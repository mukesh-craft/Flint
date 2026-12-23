import AppKit
import Darwin

// Cill Milestone 3 frontend: declarative Swift UI over the Flint ABI.
// The screen is a node tree rebuilt declaratively from Observable state;
// reconciliation preserves native views by identity key. Backend calls
// happen only on user action (button clicks), never per keystroke.

final class DeclarativeScreen {
    let ctx = RenderContext()
    let count = Observable(0)
    let name = Observable("")
    let upper = Observable("")
    let bigText = Observable("Big number!")
    let titleText = Observable("Reactive Counter")
    private var tokens: [UUID] = []
    private var root: StackNode!

    func buildRoot() -> StackNode {
        let countBox = count
        let nameBox = name
        let upperBox = upper
        let bigBox = bigText
        let titleBox = titleText
        let root = StackNode("root", spacing: 14) {
            var nodes: [CillNode] = [
                TextNode("title", state: titleBox) { $0 },
                TextNode("count", state: countBox) { "Count: \($0)" },
            ]
            if countBox.value >= 5 {
                nodes.append(TextNode("big", state: bigBox) { $0 })
            }
            nodes.append(ButtonNode("inc", title: "Increment (Flint backend)") {
                countBox.set(Int(cill_counter_next()))
            })
            nodes.append(TextFieldNode("name", state: nameBox))
            nodes.append(TextNode("echo", state: nameBox) { "Echo: \($0)" })
            nodes.append(ButtonNode("upper-btn", title: "Uppercase in Flint") {
                upperBox.set(String(cString: cill_upper(nameBox.value)!))
            })
            nodes.append(TextNode("upper-out", state: upperBox) { $0.isEmpty ? "—" : $0 })
            return nodes
        }
        self.root = root
        return root
    }

    func mount(into parent: NSView) -> NSView {
        let rootView = buildRoot().mount(into: parent, ctx: ctx)
        if let title = ctx.view(forKey: "title") as? NSTextField {
            title.font = NSFont.systemFont(ofSize: 24, weight: .bold)
            title.alignment = .center
        }
        if let countLabel = ctx.view(forKey: "count") as? NSTextField {
            countLabel.font = NSFont.systemFont(ofSize: 30, weight: .semibold)
            countLabel.alignment = .center
        }
        if let big = ctx.view(forKey: "big") as? NSTextField {
            big.font = NSFont.systemFont(ofSize: 18, weight: .semibold)
        }
        // Structural state changes re-run the builder; leaf subscriptions
        // handle value-only updates without reconciliation.
        tokens.append(count.observe { [weak self] _ in
            guard let self else { return }
            self.root.update(ctx: self.ctx)
        })
        tokens.append(name.observe { [weak self] _ in
            guard let self else { return }
            self.root.update(ctx: self.ctx)
        })
        return rootView
    }

    func teardown() {
        for token in tokens {
            count.removeObserver(token)
            name.removeObserver(token)
        }
        tokens = []
        root?.teardown()
    }
}

func makeWindow(screen: DeclarativeScreen) -> NSWindow {
    let window = NSWindow(
        contentRect: NSRect(x: 0, y: 0, width: 520, height: 420),
        styleMask: [.titled, .closable, .miniaturizable, .resizable],
        backing: .buffered, defer: false)
    window.title = "Cill Declarative"
    let host = NSView()
    host.translatesAutoresizingMaskIntoConstraints = false
    window.contentView = host
    let rootView = screen.mount(into: host)
    rootView.translatesAutoresizingMaskIntoConstraints = false
    NSLayoutConstraint.activate([
        rootView.leadingAnchor.constraint(equalTo: host.leadingAnchor),
        rootView.trailingAnchor.constraint(equalTo: host.trailingAnchor),
        rootView.topAnchor.constraint(equalTo: host.topAnchor),
        rootView.bottomAnchor.constraint(equalTo: host.bottomAnchor),
    ])
    window.center()
    return window
}

let app = NSApplication.shared
app.setActivationPolicy(.regular)
let screen = DeclarativeScreen()
let window = makeWindow(screen: screen)

if ProcessInfo.processInfo.environment["CILL_SELFTEST"] != nil {
    var failures = 0
    func check(_ cond: Bool, _ name: String) {
        if cond { print("ok: \(name)") } else { failures += 1; print("FAIL: \(name)") }
    }
    func label(_ key: String) -> String {
        (screen.ctx.view(forKey: key) as? NSTextField)?.stringValue ?? "<missing>"
    }
    func click(_ key: String) {
        guard let button = screen.ctx.view(forKey: key) as? NSButton else { return }
        button.sendAction(button.action, to: button.target)
    }
    check(label("count") == "Count: 0", "initial declarative render")
    let incBefore = ObjectIdentifier(screen.ctx.view(forKey: "inc")!)
    click("inc")
    check(label("count") == "Count: 1", "state subscription updates label")
    for _ in 0..<4 { click("inc") }
    check(label("count") == "Count: 5", "backend counter drives Swift state")
    check(screen.ctx.view(forKey: "big") != nil && label("big") == "Big number!",
          "conditional node mounted at threshold")
    let incAfter = ObjectIdentifier(screen.ctx.view(forKey: "inc")!)
    check(incBefore == incAfter, "reconciliation preserves button identity")
    // Binding: field -> state -> echo label, then state -> field.
    let field = screen.ctx.view(forKey: "name") as! NSTextField
    field.stringValue = "hello"
    let note = Notification(name: NSTextField.textDidChangeNotification, object: field)
    (field.delegate as? TextFieldNode)?.controlTextDidChange(note)
    check(screen.name.value == "hello" && label("echo") == "Echo: hello",
          "typing updates state and echo")
    screen.name.set("from state")
    check(field.stringValue == "from state", "state writes back to field")
    click("upper-btn")
    check(label("upper-out") == "FROM STATE", "backend transform updates label")
    // Teardown: subscriptions die, later state writes are inert for views.
    let frozen = label("count")
    screen.teardown()
    screen.count.set(99)
    check(label("count") == frozen, "after teardown views no longer update")
    print(failures == 0 ? "selftest ok" : "selftest FAILED")
    Darwin.exit(failures == 0 ? 0 : 1)
} else {
    window.makeKeyAndOrderFront(nil)
    app.activate(ignoringOtherApps: true)
    app.run()
}
