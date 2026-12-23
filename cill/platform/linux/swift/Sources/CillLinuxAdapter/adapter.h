// Cill Linux platform adapter API (GTK4 + optional WebKitGTK).
// Consumed by the Swift frontend through a module map (SwiftPM
// C target). Handles are opaque pointers owned by the caller;
// destroy with the matching _free/_close entry points.
#ifndef CILL_LINUX_ADAPTER_H
#define CILL_LINUX_ADAPTER_H

#ifdef __cplusplus
extern "C" {
#endif

// Opaque window handle (wraps GtkWidget*).
typedef struct CillLinuxWindow CillLinuxWindow;

// WebKitGTK compiled in?
int cill_platform_webview_available(void);

// Create (but do not show) a window with greeting label, count label
// and Increment button wired to the Flint backend counter.
CillLinuxWindow* cill_window_new(const char* title, int width, int height);
void cill_window_show(CillLinuxWindow* win);
void cill_window_free(CillLinuxWindow* win);

// Run the GTK application loop (blocks until last window closed).
int cill_platform_run(void);

// Headless self-test: build window, emit clicked, verify label.
// Returns 0 on success, 1 on failure. Prints result lines.
int cill_platform_selftest(void);

#ifdef __cplusplus
}
#endif

#endif // CILL_LINUX_ADAPTER_H
