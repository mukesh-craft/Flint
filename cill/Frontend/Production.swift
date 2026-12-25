import AppKit
import IOKit

// Production frontend layer (additive; existing Declarative/Components
// APIs are unchanged and remain the building blocks).
//
// Goal: writing a Cill app frontend in Swift should feel like writing
// it in any other declarative Swift framework:
//
//     SidebarSplit("main", sidebarWidth: 220) {
//         ListNode("nav", items: pages, selection: selectedPage)
//     } content: {
//         VStack("content") {
//             ChartNode("chart", values: chartData)
//             EditorNode("notes", state: notesText)
//         }
//     }
//
// Layout (HStack/VStack/Spacer/Divider), modifiers (.padding/.frame/
// .background/.cornerRadius), Sidebar/Canvas/Chart/Editor nodes, and a
// Swift-side hardware probe live here so app code never drops to raw
// AppKit or reaches into RenderContext views by key.

// MARK: - Result builder

@resultBuilder
enum NodeBuilder {
    static func buildExpression(_ node: CillNode) -> [CillNode] { [node] }
    static func buildExpression(_ nodes: [CillNode]) -> [CillNode] { nodes }
    static func buildBlock(_ components: [CillNode]...) -> [CillNode] {
        components.flatMap { $0 }
    }
    static func buildOptional(_ component: [CillNode]?) -> [CillNode] { component ?? [] }
    static func buildEither(first component: [CillNode]) -> [CillNode] { component }
    static func buildEither(second component: [CillNode]) -> [CillNode] { component }
    static func buildArray(_ components: [[CillNode]]) -> [CillNode] {
        components.flatMap { $0 }
    }
    static func buildFinalResult(_ components: [CillNode]) -> [CillNode] { components }
}

// MARK: - Stacks with insets/alignment/distribution

final class ProductionStackNode: StackNode {
    let insets: NSEdgeInsets
    let alignment: NSLayoutConstraint.Attribute
    let distribution: NSStackView.Distribution

    init(
        _ key: String,
        orientation: NSUserInterfaceLayoutOrientation = .vertical,
        spacing: CGFloat = 12,
        insets: NSEdgeInsets = NSEdgeInsets(top: 20, left: 20, bottom: 20, right: 20),
        alignment: NSLayoutConstraint.Attribute = .leading,
        distribution: NSStackView.Distribution = .fill,
        builder: @escaping () -> [CillNode]
    ) {
        self.insets = insets
        self.alignment = alignment
        self.distribution = distribution
        super.init(key, orientation: orientation, spacing: spacing, builder: builder)
    }

    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        self.ctx = ctx
        let stack = ctx.obtain(key) {
            let s = NSStackView()
            s.orientation = self.orientation
            s.spacing = self.spacing
            s.edgeInsets = self.insets
            s.alignment = self.alignment
            s.distribution = self.distribution
            return s
        } as! NSStackView
        attach(stack)
        parent.addSubviewIfNeeded(stack)
        reconcile(ctx: ctx)
        return stack
    }

    override func update(ctx: RenderContext) {
        super.update(ctx: ctx)
        if let stack = mountedView as? NSStackView {
            stack.alignment = alignment
            stack.distribution = distribution
            stack.edgeInsets = insets
        }
    }
}

func VStack(
    _ key: String,
    spacing: CGFloat = 12,
    alignment: NSLayoutConstraint.Attribute = .leading,
    insets: NSEdgeInsets = NSEdgeInsets(top: 20, left: 20, bottom: 20, right: 20),
    @NodeBuilder content: @escaping () -> [CillNode]
) -> CillNode {
    ProductionStackNode(key, orientation: .vertical, spacing: spacing, insets: insets, alignment: alignment, builder: content)
}

func HStack(
    _ key: String,
    spacing: CGFloat = 12,
    alignment: NSLayoutConstraint.Attribute = .centerY,
    insets: NSEdgeInsets = NSEdgeInsets(top: 12, left: 12, bottom: 12, right: 12),
    @NodeBuilder content: @escaping () -> [CillNode]
) -> CillNode {
    ProductionStackNode(key, orientation: .horizontal, spacing: spacing, insets: insets, alignment: alignment, builder: content)
}

final class SpacerNode: CillNode {
    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        let view = ctx.obtain(key) { NSView() }
        view.setContentHuggingPriority(.defaultLow, for: .horizontal)
        view.setContentHuggingPriority(.defaultLow, for: .vertical)
        view.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        view.setContentCompressionResistancePriority(.defaultLow, for: .vertical)
        attach(view)
        parent.addSubviewIfNeeded(view)
        return view
    }
}

func Spacer(_ key: String = "spacer") -> CillNode { SpacerNode(key) }

final class DividerNode: CillNode {
    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        let box = ctx.obtain(key) { let b = NSBox(); b.boxType = .separator; return b }
        attach(box)
        parent.addSubviewIfNeeded(box)
        return box
    }
}

func Divider(_ key: String = "divider") -> CillNode { DividerNode(key) }

// MARK: - Modifiers (padding / frame / background / corner radius)

final class ModifiedNode: CillNode {
    let child: CillNode
    var paddingAmount: CGFloat = 0
    var fixedWidth: CGFloat?
    var fixedHeight: CGFloat?
    var backgroundColor: NSColor?
    var cornerRadiusValue: CGFloat = 0

    init(key: String, child: CillNode) {
        self.child = child
        super.init(key)
    }

    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        let container = ctx.obtain(key) { NSView() }
        if let backgroundColor {
            container.wantsLayer = true
            container.layer?.backgroundColor = backgroundColor.cgColor
        }
        if cornerRadiusValue > 0 {
            container.wantsLayer = true
            container.layer?.cornerRadius = cornerRadiusValue
            container.layer?.masksToBounds = true
        }
        attach(container)
        parent.addSubviewIfNeeded(container)
        let childView = child.mount(into: container, ctx: ctx)
        childView.translatesAutoresizingMaskIntoConstraints = false
        NSLayoutConstraint.activate([
            childView.leadingAnchor.constraint(equalTo: container.leadingAnchor, constant: paddingAmount),
            childView.trailingAnchor.constraint(equalTo: container.trailingAnchor, constant: -paddingAmount),
            childView.topAnchor.constraint(equalTo: container.topAnchor, constant: paddingAmount),
            childView.bottomAnchor.constraint(equalTo: container.bottomAnchor, constant: -paddingAmount),
        ])
        if let fixedWidth {
            let c = container.widthAnchor.constraint(equalToConstant: fixedWidth)
            c.priority = NSLayoutConstraint.Priority(rawValue: 999)
            c.isActive = true
        }
        if let fixedHeight {
            let c = container.heightAnchor.constraint(equalToConstant: fixedHeight)
            c.priority = NSLayoutConstraint.Priority(rawValue: 999)
            c.isActive = true
        }
        return container
    }

    override func update(ctx: RenderContext) { child.update(ctx: ctx) }

    override func teardown() {
        child.teardown()
        super.teardown()
    }
}

extension CillNode {
    func padding(_ amount: CGFloat = 12) -> CillNode {
        let node = ModifiedNode(key: key + "-pad", child: self)
        node.paddingAmount = amount
        return node
    }

    func frame(width: CGFloat? = nil, height: CGFloat? = nil) -> CillNode {
        let node = ModifiedNode(key: key + "-frame", child: self)
        node.fixedWidth = width
        node.fixedHeight = height
        return node
    }

    func background(_ color: NSColor) -> CillNode {
        let node = ModifiedNode(key: key + "-bg", child: self)
        node.backgroundColor = color
        return node
    }

    func cornerRadius(_ radius: CGFloat) -> CillNode {
        let node = ModifiedNode(key: key + "-radius", child: self)
        node.cornerRadiusValue = radius
        return node
    }
}

// MARK: - Sidebar split (sidebar | content, resizable divider)

final class SidebarNode: CillNode {
    let sidebar: CillNode
    let content: CillNode
    let sidebarWidth: CGFloat

    init(_ key: String, sidebarWidth: CGFloat = 240, sidebar: CillNode, content: CillNode) {
        self.sidebar = sidebar
        self.content = content
        self.sidebarWidth = sidebarWidth
        super.init(key)
    }

    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        let split = ctx.obtain(key) {
            let s = NSSplitView()
            s.isVertical = true
            s.dividerStyle = .thin
            return s
        } as! NSSplitView
        attach(split)
        parent.addSubviewIfNeeded(split)

        let sidebarPane = ctx.obtain(key + "-sidebar-pane") {
            let v = NSVisualEffectView()
            v.material = .sidebar
            v.blendingMode = .behindWindow
            v.state = .active
            return v
        }
        let contentPane = ctx.obtain(key + "-content-pane") { NSView() }
        if sidebarPane.superview !== split { split.addSubview(sidebarPane) }
        if contentPane.superview !== split { split.addSubview(contentPane) }
        split.setHoldingPriority(NSLayoutConstraint.Priority(249), forSubviewAt: 0)
        split.setHoldingPriority(NSLayoutConstraint.Priority(251), forSubviewAt: 1)
        sidebarPane.widthAnchor.constraint(equalToConstant: sidebarWidth).isActive = true

        _ = sidebar.mount(into: sidebarPane, ctx: ctx)
        _ = content.mount(into: contentPane, ctx: ctx)
        return split
    }

    override func update(ctx: RenderContext) {
        sidebar.update(ctx: ctx)
        content.update(ctx: ctx)
    }

    override func teardown() {
        sidebar.teardown()
        content.teardown()
        super.teardown()
    }
}

func SidebarSplit(
    _ key: String,
    sidebarWidth: CGFloat = 240,
    @NodeBuilder sidebar: @escaping () -> [CillNode],
    @NodeBuilder content: @escaping () -> [CillNode]
) -> CillNode {
    SidebarNode(
        key,
        sidebarWidth: sidebarWidth,
        sidebar: ProductionStackNode(
            key + "-sidebar", orientation: .vertical, spacing: 8,
            insets: NSEdgeInsets(top: 16, left: 16, bottom: 16, right: 16), builder: sidebar),
        content: ProductionStackNode(
            key + "-content", orientation: .vertical, spacing: 12,
            insets: NSEdgeInsets(top: 20, left: 20, bottom: 20, right: 20), builder: content)
    )
}

// MARK: - Canvas

public struct CanvasGraphics {
    public let rect: CGRect

    public func line(from: CGPoint, to: CGPoint, color: NSColor = .labelColor, width: CGFloat = 1) {
        color.setStroke()
        let path = NSBezierPath()
        path.lineWidth = width
        path.move(to: from)
        path.line(to: to)
        path.stroke()
    }

    public func fillRect(_ rect: CGRect, color: NSColor) {
        color.setFill()
        NSBezierPath(rect: rect).fill()
    }

    public func strokeRect(_ rect: CGRect, color: NSColor = .labelColor, width: CGFloat = 1) {
        color.setStroke()
        let path = NSBezierPath(rect: rect)
        path.lineWidth = width
        path.stroke()
    }

    public func ellipse(in rect: CGRect, fill: NSColor? = nil, stroke: NSColor? = nil, width: CGFloat = 1) {
        let path = NSBezierPath(ovalIn: rect)
        if let fill { fill.setFill(); path.fill() }
        if let stroke { stroke.setStroke(); path.lineWidth = width; path.stroke() }
    }

    public func text(_ string: String, at point: CGPoint, font: NSFont = .systemFont(ofSize: 12), color: NSColor = .labelColor) {
        (string as NSString).draw(at: point, withAttributes: [.font: font, .foregroundColor: color])
    }
}

final class CanvasDrawingView: NSView {
    var drawHandler: ((CanvasGraphics, CGRect) -> Void)?
    override func draw(_ dirtyRect: NSRect) {
        super.draw(dirtyRect)
        drawHandler?(CanvasGraphics(rect: bounds), bounds)
    }
}

final class CanvasNode: CillNode {
    let draw: (CanvasGraphics, CGRect) -> Void

    init(_ key: String, draw: @escaping (CanvasGraphics, CGRect) -> Void) {
        self.draw = draw
        super.init(key)
    }

    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        let view = ctx.obtain(key) { CanvasDrawingView() } as! CanvasDrawingView
        view.drawHandler = draw
        view.needsDisplay = true
        attach(view)
        parent.addSubviewIfNeeded(view)
        return view
    }

    override func update(ctx: RenderContext) {
        (mountedView as? CanvasDrawingView)?.drawHandler = draw
        mountedView?.needsDisplay = true
    }
}

func Canvas(_ key: String, draw: @escaping (CanvasGraphics, CGRect) -> Void) -> CillNode {
    CanvasNode(key, draw: draw)
}

// MARK: - Chart (bars / line / area from Observable<[Double]>)

enum ChartStyle { case bars, line, area }

final class ChartDrawingView: NSView {
    var values: [Double] = []
    var style: ChartStyle = .bars
    var chartColor: NSColor = .systemBlue

    override func draw(_ dirtyRect: NSRect) {
        super.draw(dirtyRect)
        guard bounds.width > 8, bounds.height > 8, !values.isEmpty else { return }
        let lo = values.min() ?? 0
        var hi = values.max() ?? 1
        if hi == lo { hi = lo + 1 }
        let plot = bounds.insetBy(dx: 36, dy: 18)
        // Gridlines + min/max labels.
        NSColor.tertiaryLabelColor.setStroke()
        for i in 0...4 {
            let frac = CGFloat(i) / 4
            let y = plot.minY + frac * plot.height
            let grid = NSBezierPath()
            grid.lineWidth = 0.5
            grid.move(to: CGPoint(x: plot.minX, y: y))
            grid.line(to: CGPoint(x: plot.maxX, y: y))
            grid.stroke()
        }
        let labelFont = NSFont.systemFont(ofSize: 10)
        (String(format: "%.0f", hi) as NSString).draw(at: CGPoint(x: 2, y: plot.maxY - 6), withAttributes: [.font: labelFont, .foregroundColor: NSColor.secondaryLabelColor])
        (String(format: "%.0f", lo) as NSString).draw(at: CGPoint(x: 2, y: plot.minY - 2), withAttributes: [.font: labelFont, .foregroundColor: NSColor.secondaryLabelColor])
        func yFor(_ value: Double) -> CGFloat {
            plot.minY + CGFloat((value - lo) / (hi - lo)) * plot.height
        }
        switch style {
        case .bars:
            let slot = plot.width / CGFloat(values.count)
            let barW = max(2, slot * 0.62)
            chartColor.setFill()
            for (i, value) in values.enumerated() {
                let x = plot.minX + CGFloat(i) * slot + (slot - barW) / 2
                let top = yFor(value)
                NSBezierPath(rect: NSRect(x: x, y: plot.minY, width: barW, height: max(1, top - plot.minY))).fill()
            }
        case .line, .area:
            let stepX = values.count > 1 ? plot.width / CGFloat(values.count - 1) : 0
            let path = NSBezierPath()
            for (i, value) in values.enumerated() {
                let point = CGPoint(x: plot.minX + CGFloat(i) * stepX, y: yFor(value))
                if i == 0 { path.move(to: point) } else { path.line(to: point) }
            }
            if style == .area {
                let fill = path.copy() as! NSBezierPath
                fill.line(to: CGPoint(x: plot.maxX, y: plot.minY))
                fill.line(to: CGPoint(x: plot.minX, y: plot.minY))
                fill.close()
                chartColor.withAlphaComponent(0.25).setFill()
                fill.fill()
            }
            chartColor.setStroke()
            path.lineWidth = 2
            path.lineJoinStyle = .round
            path.stroke()
        }
    }
}

final class ChartNode: CillNode {
    let state: Observable<[Double]>
    let style: ChartStyle
    let color: NSColor
    private var token: UUID?

    init(_ key: String, values: Observable<[Double]>, style: ChartStyle = .bars, color: NSColor = .systemBlue) {
        self.state = values
        self.style = style
        self.color = color
        super.init(key)
    }

    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        let view = ctx.obtain(key) { ChartDrawingView() } as! ChartDrawingView
        view.values = state.value
        view.style = style
        view.chartColor = color
        attach(view)
        parent.addSubviewIfNeeded(view)
        token = state.observe { [weak view] newValues in
            view?.values = newValues
            view?.needsDisplay = true
        }
        return view
    }

    override func update(ctx: RenderContext) {
        if let view = mountedView as? ChartDrawingView {
            view.values = state.value
            view.style = style
            view.chartColor = color
            view.needsDisplay = true
        }
    }

    override func teardown() {
        if let token { state.removeObserver(token) }
        token = nil
        super.teardown()
    }
}

// MARK: - Multi-line editor (bound Observable<String>)

final class EditorNode: CillNode, NSTextViewDelegate {
    let state: Observable<String>
    private var token: UUID?
    private var suppressEdit = false

    init(_ key: String, state: Observable<String>) {
        self.state = state
        super.init(key)
    }

    override func mount(into parent: NSView, ctx: RenderContext) -> NSView {
        let scroll = ctx.obtain(key) { () -> NSView in
            let textView = NSTextView.scrollableTextView().documentView as! NSTextView
            textView.isRichText = false
            textView.font = NSFont.monospacedSystemFont(ofSize: 12, weight: .regular)
            return textView.enclosingScrollView!
        }
        let textView = (scroll as? NSScrollView)?.documentView as? NSTextView
        textView?.delegate = self
        if let textView, textView.string != state.value {
            suppressEdit = true
            textView.string = state.value
            suppressEdit = false
        }
        attach(scroll)
        parent.addSubviewIfNeeded(scroll)
        token = state.observe { [weak textView] newValue in
            guard let textView, textView.string != newValue else { return }
            textView.string = newValue
        }
        return scroll
    }

    override func update(ctx: RenderContext) {
        if let textView = ((mountedView as? NSScrollView)?.documentView as? NSTextView), textView.string != state.value {
            textView.string = state.value
        }
    }

    override func teardown() {
        if let token { state.removeObserver(token) }
        token = nil
        if let textView = ((mountedView as? NSScrollView)?.documentView as? NSTextView) { textView.delegate = nil }
        super.teardown()
    }

    func textDidChange(_ notification: Notification) {
        guard !suppressEdit, let textView = notification.object as? NSTextView else { return }
        state.set(textView.string)
    }
}

// MARK: - Swift-side hardware probe + sustained GPU sampling

public struct HardwareInfo {
    public let chipName: String
    public let architecture: String
    public let logicalCPUCount: Int
    public let physicalMemoryGB: Double
    public let operatingSystem: String
    public let gpuName: String?
}

public enum HardwareProbe {
    static func current() -> HardwareInfo {
        HardwareInfo(
            chipName: sysctlString("machdep.cpu.brand_string"),
            architecture: sysctlString("hw.machine"),
            logicalCPUCount: sysctlInt("hw.logicalcpu"),
            physicalMemoryGB: Double(sysctlUInt64("hw.memsize")) / 1_073_741_824.0,
            operatingSystem: ProcessInfo.processInfo.operatingSystemVersionString,
            gpuName: ioServiceName(matching: "IOAccelerator")
        )
    }

    private static func sysctlString(_ name: String) -> String {
        var size = 0
        sysctlbyname(name, nil, &size, nil, 0)
        guard size > 0 else { return "" }
        var buffer = [CChar](repeating: 0, count: size)
        sysctlbyname(name, &buffer, &size, nil, 0)
        return String(cString: buffer)
    }

    private static func sysctlInt(_ name: String) -> Int {
        var value: Int32 = 0
        var length = MemoryLayout<Int32>.size
        sysctlbyname(name, &value, &length, nil, 0)
        return Int(value)
    }

    private static func sysctlUInt64(_ name: String) -> UInt64 {
        var value: UInt64 = 0
        var length = MemoryLayout<UInt64>.size
        sysctlbyname(name, &value, &length, nil, 0)
        return value
    }

    private static func ioServiceName(matching className: String) -> String? {
        guard let matching = IOServiceMatching(className) else { return nil }
        let service = IOServiceGetMatchingService(kIOMainPortDefault, matching)
        guard service != 0 else { return nil }
        defer { IOObjectRelease(service) }
        var name = [CChar](repeating: 0, count: 128)
        guard IORegistryEntryGetName(service, &name) == KERN_SUCCESS else { return nil }
        return String(cString: name)
    }
}

public enum GPUUsageSampler {
    /// One-shot GPU Activity (%) from IOAccelerator PerformanceStatistics,
    /// or nil when the platform/driver does not expose it.
    static func currentPercent() -> Double? {
        var iterator: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &iterator) == KERN_SUCCESS, iterator != 0 else { return nil }
        defer { IOObjectRelease(iterator) }
        let keys = ["GPU Activity(%)", "Device Utilization %", "GPU Utilization %", "Busy %", "busy %"]
        while true {
            let service = IOIteratorNext(iterator)
            if service == 0 { break }
            defer { IOObjectRelease(service) }
            guard let stats = IORegistryEntryCreateCFProperty(service, "PerformanceStatistics" as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() as? NSDictionary else { continue }
            for key in keys {
                if let number = stats[key] as? NSNumber {
                    let value = number.doubleValue
                    if value >= 0 { return min(max(value, 0), 100) }
                }
            }
        }
        return nil
    }

    /// Average GPU % over `duration` seconds, sampling every `interval`.
    /// Returns nil when no sample was available (sustained metric is
    /// best-effort: some Apple Silicon configurations expose no counter).
    static func sampleSustained(duration: TimeInterval = 1.0, interval: TimeInterval = 0.1) -> Double? {
        var samples: [Double] = []
        let deadline = Date().addingTimeInterval(duration)
        while Date() < deadline {
            if let value = currentPercent() { samples.append(value) }
            Thread.sleep(forTimeInterval: interval)
        }
        guard !samples.isEmpty else { return nil }
        return samples.reduce(0, +) / Double(samples.count)
    }
}
