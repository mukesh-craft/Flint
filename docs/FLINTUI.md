# Flint UI Framework

Flint UI is a native macOS UI framework written in Flint. App code lives
in `std/flintui.fl` (the public API); `runtime/flintui_bridge.m` is a thin
Obj-C/AppKit translation layer that app developers never touch.

## Architecture

- **Bridge (`fui_*`)**: ~140 AppKit wrappers. Views are owned by their
  superviews for the app lifetime (no ARC, by design). Callbacks cross
  the bridge by integer id only (Flint fn values are closure descriptors,
  not code pointers), via `fui_dispatch_arg(id, arg)` in Flint.
- **Public API (`std/flintui.fl`)**: windows, stacks, split/tabs/toolbars,
  controls, lists/tables/grids, popovers, menus+shortcuts, WebView,
  images/SF Symbols, gradients, themes, drag-and-drop, animation.
- **CLI (`flint-ui`)**: `new` (templates), `build`, `run`, `watch`,
  `doctor`, `package` (signed .app bundle).

## Programming model

Two layers, one mechanism:

1. **Imperative base (escape hatch)**: `ui_button(parent, title, cb)`,
   `ui_text_bind(parent, getter)` etc. Callbacks are `fn(i64) -> i64`; the
   argument is a component instance id (`ui_button_a`, `ui_text_bind_a`),
   a row index (lists/tables), a segment index (segmented/popup), or 0.
2. **Declarative/reactive layer**: observable state cells
   (`st_set_i/st_get_i`, `st_set_f`, `st_set_s`, ids 0..31). Bind views
   once with `ui_text_state_i/f/s`, `ui_vis_if` (visible iff cell != 0),
   `ui_progress_state`. Handlers only write state; after every dispatch
   `ui_refresh_all` recomputes bound texts, conditional visibility and
   progress values. See `examples/flintui_declarative.fl`.

Reusable components are factory functions + instance slots in parallel
registries (see `examples/flintui_components.fl`). There is no
reconciliation: views are built once, state updates them in place.

## Lifecycle and limits (contracts)

- Views live as long as their superview (app lifetime in practice).
- Callback/binding registries hold 64 entries; state cells 32. Overflow
  is guarded (dispatch ignores bad ids, bindings stop registering).
- All `ui_*` calls and callbacks run on the **main thread** (bridge
  asserts in `fui_app_new`/`fui_run`). Do background work elsewhere and
  hop back through a callback/dialog; there is no async task API yet.
- Lives in one process, one `NSApplication`. Multiple windows are
  independent view trees sharing the callback registry.
- List/table cells are **read-only by default**; opt in per list with
  `ui_set_list_editable(list, 1)`.

## Lifecycle manager

Components are subtrees built between `ui_mount(root)` and
`ui_mount_end()`. Everything registered in that window (callbacks via
`ui_reg_cb`, bound texts, conditional views, progress bindings) is
stamped with the component id. `ui_unmount(id)` detaches the root
view (`removeFromSuperview`) and permanently disables the component:
dispatch to its callbacks is ignored and refresh skips its bindings.
Unmount is safe in any order and rejects invalid/dead ids. Views are
never freed behind Flint handles (bridge keeps the +1 alloc retain);
ownership is logical, enforced by the registries. See
`examples/flintui_lifecycle.fl` and scenario T12 in
`tests/test_reactive.sh`.

## Accessibility

`ui_set_accessibility(view, label, hint)` sets the VoiceOver label/help
on any view. Native controls provide roles/actions; custom stacks do not
expose semantic containers yet.

## Testing

`bash tests/test_flintui.sh` builds the bridge and runs a headless
Obj-C harness (43 checks: dispatch, filtering, layout state, drag/drop,
animation targets, accessibility) with a recording dispatch stub.
`bash tests/test_reactive.sh` runs the Flint-side reactive suite (22
checks: multi-view binding, dirty-only refresh counts via the bridge
set-text counter, conditional visibility, invalid-id rejection,
same-value dedupe, string ownership, reentrant dispatch, capacity).
Examples double as visual tests: `examples/flintui_*.fl`.

## Known limitations / roadmap

- No reconciliation or virtualized lists; no navigation stacks/routing.
- No async tasks/cancellation, undo/redo, or localization APIs.
- Fixed-size pieces remain in a few creators (list column widths, tab
  and grid cell sizes); prefer `ui_set_size`/`ui_set_stretch`+fill stacks.
- Layout: stacks + split + scroll + fill alignment; no custom layout
  guides or lazy containers yet.
