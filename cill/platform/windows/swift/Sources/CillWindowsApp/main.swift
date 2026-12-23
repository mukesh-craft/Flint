import CillWindowsAdapter
#if canImport(Darwin)
import Darwin
#elseif canImport(MSVCRT)
import MSVCRT
#endif

let args = CommandLine.arguments
if args.contains("--selftest") {
    let rc = cill_platform_selftest()
    print("webview_available=\(cill_platform_webview_available())")
    exit(rc)
} else {
    _ = cill_platform_run()
}
