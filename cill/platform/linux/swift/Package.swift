// swift-tools-version:5.9
import PackageDescription

let package = Package(
    name: "CillLinux",
    targets: [
        .target(
            name: "CillLinuxAdapter",
            path: "Sources/CillLinuxAdapter",
            sources: [],
            publicHeadersPath: ".",
            linkerSettings: [
                .linkedLibrary("gtk-4"),
                .linkedLibrary("webkitgtk-6.0"),
                .unsafeFlags(["../build/libcill_backend.a", "-lsqlite3", "-lcurl"]),
            ]
        ),
        .executableTarget(
            name: "CillLinuxApp",
            dependencies: ["CillLinuxAdapter"],
            path: "Sources/CillLinuxApp"
        ),
    ]
)
