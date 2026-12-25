# Cill -- Swift frontend. Flint backend. Native everywhere.

Status: **Milestones 1-8 done; M9 audits done; Cill 1.0 pending
API freeze review.** M7: Linux
GTK4/WebKitGTK adapter + Swift frontend built and run-verified in
a Debian container under Xvfb (Swift self-test: button click into
the Flint backend, Count: 1, WebKitGTK present). Windows
Win32/WebView2-detection adapter + Swift frontend built and
run-verified on native Windows in the standalone
cill-windows-verify repo (run 51318210844: SwiftPM build on
windows-latest, real window/button/self-test Count: 1, GUI smoke,
WebView2 present, core C ABI 15/15) and integrated under
cill/platform/windows/ for local native builds (no CI job in this
repo by design; see cill/platform/windows/README.md). The older
MinGW cross-compile + Wine 11 verification also stands.
Flint UI work is paused; Cill is the active framework direction.
TypeScript is not part of the Cill roadmap. Web content is an optional
embedded subsystem (platform WebView), never the main interface.

## Architecture (this prototype, macOS)

```
Swift app (AppKit window/button/label)
  -> generated C ABI (cill/ABI/cill_abi.h, imported via bridging header)
  -> Flint backend compiled to a native object (flintc -o backend.o)
  -> Flint runtime objects (runtime.o, flint_aegis.o, flint_util.o)
```

Function names in Flint become C symbols verbatim (`cill_add`,
`cill_counter_next`, ...). No IPC, no JSON, no HTTP, no process spawn:
a Swift call is a direct in-process C call. UI state stays in Swift;
the backend is invoked only for real work (button -> counter).

## Directory layout (platforms)

```
cill/
  Frontend/          macOS Swift frontend (AppKit): main.swift app,
                     Declarative.swift, Components.swift,
                     Services.swift, WebView.swift (WKWebView),
                     Production.swift (see below),
                     SwiftUIApp.swift (pure-SwiftUI production
                     frontend, macOS only; build-swiftui.sh)
  ABI/cill_abi.h     C ABI v1 (shared by all platforms)
  Backend/counter.fl Flint backend (shared; compiled per-platform)
  Tools/             macOS build.sh + cill CLI (doctor/build/run/
                     test/bench/package/watch)
  platform/
    linux/           GTK4 + WebKitGTK adapter (adapter.c/.h) +
                     Swift frontend (swift/); build via build.sh
                     in a Debian container (see its README/Dockerfile)
    windows/         Win32 adapter (swift/Sources/CillWindowsAdapter/)
                     + Swift frontend (swift/Sources/CillWindowsApp/);
                     native local build via build-backend.sh (MSYS2)
                     + build-windows.ps1 (see its README.md)
```

Production frontend API (`Frontend/Production.swift`, additive --
`Declarative.swift`/`Components.swift` unchanged): write app UI the
way you would in other Swift frameworks -- `VStack`/`HStack`/`Spacer`/
`Divider` layout, `.padding()/.frame()/.background()/.cornerRadius()`
modifiers, `SidebarSplit` (240pt resizable sidebar | content),
`Canvas` (custom drawing), `ChartNode` (bars/line/area from
`Observable<[Double]>`), and `EditorNode` (bound multi-line editor),
plus the Swift-side `HardwareProbe` (chip/cores/RAM/OS) and
`GPUUsageSampler` (sustained GPU % from IOAccelerator statistics,
best-effort nil where the driver exposes no counter). The self-test
mounts this whole layer offscreen and checks sidebar/chart/editor/
canvas binding plus probe/sampler behaviour.

macOS is the original/top-level frontend; `platform/` holds the
later Linux and Windows adapters. All three link the same Flint
backend object built from `Backend/counter.fl` (per-platform target
triple) through the same C ABI.

## Ownership contract (ABI v1)

- Scalars: by value, no transfer.
- `cill_greeting()`: borrowed pointer to backend-owned storage,
  valid until process exit; caller must not free.
- Future buffer APIs must document borrow vs owned per function and
  provide explicit release entry points.

## Build and run

```sh
bash cill/Tools/build.sh        # builds /tmp/cill_app
CILL_SELFTEST=1 /tmp/cill_app   # headless backend proof, exits 0
/tmp/cill_app                   # GUI: button increments via Flint
```

Requires: Swift toolchain (verified Swift 6.4.2, arm64 macOS),
Flint `flintc`, and the repo runtime objects (build.sh rebuilds
`runtime.o` if missing; `flint_aegis.o`/`flint_util.o` come from
`bash build.sh` at the repo root).

Linux and Windows native builds are documented in
`platform/linux/` and `platform/windows/README.md` respectively
(both verified: Linux in a Debian container under Xvfb, Windows
on a native windows-latest runner; no CI job for either in this
repo by design).

## Measured (this machine, self-test incl. window construction)

- Real time: ~0.11 s (3 runs: 0.12 / 0.11 / 0.12)
- Max RSS: ~43 MB (includes AppKit + Swift runtime + dyld shared libs)
- Binary size: ~109 KB (M1) / ~287 KB (M4) / ~752 KB (M6 with WebKit + SQLite + libcurl linked)
- Cold GUI start to first window: same self-test path (window is
  built before the self-test branch), i.e. ~0.1 s class.

Writing frontend code the production way (pure SwiftUI, native,
Flint backend via C ABI) is documented in `FRONTEND.md`;
commands: `cill swiftui`, `cill swiftui-run`,
`cill swiftui-package [Name]`.

SwiftUI production frontend (macOS): `bash cill/Tools/build-swiftui.sh`
builds `/tmp/cill_swiftui_app` -- a pure-SwiftUI app (sidebar
NavigationSplitView, stat cards, live GPU chart via Swift Charts,
TextEditor page, System form, Settings scene) whose every backend
call still goes to Flint through the same C ABI. This is the
recommended way to write a production-looking Cill app on macOS:
you write SwiftUI; SwiftUI (native AppKit underneath) provides
materials, adaptation, and animation. The AppKit CillNode app
above remains the headless-testable/cross-platform path.

These are measurements, not claims: re-measure with
`/usr/bin/time -l env CILL_SELFTEST=1 /tmp/cill_app`.

## CLI and services

```sh
bash cill/Tools/build.sh     # backend object + Swift app -> /tmp/cill_app
./cill/Tools/cill doctor     # toolchain + runtime object checks
./cill/Tools/cill test       # build + headless self-test
./cill/Tools/cill bench      # self-test with time/RSS report
./cill/Tools/cill package    # signed /tmp/CillApp.app (CILL_SIGN_ID env)
./cill/Tools/cill watch      # rebuild + relaunch on source edits
```

Backend services (ABI v1 additions): async tasks on Flint worker
threads (`cill_task_start/poll/result/cancel`, heap spec + atomic
cells -- Flint forbids workers touching mutable globals), file
read/write, HTTP GET (15s timeout), SQLite KV store (4-slot in-memory
mirror plus persistent `kv` table). WebView is optional and opt-in:
`WebViewNode` with scheme allowlist policy (http/https/about/data/file)
and a restricted JS bridge (allowlisted `ping`/`counter`/`upper`
commands only; remote pages never get raw backend access).

## Roadmap (from the Cill specification)

1. Swift-Flint integration prototype -- **done** (this directory, M1)
2. Native application foundation (lifecycle, windows, core controls) -- **done** (M2: window registry + delegate cleanup, counter/transform/KV backend calls, secondary windows)
3. Declarative Swift system (composition, state, identity, layout) -- **done** (M3: CillNode tree, RenderContext identity registry, Observable cells, StackNode reconciliation reusing same-key nodes, TextField two-way binding, teardown unsubscribes)
4. Native component system (lists/tables/menus/toolbar/a11y) -- **done** (M4: ListNode/TableNode bound to Observable state with selection callbacks, NavigationStackNode push/pop, ToolbarController with search field, MenuController with key equivalents, makeAlert/runAlert dialogs, accessibility labels on nodes)
5. Concurrency and services (async Flint calls, cancellation, I/O) -- **done** (M5: Flint-thread task system with poll/cancel proven headlessly, file + HTTP + SQLite KV services, notifications wrapper)
6. Optional WebView subsystem (WKWebView/WebView2/WebKitGTK + bridge security) -- **macOS done, Linux proven, Windows detection-only** (M6: WebViewNode, scheme allowlist policy, restricted JS bridge; WebKitGTK present in the Linux adapter verification; Windows adapter detects WebView2 runtime (registry + loader probe) but does not embed a WebView2 controller yet)
7. Windows (Win32/WebView2) and Linux (GTK4/WebKitGTK) adapters -- **done** (Linux: GTK4/WebKitGTK C adapter + Swift frontend run-verified in container under Xvfb, `cill/platform/linux/build.sh`; Windows: Win32 C adapter + Swift frontend run-verified on native windows-latest in standalone cill-windows-verify (run 51318210844) and integrated under `cill/platform/windows/` (local MSYS2+Swift build, no CI job here); earlier MinGW/Wine verification via `cill/platform/windows/build.sh` also stands)
8. Developer experience (Cill CLI, hot reload, inspector, profiler) -- **CLI done** (cill/Tools/cill: doctor/build/run/test/bench/package/watch; watch = rebuild+relaunch on change, package = signed .app)
9. Production readiness (audits, benchmarks, API stability, Cill 1.0) -- **audits done** (ASan-clean bridge harness 44/44 after symbolizing associated-object keys; security inventory in docs/FLINTUI.md: shell/SQL/WebView/network surfaces. Remaining for 1.0: API freeze review; WebView2 embedding on Windows; single-CRT MSVC build of the Flint runtime (mixed MinGW-objects/MSVC-CRT link today: async-task worker crashes under MSVC startup -- see cill/platform/windows/README.md limitations))

Frozen decisions: name Cill; Swift-only frontend; Flint backend;
generated C ABI; AppKit/Win32/GTK4 rendering; optional platform
WebView; no TypeScript/Chromium/Node in the core.
