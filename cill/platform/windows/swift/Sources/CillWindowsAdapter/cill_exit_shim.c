/* Harness-only shim (see INTEGRATION.md) -- NOT part of the Flint
 * adapter and never drift-checked: Swift 6.1.2 on Windows does not
 * bring CRT exit() into scope via the staged main.swift's
 * canImport(MSVCRT), so the verbatim frontend fails to compile at
 * exit(rc). From C, exit() is declared by <stdlib.h>; forward here
 * and let Sources/CillWindowsApp/ExitShim.swift expose it to Swift. */
#include <stdlib.h>
#include <stdint.h>
void cill_exit_process(int32_t code) { exit((int)code); }
