import AppKit

// Cill Milestone 2 frontend (Swift). AppKit windows/controls owned by
// an AppController with an explicit window registry (lifecycle).
// Backend work goes through the C ABI only when the user acts:
// counter increments, text transform, and the KV store are Flint calls;
// typing in the field itself never crosses the boundary.

final class AppController: NSObject, NSWindowDelegate {
    var windows: [NSWindow] = []
    var countLabel: NSTextField!
    var incrementButton: NSButton!
    var field: NSTextField!
    var resultLabel: NSTextField!
    var kvLabel: NSTextField!

    @objc func increment() {
        let n = cill_counter_next()
        countLabel.stringValue = "Count: \(n)"
    }

    @objc func transform() {
        let up = cill_upper(field.stringValue)!
        resultLabel.stringValue = String(cString: up)
    }

    @objc func saveKV() {
        _ = cill_kv_set(0, field.stringValue)
        showKV()
    }

    @objc func showKV() {
        kvLabel.stringValue = String(cString: cill_kv_get(0)!)
    }

    @objc func newWindow() {
        let w = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 340, height: 200),
            styleMask: [.titled, .closable],
            backing: .buffered, defer: false)
        w.title = "Secondary"
        w.delegate = self
        let label = NSTextField(labelWithString: "Secondary window")
        label.alignment = .center
        label.translatesAutoresizingMaskIntoConstraints = false
        w.contentView = label
        w.center()
        windows.append(w)
        w.makeKeyAndOrderFront(nil)
    }

    func windowWillClose(_ notification: Notification) {
        if let w = notification.object as? NSWindow {
            windows.removeAll { $0 === w }
        }
    }
}

func buildMainWindow(_ controller: AppController) -> NSWindow {
    let window = NSWindow(
        contentRect: NSRect(x: 0, y: 0, width: 520, height: 380),
        styleMask: [.titled, .closable, .miniaturizable, .resizable],
        backing: .buffered, defer: false)
    window.title = "Cill Prototype"
    window.delegate = controller
    let stack = NSStackView()
    stack.orientation = .vertical
    stack.spacing = 14
    stack.edgeInsets = NSEdgeInsets(top: 24, left: 24, bottom: 24, right: 24)
    let greeting = NSTextField(labelWithString: String(cString: cill_greeting()!))
    greeting.font = NSFont.systemFont(ofSize: 20, weight: .semibold)
    greeting.alignment = .center
    let count = NSTextField(labelWithString: "Count: 0")
    count.font = NSFont.systemFont(ofSize: 28, weight: .bold)
    count.alignment = .center
    controller.countLabel = count
    let button = NSButton(title: "Increment (Flint backend)", target: controller, action: #selector(AppController.increment))
    button.bezelStyle = .rounded
    button.keyEquivalent = "\r"
    controller.incrementButton = button
    let field = NSTextField()
    field.placeholderString = "Type text, then transform in Flint"
    controller.field = field
    let transformBtn = NSButton(title: "Uppercase in Flint", target: controller, action: #selector(AppController.transform))
    transformBtn.bezelStyle = .rounded
    let result = NSTextField(labelWithString: "—")
    result.alignment = .center
    controller.resultLabel = result
    let kvRow = NSStackView()
    kvRow.orientation = .horizontal
    kvRow.spacing = 10
    let saveBtn = NSButton(title: "Save to backend", target: controller, action: #selector(AppController.saveKV))
    saveBtn.bezelStyle = .rounded
    let showBtn = NSButton(title: "Read backend", target: controller, action: #selector(AppController.showKV))
    showBtn.bezelStyle = .rounded
    let kv = NSTextField(labelWithString: "(backend slot 0 empty)")
    controller.kvLabel = kv
    kvRow.addArrangedSubview(saveBtn)
    kvRow.addArrangedSubview(showBtn)
    kvRow.addArrangedSubview(kv)
    let newWinBtn = NSButton(title: "New Window", target: controller, action: #selector(AppController.newWindow))
    newWinBtn.bezelStyle = .rounded
    stack.addArrangedSubview(greeting)
    stack.addArrangedSubview(count)
    stack.addArrangedSubview(button)
    stack.addArrangedSubview(field)
    stack.addArrangedSubview(transformBtn)
    stack.addArrangedSubview(result)
    stack.addArrangedSubview(kvRow)
    stack.addArrangedSubview(newWinBtn)
    window.contentView = stack
    window.center()
    return window
}

let app = NSApplication.shared
app.setActivationPolicy(.regular)
// The controller MUST stay alive for the app lifetime: NSButton holds
// its target weakly, so discarding it silently disconnects every control
// (this was the dead-button bug in the first prototype build).
let controller = AppController()
let window = buildMainWindow(controller)
controller.windows.append(window)

if ProcessInfo.processInfo.environment["CILL_SELFTEST"] != nil {
    print("abi_version=\(cill_abi_version())")
    print("add(20,22)=\(cill_add(20, 22))")
    print("greeting=\(String(cString: cill_greeting()!))")
    controller.incrementButton.sendAction(controller.incrementButton.action, to: controller.incrementButton.target)
    print("after_click=\(controller.countLabel.stringValue)")
    controller.field.stringValue = "hello cill"
    controller.transform()
    print("upper=\(controller.resultLabel.stringValue)")
    controller.saveKV()
    print("kv=\(controller.kvLabel.stringValue)")
    controller.newWindow()
    print("windows_open=\(controller.windows.count)")
    if let extra = controller.windows.last { extra.close() }
    print("windows_after_close=\(controller.windows.count)")
    print("selftest ok")
} else {
    window.makeKeyAndOrderFront(nil)
    app.activate(ignoringOtherApps: true)
    app.run()
}
