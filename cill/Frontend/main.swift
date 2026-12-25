import AppKit
import Darwin

// Cill Milestone 4 demo: toolbar search filtering a list, navigation
// stack (list -> detail with a table), menus with shortcuts, an
// alert dialog, and accessibility labels -- all declarative Swift
// nodes over the Flint ABI backend. Self-test drives the real
// AppKit paths (selection, performKeyEquivalent, toolbar actions).

final class FileScreen {
    let ctx = RenderContext()
    let allItems = ["README.md", "main.swift", "notes.txt", "photo.png"]
    let items = Observable<[String]>([])
    let selection = Observable(-1)
    let detailName = Observable("")
    let detailRows = Observable<[[String]]>([])
    let asyncText = Observable("async: idle")
    let fileText = Observable("file: idle")
    let dbText = Observable("db: idle")
    let httpText = Observable("http: idle")
    let webNode = WebViewNode("web")
    let toolbarController = ToolbarController()
    let menuController = MenuController()
    var nav: NavigationStackNode!
    private var tokens: [UUID] = []

    func buildRoot() -> StackNode {
        let itemsBox = items
        let selectionBox = selection
        let asyncBox = asyncText
        let fileBox = fileText
        let dbBox = dbText
        let httpBox = httpText
        let web = webNode
        let titleBox = Observable("Files")
        let root = StackNode("root", spacing: 12) {
            [
                TextNode("title", state: titleBox) { $0 },
                ListNode("files", items: itemsBox, selection: selectionBox),
                ButtonNode("async-btn", title: "Async square (7) via Flint") {
                    Task { asyncBox.set("async: 7^2 = " + String(await cillAsyncSquare(7))) }
                },
                TextNode("async-out", state: asyncBox) { $0 },
                ButtonNode("file-btn", title: "File roundtrip") {
                    _ = cillWriteFile("/tmp/cill_note.txt", "hello from swift")
                    fileBox.set("file: " + cillReadFile("/tmp/cill_note.txt"))
                },
                TextNode("file-out", state: fileBox) { $0 },
                ButtonNode("db-btn", title: "DB roundtrip") {
                    _ = cillDBOpen("/tmp/cill_demo.db")
                    _ = cillDBSet("greeting", "from swift")
                    dbBox.set("db: " + cillDBGet("greeting"))
                },
                TextNode("db-out", state: dbBox) { $0 },
                ButtonNode("http-btn", title: "HTTP via Flint") {
                    let body = cillHTTPGet("https://example.com")
                    httpBox.set(body.contains("Example Domain") ? "http: example.com ok" : "http: failed")
                },
                TextNode("http-out", state: httpBox) { $0 },
                web,
                TextNode("sel", state: selectionBox) { "Selected: \($0)" },
            ]
        }
        return root
    }

    func buildDetail() -> StackNode {
        let nameBox = detailName
        let rowsBox = detailRows
        let navRef = nav
        let detail = StackNode("detail", spacing: 12) {
            [
                ButtonNode("back", title: "Back", accessibility: "Go back") {
                    _ = navRef?.pop()
                },
                TextNode("detail-title", state: nameBox) { $0 },
                TableNode("attrs", headers: ["Name", "Value"], rows: rowsBox),
            ]
        }
        return detail
    }

    func mount(into parent: NSView) -> NSView {
        let rootNode = buildRoot()
        nav = NavigationStackNode("nav", root: rootNode)
        let view = nav.mount(into: parent, ctx: ctx)
        if let title = ctx.view(forKey: "title") as? NSTextField {
            title.font = NSFont.systemFont(ofSize: 22, weight: .bold)
        }
        tokens.append(selection.observe { [weak self] idx in
            guard let self, idx >= 0, idx < self.items.value.count else { return }
            let name = self.items.value[idx]
            self.detailName.set(name)
            let kind = name.hasSuffix(".swift") ? "Swift source" : (name.hasSuffix(".md") ? "Markdown" : "File")
            self.detailRows.set([[name, kind], ["Path", name]])
            if self.nav.depth == 1 {
                self.nav.push(self.buildDetail())
            }
        })
        items.set(allItems)
        webNode.load(urlString: "https://example.com")
        return view
    }

    func teardown() {
        for token in tokens { selection.removeObserver(token) }
        tokens = []
        nav?.teardown()
    }
}

func makeWindow(screen: FileScreen) -> NSWindow {
    let window = NSWindow(
        contentRect: NSRect(x: 0, y: 0, width: 980, height: 920),
        styleMask: [.titled, .closable, .miniaturizable, .resizable],
        backing: .buffered, defer: false)
    window.title = "Cill Files"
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
    let toolbar = screen.toolbarController.makeToolbar(identifier: "main", specs: [
        ToolbarItemSpec(id: "search", label: "Search", isSearch: true, placeholder: "Filter files", onSearch: { query in
            if query.isEmpty {
                screen.items.set(screen.allItems)
            } else {
                screen.items.set(screen.allItems.filter { $0.lowercased().contains(query.lowercased()) })
            }
        }),
        ToolbarItemSpec(id: "refresh", label: "Refresh", symbol: "arrow.clockwise") {
            screen.items.set(screen.allItems)
        },
    ])
    window.toolbar = toolbar
    if #available(macOS 11.0, *) { window.toolbarStyle = .unified }
    window.center()
    return window
}

let app = NSApplication.shared
_ = cill_init()
app.setActivationPolicy(.regular)
let screen = FileScreen()
let window = makeWindow(screen: screen)
screen.menuController.install(menus: [
    (title: "File", items: [
        MenuItemSpec(title: "Back", key: "\u{1b}", modifiers: []) { _ = screen.nav.pop() },
    ]),
])

if ProcessInfo.processInfo.environment["CILL_SELFTEST"] != nil {
    var failures = 0
    func check(_ cond: Bool, _ name: String) {
        if cond { print("ok: \(name)") } else { failures += 1; print("FAIL: \(name)") }
    }
    func tableView(_ key: String) -> NSTableView? {
        guard let scroll = screen.ctx.view(forKey: key) as? NSScrollView else { return nil }
        return scroll.documentView as? NSTableView
    }
    let files = tableView("files")
    check(files?.numberOfRows == 4, "list renders 4 rows")
    files?.selectRowIndexes([1], byExtendingSelection: false)
    check(screen.selection.value == 1, "selection observer sets state")
    check(screen.nav.depth == 2, "selection pushes detail (navigation)")
    check(((screen.ctx.view(forKey: "detail-title") as? NSTextField)?.stringValue ?? "") == "main.swift", "detail shows selected item")
    let attrs = tableView("attrs")
    check(attrs?.numberOfRows == 2, "detail table renders 2 rows")
    check((screen.ctx.view(forKey: "back") as? NSButton)?.accessibilityLabel() == "Go back", "button accessibility label")
    _ = screen.nav.pop()
    check(screen.nav.depth == 1, "pop returns to list")
    screen.toolbarController.searchField?.stringValue = "main"
    if let field = screen.toolbarController.searchField {
        screen.toolbarController.searchChanged(field)
    }
    check(screen.items.value == ["main.swift"], "toolbar search filters list")
    check(window.toolbar != nil, "toolbar attached to window")
    screen.items.set(screen.allItems)
    files?.selectRowIndexes([0], byExtendingSelection: false)
    let pushed = screen.nav.depth == 2
    let escEvent = NSEvent.keyEvent(with: .keyDown, location: .zero, modifierFlags: [], timestamp: 0, windowNumber: 0, context: nil, characters: "\u{1b}", charactersIgnoringModifiers: "\u{1b}", isARepeat: false, keyCode: 53)!
    let escHandled = NSApp.mainMenu?.performKeyEquivalent(with: escEvent) ?? false
    check(pushed && escHandled && screen.nav.depth == 1, "Esc shortcut pops navigation")
    // M5 services: async tasks, files, database, HTTP, bench.
    let sem = DispatchSemaphore(value: 0)
    var asyncResult: Int64 = -1
    Task { asyncResult = await cillAsyncSquare(7); sem.signal() }
    _ = sem.wait(timeout: .now() + 10)
    check(asyncResult == 49, "async square completes via Flint thread")
    let longId = cill_task_start(-1)
    _ = cill_task_cancel(longId)
    var cst: Int64 = 0
    var spins = 0
    while cst == 0 && spins < 500 {
        Thread.sleep(forTimeInterval: 0.01)
        cst = cill_task_poll(longId)
        spins += 1
    }
    check(cst == 2, "long task cancels cooperatively")
    _ = cillWriteFile("/tmp/cill_note.txt", "hello from swift")
    check(cillReadFile("/tmp/cill_note.txt") == "hello from swift", "file write/read roundtrip")
    try? FileManager.default.removeItem(atPath: "/tmp/cill_test.db")
    check(cillDBOpen("/tmp/cill_test.db") >= 1, "db opens")
    _ = cillDBSet("greeting", "from swift")
    check(cillDBGet("greeting") == "from swift", "db set/get roundtrip")
    _ = cillDBClose()
    let httpBody = cillHTTPGet("https://example.com")
    check(httpBody.contains("Example Domain"), "http get via Flint backend")
    let benchStart = DispatchTime.now()
    var acc: Int64 = 0
    for i in 0..<100000 { acc += cill_add(Int64(i), 1) }
    let benchMs = Double(DispatchTime.now().uptimeNanoseconds - benchStart.uptimeNanoseconds) / 1_000_000.0
    print("bench_add_100k_ms=\(Int(benchMs))")
    check(acc > 0, "backend add bench completed")
    // M6 webview policy + restricted JS bridge.
    check(WebViewNode.decidePolicy(for: URL(string: "https://example.com")) == .allow, "webview allows https")
    check(WebViewNode.decidePolicy(for: URL(string: "ftp://example.com")) == .cancel, "webview cancels ftp scheme")
    check(screen.webNode.bridge.handleCommand(["cmd": "ping"]) == "pong", "js bridge ping")
    check(screen.webNode.bridge.handleCommand(["cmd": "nope"]) == nil, "js bridge rejects unknown command")
    let alert = makeAlert(title: "About Cill", message: "M4 components", buttons: ["OK", "Cancel"])
    check(alert.buttons.count == 2, "alert dialog constructed with 2 buttons")
    // Production frontend layer: sidebar split, chart/canvas/editor
    // binding, modifiers, and the Swift-side hardware/GPU probe.
    let prodCtx = RenderContext()
    let prodParent = NSView(frame: NSRect(x: 0, y: 0, width: 900, height: 600))
    let prodEditor = Observable("hello cill")
    let prodChart = Observable<[Double]>([1, 4, 2, 8])
    let prodSelection = Observable(-1)
    let prodItems = Observable<[String]>(["Overview", "Editor", "Chart"])
    let prodSidebar = SidebarSplit("prod-main", sidebarWidth: 200, sidebar: {
        [ListNode("prod-nav", items: prodItems, selection: prodSelection)]
    }, content: {
        VStack("prod-content") {
            ChartNode("prod-chart", values: prodChart)
            EditorNode("prod-editor", state: prodEditor)
            CanvasNode("prod-canvas") { g, _ in g.fillRect(g.rect.insetBy(dx: 8, dy: 8), color: .controlAccentColor) }
        }
    })
    _ = prodSidebar.mount(into: prodParent, ctx: prodCtx)
    check(prodCtx.view(forKey: "prod-main") is NSSplitView, "production sidebar mounts split view")
    check(prodCtx.view(forKey: "prod-chart") != nil, "production chart mounts")
    let prodScroll = prodCtx.view(forKey: "prod-editor") as? NSScrollView
    let prodText = prodScroll?.documentView as? NSTextView
    check(prodText?.string == "hello cill", "production editor shows bound text")
    prodEditor.set("edited in swift")
    check(prodText?.string == "edited in swift", "production editor two-way binding")
    prodChart.set([8, 2, 4])
    check(prodCtx.view(forKey: "prod-canvas") != nil, "production canvas mounts")
    let hw = HardwareProbe.current()
    check(!hw.chipName.isEmpty && hw.logicalCPUCount > 0 && hw.physicalMemoryGB > 0, "hardware probe reports machine")
    let gpu = GPUUsageSampler.sampleSustained(duration: 0.3)
    print("gpu_percent=\(gpu.map { String(format: "%.1f", $0) } ?? "unavailable")")
    check(gpu == nil || (gpu! >= 0 && gpu! <= 100), "gpu sampler returns valid percent or unavailable")
    prodSidebar.teardown()
    print(failures == 0 ? "selftest ok" : "selftest FAILED")
    Darwin.exit(failures == 0 ? 0 : 1)
} else {
    window.makeKeyAndOrderFront(nil)
    app.activate(ignoringOtherApps: true)
    app.run()
}
