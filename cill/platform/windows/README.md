# Cill Windows adapter + Swift frontend (native Windows build)

Verified end-to-end on a native `windows-latest` runner in the
standalone <https://github.com/mukesh-craft/cill-windows-verify>
repo (green run 51318210844) and integrated here. This repo has
**no CI job** for it by design -- build locally on Windows:

## Prerequisites (native Windows)

- Visual Studio 2022 with C++ tools + Windows 11 SDK
- Swift for Windows (`winget install Swift.Toolchain` or the
  swift.org `.exe` installer; verified with 6.1.2-RELEASE)
- Rust with `x86_64-pc-windows-msvc` target (verified 1.85.0)
- MSYS2 CLANG64: `mingw-w64-clang-x86_64-clang`, `-llvm`, `-python`,
  `-curl`, `-sqlite3`, `-make`, `-gcc`

## Build order

```pwsh
# 1) MSYS2 CLANG64 shell (from repo root):
bash cill/platform/windows/build-backend.sh
#    -> flintc.exe, backend object (MSVC target), runtime objects,
#       sqlite3, mingw-shim.obj, converted winpthread/mingwex/
#       libgcc/libcurl libs under cill/platform/windows/build/

# 2) PowerShell (VS dev environment):
.\cill\platform\windows\build-windows.ps1
#    -> stages SDK ucrt.lib, cargo flint_std (MSVC), swift build
#       -c release (swift/.build/release/CillWindowsApp.exe),
#       builds+runs tests/abi-check.c with lld-link

# 3) Runtime tests (window self-test + GUI smoke):
.\cill\platform\windows\tests\run-tests.ps1 `
  -ExePath cill/platform/windows/.build/release/CillWindowsApp.exe `
  -Phase Absent   # then -Phase Present after installing WebView2
```

`build.sh` in this directory remains the older macOS/MinGW
cross-check producing standalone exes; `build-backend.sh` above is
the native-Windows SwiftPM path. Do not mix their outputs.

## Layout

- `swift/Sources/CillWindowsAdapter/adapter.c/.h`, `module.modulemap` -- Win32 adapter (window,
  button->Flint counter->label, WebView2 detection, self-test)
- `swift/Sources/CillWindowsAdapter/cill_exit_shim.c` + `swift/Sources/CillWindowsApp/ExitShim.swift`
  -- CRT `exit()` shim (Swift 6.1.2/Windows does not surface it via
  `canImport(MSVCRT)`; `main.swift` itself is unchanged)
- `mingw-shim.c` -- MinGW CRT name forwards for MSVC-mode lld-link
  (vfprintf family via vsnprintf+fwrite; see file header)
- `build-backend.sh` -- MSYS2: flintc + backend/runtime/sqlite
  objects (no stack-protector/probe), llvm-lib archive conversion
- `build-windows.ps1` -- ucrt staging, cargo, Swift build, ABI check
- `tests/abi-check.c` -- direct C ABI driver (counter/KV/file/
  SQLite; async-task section behind `ABI_CHECK_TASK=1`)
- `tests/run-tests.ps1` -- self-test + GUI smoke, WebView2 phases
- `swift/Sources/CillWindowsAdapter/selftest.c` -- C-only driver for adapter self-test (MinGW path)

## Known limitations (verified, documented)

- Async task backend (`cill_task_*` via winpthreads) crashes in the
  worker after `task_start` under this mixed MinGW-objects +
  MSVC-startup link (winpthreads needs MinGW CRT TLS/pseudo-reloc
  startup processing). Isolated as a non-gating probe; production
  fix is a single-CRT MSVC build of the Flint runtime.
- Runtime objects are compiled without `-fstack-protector-strong`
  / stack probes (CLANG64 has no libgcc.a for `___chkstk_ms` /
  `__stack_chk_*`); MSVC production builds should use `/GS`.
- WebView2 *embedding* is not implemented -- the adapter detects
  the runtime (registry + loader probe) and the app runs fine
  without it. Detection probe caveat: on some images the registry
  `pv` reads empty while loader detection works; the exe's own
  detection is ground truth.
