import Foundation
import UserNotifications

// Cill Milestone 5: Swift-facing services over the Flint ABI.
// Async work runs on Flint worker threads; Swift polls via poll()
// inside structured concurrency, so the main thread never blocks.
// Strings crossing the ABI are borrowed: copied into Swift String
// immediately at the boundary (String(cString:) copies).

func cillAsyncSquare(_ x: Int64) async -> Int64 {
    let id = cill_task_start(x)
    if id < 0 { return -1 }
    while true {
        let state = cill_task_poll(id)
        if state == 1 { return cill_task_result(id) }
        if state != 0 { return -1 }
        try? await Task.sleep(nanoseconds: 2_000_000)
    }
}

func cillReadFile(_ path: String) -> String {
    guard let ptr = cill_file_read(path) else { return "" }
    return String(cString: ptr)
}

@discardableResult
func cillWriteFile(_ path: String, _ text: String) -> Int64 {
    cill_file_write(path, text)
}

func cillHTTPGet(_ url: String) -> String {
    guard let ptr = cill_http_get(url) else { return "" }
    return String(cString: ptr)
}

@discardableResult
func cillDBOpen(_ path: String) -> Int64 { cill_db_open(path) }

@discardableResult
func cillDBSet(_ key: String, _ value: String) -> Int64 { cill_db_set(key, value) }

func cillDBGet(_ key: String) -> String {
    String(cString: cill_db_get(key)!)
}

@discardableResult
func cillDBClose() -> Int64 { cill_db_close() }

// Posts a local notification. Returns false when authorization is
// denied or unavailable (e.g. unbundled binaries) -- never traps.
func postNotification(title: String, body: String) async -> Bool {
    let center = UNUserNotificationCenter.current()
    do {
        let granted = try await center.requestAuthorization(options: [.alert, .sound])
        if !granted { return false }
    } catch {
        print("notification auth unavailable: \(error.localizedDescription)")
        return false
    }
    let content = UNMutableNotificationContent()
    content.title = title
    content.body = body
    content.sound = .default
    let request = UNNotificationRequest(identifier: UUID().uuidString, content: content, trigger: nil)
    do {
        try await center.add(request)
        return true
    } catch {
        print("notification schedule failed: \(error.localizedDescription)")
        return false
    }
}
