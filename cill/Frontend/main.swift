import AppKit

// Cill prototype frontend (Swift). The backend is Flint, reached only
// through the generated C ABI (cill_abi.h): direct in-process calls,
// scalars by value, borrowed strings. UI state stays in Swift; the
// button asks Flint for the next count only when clicked.

final class Controller: NSObject {
    var label: NSTextField!

    @objc func increment() {
        let n = cill_counter_next()
        label.stringValue = "Count: \(n)"
    }
}

func buildWindow() -> (NSWindow, Controller) {
    let controller = Controller()
    let window = NSWindow(
        contentRect: NSRect(x: 0, y: 0, width: 460, height: 300),
        styleMask: [.titled, .closable, .miniaturizable, .resizable],
        backing: .buffered,
        defer: false
    )
    window.title = "Cill Prototype"
    let stack = NSStackView()
    stack.orientation = .vertical
    stack.spacing = 16
    stack.edgeInsets = NSEdgeInsets(top: 24, left: 24, bottom: 24, right: 24)
    let greeting = NSTextField(labelWithString: String(cString: cill_greeting()))
    greeting.font = NSFont.systemFont(ofSize: 20, weight: .semibold)
    greeting.alignment = .center
    let count = NSTextField(labelWithString: "Count: 0")
    count.font = NSFont.systemFont(ofSize: 28, weight: .bold)
    count.alignment = .center
    controller.label = count
    let button = NSButton(title: "Increment (Flint backend)", target: controller, action: #selector(Controller.increment))
    button.bezelStyle = .rounded
    button.keyEquivalent = "\r"
    stack.addArrangedSubview(greeting)
    stack.addArrangedSubview(count)
    stack.addArrangedSubview(button)
    window.contentView = stack
    window.center()
    return (window, controller)
}

let app = NSApplication.shared
app.setActivationPolicy(.regular)
let (window, _) = buildWindow()

if ProcessInfo.processInfo.environment["CILL_SELFTEST"] != nil {
    // Headless proof of the boundary: same calls the button makes.
    print("abi_version=\(cill_abi_version())")
    print("add(20,22)=\(cill_add(20, 22))")
    print("greeting=\(String(cString: cill_greeting()))")
    print("counter=\(cill_counter_next()),\(cill_counter_next()),\(cill_counter_next())")
    print("selftest ok")
} else {
    window.makeKeyAndOrderFront(nil)
    app.activate(ignoringOtherApps: true)
    app.run()
}
