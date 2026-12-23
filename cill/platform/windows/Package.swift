// swift-tools-version:5.9
import PackageDescription

// Cill Windows SwiftPM package (native Windows build). Package root
// is this directory; the Swift executable sources stay under
// swift/Sources/CillWindowsApp/ (main.swift verbatim from the
// original layout + ExitShim.swift harness shim).
// Verified end-to-end on a windows-latest runner in the standalone
// cill-windows-verify repo (run 51318210844) and integrated here;
// no CI job in this repo by design -- build locally with
// build-backend.sh (MSYS2) + build-windows.ps1 (see README.md).
let package = Package(
    name: "CillWindows",
    targets: [
        .target(
            name: "CillWindowsAdapter",
            path: "swift/Sources/CillWindowsAdapter",
            exclude: ["selftest.c"],
            publicHeadersPath: ".",
            cSettings: [.unsafeFlags(["-DCILL_ADAPTER_NO_MAIN"])],
            linkerSettings: [
                .linkedLibrary("user32"),
                .linkedLibrary("kernel32"),
                .linkedLibrary("gdi32"),
                .linkedLibrary("ws2_32"),
                .linkedLibrary("bcrypt"),
                .linkedLibrary("crypt32"),
                .linkedLibrary("secur32"),
                .linkedLibrary("advapi32"),
                .linkedLibrary("iphlpapi"),
                .linkedLibrary("wldap32"),
                .linkedLibrary("ntdll"),
                .linkedLibrary("msvcrt"),
                .linkedLibrary("ucrt"),
                .unsafeFlags([
                    "build/objs/mingw_shim.obj",
                    "build/objs/cill_backend.obj",
                    "build/objs/runtime.obj",
                    "build/objs/flint_aegis.obj",
                    "build/objs/flint_util.obj",
                    "build/objs/flint_net.obj",
                    "build/objs/sqlite3.obj",
                    "build/flint_std.lib",
                    "build/libcurl.lib",
                    "build/winpthread.lib",
                    "build/mingwex.lib",
                    "build/libgcc.lib",
                    "build/ucrt.lib",
                ]),
            ]
        ),
        .executableTarget(
            name: "CillWindowsApp",
            dependencies: ["CillWindowsAdapter"],
            path: "swift/Sources/CillWindowsApp"
        ),
    ]
)
