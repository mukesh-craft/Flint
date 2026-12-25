# Writing a Cill app frontend (the native Swift method)

Cill rule: **frontend in Swift, backend in Flint.** You never write
UI in Flint, and you never write business logic in Swift that
belongs in the backend. The two sides meet at the generated C ABI
(`cill/ABI/cill_abi.h`), in-process, no IPC/JSON/HTTP between them.

## Recommended production path (macOS): pure SwiftUI

Write the whole frontend as SwiftUI views. SwiftUI renders through
native AppKit underneath, so the app is a real native macOS app
(materials, dark mode, Liquid Glass where the OS provides it,
animations) with zero manual AppKit plumbing in your code.

```swift
import SwiftUI

@main
struct MyApp: App {
    var body: some Scene {
        WindowGroup {
            NavigationSplitView {
                List(["Overview", "Editor"], id: \.self) { page in
                    NavigationLink(page, value: page)
                }
            } detail: {
                Text("Backend counter below is Flint")
                Button("Increment (Flint)") { counter = cill_counter_next() }
            }
        }
    }
}
```

Backend calls are ordinary C functions imported through
`cill/Frontend/BridgingHeader.h` (`cill_counter_next`,
`cill_upper`, `cill_task_start/poll/result`, file/HTTP/SQLite
wrappers in `Frontend/Services.swift` for the AppKit path).
Keep Swift state in `@State`/`@Observable` models; call Flint only
for real work (transforms, storage, tasks, I/O).

Build and run (native .app bundle, signed ad-hoc by default):

```sh
bash cill/Tools/cill swiftui                 # -> /tmp/cill_swiftui_app
bash cill/Tools/cill swiftui-run             # build + launch
bash cill/Tools/cill swiftui-package MyApp   # -> /tmp/MyApp.app
```

The working reference app is `Frontend/SwiftUIApp.swift`
(sidebar, stat cards from `HardwareProbe`, live Swift Charts GPU
chart fed by `GPUUsageSampler`, TextEditor page, System form,
Settings scene).

## Alternative path: AppKit CillNode layer

`Frontend/main.swift` + `Declarative.swift` + `Components.swift`
+ `Production.swift` is the older declarative AppKit path. Use it
for headless self-tests and as the basis for the Windows/Linux
ports (same Swift model, per-platform adapters under
`platform/`). New macOS apps should prefer SwiftUI above.

## Rules

- Frontend: Swift/SwiftUI only. Native rendering always; a WebView
  appears only where a view explicitly embeds one.
- Backend: Flint only, reached solely through the C ABI.
- New backend capability = new Flint function + ABI declaration
  (additive; ABI v1 symbol set is frozen -- see
  `scripts/abi-freeze.txt` in the cill-windows-verify repo).
- New platform = new adapter under `platform/` implementing the
  same Swift frontend contract; Flint backend object is rebuilt
  per target triple.
