import SwiftUI
import Charts

// Production SwiftUI frontend for Cill (macOS).
//
// This is the user-facing way to write a Cill app frontend in pure
// Swift: SwiftUI views (no manual AppKit plumbing), while every
// backend call still goes to Flint through the same C ABI
// (cill_counter_next / cill_upper / services) -- Flint is the
// backend, Swift is the frontend, exactly as designed. Rendering
// is native AppKit underneath SwiftUI; there is no web view unless
// a view explicitly adds one.
//
// The older AppKit CillNode app (main.swift + Production.swift)
// remains the cross-platform/headless-testable path; this file is
// the macOS production UI. Build with cill/Tools/build-swiftui.sh.

private enum Page: String, CaseIterable, Identifiable {
    case overview = "Overview"
    case chart = "Chart"
    case editor = "Editor"
    case system = "System"
    var id: String { rawValue }
    var icon: String {
        switch self {
        case .overview: return "house"
        case .chart: return "chart.bar"
        case .editor: return "doc.text"
        case .system: return "cpu"
        }
    }
}

private struct Sample: Identifiable {
    let id = UUID()
    let index: Int
    let gpu: Double
    let label: String
}

@main
struct CillSwiftUIApp: App {
    @AppStorage("showBackgroundSampling") private var showBackgroundSampling = true

    var body: some Scene {
        WindowGroup {
            RootView(showBackgroundSampling: $showBackgroundSampling)
                .frame(minWidth: 920, minHeight: 620)
        }
        .windowToolbarStyle(.unified)
        .defaultSize(width: 1080, height: 720)

        Settings {
            Form {
                Toggle("Sample GPU in background", isOn: $showBackgroundSampling)
                Text("Backend: Flint via C ABI (cill_counter_next, cill_upper)")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
            .padding(20)
            .frame(width: 380)
        }
    }
}

@MainActor
private final class SamplerModel: ObservableObject {
    @Published var samples: [Sample] = []
    @Published var gpuPercent: Double?
    @Published var selection: Page? = .overview
    @Published var counter: Int64 = 0
    @Published var upperInput = "hello cill"
    @Published var upperOutput = ""
    @Published var notes = "Write the whole frontend in Swift.\nBackend stays Flint."
    @Published var hardware: HardwareInfo?
    private var backendReady = false
    var enabled = true
    private var index = 0

    func ensureBackend() {
        guard !backendReady else { return }
        _ = cill_init()
        hardware = HardwareProbe.current()
        backendReady = true
    }

    func incrementCounter() { counter = cill_counter_next() }

    func uppercase() {
        upperOutput = upperInput.withCString { ptr in
            guard let result = cill_upper(ptr) else { return "" }
            return String(cString: result)
        }
    }

    func run() async {
        while !Task.isCancelled {
            if enabled {
                gpuPercent = GPUUsageSampler.currentPercent()
                if let gpuPercent {
                    index += 1
                    samples.append(Sample(index: index, gpu: gpuPercent, label: "\(index)"))
                    if samples.count > 40 { samples.removeFirst(samples.count - 40) }
                }
            }
            try? await Task.sleep(nanoseconds: 1_000_000_000)
        }
    }
}

private struct RootView: View {
    @Binding var showBackgroundSampling: Bool
    @StateObject private var sampler = SamplerModel()

    var body: some View {
        NavigationSplitView {
            List(Page.allCases, selection: $sampler.selection) { page in
                Label(page.rawValue, systemImage: page.icon).tag(page)
            }
            .navigationTitle("Cill")
            .listStyle(.sidebar)
        } detail: {
            detail
                .toolbar {
                    ToolbarItem(placement: .primaryAction) {
                        Button("Settings\u{2026}") { openSettings() }
                    }
                }
        }
        .task { await sampler.run() }
        .onChange(of: showBackgroundSampling) { _, newValue in sampler.enabled = newValue }
        .onAppear {
            sampler.enabled = showBackgroundSampling
            sampler.ensureBackend()
        }
    }

    @ViewBuilder private var detail: some View {
        switch sampler.selection ?? .overview {
        case .overview: overview
        case .chart: chartPage
        case .editor: editorPage
        case .system: systemPage
        }
    }

    private var overview: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 20) {
                Text("Overview")
                    .font(.largeTitle.bold())
                statGrid
                counterCard
                upperCard
            }
            .padding(24)
            .frame(maxWidth: .infinity, alignment: .leading)
        }
    }

    private var statGrid: some View {
        LazyVGrid(columns: [GridItem(.flexible()), GridItem(.flexible()), GridItem(.flexible())], spacing: 16) {
            statCard(title: "Chip", value: sampler.hardware?.chipName ?? "\u{2026}", icon: "cpu")
            statCard(title: "Cores", value: sampler.hardware.map { "\($0.logicalCPUCount)" } ?? "\u{2026}", icon: "number")
            statCard(title: "Memory", value: sampler.hardware.map { String(format: "%.0f GB", $0.physicalMemoryGB) } ?? "\u{2026}", icon: "memorychip")
            statCard(title: "GPU now", value: sampler.gpuPercent.map { String(format: "%.0f%%", $0) } ?? "unavailable", icon: "gpu")
            statCard(title: "macOS", value: sampler.hardware?.operatingSystem ?? "\u{2026}", icon: "applelogo")
            statCard(title: "Samples", value: "\(sampler.samples.count)", icon: "chart.bar")
        }
    }

    private func statCard(title: String, value: String, icon: String) -> some View {
        VStack(alignment: .leading, spacing: 8) {
            Label(title, systemImage: icon)
                .font(.caption)
                .foregroundStyle(.secondary)
            Text(value)
                .font(.title3.weight(.semibold))
                .lineLimit(1)
                .minimumScaleFactor(0.6)
        }
        .padding(16)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 12))
    }

    private var counterCard: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("Flint backend counter")
                .font(.headline)
            HStack {
                Button("Increment (Flint)") { sampler.incrementCounter() }
                    .buttonStyle(.borderedProminent)
                Text("Count: \(sampler.counter)")
                    .font(.title3.monospacedDigit())
            }
        }
        .padding(16)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 12))
    }

    private var upperCard: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("Flint backend transform")
                .font(.headline)
            HStack {
                TextField("Text", text: $sampler.upperInput)
                    .textFieldStyle(.roundedBorder)
                Button("Uppercase") { sampler.uppercase() }
                .buttonStyle(.bordered)
            }
            if !sampler.upperOutput.isEmpty {
                Text(sampler.upperOutput).font(.body.monospaced())
            }
        }
        .padding(16)
        .frame(maxWidth: .infinity, alignment: .leading)
        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 12))
    }

    private var chartPage: some View {
        VStack(alignment: .leading, spacing: 16) {
            Text("Live GPU samples")
                .font(.largeTitle.bold())
            Chart(sampler.samples) { sample in
                BarMark(
                    x: .value("Sample", sample.label),
                    y: .value("GPU %", sample.gpu)
                )
                .foregroundStyle(.blue.gradient)
            }
            .chartYScale(domain: 0...100)
            .frame(height: 320)
            Text(sampler.samples.isEmpty ? "Collecting samples\u{2026}" : "Latest: \(String(format: "%.0f", sampler.samples.last?.gpu ?? 0))% \u{00b7} \(sampler.samples.count) samples")
                .foregroundStyle(.secondary)
            SwiftUI.Spacer()
        }
        .padding(24)
        .frame(maxWidth: .infinity, alignment: .leading)
    }

    private var editorPage: some View {
        VStack(alignment: .leading, spacing: 16) {
            Text("Editor")
                .font(.largeTitle.bold())
            TextEditor(text: $sampler.notes)
                .font(.body.monospaced())
                .padding(8)
                .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 12))
                .frame(minHeight: 320)
            Text("\(sampler.notes.count) characters \u{00b7} bound @State, no AppKit code")
                .foregroundStyle(.secondary)
            SwiftUI.Spacer()
        }
        .padding(24)
        .frame(maxWidth: .infinity, alignment: .leading)
    }

    private var systemPage: some View {
        VStack(alignment: .leading, spacing: 16) {
            Text("System")
                .font(.largeTitle.bold())
            Form {
                LabeledContent("Chip", value: sampler.hardware?.chipName ?? "\u{2026}")
                LabeledContent("Architecture", value: sampler.hardware?.architecture ?? "\u{2026}")
                LabeledContent("Logical cores", value: sampler.hardware.map { "\($0.logicalCPUCount)" } ?? "\u{2026}")
                LabeledContent("Memory", value: sampler.hardware.map { String(format: "%.1f GB", $0.physicalMemoryGB) } ?? "\u{2026}")
                LabeledContent("GPU", value: sampler.hardware?.gpuName ?? "unavailable")
                LabeledContent("macOS", value: sampler.hardware?.operatingSystem ?? "\u{2026}")
                LabeledContent("GPU now", value: sampler.gpuPercent.map { String(format: "%.1f%%", $0) } ?? "unavailable")
            }
            .formStyle(.grouped)
            SwiftUI.Spacer()
        }
        .padding(24)
        .frame(maxWidth: .infinity, alignment: .leading)
    }

    private func openSettings() {
        NSApp.sendAction(Selector(("showSettingsWindow:")), to: nil, from: nil)
    }
}
