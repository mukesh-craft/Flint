// Cill Windows platform adapter (Win32 + WebView2 detection).
// Cross-compiled with MinGW-w64; runtime verification needs Windows
// or Wine (see cill/README.md M7). WebView2 embedding itself needs
// the WebView2 SDK headers/loader, which are not vendored here:
// this adapter detects the runtime and reports a clear install path.
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

int64_t cill_counter_next(void);
const char* cill_greeting(void);

static HWND g_label;

int cill_platform_webview2_available(void) {
    DWORD type = 0;
    BYTE buf[256];
    DWORD cb = sizeof buf;
    LONG rc = RegGetValueA(HKEY_LOCAL_MACHINE,
        "SOFTWARE\\Microsoft\\EdgeUpdate\\Clients\\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}",
        "pv", RRF_RT_REG_SZ, &type, buf, &cb);
    if (rc == ERROR_SUCCESS) return 1;
    HMODULE m = LoadLibraryA("WebView2Loader.dll");
    if (m) { FreeLibrary(m); return 1; }
    return 0;
}

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_COMMAND) {
        int64_t n = cill_counter_next();
        char buf[64];
        snprintf(buf, sizeof buf, "Count: %lld", (long long)n);
        SetWindowTextA(g_label, buf);
        return 0;
    }
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcA(h, msg, w, l);
}


// Swift-consumable API (same shape as the Linux adapter).
int cill_platform_webview_available(void) { return cill_platform_webview2_available(); }

static HWND cill_make_window(HINSTANCE hi, int* out_button) {
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hi;
    wc.lpszClassName = "CillWindow";
    RegisterClassA(&wc);
    HWND win = CreateWindowExA(0, "CillWindow", "Cill Prototype (Win32)",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 480, 300,
        NULL, NULL, hi, NULL);
    g_label = CreateWindowExA(0, "STATIC", cill_greeting(),
        WS_CHILD | WS_VISIBLE, 20, 20, 440, 24, win, NULL, hi, NULL);
    HWND btn = CreateWindowExA(0, "BUTTON", "Increment (Flint backend)",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 20, 60, 260, 32,
        win, (HMENU)(UINT_PTR)1, hi, NULL);
    if (out_button) *out_button = 1;
    return win;
}

int cill_platform_run(void) {
    HINSTANCE hi = GetModuleHandleA(NULL);
    HWND win = cill_make_window(hi, NULL);
    ShowWindow(win, SW_SHOW);
    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}

int cill_platform_selftest(void) {
    HINSTANCE hi = GetModuleHandleA(NULL);
    HWND win = cill_make_window(hi, NULL);
    SendMessageA(win, WM_COMMAND, MAKEWPARAM(1, BN_CLICKED), 0);
    char buf[64];
    GetWindowTextA(g_label, buf, sizeof buf);
    printf("win32_click_label=%s\n", buf);
    printf("webview2=%d\n", cill_platform_webview2_available());
    int ok = strcmp(buf, "Count: 1") == 0;
    printf(ok ? "selftest ok\n" : "selftest FAILED\n");
    DestroyWindow(win);
    return ok ? 0 : 1;
}

#ifndef CILL_ADAPTER_NO_MAIN
int WINAPI WinMain(HINSTANCE hi, HINSTANCE prev, LPSTR cmd, int show) {
    (void)prev;
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hi;
    wc.lpszClassName = "CillWindow";
    RegisterClassA(&wc);
    HWND win = CreateWindowExA(0, "CillWindow", "Cill Prototype (Win32)",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 480, 300,
        NULL, NULL, hi, NULL);
    g_label = CreateWindowExA(0, "STATIC", cill_greeting(),
        WS_CHILD | WS_VISIBLE, 20, 20, 440, 24, win, NULL, hi, NULL);
    g_label = CreateWindowExA(0, "STATIC", "Count: 0",
        WS_CHILD | WS_VISIBLE, 20, 55, 440, 24, win, NULL, hi, NULL);
    HWND btn = CreateWindowExA(0, "BUTTON", "Increment (Flint backend)",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 20, 95, 260, 32,
        win, (HMENU)(UINT_PTR)1, hi, NULL);
    int selftest = cmd && strstr(cmd, "--selftest");
    if (selftest) {
        SendMessageA(win, WM_COMMAND, MAKEWPARAM(1, BN_CLICKED), (LPARAM)btn);
        char buf[64];
        GetWindowTextA(g_label, buf, sizeof buf);
        printf("win32_click_label=%s\n", buf);
        printf("webview2=%d\n", cill_platform_webview2_available());
        int ok = strcmp(buf, "Count: 1") == 0;
        printf(ok ? "selftest ok\n" : "selftest FAILED\n");
        DestroyWindow(win);
        return ok ? 0 : 1;
    }
    ShowWindow(win, show);
    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}

// --- Cross-check-only libcurl stubs -------------------------------------
// The real Windows build links system libcurl (as Flint CI does).
// This MinGW cross-check environment has no curl library, so when
// CILL_STUB_CURL is defined we stub the five entry points flint_net
// references. NOT for shipping builds: HTTP then always fails cleanly.
#ifdef CILL_STUB_CURL
void* curl_easy_init(void) { return 0; }
int curl_easy_perform(void* h) { (void)h; return 7; /* CURLE_COULDNT_CONNECT */ }
void curl_easy_cleanup(void* h) { (void)h; }
int curl_easy_setopt(void* h, int opt, ...) { (void)h; (void)opt; return 0; }
int curl_easy_getinfo(void* h, int info, ...) { (void)h; (void)info; return 0; }
#endif
#endif // CILL_ADAPTER_NO_MAIN
