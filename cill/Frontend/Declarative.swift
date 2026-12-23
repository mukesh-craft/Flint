import AppKit

// Cill declarative layer (Milestone 3).
//
// Model: nodes describe the view tree; a RenderContext owns native views
// by stable identity key. Re-rendering reconciles by key: existing views
// are updated in place, new keys mount, vanished keys teardown+detach.
// State is Observable cells; leaf nodes subscribe and update themselves,
// containers re-run their builder and reconcile structure. Unmounting
// unsubscribes everything, so post-teardown state writes are inert.

final class Observable<Value: Equatable> {
    private(set) var value: Value
    private var observers: [UUID: (Value) -> Void] = [:]

    init(_ value: Value) { self.value = value }

    func set(_ newValue: Value) {
        guard newValue != value else { return }
        value = newValue
        for observer in observers.values { observer(newValue) }
    }

    @discardableResult
    func observe(_ body: @escaping (Value) -> Void) -> UUID {
        let id = UUID()
        observers[id] = body
        return id
    }

    func removeObserver(_ id: UUID) { observers.removeValue(forKey: id) }
    var observerCount: Int { observers.count }
}

final class RenderContext {
    private(set) var views: [String: NSView] = [:]

    func obtain(_ key: String, make: () -> NSView) -> NSView {
        if let existing = views[key] { return existing }
        let created = make()
        views[key] = created
        return created
    }

    func view(forKey key: String) -> NSView? { views[key] }
    func forget(_ key: String) { views.removeValue(forKey: key) }
}

class CillNode: NSObject {
    public let key: String
    public private(set) var mountedView: NSView?

    public init(_ key: String) { self.key = key }

    func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        fatalError("CillNode.mount must be overridden")
    }

    func update(ctx: RenderContext) {}
    func teardown() { mountedView = nil }

    func attach(_ view: NSView) { mountedView = view }
}

final class TextNode<Value: Equatable>: CillNode {
    let state: Observable<Value>
    let format: (Value) -> String
    let accessibility: String?
    private var token: UUID?

    init(_ key: String, state: Observable<Value>, accessibility: String? = nil, format: @escaping (Value) -> String) {
        self.state = state
        self.format = format
        self.accessibility = accessibility
        super.init(key)
    }

    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        let label = ctx.obtain(key) {
            NSTextField(labelWithString: self.format(self.state.value))
        } as! NSTextField
        label.stringValue = format(state.value)
        if let accessibility { label.setAccessibilityLabel(accessibility) }
        attach(label)
        parent.addSubviewIfNeeded(label)
        token = state.observe { [weak label] newValue in
            label?.stringValue = self.format(newValue)
        }
        return label
    }

    override func update(ctx: RenderContext) {
        if let label = mountedView as? NSTextField {
            label.stringValue = format(state.value)
        }
    }

    override func teardown() {
        if let token { state.removeObserver(token) }
        token = nil
        super.teardown()
    }
}

final class ButtonNode: CillNode {
    let title: String
    let action: () -> Void
    let accessibility: String?

    init(_ key: String, title: String, accessibility: String? = nil, action: @escaping () -> Void) {
        self.title = title
        self.action = action
        self.accessibility = accessibility
        super.init(key)
    }

    @objc func pressed() { action() }

    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        let button = ctx.obtain(key) {
            NSButton(title: self.title, target: self, action: #selector(ButtonNode.pressed))
        } as! NSButton
        button.title = title
        button.bezelStyle = .rounded
        if let accessibility { button.setAccessibilityLabel(accessibility) }
        attach(button)
        parent.addSubviewIfNeeded(button)
        return button
    }

    override func update(ctx: RenderContext) {
        if let button = mountedView as? NSButton {
            button.title = title
            button.target = self
            button.action = #selector(ButtonNode.pressed)
        }
    }
}

final class TextFieldNode: CillNode, NSTextFieldDelegate {
    let state: Observable<String>
    private var token: UUID?
    private var suppressNextEdit = false

    init(_ key: String, state: Observable<String>) {
        self.state = state
        super.init(key)
    }

    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        let field = ctx.obtain(key) { NSTextField() } as! NSTextField
        field.delegate = self
        field.placeholderString = "Type something"
        field.stringValue = state.value
        attach(field)
        parent.addSubviewIfNeeded(field)
        token = state.observe { [weak field] newValue in
            guard let field else { return }
            if field.stringValue != newValue { field.stringValue = newValue }
        }
        return field
    }

    override func update(ctx: RenderContext) {
        if let field = mountedView as? NSTextField, field.stringValue != state.value {
            field.stringValue = state.value
        }
    }

    override func teardown() {
        if let token { state.removeObserver(token) }
        token = nil
        super.teardown()
    }

    func controlTextDidChange(_ obj: Notification) {
        guard !suppressNextEdit, let field = mountedView as? NSTextField else { return }
        state.set(field.stringValue)
    }
}

class StackNode: CillNode {
    let orientation: NSUserInterfaceLayoutOrientation
    let spacing: CGFloat
    let builder: () -> [CillNode]
    private(set) var children: [CillNode] = []
    weak var ctx: RenderContext?

    init(_ key: String, orientation: NSUserInterfaceLayoutOrientation = .vertical, spacing: CGFloat = 12, builder: @escaping () -> [CillNode]) {
        self.orientation = orientation
        self.spacing = spacing
        self.builder = builder
        super.init(key)
    }

    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        self.ctx = ctx
        let stack = ctx.obtain(key) {
            let s = NSStackView()
            s.orientation = self.orientation
            s.spacing = self.spacing
            s.edgeInsets = NSEdgeInsets(top: 20, left: 20, bottom: 20, right: 20)
            return s
        } as! NSStackView
        attach(stack)
        parent.addSubviewIfNeeded(stack)
        reconcile(ctx: ctx)
        return stack
    }

    override func update(ctx: RenderContext) {
        self.ctx = ctx
        reconcile(ctx: ctx)
    }

    func reconcile(ctx: RenderContext) {
        guard let stack = mountedView as? NSStackView else { return }
        let fresh = builder()
        let freshKeys = Set(fresh.map { $0.key })
        for old in children where !freshKeys.contains(old.key) {
            old.teardown()
            old.mountedView?.removeFromSuperview()
            ctx.forget(old.key)
        }
        // Identity: a fresh node with the same key (and type) as a live
        // child reuses the existing instance -- subscriptions and control
        // targets stay valid; only its props are refreshed via update().
        var oldByKey: [String: CillNode] = [:]
        for old in children where freshKeys.contains(old.key) { oldByKey[old.key] = old }
        var reconciled: [CillNode] = []
        for node in fresh {
            if let reused = oldByKey[node.key], type(of: reused) == type(of: node) {
                reconciled.append(reused)
            } else {
                reconciled.append(node)
            }
        }
        children = reconciled
        var expected: [NSView] = []
        for child in children {
            if let existing = child.mountedView {
                child.update(ctx: ctx)
                expected.append(existing)
            } else {
                let v = child.mount(into: stack, ctx: ctx)
                expected.append(v)
            }
        }
        // Reorder arranged subviews to builder order when needed.
        let arranged = stack.arrangedSubviews
        if arranged.count == expected.count && arranged != expected {
            for v in arranged { stack.removeArrangedSubview(v) }
            for v in expected { stack.addArrangedSubview(v) }
        }
    }

    override func teardown() {
        for child in children { child.teardown() }
        children = []
        super.teardown()
    }
}

extension NSView {
    func addSubviewIfNeeded(_ view: NSView) {
        if let stack = self as? NSStackView {
            if !stack.arrangedSubviews.contains(view) { stack.addArrangedSubview(view) }
        } else if view.superview !== self {
            addSubview(view)
        }
    }
}
