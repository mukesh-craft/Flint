// Cill Windows platform adapter API (mirrors the Linux adapter shape).
#ifndef CILL_WINDOWS_ADAPTER_H
#define CILL_WINDOWS_ADAPTER_H
#ifdef __cplusplus
extern "C" {
#endif
int cill_platform_webview_available(void);
int cill_platform_webview2_available(void);
int cill_platform_run(void);
int cill_platform_selftest(void);
#ifdef __cplusplus
}
#endif
#endif
