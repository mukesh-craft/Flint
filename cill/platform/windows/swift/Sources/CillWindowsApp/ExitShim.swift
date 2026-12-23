// Harness-only shim (see INTEGRATION.md) -- NOT part of the Flint
// frontend: provides the `exit` symbol the staged, verbatim
// main.swift expects from MSVCRT on Windows. Calls the MSVC CRT
// exit() through the C shim in CillWindowsAdapter.
@_silgen_name("cill_exit_process")
func cill_exit_process(_ code: Int32)

func exit(_ code: Int32) -> Never {
    cill_exit_process(code)
    while true {}
}
