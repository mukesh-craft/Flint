import AppKit

// Cill Milestone 4 components: lists, tables, toolbar, menus, dialogs,
// navigation. Native AppKit controls driven by Observable state,
// mounted through the same identity reconciliation as Declarative.swift.

// MARK: - List

final class ListNode: CillNode, NSTableViewDataSource, NSTableViewDelegate {
    let items: Observable<[String]>
    let selection: Observable<Int>
    private var token: UUID?

    init(_ key: String, items: Observable<[String]>, selection: Observable<Int>) {
        self.items = items
        self.selection = selection
        super.init(key)
    }

    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        let scroll = ctx.obtain(key) {
            let sv = NSScrollView()
            let tv = NSTableView()
            let col = NSTableColumn(identifier: NSUserInterfaceItemIdentifier("c"))
            col.width = 320
            tv.addTableColumn(col)
            tv.headerView = nil
            tv.dataSource = self
            tv.delegate = self
            sv.documentView = tv
            sv.hasVerticalScroller = true
            sv.borderType = .noBorder
            sv.translatesAutoresizingMaskIntoConstraints = false
            sv.widthAnchor.constraint(equalToConstant: 340).isActive = true
            sv.heightAnchor.constraint(equalToConstant: 220).isActive = true
            return sv
        } as! NSScrollView
        attach(scroll)
        parent.addSubviewIfNeeded(scroll)
        reload()
        token = items.observe { [weak self] _ in self?.reload() }
        return scroll
    }

    private func reload() {
        guard let scroll = mountedView as? NSScrollView,
              let tv = scroll.documentView as? NSTableView else { return }
        tv.reloadData()
    }

    override func teardown() {
        if let token { items.removeObserver(token) }
        token = nil
        super.teardown()
    }

    func numberOfRows(in tableView: NSTableView) -> Int { items.value.count }

    func tableView(_ tableView: NSTableView, viewFor tableColumn: NSTableColumn?, row: Int) -> NSView? {
        let cell = (tableView.makeView(withIdentifier: NSUserInterfaceItemIdentifier("cell"), owner: self) as? NSTableCellView) ?? NSTableCellView()
        let tf: NSTextField
        if let existing = cell.textField {
            tf = existing
        } else {
            tf = NSTextField(labelWithString: "")
            tf.tag = 1
            tf.translatesAutoresizingMaskIntoConstraints = false
            cell.addSubview(tf)
            NSLayoutConstraint.activate([
                tf.leadingAnchor.constraint(equalTo: cell.leadingAnchor, constant: 8),
                tf.trailingAnchor.constraint(equalTo: cell.trailingAnchor, constant: -8),
                tf.centerYAnchor.constraint(equalTo: cell.centerYAnchor),
            ])
        }
        tf.stringValue = items.value[row]
        return cell
    }

    func tableViewSelectionDidChange(_ notification: Notification) {
        guard let tv = notification.object as? NSTableView else { return }
        let row = tv.selectedRow
        if row >= 0 { selection.set(row) }
    }
}

// MARK: - Table

final class TableNode: CillNode, NSTableViewDataSource {
    let headers: [String]
    let rows: Observable<[[String]]>
    private var token: UUID?
    private var configured = false

    init(_ key: String, headers: [String], rows: Observable<[[String]]>) {
        self.headers = headers
        self.rows = rows
        super.init(key)
    }

    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        let scroll = ctx.obtain(key) {
            let sv = NSScrollView()
            let tv = NSTableView()
            if !self.configured {
                for (idx, title) in self.headers.enumerated() {
                    let col = NSTableColumn(identifier: NSUserInterfaceItemIdentifier("\(idx)"))
                    col.title = title
                    col.width = 140
                    tv.addTableColumn(col)
                }
                self.configured = true
            }
            tv.dataSource = self
            sv.documentView = tv
            sv.hasVerticalScroller = true
            sv.borderType = .lineBorder
            sv.translatesAutoresizingMaskIntoConstraints = false
            sv.widthAnchor.constraint(equalToConstant: 460).isActive = true
            sv.heightAnchor.constraint(equalToConstant: 180).isActive = true
            return sv
        } as! NSScrollView
        attach(scroll)
        parent.addSubviewIfNeeded(scroll)
        reload()
        token = rows.observe { [weak self] _ in self?.reload() }
        return scroll
    }

    private func reload() {
        guard let scroll = mountedView as? NSScrollView,
              let tv = scroll.documentView as? NSTableView else { return }
        tv.reloadData()
    }

    override func teardown() {
        if let token { rows.removeObserver(token) }
        token = nil
        super.teardown()
    }

    func numberOfRows(in tableView: NSTableView) -> Int { rows.value.count }

    func tableView(_ tableView: NSTableView, viewFor tableColumn: NSTableColumn?, row: Int) -> NSView? {
        guard let tableColumn else { return nil }
        let colIdx = tableView.column(withIdentifier: tableColumn.identifier)
        let cell = (tableView.makeView(withIdentifier: NSUserInterfaceItemIdentifier("tcell"), owner: self) as? NSTableCellView) ?? NSTableCellView()
        let tf: NSTextField
        if let existing = cell.textField {
            tf = existing
        } else {
            tf = NSTextField(labelWithString: "")
            tf.tag = 1
            tf.translatesAutoresizingMaskIntoConstraints = false
            cell.addSubview(tf)
            NSLayoutConstraint.activate([
                tf.leadingAnchor.constraint(equalTo: cell.leadingAnchor, constant: 8),
                tf.trailingAnchor.constraint(equalTo: cell.trailingAnchor, constant: -8),
                tf.centerYAnchor.constraint(equalTo: cell.centerYAnchor),
            ])
        }
        let rowValues = rows.value[row]
        tf.stringValue = (colIdx >= 0 && colIdx < rowValues.count) ? rowValues[colIdx] : ""
        return cell
    }
}

// MARK: - Navigation stack

final class NavigationStackNode: CillNode {
    private(set) var screens: [CillNode] = []
    weak var ctx: RenderContext?
    private var stackView: NSStackView?

    init(_ key: String, root: CillNode) {
        super.init(key)
        screens = [root]
    }

    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        self.ctx = ctx
        let stack = ctx.obtain(key) {
            let s = NSStackView()
            s.orientation = .vertical
            s.spacing = 10
            s.translatesAutoresizingMaskIntoConstraints = false
            return s
        } as! NSStackView
        attach(stack)
        stackView = stack
        parent.addSubviewIfNeeded(stack)
        if let first = screens.first {
            _ = first.mount(into: stack, ctx: ctx)
        }
        refreshVisibility()
        return stack
    }

    var depth: Int { screens.count }

    func push(_ node: CillNode) {
        guard let ctx, let stack = stackView else { return }
        screens.append(node)
        _ = node.mount(into: stack, ctx: ctx)
        refreshVisibility()
    }

    @discardableResult
    func pop() -> CillNode? {
        guard screens.count > 1 else { return nil }
        let popped = screens.removeLast()
        popped.teardown()
        popped.mountedView?.removeFromSuperview()
        ctx?.forget(popped.key)
        refreshVisibility()
        return popped
    }

    private func refreshVisibility() {
        for (idx, screen) in screens.enumerated() {
            screen.mountedView?.isHidden = idx != screens.count - 1
        }
    }

    override func teardown() {
        for screen in screens { screen.teardown() }
        screens = []
        super.teardown()
    }
}

// MARK: - Toolbar

struct ToolbarItemSpec {
    var id: String
    var label: String
    var symbol: String? = nil
    var isSearch: Bool = false
    var placeholder: String = "Search"
    var action: (() -> Void)? = nil
    var onSearch: ((String) -> Void)? = nil
}

final class ToolbarController: NSObject, NSToolbarDelegate {
    private var itemsById: [String: NSToolbarItem] = [:]
    private var order: [String] = []
    private(set) var searchField: NSSearchField?

    func makeToolbar(identifier: String, specs: [ToolbarItemSpec]) -> NSToolbar {
        let toolbar = NSToolbar(identifier: identifier)
        toolbar.delegate = self
        toolbar.allowsUserCustomization = false
        toolbar.displayMode = .iconAndLabel
        for spec in specs {
            let item = NSToolbarItem(itemIdentifier: NSToolbarItem.Identifier(spec.id))
            item.label = spec.label
            item.paletteLabel = spec.label
            item.toolTip = spec.label
            if spec.isSearch {
                let field = NSSearchField()
                field.placeholderString = spec.placeholder
                field.translatesAutoresizingMaskIntoConstraints = false
                field.widthAnchor.constraint(equalToConstant: 220).isActive = true
                field.target = self
                field.action = #selector(searchChanged(_:))
                if let onSearch = spec.onSearch {
                    objc_setAssociatedObject(field, &searchHandlerKey, onSearch as AnyObject, .OBJC_ASSOCIATION_RETAIN_NONATOMIC)
                }
                searchField = field
                item.view = field
            } else {
                let button = NSButton(title: spec.label, target: self, action: #selector(itemPressed(_:)))
                button.bezelStyle = .rounded
                button.tag = order.count
                if let symbol = spec.symbol,
                   let image = NSImage(systemSymbolName: symbol, accessibilityDescription: nil) {
                    button.image = image
                    button.imagePosition = .imageLeft
                }
                if let action = spec.action {
                    objc_setAssociatedObject(button, &actionHandlerKey, action as AnyObject, .OBJC_ASSOCIATION_RETAIN_NONATOMIC)
                }
                item.view = button
            }
            itemsById[spec.id] = item
            order.append(spec.id)
        }
        return toolbar
    }

    @objc func itemPressed(_ sender: NSButton) {
        let handler = objc_getAssociatedObject(sender, &actionHandlerKey) as? () -> Void
        handler?()
    }

    @objc func searchChanged(_ sender: NSSearchField) {
        let handler = objc_getAssociatedObject(sender, &searchHandlerKey) as? (String) -> Void
        handler?(sender.stringValue)
    }

    func toolbar(_ toolbar: NSToolbar, itemForItemIdentifier itemIdentifier: NSToolbarItem.Identifier, willBeInsertedIntoToolbar flag: Bool) -> NSToolbarItem? {
        itemsById[itemIdentifier.rawValue]
    }

    func toolbarDefaultItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        order.map { NSToolbarItem.Identifier($0) }
    }

    func toolbarAllowedItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        order.map { NSToolbarItem.Identifier($0) }
    }

    func toolbarSelectableItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] { [] }
}

private var actionHandlerKey: UInt8 = 0
private var searchHandlerKey: UInt8 = 0

// MARK: - Menus and shortcuts

struct MenuItemSpec {
    var title: String
    var key: String = ""
    var modifiers: NSEvent.ModifierFlags = [.command]
    var action: () -> Void
}

final class MenuController: NSObject {
    private var handlers: [String: () -> Void] = [:]

    @objc func pressed(_ sender: NSMenuItem) {
        let key = sender.representedObject as? String ?? sender.title
        handlers[key]?()
    }

    func install(menus: [(title: String, items: [MenuItemSpec])]) {
        let mainMenu = NSMenu()
        let appMenuItem = NSMenuItem()
        let appMenu = NSMenu()
        let appName = ProcessInfo.processInfo.processName
        let quit = NSMenuItem(title: "Quit \(appName)", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        appMenu.addItem(quit)
        appMenuItem.submenu = appMenu
        mainMenu.addItem(appMenuItem)
        for spec in menus {
            let menu = NSMenu(title: spec.title)
            for item in spec.items {
                let handlerKey = "\(spec.title)|\(item.title)"
                let menuItem = NSMenuItem(title: item.title, action: #selector(MenuController.pressed), keyEquivalent: item.key)
                menuItem.keyEquivalentModifierMask = item.modifiers
                menuItem.target = self
                menuItem.representedObject = handlerKey
                handlers[handlerKey] = item.action
                menu.addItem(menuItem)
            }
            let top = NSMenuItem()
            top.submenu = menu
            mainMenu.addItem(top)
        }
        NSApp.mainMenu = mainMenu
    }
}

// MARK: - Dialogs

func makeAlert(title: String, message: String, buttons: [String]) -> NSAlert {
    let alert = NSAlert()
    alert.messageText = title
    alert.informativeText = message
    alert.alertStyle = .informational
    for button in buttons { alert.addButton(withTitle: button) }
    return alert
}

@discardableResult
func runAlert(_ alert: NSAlert) -> Int {
    alert.runModal().rawValue - NSApplication.ModalResponse.alertFirstButtonReturn.rawValue
}
