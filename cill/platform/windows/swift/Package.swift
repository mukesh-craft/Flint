// swift-tools-version:5.9
import PackageDescription

// NOTE: authored for a Windows host with the Swift Windows SDK.
// It cannot be compiled on macOS (no Windows Swift toolchain);
// the C adapter itself is MinGW cross-compile-verified.
let package = Package(
    name: "CillWindows",
    targets: [
        .target(
            name: "CillWindowsAdapter",
            path: "..",
            sources: ["adapter.c"],
            publicHeadersPath: ".",
            cSettings: [.unsafeFlags(["-DCILL_ADAPTER_NO_MAIN"])],
            linkerSettings: [
                .linkedLibrary("sqlite3"),
                .linkedLibrary("ws2_32"),
                .unsafeFlags(["../build/libcill_backend_win.a"]),
            ]
        ),
        .executableTarget(
            name: "CillWindowsApp",
            dependencies: ["CillWindowsAdapter"],
            path: "Sources/CillWindowsApp"
        ),
    ]
)
