import Foundation
import CillLinuxAdapter
#if canImport(Darwin)
import Darwin
#else
import Glibc
#endif

func cillExit(_ code: Int32) -> Never {
#if canImport(Darwin)
    Darwin.exit(code)
#else
    Glibc.exit(code)
#endif
}

// Swift frontend over the GTK4 platform adapter + Flint backend.
let args = CommandLine.arguments
let wantsSelfTest = args.contains("--selftest")
    || ProcessInfo.processInfo.environment["CILL_SELFTEST"] != nil
if wantsSelfTest {
    let rc = cill_platform_selftest()
    print("webview_available=\(cill_platform_webview_available())")
    cillExit(rc)
} else {
    _ = cill_platform_run()
}
