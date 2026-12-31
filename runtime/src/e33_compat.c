/*
 * e33_compat.c - what Clair Obscur: Expedition 33 (Unreal Engine 5.4) needs on top of ue5_compat.c.
 * Compiled for every game, active only with -DW64_GAME_E33=1.
 */
#define _GNU_SOURCE
#include "w64.h"
#if defined(W64_GAME_E33)
#include <math.h>
#include <pthread.h>
#include <time.h>

/* ---- Intel XeLL (latency) and XeSS frame generation ----
 * Delay-loaded; a missing library is an uncaught exception. Answer like a PC whose GPU cannot run them:
 * XELL/XEFG_RESULT_ERROR_UNSUPPORTED_DEVICE (-1), and no context. */
static void intel_no_(CPU *c) { RET((uint32_t)-1); }
static void intel_ctx_(CPU *c) { if (A(1)) wr64(A(1), 0); RET((uint32_t)-1); }      /* (device, *context) */
static void intel_ok_(CPU *c) { RET(0); }

/* ---- C runtime ---- */
static void crt_wcsdup_(CPU *c)
{
    const uint16_t *s = AW(0);
    if (!s) RET(0);
    size_t n = 0; while (s[n]) n++;
    uint16_t *d = malloc((n + 1) * 2);
    if (d) memcpy(d, s, (n + 1) * 2);
    RET((uintptr_t)d);
}
static void crt_isupper_(CPU *c) { int ch = AI(0); RET(ch >= 'A' && ch <= 'Z'); }
static void crt_cbrt_(CPU *c) { RETD(cbrt(AD(0))); }
static void crt_mkgmtime64_(CPU *c)
{
    const int32_t *t = AP(0);           /* struct tm starts with the same nine ints */
    if (!t) RET((uint64_t)-1);
    struct tm m = { .tm_sec = t[0], .tm_min = t[1], .tm_hour = t[2], .tm_mday = t[3], .tm_mon = t[4], .tm_year = t[5] };
    RET((uint64_t)(int64_t)timegm(&m));
}

static const w64_export_t g_e33[] = {
    { "libxell.dll", "xellD3D12CreateContext", intel_ctx_ },
    { "libxell.dll", "xellDestroyContext", intel_ok_ },
    { "libxell.dll", "xellAddMarkerData", intel_no_ },
    { "libxell.dll", "xellGetSleepMode", intel_no_ },
    { "libxell.dll", "xellGetVersion", intel_no_ },
    { "libxell.dll", "xellSetLoggingCallback", intel_no_ },
    { "libxell.dll", "xellSetSleepMode", intel_no_ },
    { "libxell.dll", "xellSleep", intel_no_ },
    { "libxess_fg.dll", "xefgSwapChainD3D12CreateContext", intel_ctx_ },
    { "libxess_fg.dll", "xefgSwapChainDestroy", intel_ok_ },
    { "libxess_fg.dll", "xefgSwapChainD3D12GetSwapChainPtr", intel_no_ },
    { "libxess_fg.dll", "xefgSwapChainD3D12InitFromSwapChainDesc", intel_no_ },
    { "libxess_fg.dll", "xefgSwapChainD3D12TagFrameResource", intel_no_ },
    { "libxess_fg.dll", "xefgSwapChainGetLastPresentStatus", intel_no_ },
    { "libxess_fg.dll", "xefgSwapChainGetProperties", intel_no_ },
    { "libxess_fg.dll", "xefgSwapChainGetVersion", intel_no_ },
    { "libxess_fg.dll", "xefgSwapChainSetEnabled", intel_no_ },
    { "libxess_fg.dll", "xefgSwapChainSetLatencyReduction", intel_no_ },
    { "libxess_fg.dll", "xefgSwapChainSetLoggingCallback", intel_no_ },
    { "libxess_fg.dll", "xefgSwapChainSetPresentId", intel_no_ },
    { "libxess_fg.dll", "xefgSwapChainTagFrameConstants", intel_no_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "_wcsdup", crt_wcsdup_ },
    { "api-ms-win-crt-string-l1-1-0.dll", "isupper", crt_isupper_ },
    { "api-ms-win-crt-math-l1-1-0.dll", "cbrt", crt_cbrt_ },
    { "api-ms-win-crt-time-l1-1-0.dll", "_mkgmtime64", crt_mkgmtime64_ },
    { 0 }
};
__attribute__((constructor(102))) static void e33_init(void)
{
    w64_register(g_e33);
}
/* _beginthreadex has CreateThread's arguments; its table (k32_sync.c) registers later than ours */
__attribute__((constructor(65535))) static void e33_threads(void)
{
    static w64_export_t th[2] = { { "api-ms-win-crt-runtime-l1-1-0.dll", "_beginthreadex", NULL } };
    th[0].fn = w64_find("ucrtbase.dll", "_beginthreadex");
    if (th[0].fn) w64_register(th);
}
#endif
