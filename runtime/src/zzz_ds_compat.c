/*
 * zzz_ds_compat.c - Win64/CRT entry points first needed by Death Stranding (Decima engine).
 *
 * Two kinds of entries:
 *   - aliases: the same function under another DLL name (API sets, XINPUTUAP, "_s" stdio
 *     variants with an identical argument list, *_l locale variants whose locale is ignored),
 *     resolved at start-up from the functions the runtime already registers;
 *   - small new implementations (math, string, PMD pointer adjustment, ...).
 * Every entry is added only if nothing already answers that DLL!name, so existing games
 * keep exactly the bindings they had. Clean-room: written from public Win32/UCRT
 * documentation only.
 */
#define _GNU_SOURCE
#include "w64.h"
#include <stdatomic.h>
#include <math.h>
#include <sched.h>
#include <time.h>
#include <errno.h>
#include <malloc.h>
#include <pthread.h>
#include <string.h>

void w64_shutdown(int code);

/* ---------------- new implementations ---------------- */

/* PMD { int mdisp; int pdisp; int vdisp; }: this-pointer adjustment for a caught base class. */
static void vc_AdjustPointer_(CPU *c)
{
    uint64_t p = A(0);
    const int32_t *pmd = (const int32_t *)AP(1);
    uint64_t r = p + (int64_t)pmd[0];
    if (pmd[1] >= 0) {
        uint64_t vbtable = *(uint64_t *)(uintptr_t)(p + (int64_t)pmd[1]);
        r += (int64_t)*(int32_t *)(uintptr_t)(vbtable + (int64_t)pmd[2]) + (int64_t)pmd[1];
    }
    RET(r);
}
static int32_t g_processing_throw;
static void vc_processing_throw_(CPU *c) { RET((uintptr_t)&g_processing_throw); }
static void vc_ret0_(CPU *c) { RET(0); }

static void crt_strtoui64_l_(CPU *c)
{
    char *end = NULL;
    unsigned long long v = strtoull(AS(0), &end, AI(2));
    if (A(1)) *(uint64_t *)AP(1) = (uintptr_t)end;
    RET(v);
}
/* errno_t wcstombs_s(size_t *ret, char *dst, size_t dstsz, const wchar_t *src, size_t count) */
static void crt_wcstombs_s_(CPU *c)
{
    uint64_t *ret = (uint64_t *)AP(0);
    char *dst = (char *)AP(1);
    uint64_t dstsz = A(2), count = A(4);
    const uint16_t *src = AW(3);
    if (!src) RET(EINVAL);
    uint64_t n = 0;
    while (src[n] && n < count) n++;
    uint32_t rc = 0;
    if (dst) {
        if (n + 1 > dstsz) {
            if (count != (uint64_t)-1 || dstsz == 0) { if (dstsz) dst[0] = 0; RET(34 /* ERANGE */); }
            n = dstsz - 1;
            rc = 80; /* STRUNCATE */
        }
        for (uint64_t i = 0; i < n; i++) dst[i] = src[i] < 0x80 ? (char)src[i] : '?';
        dst[n] = 0;
    }
    if (ret) *ret = n + 1;
    RET(rc);
}
static void crt_wcsupr_(CPU *c)
{
    uint16_t *s = (uint16_t *)AP(0);
    for (uint16_t *p = s; p && *p; p++) if (*p >= 'a' && *p <= 'z') *p -= 32;
    RET((uintptr_t)s);
}
static void crt_putenv_(CPU *c) { RET(0); }
static void crt_clearfp_(CPU *c) { RET(0); }
static void crt_controlfp_(CPU *c) { RET(0x0008001Fu); /* _CW_DEFAULT */ }
static void crt_Exit_(CPU *c) { w64_shutdown(AI(0)); RETV(); }
static void crt_abs_(CPU *c) { int32_t v = AI(0); RET((uint32_t)(v < 0 ? -v : v)); }
static void crt_clock_(CPU *c)
{
    static struct timespec t0;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (!t0.tv_sec && !t0.tv_nsec) t0 = t;
    int64_t ms = (int64_t)(t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000;
    RET((uint32_t)ms);
}
/* short _fdtest(float *): FP_INFINITE 1, FP_NAN 2, FP_NORMAL -1, FP_SUBNORMAL -2, FP_ZERO 0 */
static void crt_fdtest_(CPU *c)
{
    float f = *(float *)AP(0);
    int r;
    switch (fpclassify(f)) {
    case FP_INFINITE: r = 1; break;
    case FP_NAN: r = 2; break;
    case FP_ZERO: r = 0; break;
    case FP_SUBNORMAL: r = -2; break;
    default: r = -1; break;
    }
    RET((uint16_t)(int16_t)r);
}
static void crt_copysignf_(CPU *c) { RETF(copysignf(AF(0), AF(1))); }
static void crt_coshf_(CPU *c) { RETF(coshf(AF(0))); }
static void crt_exp2f_(CPU *c) { RETF(exp2f(AF(0))); }
static void crt_fmax_(CPU *c) { RETD(fmax(AD(0), AD(1))); }
static void crt_fmin_(CPU *c) { RETD(fmin(AD(0), AD(1))); }

/* void GetCurrentProcessorNumberEx(PROCESSOR_NUMBER *): { WORD Group; BYTE Number; BYTE Reserved; } */
static void k32_GetCurrentProcessorNumberEx_(CPU *c)
{
    uint8_t *p = (uint8_t *)AP(0);
    int cpu = sched_getcpu();
    if (p) { p[0] = p[1] = 0; p[2] = (uint8_t)(cpu < 0 ? 0 : cpu); p[3] = 0; }
    RETV();
}
/* BOOL GetComputerNameExA(format, char *buf, DWORD *size) */
static void k32_GetComputerNameExA_(CPU *c)
{
    static const char name[] = "ANDROID";
    uint32_t *size = (uint32_t *)AP(2);
    if (!size) { w64_set_last_error(87); RET(0); }
    if (!A(1) || *size < sizeof name) { *size = sizeof name; w64_set_last_error(234 /* ERROR_MORE_DATA */); RET(0); }
    memcpy(AP(1), name, sizeof name);
    *size = sizeof name - 1;
    RET(1);
}
static void ole_CoIncrementMTAUsage_(CPU *c) { if (A(0)) *(uint64_t *)AP(0) = 1; RET(0); }
static void ole_E_NOINTERFACE_(CPU *c) { RET(0x80004002u); }
static void ole_E_NOTIMPL_(CPU *c) { RET(0x80004001u); }

/* ---------------- IMalloc (CoGetMalloc) ----------------
 * dxcompiler's DllMain takes the task allocator and calls through it unconditionally.
 * Same host heap as CoTaskMemAlloc/CoTaskMemFree (win_extra.c). */
static uint64_t g_imalloc_obj; /* guest-visible object: first qword = vtable pointer */
static void im_QueryInterface_(CPU *c) { if (A(2)) *(uint64_t *)AP(2) = A(0); RET(0); }
static void im_AddRef_(CPU *c) { RET(1); }
static void im_Release_(CPU *c) { RET(1); }
static void im_Alloc_(CPU *c) { RET((uintptr_t)malloc(A(1) ? A(1) : 1)); }
static void im_Realloc_(CPU *c)
{
    if (!A(2) && A(1)) { free(AP(1)); RET(0); }
    RET((uintptr_t)realloc(AP(1), A(2)));
}
static void im_Free_(CPU *c) { free(AP(1)); RETV(); }
static void im_GetSize_(CPU *c) { RET(A(1) ? (uint64_t)malloc_usable_size(AP(1)) : (uint64_t)-1); }
static void im_DidAlloc_(CPU *c) { RET(A(1) ? 1 : (uint32_t)-1); }
static void im_HeapMinimize_(CPU *c) { RETV(); }
static void ole_CoGetMalloc_(CPU *c)
{
    if (!g_imalloc_obj) {
        static uint64_t vtbl[9], obj[2];
        vtbl[0] = w64_hostfn("IMalloc::QueryInterface", im_QueryInterface_);
        vtbl[1] = w64_hostfn("IMalloc::AddRef", im_AddRef_);
        vtbl[2] = w64_hostfn("IMalloc::Release", im_Release_);
        vtbl[3] = w64_hostfn("IMalloc::Alloc", im_Alloc_);
        vtbl[4] = w64_hostfn("IMalloc::Realloc", im_Realloc_);
        vtbl[5] = w64_hostfn("IMalloc::Free", im_Free_);
        vtbl[6] = w64_hostfn("IMalloc::GetSize", im_GetSize_);
        vtbl[7] = w64_hostfn("IMalloc::DidAlloc", im_DidAlloc_);
        vtbl[8] = w64_hostfn("IMalloc::HeapMinimize", im_HeapMinimize_);
        obj[0] = (uintptr_t)vtbl;
        g_imalloc_obj = (uintptr_t)obj;
    }
    if (!A(1)) RET(0x80070057u); /* E_INVALIDARG */
    *(uint64_t *)AP(1) = g_imalloc_obj;
    RET(0);
}
static void ole_CoTaskMemRealloc_(CPU *c)
{
    if (!A(1) && A(0)) { free(AP(0)); RET(0); }
    RET((uintptr_t)realloc(AP(0), A(1) ? A(1) : 1));
}

#if defined(W64_GAME_DS)
/* ---------------- WMI (CLSID_WbemLocator) ----------------
 * Decima queries WMI at start-up and uses the result without checking for failure.
 * IWbemLocator::ConnectServer -> IWbemServices; ExecQuery/CreateInstanceEnum -> an empty
 * IEnumWbemClassObject (Next: WBEM_S_FALSE, 0 objects). Every query is logged. */
static const uint8_t CLSID_WbemLocator_[16] = { 0x11, 0xf8, 0x90, 0x45, 0x3a, 0x1d, 0xd0, 0x11,
                                                0x89, 0x1f, 0x00, 0xaa, 0x00, 0x4b, 0x2e, 0x24 };
/* {CB8555CC-9128-11D1-AD9B-00C04FD8FDFF}: what Decima actually asks for */
static const uint8_t CLSID_WbemAdministrativeLocator_[16] = { 0xcc, 0x55, 0x85, 0xcb, 0x28, 0x91, 0xd1, 0x11,
                                                              0xad, 0x9b, 0x00, 0xc0, 0x4f, 0xd8, 0xfd, 0xff };
static void wbem_log_bstr(const char *what, uint64_t bstr)
{
    char buf[512];
    size_t n = 0;
    const uint16_t *w = (const uint16_t *)(uintptr_t)bstr;
    while (w && w[n] && n + 1 < sizeof buf) { buf[n] = w[n] < 0x80 ? (char)w[n] : '?'; n++; }
    buf[n] = 0;
    w64_log("[wmi] %s \"%s\"", what, buf);
}
static uint64_t g_wbem_loc, g_wbem_svc, g_wbem_enum;
static void wb_QueryInterface_(CPU *c) { if (A(2)) *(uint64_t *)AP(2) = A(0); RET(0); }
static void wb_AddRef_(CPU *c) { RET(1); }
static void wb_Release_(CPU *c) { RET(1); }
static void wb_NotSupported_(CPU *c) { RET(0x8004100Cu); /* WBEM_E_NOT_SUPPORTED */ }
/* IWbemLocator::ConnectServer(this, ns, user, pw, locale, flags, authority, ctx, IWbemServices **) */
static void wb_ConnectServer_(CPU *c)
{
    wbem_log_bstr("ConnectServer", A(1));
    if (A(8)) *(uint64_t *)AP(8) = g_wbem_svc;
    RET(0);
}
/* IWbemServices::ExecQuery(this, lang, query, flags, ctx, IEnumWbemClassObject **) */
static void wb_ExecQuery_(CPU *c)
{
    wbem_log_bstr("ExecQuery", A(2));
    if (A(5)) *(uint64_t *)AP(5) = g_wbem_enum;
    RET(0);
}
/* IWbemServices::CreateInstanceEnum(this, class, flags, ctx, IEnumWbemClassObject **) */
static void wb_CreateInstanceEnum_(CPU *c)
{
    wbem_log_bstr("CreateInstanceEnum", A(1));
    if (A(4)) *(uint64_t *)AP(4) = g_wbem_enum;
    RET(0);
}
/* IEnumWbemClassObject::Next(this, timeout, count, IWbemClassObject **objs, ULONG *returned) */
static void wb_Next_(CPU *c)
{
    if (A(4)) *(uint32_t *)AP(4) = 0;
    RET(1); /* WBEM_S_FALSE: no more objects */
}
static void wb_Reset_(CPU *c) { RET(0); }
static uint64_t wbem_obj(int nslots, const w64_fn *fns, const char *name)
{
    uint64_t *vt = calloc((size_t)nslots, 8), *obj = calloc(2, 8);
    char nm[96];
    for (int i = 0; i < nslots; i++) {
        snprintf(nm, sizeof nm, "%s#%d", name, i);
        vt[i] = w64_hostfn(strdup(nm), fns[i] ? fns[i] : wb_NotSupported_);
    }
    obj[0] = (uintptr_t)vt;
    return (uintptr_t)obj;
}
int32_t hp_com_create_extra(const uint8_t *clsid, const uint8_t *iid, uint64_t *out)
{
    (void)iid;
    if (memcmp(clsid, CLSID_WbemLocator_, 16) && memcmp(clsid, CLSID_WbemAdministrativeLocator_, 16)) return -1;
    if (!g_wbem_loc) {
        w64_fn loc[4] = { wb_QueryInterface_, wb_AddRef_, wb_Release_, wb_ConnectServer_ };
        w64_fn svc[26] = { wb_QueryInterface_, wb_AddRef_, wb_Release_ };
        svc[18] = wb_CreateInstanceEnum_;
        svc[20] = wb_ExecQuery_;
        w64_fn en[8] = { wb_QueryInterface_, wb_AddRef_, wb_Release_, wb_Reset_, wb_Next_ };
        g_wbem_enum = wbem_obj(8, en, "IEnumWbemClassObject");
        g_wbem_svc = wbem_obj(26, svc, "IWbemServices");
        g_wbem_loc = wbem_obj(4, loc, "IWbemLocator");
    }
    *out = g_wbem_loc;
    return 0;
}
#endif

/* ---------------- aliases ----------------
 * Resolved on first call, not at start-up: constructors run in an unspecified order across
 * files, so the target may not be registered yet when this file's constructor runs. */
static w64_fn ds_resolve(const char *const *from)
{
    for (int k = 0; from[k]; k++) {
        char dll[64];
        const char *bang = strchr(from[k], '!');
        size_t l = (size_t)(bang - from[k]);
        if (l >= sizeof dll) continue;
        memcpy(dll, from[k], l);
        dll[l] = 0;
        w64_fn fn = w64_find(dll, bang + 1);
        if (fn) return fn;
    }
    return NULL;
}
#define CRT(set) "api-ms-win-crt-" set "-l1-1-0.dll"
#define ALIAS_THUNK(id, ...) \
    static void id(CPU *c) \
    { \
        static const char *const from[] = { __VA_ARGS__, NULL }; \
        static w64_fn fn; \
        if (!fn) fn = ds_resolve(from); \
        if (!fn) w64_fatal(c, "ds_compat: no implementation behind alias %s", from[0]); \
        fn(c); \
    }
ALIAS_THUNK(al0, "KERNEL32.dll!InitializeCriticalSectionEx")
ALIAS_THUNK(al1, CRT("convert") "!strtod", "MSVCR100.dll!strtod")
ALIAS_THUNK(al2, "MSVCR100.dll!_strtoi64")
ALIAS_THUNK(al3, CRT("heap") "!malloc")
ALIAS_THUNK(al4, CRT("heap") "!free")
ALIAS_THUNK(al5, "MSVCR100.dll!_msize")
ALIAS_THUNK(al6, "MSVCR100.dll!_beginthread")
ALIAS_THUNK(al7, "MSVCR100.dll!_endthread", "MSVCR100.dll!_endthreadex")
ALIAS_THUNK(al8, CRT("stdio") "!__stdio_common_vfprintf")
ALIAS_THUNK(al9, CRT("stdio") "!__stdio_common_vfwprintf")
ALIAS_THUNK(al10, CRT("stdio") "!__stdio_common_vswprintf")
ALIAS_THUNK(al11, CRT("stdio") "!_wfopen")
ALIAS_THUNK(al12, "MSVCR100.dll!_wcsdup")
ALIAS_THUNK(al13, "MSVCR100.dll!strncat_s")
ALIAS_THUNK(al14, "MSVCR100.dll!wcsncat_s")
ALIAS_THUNK(al15, "WINMM.dll!timeBeginPeriod")
ALIAS_THUNK(al16, "WINMM.dll!timeEndPeriod")
ALIAS_THUNK(al17, "WINMM.dll!timeGetDevCaps")
ALIAS_THUNK(al18, "WINMM.dll!timeGetTime")
ALIAS_THUNK(al19, "ADVAPI32.dll!RegOpenKeyExW")
ALIAS_THUNK(al20, "ADVAPI32.dll!RegQueryValueExW")
ALIAS_THUNK(al21, "ADVAPI32.dll!AdjustTokenPrivileges")
ALIAS_THUNK(al22, "ADVAPI32.dll!LookupPrivilegeValueA")
ALIAS_THUNK(al23, "USER32.dll!MessageBoxA")
ALIAS_THUNK(al24, "xinput1_4.dll!XInputGetState")
ALIAS_THUNK(al25, "xinput1_4.dll!XInputSetState")
ALIAS_THUNK(al26, "xinput1_4.dll!XInputGetCapabilities")

/* ---------------- table ---------------- */

void w64_MapViewOfFileEx_(CPU *c);
#define IMPL(dll, name, fn) { dll, name, fn }

static const w64_export_t g_ds[] = {
    /* VCRUNTIME140 */
    IMPL("VCRUNTIME140.dll", "__vcrt_InitializeCriticalSectionEx", al0),
    IMPL("VCRUNTIME140.dll", "__AdjustPointer", vc_AdjustPointer_),
    IMPL("VCRUNTIME140.dll", "__processing_throw", vc_processing_throw_),
    IMPL("VCRUNTIME140.dll", "__uncaught_exception", vc_ret0_),
    /* UCRT: delay-loaded api-ms-win-crt-* resolve through ucrtbase */
    IMPL("ucrtbase.dll", "_strtod_l", al1),
    IMPL("ucrtbase.dll", "_strtoi64_l", al2),
    IMPL("ucrtbase.dll", "_strtoui64_l", crt_strtoui64_l_),
    IMPL("ucrtbase.dll", "wcstombs_s", crt_wcstombs_s_),
    IMPL("ucrtbase.dll", "_putenv", crt_putenv_),
    IMPL("ucrtbase.dll", "_malloc_base", al3),
    IMPL("ucrtbase.dll", "_free_base", al4),
    IMPL("ucrtbase.dll", "_msize", al5),
    IMPL("ucrtbase.dll", "_fdtest", crt_fdtest_),
    IMPL("ucrtbase.dll", "copysignf", crt_copysignf_),
    IMPL("ucrtbase.dll", "coshf", crt_coshf_),
    IMPL("ucrtbase.dll", "exp2f", crt_exp2f_),
    IMPL("ucrtbase.dll", "fmax", crt_fmax_),
    IMPL("ucrtbase.dll", "fmin", crt_fmin_),
    IMPL("ucrtbase.dll", "_beginthread", al6),
    IMPL("ucrtbase.dll", "_endthread", al7),
    IMPL("ucrtbase.dll", "_clearfp", crt_clearfp_),
    IMPL("ucrtbase.dll", "_controlfp", crt_controlfp_),
    IMPL("ucrtbase.dll", "_Exit", crt_Exit_),
    IMPL("ucrtbase.dll", "__stdio_common_vfprintf_s", al8),
    IMPL("ucrtbase.dll", "__stdio_common_vfwprintf_s", al9),
    IMPL("ucrtbase.dll", "__stdio_common_vswprintf_s", al10),
    IMPL("ucrtbase.dll", "_wfsopen", al11),
    IMPL("ucrtbase.dll", "_wcsdup", al12),
    IMPL("ucrtbase.dll", "_wcsupr", crt_wcsupr_),
    IMPL("ucrtbase.dll", "strncat_s", al13),
    IMPL("ucrtbase.dll", "wcsncat_s", al14),
    IMPL("ucrtbase.dll", "clock", crt_clock_),
    IMPL("ucrtbase.dll", "abs", crt_abs_),
    /* Win32 API sets (delay-loaded: LoadLibrary maps unknown API sets to kernel32) */
    IMPL("KERNEL32.dll", "timeBeginPeriod", al15),
    IMPL("KERNEL32.dll", "timeEndPeriod", al16),
    IMPL("KERNEL32.dll", "timeGetDevCaps", al17),
    IMPL("KERNEL32.dll", "timeGetTime", al18),
    IMPL("KERNEL32.dll", "RegOpenKeyExW", al19),
    IMPL("KERNEL32.dll", "RegQueryValueExW", al20),
    IMPL("KERNEL32.dll", "AdjustTokenPrivileges", al21),
    IMPL("KERNEL32.dll", "LookupPrivilegeValueA", al22),
    IMPL("KERNEL32.dll", "GetCurrentProcessorNumberEx", k32_GetCurrentProcessorNumberEx_),
    IMPL("KERNEL32.dll", "GetComputerNameExA", k32_GetComputerNameExA_),
    IMPL("KERNEL32.dll", "MapViewOfFileEx", w64_MapViewOfFileEx_),
    IMPL("KERNEL32.dll", "SetRestrictedErrorInfo", vc_ret0_),
    IMPL("KERNEL32.dll", "RoOriginateLanguageException", vc_ret0_),
    IMPL("KERNEL32.dll", "WindowsPreallocateStringBuffer", ole_E_NOTIMPL_),
    IMPL("KERNEL32.dll", "WindowsPromoteStringBuffer", ole_E_NOTIMPL_),
    IMPL("KERNEL32.dll", "WindowsDeleteStringBuffer", vc_ret0_),
    /* other DLLs */
    IMPL("USER32.dll", "MessageBoxTimeoutA", al23),
    IMPL("ole32.dll", "CoIncrementMTAUsage", ole_CoIncrementMTAUsage_),
    IMPL("ole32.dll", "CoQueryProxyBlanket", ole_E_NOINTERFACE_),
    IMPL("SETUPAPI.dll", "SetupDiGetDeviceInstanceIdW", vc_ret0_),
    IMPL("XINPUTUAP.dll", "XInputGetState", al24),
    IMPL("XINPUTUAP.dll", "XInputSetState", al25),
    IMPL("XINPUTUAP.dll", "XInputGetCapabilities", al26),
};
#define N_DS (sizeof g_ds / sizeof g_ds[0])

#if defined(W64_GAME_DS)
/* ---- Windows.Gaming.Input.Gamepad (C++/WinRT throws hresult_error if the factory is missing) ----
 * IGamepadStatics with no gamepads and events that are accepted but never fire: the runtime
 * delivers controllers through XInput, which the game also reads. */
typedef struct { uint32_t len; uint32_t flags; const uint16_t *ptr; } ds_hstr_t;
static const uint8_t IID_IUnknown_[16]      = {0,0,0,0, 0,0, 0,0, 0xC0,0,0,0,0,0,0,0x46};
static const uint8_t IID_IInspectable_[16]  = {0xE0,0xE2,0x86,0xAF, 0x2D,0xB1, 0x6A,0x4C, 0x9C,0x5A,0xD7,0xAA,0x65,0x10,0x1E,0x90};
static const uint8_t IID_IAgileObject_[16]  = {0x94,0x2B,0xEA,0x94, 0xCC,0xE9, 0xE0,0x49, 0xC0,0xFF,0xEE,0x64,0xCA,0x8F,0x5B,0x90};
static const uint8_t IID_IActFactory_[16]   = {0x35,0,0,0, 0,0, 0,0, 0xC0,0,0,0,0,0,0,0x46};
static const uint8_t IID_IGamepadStatics_[16] = {0x29,0xE5,0xBC,0x8B, 0x9C,0xD4, 0xE9,0x39, 0x95,0x60,0xE4,0x7D,0xDE,0x96,0xB7,0xC8};
static uint64_t g_gp_statics, g_gp_vector;
static void gp_log_iid(const char *what, const uint8_t *g)
{
    w64_log("[winrt] %s: no %08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", what,
            *(const uint32_t *)g, *(const uint16_t *)(g + 4), *(const uint16_t *)(g + 6),
            g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}
static int gp_base_iid(const uint8_t *g)
{
    return !memcmp(g, IID_IUnknown_, 16) || !memcmp(g, IID_IInspectable_, 16) || !memcmp(g, IID_IAgileObject_, 16);
}
static void gp_QI_(CPU *c)
{
    const uint8_t *g = (const uint8_t *)AP(1);
    if (!A(2)) RET(0x80004003u);
    if (g && (gp_base_iid(g) || !memcmp(g, IID_IActFactory_, 16) || !memcmp(g, IID_IGamepadStatics_, 16))) { wr64(A(2), A(0)); RET(0); }
    if (g) gp_log_iid("Gamepad statics QueryInterface", g);
    wr64(A(2), 0);
    RET(0x80004002u);
}
static void gpv_QI_(CPU *c)   /* IVectorView<Gamepad>: any interface the game asks for here is a view of the empty list */
{
    if (!A(2)) RET(0x80004003u);
    wr64(A(2), A(0));
    RET(0);
}
static void gp_AddRef_(CPU *c) { RET(1); }
static void gp_GetIids_(CPU *c) { if (A(1)) wr32(A(1), 0); if (A(2)) wr64(A(2), 0); RET(0); }
static void gp_ClassName_(CPU *c) { if (A(1)) wr64(A(1), 0); RET(0); }
static void gp_TrustLevel_(CPU *c) { if (A(1)) wr32(A(1), 0); RET(0); }
static void gp_add_event_(CPU *c) { if (A(2)) wr64(A(2), 1); RET(0); }
static void gp_ok_(CPU *c) { RET(0); }
static void gp_get_Gamepads_(CPU *c) { if (!A(1)) RET(0x80004003u); wr64(A(1), g_gp_vector); RET(0); }
static void gpv_GetAt_(CPU *c) { if (A(2)) wr64(A(2), 0); RET(0x8000000Bu); }          /* E_BOUNDS */
static void gpv_Size_(CPU *c) { if (A(1)) wr32(A(1), 0); RET(0); }
static void gpv_IndexOf_(CPU *c) { if (A(2)) wr32(A(2), 0); if (A(3)) *(uint8_t *)AP(3) = 0; RET(0); }
static void gpv_GetMany_(CPU *c) { if (A(4)) wr32(A(4), 0); RET(0); }
static void gp_init(void)
{
    static uint64_t vs[11], vv[10], os[2], ov[2];
    vs[0] = w64_hostfn("IGamepadStatics::QueryInterface", gp_QI_);
    vs[1] = w64_hostfn("IGamepadStatics::AddRef", gp_AddRef_);
    vs[2] = w64_hostfn("IGamepadStatics::Release", gp_AddRef_);
    vs[3] = w64_hostfn("IGamepadStatics::GetIids", gp_GetIids_);
    vs[4] = w64_hostfn("IGamepadStatics::GetRuntimeClassName", gp_ClassName_);
    vs[5] = w64_hostfn("IGamepadStatics::GetTrustLevel", gp_TrustLevel_);
    vs[6] = w64_hostfn("IGamepadStatics::add_GamepadAdded", gp_add_event_);
    vs[7] = w64_hostfn("IGamepadStatics::remove_GamepadAdded", gp_ok_);
    vs[8] = w64_hostfn("IGamepadStatics::add_GamepadRemoved", gp_add_event_);
    vs[9] = w64_hostfn("IGamepadStatics::remove_GamepadRemoved", gp_ok_);
    vs[10] = w64_hostfn("IGamepadStatics::get_Gamepads", gp_get_Gamepads_);
    vv[0] = w64_hostfn("IVectorView<Gamepad>::QueryInterface", gpv_QI_);
    vv[1] = vs[1]; vv[2] = vs[2]; vv[3] = vs[3]; vv[4] = vs[4]; vv[5] = vs[5];
    vv[6] = w64_hostfn("IVectorView<Gamepad>::GetAt", gpv_GetAt_);
    vv[7] = w64_hostfn("IVectorView<Gamepad>::get_Size", gpv_Size_);
    vv[8] = w64_hostfn("IVectorView<Gamepad>::IndexOf", gpv_IndexOf_);
    vv[9] = w64_hostfn("IVectorView<Gamepad>::GetMany", gpv_GetMany_);
    os[0] = (uintptr_t)vs; ov[0] = (uintptr_t)vv;
    g_gp_vector = (uintptr_t)ov;
    __atomic_store_n(&g_gp_statics, (uintptr_t)os, __ATOMIC_RELEASE);
}
/* RoGetActivationFactory(HSTRING class, REFIID, void **factory) */
static void ds_RoGetActivationFactory_(CPU *c)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    char name[128] = "";
    const ds_hstr_t *h = (const ds_hstr_t *)AP(0);
    if (h && h->ptr) {
        uint32_t i;
        for (i = 0; i < h->len && i < sizeof name - 1; i++) name[i] = (char)h->ptr[i];
        name[i] = 0;
    }
    if (A(2)) wr64(A(2), 0);
    if (!strcmp(name, "Windows.Gaming.Input.Gamepad")) {
        pthread_once(&once, gp_init);
        const uint8_t *g = (const uint8_t *)AP(1);
        if (g && (gp_base_iid(g) || !memcmp(g, IID_IActFactory_, 16) || !memcmp(g, IID_IGamepadStatics_, 16))) {
            if (A(2)) wr64(A(2), g_gp_statics);
            w64_log("[winrt] RoGetActivationFactory(%s) -> no-gamepad statics", name);
            RET(0);
        }
        if (g) gp_log_iid("RoGetActivationFactory(Windows.Gaming.Input.Gamepad)", g);
        RET(0x80004002u);
    }
    w64_log("[winrt] RoGetActivationFactory(%s) -> REGDB_E_CLASSNOTREG", name);
    RET(0x80040154u);
}
#endif

#if defined(W64_GAME_DS)
/* libxess.dll (Intel XeSS upscaler): ds.exe delay-loads it to probe for support even with XeSS
 * off, and an unresolved delay-load ends in an uncaught 0xC06D007E. Answer like a PC whose GPU
 * cannot run XeSS: every call fails with XESS_RESULT_ERROR_UNSUPPORTED_DEVICE (-1), out
 * handles stay NULL, so the game keeps its own upscaling. */
static void xess_unsupported_(CPU *c) { RET((uint32_t)-1); }
static void xess_create_ctx_(CPU *c) { if (A(1)) wr64(A(1), 0); RET((uint32_t)-1); }   /* (device, *ctx) */
static void xess_destroy_ctx_(CPU *c) { RET(0); }
static const w64_export_t g_ds_xess[] = {
    { "libxess.dll", "xessD3D12CreateContext", xess_create_ctx_ },
    { "libxess.dll", "xessD3D12Init", xess_unsupported_ },
    { "libxess.dll", "xessD3D12Execute", xess_unsupported_ },
    { "libxess.dll", "xessGetProperties", xess_unsupported_ },
    { "libxess.dll", "xessGetInputResolution", xess_unsupported_ },
    { "libxess.dll", "xessDestroyContext", xess_destroy_ctx_ },
    { 0 }
};
__attribute__((constructor(103))) static void ds_xess_init(void) { w64_register(g_ds_xess); }

/* Replacements for existing entries that are wrong for this game. Registered before every
 * default-priority constructor, so w64_find() (first match wins) returns these. */
static const w64_export_t g_ds_override[] = {
    { "OLE32.dll", "CoGetMalloc", ole_CoGetMalloc_ },
    { "OLE32.dll", "CoTaskMemRealloc", ole_CoTaskMemRealloc_ },
    { "OLE32.dll", "CoSetProxyBlanket", vc_ret0_ },   /* WMI proxies: S_OK */
    { "api-ms-win-core-winrt-l1-1-0.dll", "RoGetActivationFactory", ds_RoGetActivationFactory_ },
    { "combase.dll", "RoGetActivationFactory", ds_RoGetActivationFactory_ },
    { 0 }
};
__attribute__((constructor(101))) static void ds_compat_override(void) { w64_register(g_ds_override); }
#endif

__attribute__((constructor)) static void ds_compat_init(void)
{
    static w64_export_t tab[N_DS + 1];
    memcpy(tab, g_ds, sizeof g_ds);
    w64_register(tab);
}

#if defined(W64_GAME_DS)
#include <sys/mman.h>
#include <unistd.h>
#include <sys/syscall.h>
/* Texture pool block size. ds.exe's GPU heap allocator asks a virtual method (vtable 0x143b9c9b8,
 * slot 5 = 0x1419a41a0) how big each new heap block is: kind 0 (texture heaps) -> 256 MB when the
 * third argument is above 0x1000, else 64 MB; kind 2 -> 32 MB; others 0. Big blocks are mostly empty
 * on a memory-starved handheld, so W64_DS_TEX_BLOCK_MB (default 64 on Android, 0 = game default)
 * caps the texture block size. */
static int g_tex_block_mb = -1;
static void ds_heap_block_size_(CPU *c)
{
    uint8_t kind = (uint8_t)A(1);
    uint32_t n = AU(2);
    uint32_t r = kind == 0 ? (n > 0x1000 ? 0x10000000u : 0x4000000u) : kind == 2 ? 0x2000000u : 0;
    uint32_t orig = r;
    if (kind == 0 && g_tex_block_mb > 0 && r > (uint32_t)g_tex_block_mb << 20) r = (uint32_t)g_tex_block_mb << 20;
    static int nlog;
    if (nlog < 40) { nlog++; w64_log("[heap] block size kind %u arg %#x -> %u MB (game %u MB) ret %#llx", kind, n, r >> 20, orig >> 20, (unsigned long long)rd64(c->rsp)); }
    RET(r);
}
/* Slot 1 of the same vtable (0x1419aaf70) sets up a new pool heap: (this, kind, index, SIZE, align).
 * Its caller (0x14199f8a0) sized it as min(block, pool budget - bytes in use) with the block size an
 * inlined constant. Here: cap SIZE at W64_DS_TEX_BLOCK_MB and hold the pool budget at g_tex_pool_mb, so the
 * game stops adding texture heaps sooner.
 * The pool is part of the renderer object, not taken from r13: recompiled code keeps no guest registers, and
 * with r13 the cap silently did nothing there. settings.cfg cannot lower the budget either: the setter
 * (0x1419aa910) raises streaming_memory_mb to at least 1536, and 0x14199e870 has the same 1.5 GB floor. */
#define DS_RENDERER 0x144f6d430ull
static _Atomic int g_tex_pool_mb = 0;    /* 0 = the game's own; live tex=N */
static uint64_t ds_tex_pool(void)
{
#if defined(W64_GAME_E33)
    return 0;       /* a fixed address in ds.exe */
#endif
    uint64_t r = rd64(DS_RENDERER);
    return r >= 0x10000 && !(r & 7) ? r + 0x2cd28 : 0;
}
/* What the pool should be held at: the cap, but always with 256 MB for streaming on top of what the game keeps
 * loaded anyway (the sum 0x1419aacf0 uses). 0 = leave the game's budget alone. */
static uint64_t ds_tex_want(uint64_t r)
{
    uint64_t fixed = ((rd64(r + 0x5b8638) + 0x1ffffff) & ~0x1ffffffull) + ((rd64(r + 0x5b8628) + 0xfffffff) & ~0xfffffffull) + 0x4000000;
    int mb = atomic_load(&g_tex_pool_mb);
    if (mb <= 0) return 0;
    uint64_t want = (uint64_t)mb << 20;
    return want < fixed + 0x10000000 ? fixed + 0x10000000 : want;
}
/* The renderer's update (0x14199d830) sets the budget again and again, and the setter (0x1419aacf0) splits it at once
 * into limits per kind (0x1419ac890: buffers, textures, all): those are what streaming obeys. The next thing it does is
 * call the pool's virtual method 3, so that is where the cap goes in: lower the budget and split it again, with the
 * pool's lock held as in the setter. */
static uint64_t g_pool_update;
static void ds_pool_update_(CPU *c)
{
    uint64_t self = A(0), arg = AU(1), pool = ds_tex_pool();
    if (self == pool) {
        uint64_t r = rd64(DS_RENDERER), now = rd64(pool + 0x10), want = ds_tex_want(r);
        if (want && now > want && now < (64ull << 30)) {
            w64_call(c, 0x141a03f20ull, 1, pool + 0x28);
            wr64(pool + 0x10, want);
            w64_call(c, 0x1419ac890ull, 3, pool, rd64(r + 0x5b87e8), rd64(r + 0x5b8648));
            w64_call(c, 0x141943a30ull, 1, pool + 0x28);
            static int nlog;
            if (nlog < 6) { nlog++; w64_log("[heap] texture budget %llu -> %llu MB, split again", (unsigned long long)(now >> 20), (unsigned long long)(want >> 20)); }
        }
    }
    uint64_t ret = w64_call(c, g_pool_update, 2, self, arg);
    RET(ret);
}
static void ds_hook_pool(uint64_t pool)
{
    static atomic_flag once = ATOMIC_FLAG_INIT;
    uint64_t vt = rd64(pool);
    if (vt < 0x143b3a000ull || vt >= 0x144560000ull || atomic_flag_test_and_set(&once)) return;     /* .rdata */
    uint64_t *slot = (uint64_t *)(uintptr_t)(vt + 0x18);
    if (*slot < 0x140001000ull || *slot >= 0x143b3a000ull) { w64_log("[heap] pool methods differ: texture budget not capped"); return; }
    g_pool_update = *slot;
    uintptr_t pg = (uintptr_t)slot & ~(uintptr_t)4095;
    if (mprotect((void *)pg, 4096, PROT_READ | PROT_WRITE)) { w64_log("[heap] texture budget not capped: %s", strerror(errno)); return; }
    *slot = w64_hostfn("ds_pool_update", ds_pool_update_);
    mprotect((void *)pg, 4096, PROT_READ);
    w64_log("[heap] texture budget cap ready (method %#llx)", (unsigned long long)g_pool_update);
}
static void ds_heap_init_(CPU *c)
{
    uint64_t size = A(3), nsize = size, pool = ds_tex_pool(), budget = 0;
    if (pool) {
        if (atomic_load(&g_tex_pool_mb) > 0) ds_hook_pool(pool);
        budget = rd64(pool + 0x10);
    }
    if (g_tex_block_mb > 0 && nsize > ((uint64_t)g_tex_block_mb << 20)) nsize = (uint64_t)g_tex_block_mb << 20;
    static int nlog;
    if (nlog < 60) { nlog++; w64_log("[heap] budget %llu MB, heap #%u size %llu -> %llu MB (kind %u)",
        (unsigned long long)(budget >> 20), AU(2), (unsigned long long)(size >> 20), (unsigned long long)(nsize >> 20), (unsigned)(uint8_t)A(1)); }
    uint64_t r = w64_call(c, 0x1419aaf70ull, 5, A(0), A(1), A(2), nsize, A(4));
    RET(r);
}
#ifndef DS_DEFAULT_SPIN_US
#define DS_DEFAULT_SPIN_US 25.0f
#endif
/* Job worker idle spin length (us). The translator points the worker loop's `100 us` constant at
 * this spare float past the end of .data (see jit/src/decoder.rs DECODE_PATCHES); it must always be
 * set, or the workers would never spin at all. */
static void ds_set_worker_spin(void)
{
    const char *e = getenv("W64_DS_SPIN_US");
    float us = e && *e ? (float)atof(e) : DS_DEFAULT_SPIN_US;
    if (us < 0) us = 0;
    static const uint8_t mul[] = { 0xc5, 0xfa, 0x59, 0x0d, 0xd0, 0xa0, 0x18, 0x02 };
    float *knob = (float *)(uintptr_t)0x147e9dff0ull;
    if (memcmp((void *)(uintptr_t)0x141a08f9cull, mul, sizeof mul)) {
        w64_log("[spin] worker spin patch: ds.exe layout differs, not set");
        return;
    }
    *knob = us;
    w64_log("[spin] job worker idle spin = %.0f us (game default 100)", us);
}

#ifdef __ANDROID__
/* W64_FSR4=1 (launcher: Upscaler): the game's one call of its built-in ffxFsr2ContextDispatch goes to gfx/hp_fsr4.c first;
 * a frame that cannot take runs the game's FSR 2. Only the copy of ds.exe in memory changes, and only under FEX. */
#define DS_FSR2_DISPATCH 0x1438eec00ull
int hp_fsr4_dispatch(const void *desc);
static _Atomic int g_fsr4_on = 1;       /* live fsr4=0|1 */
static void ds_fsr2_dispatch_(CPU *c)
{
    if (atomic_load(&g_fsr4_on) && hp_fsr4_dispatch(AP(1))) RET(0);   /* FFX_OK */
    uint64_t r = w64_call(c, DS_FSR2_DISPATCH, 2, A(0), A(1));
    RET(r);
}
static void ds_hook_fsr2(void)
{
    const char *on = getenv("W64_FSR4"), *fex = getenv("W64_FEX");
    /* recompiled code makes this call through a spare pointer at the end of ds.exe's .data (jit/src/decoder.rs SLOT_CALLS) */
    volatile uint64_t *slot = (volatile uint64_t *)(uintptr_t)0x147e9dff8ull;
    *slot = DS_FSR2_DISPATCH;
    if (!on || !atoi(on)) return;
    { const char *rc = getenv("W64_RECOMP");
      if (rc && *rc) {
          *slot = w64_hostfn("ds_fsr2_dispatch", ds_fsr2_dispatch_);
          w64_log("[fsr4] FSR 4 Lite takes the recompiled game's FSR 2 calls");
          return;
      } }
    if (!fex || !atoi(fex)) { w64_log("[fsr4] needs the FEX translator: FSR 2 stays"); return; }
    uint8_t *site = (uint8_t *)(uintptr_t)0x141d3c76dull;
    const uint64_t next = 0x141d3c772ull;
    int32_t rel;
    memcpy(&rel, site + 1, 4);
    if (site[0] != 0xe8 || next + (int64_t)rel != DS_FSR2_DISPATCH) { w64_log("[fsr4] ds.exe layout differs: FSR 2 stays"); return; }
    int64_t to = (int64_t)(w64_hostfn("ds_fsr2_dispatch", ds_fsr2_dispatch_) - next);
    if (to != (int32_t)to) { w64_log("[fsr4] hook out of reach: FSR 2 stays"); return; }
    rel = (int32_t)to;
    void *pg = (void *)((uintptr_t)site & ~(uintptr_t)4095);
    if (mprotect(pg, 4096, PROT_READ | PROT_WRITE)) { w64_log("[fsr4] cannot patch the call: FSR 2 stays"); return; }
    memcpy(site + 1, &rel, 4);
    mprotect(pg, 4096, PROT_READ);
    w64_log("[fsr4] FSR 4 Lite takes the game's FSR 2 calls");
}
#endif

#ifdef __ANDROID__
/* Size of the game's two job worker pools. WinMain passes the job system (0x14577b780) a constant block at 0x143c1faa0:
 * [0] normal workers (0 = CPUs - 1; the game never starts fewer than 3), [2] low-priority workers (-1 = same number, at most 6).
 * W64_DS_JOBS="normal,low" replaces the two numbers in memory. At least one low-priority worker: nobody else takes those jobs. */
#define DS_JOBS_CFG 0x143c1faa0ull
#define DS_JOBS     0x14577b780ull
static void ds_set_jobs(void)
{
    const char *e = getenv("W64_DS_JOBS");
    int normal = 0, low = 0;
    if (!e || !*e) return;
    static const int32_t expect[8] = { 0, -1, -1, -1, -1, -1, -1, -1 };
    int32_t *cfg = (int32_t *)(uintptr_t)DS_JOBS_CFG;
    if (sscanf(e, "%d,%d", &normal, &low) != 2 || normal < 3 || normal > 8 || low < 1 || low > 6) { w64_log("[jobs] W64_DS_JOBS=%s not understood (3-8,1-6)", e); return; }
    if (memcmp(cfg, expect, sizeof expect)) { w64_log("[jobs] ds.exe layout differs: worker count not changed"); return; }
    void *pg = (void *)((uintptr_t)cfg & ~(uintptr_t)4095);
    if (mprotect(pg, 4096, PROT_READ | PROT_WRITE)) { w64_log("[jobs] cannot change the worker count"); return; }
    cfg[0] = normal; cfg[2] = low;
    mprotect(pg, 4096, PROT_READ);
    w64_log("[jobs] asking for %d normal + %d low-priority workers", normal, low);
}
/* what the game really started, once */
static void ds_log_jobs(void)
{
    static int done;
    int32_t n = *(volatile int32_t *)(uintptr_t)(DS_JOBS + 0x14c8), l = *(volatile int32_t *)(uintptr_t)(DS_JOBS + 0x14d0);
    if (done || n <= 0) return;
    done = 1;
    w64_log("[jobs] running with %d normal + %d low-priority workers", n, l);
}

/* Live switches for side-by-side tests without a restart: `setprop debug.wdrecomp.live "chain=2;spin=50;stat=1;census=5"`.
 * Only named values change. chain: chained wake-ups, spin: worker idle spin (us), inline: maths and SRW locks inside the translated code, stat: [sem] lines, census: import counts. */
#include <sys/system_properties.h>
extern void w64_sem_chain_set(int n), w64_sem_chain_drain(void), w64_slot_census(int sec), w64_fex_inline_set(int on);
extern int g_sem_stats;
extern int w64_main_nice(int nice);
extern volatile int w64_pin_mode;      /* core.c pinner(): which cores the threads may use (0-3) */
/* vkd3d swapchain.c: pace (frame spacing with frame generation: 0 none, 1 sleep on the queue thread, 2 own thread),
 * lat (extra frames the game may queue ahead), tl (seconds: what the GPU waits for, [tl] lines) */
extern int hp_dump_frames; extern const char *hp_dump_dir;      /* live dump=N: the game's own picture, raw, to <user>/dump*.raw (swapchain.c) */
extern int hp_fg_pace_mode, hp_extra_latency, hp_frame_cut;   /* hp_frame_cut: vkd3d command.c, live cut= */

/* Frame recorder (live tr=1): 0.4 s of what the game sends to the GPU, when it finishes, and who waits. <user>/trace.txt:
 * microseconds, thread, kind, two values, game code addresses. Kinds: X ExecuteCommandLists, S/Q queue signal/wait (fence, value;
 * the q before it names queue and fence), s submission thread runs lists, F fence reached, E SetEventOnCompletion, W a wait that
 * ended (length in us), P Present. */
typedef struct { uint64_t t, a, b, st[6]; int tid, kind; } tr_t;
#define TR_N 65536
static tr_t *g_tr;
static _Atomic uint32_t g_tr_n;
volatile int hp_trace_on;
static tr_t *tr_new(int kind, uint64_t a, uint64_t b)
{
    uint32_t i = atomic_fetch_add(&g_tr_n, 1);
    if (i >= TR_N) return NULL;
    tr_t *r = &g_tr[i];
    r->t = w64_now_ns(); r->a = a; r->b = b; r->tid = (int)syscall(SYS_gettid); r->kind = kind;
    return r;
}
void hp_trace(int kind, uint64_t a, uint64_t b) { tr_new(kind, a, b); }
void hp_trace_wait(uint64_t t0, uint64_t rsp)
{
    uint64_t dt = w64_now_ns() - t0;
    if (dt < 50000) return;
    tr_t *r = tr_new('W', dt / 1000, 0);
    if (!r) return;
    int n = 0;
    r->st[n++] = rd64(rsp);
    uint64_t top = w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + 8) : 0;                    /* the stack's end */
    if (top > rsp + 0x500) top = rsp + 0x500;
    for (uint64_t a = rsp + 8; a + 8 <= top && n < 6; a += 8) {      /* words that point just past a call */
        uint64_t v = rd64(a);
        if (v < 0x140001000ull || v >= 0x143b39000ull) continue;
        const uint8_t *q = (const uint8_t *)(uintptr_t)v;
        if (q[-5] == 0xE8 || (q[-6] == 0xFF && q[-5] == 0x15) || (q[-3] == 0xFF && (q[-2] & 0x38) == 0x10) || (q[-2] == 0xFF && (q[-1] & 0x38) == 0x10)) r->st[n++] = v;
    }
}
static void tr_run(void)
{
    if (!g_tr && !(g_tr = calloc(TR_N, sizeof *g_tr))) return;
    memset(g_tr, 0, TR_N * sizeof *g_tr);
    atomic_store(&g_tr_n, 0);
    hp_trace_on = 1; usleep(400000); hp_trace_on = 0; usleep(200000);
    char p[1200]; snprintf(p, sizeof p, "%s/trace.txt", w64_userdir);
    FILE *f = fopen(p, "w");
    uint32_t n = atomic_load(&g_tr_n); if (n > TR_N) n = TR_N;
    for (uint32_t i = 0; f && i < n; i++) {
        tr_t *r = &g_tr[i];
        fprintf(f, "%.0f %d %c %llx %llx", (r->t - g_tr[0].t) / 1e3, r->tid, r->kind ? r->kind : '?', (unsigned long long)r->a, (unsigned long long)r->b);
        for (int k = 0; k < 6 && r->st[k]; k++) fprintf(f, " %llx", (unsigned long long)r->st[k]);
        fputc('\n', f);
    }
    if (f) fclose(f);
    w64_log("[tr] %u events in trace.txt", n);
}
extern void hp_present_timeline(int seconds);

/* Full graphics clock (launcher: Graphics clock; W64_GPU_TURBO=1; live turbo=0|1). The kernel's governor sees the GPU
 * ~75% busy and parks it one step below the top (615 of 680 MHz on the Retroid Pocket 6): 43.6 instead of 41.6 ms a frame.
 * KGSL_PROP_PWRCTRL 1 hands the clock to the governor, which first jumps to the top; 0 freezes the clock where it is.
 * So: 1, a short wait, 0. The setting belongs to the device, not to this process: it is undone when the game leaves the
 * screen, when the GPU passes TURBO_HOT, and by a small child process as soon as this one is gone, however it ends.
 * The kernel's own heat limits still apply on top. */
#include <fcntl.h>
#include <jni.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#define TURBO_HOT 92000          /* millidegrees: hand the clock back ... */
#define TURBO_COOL 85000         /* ... until it is below this again */
static _Atomic int g_turbo_want, g_turbo_fg = 1;
static int kgsl_pwrctrl(int fd, uint32_t governor)
{
    struct { uint32_t type; void *value; size_t size; } p = { 0xE /* KGSL_PROP_PWRCTRL */, &governor, sizeof governor };
    return ioctl(fd, _IOC(_IOC_WRITE, 0x09, 0x32, sizeof p), &p);
}
static long kgsl_read(const char *name)
{
    char path[96], b[32];
    snprintf(path, sizeof path, "/sys/class/kgsl/kgsl-3d0/%s", name);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, b, sizeof b - 1);
    close(fd);
    if (n <= 0) return -1;
    b[n] = 0;
    return atol(b);
}
static void *turbo_thread(void *arg)
{
    int fd = (int)(intptr_t)arg, held = 0, hot = 0, tick = 0;
    long top = kgsl_read("max_gpuclk"), clk0 = kgsl_read("gpuclk");
    w64_log("[turbo] ready: clock %ld of %ld MHz, temperature %ld", clk0 / 1000000, top / 1000000, kgsl_read("temp"));
    if (clk0 <= 0) {    /* Fold8 (Adreno 840): the clock is not readable, and the hold can freeze it far too low (160 of 1300 MHz) */
        kgsl_pwrctrl(fd, 1);
        w64_log("[turbo] the graphics clock cannot be read here: left on automatic");
        return NULL;
    }
    for (;; sleep(1), tick++) {
        long temp = kgsl_read("temp");
        if (temp >= TURBO_HOT && !hot) { hot = 1; w64_log("[turbo] GPU at %ld C: clock back to automatic", temp / 1000); }
        else if (hot && temp >= 0 && temp < TURBO_COOL) hot = 0;
        int want = atomic_load(&g_turbo_want) && atomic_load(&g_turbo_fg) && !hot;
        if (!want) {
            if (held) { kgsl_pwrctrl(fd, 1); held = 0; w64_log("[turbo] clock automatic"); }
            continue;
        }
        long clk = kgsl_read("gpuclk");
        /* the clock can only be read where the app may: without it, renew once a minute */
        if (held && (clk > 0 && top > 0 ? clk >= top || tick % 5 : tick % 60)) continue;
        if (kgsl_pwrctrl(fd, 1)) { w64_log("[turbo] refused: %s", strerror(errno)); return NULL; }
        usleep(20000);
        kgsl_pwrctrl(fd, 0);
        if (!held) w64_log("[turbo] clock held: %ld -> %ld MHz", clk / 1000000, kgsl_read("gpuclk") / 1000000);
        held = 1;
    }
}
static void turbo_setup(void)
{
    const char *e = getenv("W64_GPU_TURBO");
    atomic_store(&g_turbo_want, e && atoi(e));
    int fd = open("/dev/kgsl-3d0", O_RDWR | O_CLOEXEC), pp[2];
    if (fd < 0) { w64_log("[turbo] no KGSL device (%s)", strerror(errno)); return; }
    if (pipe(pp)) { close(fd); return; }
    pid_t pid = fork();
    if (pid == 0) {              /* only system calls here: the other threads do not exist in the child */
        char b;
        prctl(PR_SET_NAME, "gpuclk-guard");
        for (int s = 1; s < 32; s++) if (s != SIGKILL && s != SIGSTOP) signal(s, s == SIGCHLD || s == SIGPIPE ? SIG_IGN : SIG_DFL);
        close(pp[1]);
        while (read(pp[0], &b, 1) < 0 && errno == EINTR) {}     /* returns when the game process is gone */
        kgsl_pwrctrl(fd, 1);
        _exit(0);
    }
    close(pp[0]);
    if (pid < 0) { close(pp[1]); close(fd); w64_log("[turbo] no guard process: off"); return; }   /* never without it */
    fcntl(pp[1], F_SETFD, FD_CLOEXEC);
    pthread_t th;
    if (!pthread_create(&th, NULL, turbo_thread, (void *)(intptr_t)fd)) pthread_detach(th);
}
__attribute__((visibility("default"), used)) JNIEXPORT void JNICALL
Java_ch_plum_wdrecomp_WdActivity_nativeGameVisible(JNIEnv *env, jclass cls, jboolean on)
{
    (void)env; (void)cls;
    atomic_store(&g_turbo_fg, on ? 1 : 0);
}
/* Every 10 s: what a slow or killed game looked like from outside (free memory, swap, the game's own size, heat). */
static long ds_proc_kb(const char *file, const char *key)
{
    char line[160]; long v = -1; size_t n = strlen(key);
    FILE *f = fopen(file, "r");
    if (!f) return -1;
    while (v < 0 && fgets(line, sizeof line, f)) if (!strncmp(line, key, n)) v = atol(line + n);
    fclose(f);
    return v;
}
static void ds_log_memory(void)
{
    static const char *mi = "/proc/meminfo", *st = "/proc/self/status";
    uint64_t pool = ds_tex_pool(), r = pool ? rd64(DS_RENDERER) : 0;
    long temp = kgsl_read("temp"), mhz = kgsl_read("gpuclk") / 1000000;
    w64_log("[mem] free %ld MB, available %ld MB, swap free %ld MB; game %ld MB + %ld MB swapped; textures: budget %llu MB, fixed %llu + %llu, streaming asks %llu + %llu; GPU %ld C, %ld MHz",
            ds_proc_kb(mi, "MemFree:") / 1024, ds_proc_kb(mi, "MemAvailable:") / 1024, ds_proc_kb(mi, "SwapFree:") / 1024,
            ds_proc_kb(st, "VmRSS:") / 1024, ds_proc_kb(st, "VmSwap:") / 1024, (unsigned long long)(pool ? rd64(pool + 0x10) >> 20 : 0),
            (unsigned long long)(r ? rd64(r + 0x5b8628) >> 20 : 0), (unsigned long long)(r ? rd64(r + 0x5b8638) >> 20 : 0),
            (unsigned long long)(r ? rd64(r + 0x5b8648) >> 20 : 0), (unsigned long long)(r ? rd64(r + 0x5b87e8) >> 20 : 0),
            temp > 0 ? temp / 1000 : temp, mhz);
}
/* Freeze report: no new frame for 20 s while the game is on screen -> where every thread stands, once per freeze.
 * Each thread copies its registers and the top of its stack in a signal handler; everything else happens here. Code
 * addresses found on the stack are printed as library+offset (a scan, not a real unwind: some are left-overs). */
#include <dirent.h>
#include <dlfcn.h>
#include <sys/uio.h>
#include <ucontext.h>
unsigned long hp_present_count(void) __attribute__((weak));
static struct { uint64_t pc, lr, sp, st[3072]; long n; } g_frz;
static _Atomic int g_frz_tid, g_frz_done;
static void ds_freeze_sig(int sig, siginfo_t *si, void *uc)
{
    (void)sig; (void)si;
    int e = errno, me = (int)syscall(SYS_gettid);
    if (atomic_load(&g_frz_tid) != me) { errno = e; return; }
    mcontext_t *m = &((ucontext_t *)uc)->uc_mcontext;
    g_frz.pc = m->pc; g_frz.lr = m->regs[30]; g_frz.sp = m->sp; g_frz.n = 0;
    for (int i = 0; i < 6; i++) {        /* page by page: stops at the end of the stack instead of crashing */
        struct iovec to = { (char *)g_frz.st + i * 4096, 4096 }, from = { (char *)(uintptr_t)m->sp + i * 4096, 4096 };
        long k = syscall(SYS_process_vm_readv, getpid(), &to, 1ul, &from, 1ul, 0ul);
        if (k <= 0) break;
        g_frz.n += k;
        if (k < 4096) break;
    }
    atomic_store(&g_frz_done, me);
    errno = e;
}
static int ds_code_name(uint64_t a, char *out, size_t cap)
{
    Dl_info d;
    if (a < 0x10000 || !dladdr((void *)(uintptr_t)a, &d) || !d.dli_fname) return 0;
    const char *f = strrchr(d.dli_fname, '/');
    f = f ? f + 1 : d.dli_fname;
    if (d.dli_sname) snprintf(out, cap, " %s+%#llx(%s)", f, (unsigned long long)(a - (uintptr_t)d.dli_fbase), d.dli_sname);
    else snprintf(out, cap, " %s+%#llx", f, (unsigned long long)(a - (uintptr_t)d.dli_fbase));
    return 1;
}
static void ds_freeze_report(void)
{
    struct sigaction sa, old;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = ds_freeze_sig;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    if (sigaction(SIGURG, &sa, &old)) return;
    w64_log("[freeze] no new frame for 20 s (frame %lu); every thread:", hp_present_count());
    DIR *d = opendir("/proc/self/task");
    int me = (int)syscall(SYS_gettid);
    for (struct dirent *e; d && (e = readdir(d)); ) {
        int tid = atoi(e->d_name);
        if (tid <= 0 || tid == me) continue;
        char p[64], comm[32] = "", line[900], name[200];
        snprintf(p, sizeof p, "/proc/self/task/%d/comm", tid);
        FILE *f = fopen(p, "r");
        if (f) { if (fgets(comm, sizeof comm, f)) comm[strcspn(comm, "\n")] = 0; fclose(f); }
        atomic_store(&g_frz_done, 0);
        atomic_store(&g_frz_tid, tid);
        if (syscall(SYS_tgkill, getpid(), tid, SIGURG)) continue;
        for (int i = 0; i < 100 && atomic_load(&g_frz_done) != tid; i++) usleep(1000);
        if (atomic_exchange(&g_frz_tid, 0) && atomic_load(&g_frz_done) != tid) { usleep(5000); w64_log("[freeze] %d %s: no answer", tid, comm); continue; }
        size_t o = (size_t)snprintf(line, sizeof line, "[freeze] %d %s:", tid, comm);
        int shown = 0;
        for (long i = -2; i < g_frz.n / 8 && shown < 14 && o < sizeof line - 210; i++) {
            uint64_t a = i == -2 ? g_frz.pc : i == -1 ? g_frz.lr : g_frz.st[i];
            if ((a & 3) || !ds_code_name(a, name, sizeof name)) continue;
            if (i >= 0 && strstr(line, name)) continue;
            o += (size_t)snprintf(line + o, sizeof line - o, "%s", name);
            shown++;
        }
        w64_log("%s", line);
    }
    if (d) closedir(d);
    sigaction(SIGURG, &old, NULL);
    w64_log("[freeze] end");
}
static void *ds_live_thread(void *arg)
{
    (void)arg;
    unsigned tick = 0, still = 0;
    unsigned long seen = 0;
    char last[PROP_VALUE_MAX] = "", v[PROP_VALUE_MAX];
    int drain = 0;
    for (;;) {
        sleep(2);
        if (drain && !--drain) w64_sem_chain_drain();
#if !defined(W64_GAME_E33)
        ds_log_jobs();
#endif
        if (hp_present_count) {
            unsigned long now = hp_present_count();
            if (now != seen || now < 100 || !atomic_load(&g_turbo_fg)) { if (still >= 10 && now != seen) w64_log("[freeze] frames again after %u s", still * 2); seen = now; still = 0; }
            else if (++still == 10) { ds_log_memory(); ds_freeze_report(); }
        }
        if (!(++tick % 5) && atomic_load(&g_turbo_fg)) ds_log_memory();
        v[0] = 0;
        __system_property_get("debug.wdrecomp.live", v);
        if (!strcmp(v, last)) continue;
        strcpy(last, v);
        const char *p; int census = 0;
        if ((p = strstr(v, "chain="))) { int n = atoi(p + 6); if (n >= 0 && n <= 16) { w64_sem_chain_set(n); drain = n ? 0 : 3; } }
#if !defined(W64_GAME_E33)
        if ((p = strstr(v, "spin="))) { int n = atoi(p + 5); if (n >= 0 && n <= 1000) *(volatile float *)(uintptr_t)0x147e9dff0ull = (float)n; }
#endif
        if ((p = strstr(v, "turbo="))) atomic_store(&g_turbo_want, atoi(p + 6) != 0);
#ifdef W64_FEX
        if ((p = strstr(v, "inline="))) w64_fex_inline_set(atoi(p + 7) != 0);
#endif
        if ((p = strstr(v, "pace="))) { int n = atoi(p + 5); if (n >= 0 && n <= 2) hp_fg_pace_mode = n; }
        if ((p = strstr(v, "lat="))) { int n = atoi(p + 4); if (n >= 0 && n <= 2) hp_extra_latency = n; }
        if ((p = strstr(v, "core="))) { int n = atoi(p + 5); if (n >= 0 && n <= 3) w64_pin_mode = n; }
        if ((p = strstr(v, "main="))) { int n = atoi(p + 5); if (n >= -20 && n <= 0 && w64_main_nice(n)) w64_log("[live] main thread priority refused"); }
        if ((p = strstr(v, "cut="))) { int n = atoi(p + 4); if (n >= 0 && n <= 64) hp_frame_cut = n; }
        if ((p = strstr(v, "fsr4="))) atomic_store(&g_fsr4_on, atoi(p + 5) != 0);
        if ((p = strstr(v, "dump="))) { int n = atoi(p + 5); hp_dump_dir = w64_userdir; if (n > 0 && n <= 20) hp_dump_frames = n; }
        if (strstr(v, "freeze=1")) ds_freeze_report();      /* try the freeze report on a running game */
        if ((p = strstr(v, "tex="))) { int n = atoi(p + 4); if (n >= 0 && n <= 8192) atomic_store(&g_tex_pool_mb, n); }
        if ((p = strstr(v, "tr=")) && atoi(p + 3)) tr_run();
        if ((p = strstr(v, "tl="))) hp_present_timeline(atoi(p + 3));
        if ((p = strstr(v, "stat="))) g_sem_stats = atoi(p + 5) != 0;
        if ((p = strstr(v, "census="))) census = atoi(p + 7);
        w64_log("[live] %s", v);
        if (census > 0 && census <= 30) w64_slot_census(census);
    }
    return NULL;
}
#endif

#if !defined(W64_GAME_E33)
/* W64_DS_DRAW_DIST=30..99 (launcher: Draw distance), percent; unset or 100 = the game's own.
 * An object with detail levels (LodMeshResource) carries MaxDistance at +0x80, where it stops being drawn, and at +0x88
 * the array of its models (32 bytes each, start distance at +8). Its MsgInit handler (0x141b1ce60, reached through the type's
 * handler table in .data) runs once when it is loaded and works out the range of each model from both. Shortening
 * MaxDistance just before that pulls in the far edge only: which model is used nearer by stays the same, unlike the game's
 * Model Detail (lod_scale), which scales all of the distances. */
#define DS_LOD_INIT 0x141b1ce60ull
static float g_draw_scale = 1.0f;
static _Atomic unsigned g_dd_cut, g_dd_open, g_dd_last;
static void ds_lod_init_(CPU *c)
{
    uint64_t o = A(0);
    float *max = (float *)(uintptr_t)(o + 0x80), old = *max;
    if (old > 0 && old < 1e6f) {
        int32_t n = *(int32_t *)(uintptr_t)(o + 0x88);
        uint64_t parts = rd64(o + 0x90);
        float to = old * g_draw_scale;
        if (n > 0 && n < 64 && parts) {      /* never below the start of the last model: that would turn its range around */
            float start = *(float *)(uintptr_t)(parts + (uint64_t)(n - 1) * 32 + 8);
            if (start > to && start <= old) { to = start; atomic_fetch_add(&g_dd_last, 1); }
        }
        *max = to;
        unsigned k = atomic_fetch_add(&g_dd_cut, 1) + 1;
        if (k <= 12 || k % 4000 == 0)
            w64_log("[dist] object %u: %d models, max distance %.0f -> %.0f m (%u without a limit, %u stop at their last model)",
                    k, n, old, to, atomic_load(&g_dd_open), atomic_load(&g_dd_last));
    } else atomic_fetch_add(&g_dd_open, 1);
    uint64_t r = w64_call(c, DS_LOD_INIT, 2, A(0), A(1));
    RET(r);
}
static void ds_set_draw_dist(void)
{
    const char *e = getenv("W64_DS_DRAW_DIST");
    int pc = e && *e ? atoi(e) : 100;
    if (pc < 30 || pc >= 100) return;
    static const uint8_t expect[] = { 0x40, 0x55, 0x57, 0x41, 0x56, 0x48, 0x83, 0xec, 0x40 };
    uint64_t *slot = (uint64_t *)(uintptr_t)0x14488c7a8ull;      /* { MsgInit type, handler } */
    if (slot[-1] != 0x14486b1c0ull || *slot != DS_LOD_INIT || memcmp((void *)(uintptr_t)DS_LOD_INIT, expect, sizeof expect)) {
        w64_log("[dist] draw distance: ds.exe layout differs, not changed");
        return;
    }
    g_draw_scale = (float)pc / 100.0f;
    *slot = w64_hostfn("ds_lod_init", ds_lod_init_);
    w64_log("[dist] draw distance of objects: %d %%", pc);
}
#endif

void w64_game_post_load(void)
{
#if !defined(W64_GAME_E33)
    ds_set_worker_spin();
    ds_set_draw_dist();
#endif
#ifdef __ANDROID__
    { const char *e = getenv("W64_FRAME_CUT"); if (e && *e) hp_frame_cut = atoi(e) < 0 ? 0 : atoi(e); }   /* lists per piece of a frame, 0 = whole frames */
    w64_log("[cut] frames go to the GPU in pieces of %d command lists", hp_frame_cut);
    turbo_setup();
#if !defined(W64_GAME_E33)
    ds_set_jobs();
#endif
    { pthread_t th; if (!pthread_create(&th, NULL, ds_live_thread, NULL)) pthread_detach(th); }
#endif
#if defined(W64_GAME_E33)
    return;     /* everything below patches ds.exe */
#endif
#ifdef __ANDROID__
    ds_hook_fsr2();
#endif
    const char *e = getenv("W64_DS_TEX_BLOCK_MB");
#ifdef __ANDROID__
    g_tex_block_mb = e && *e ? atoi(e) : 64;
#else
    g_tex_block_mb = e && *e ? atoi(e) : 0;
#endif
    if (g_tex_block_mb <= 0) return;
    static const uint8_t expect[] = { 0x84, 0xd2, 0x74, 0x0e, 0x80, 0xfa, 0x02 };   /* test dl,dl; je; cmp dl,2 */
    uint64_t *slot = (uint64_t *)(uintptr_t)0x143b9c9e0ull;
    if (*slot != 0x1419a41a0ull || memcmp((void *)(uintptr_t)0x1419a41a0ull, expect, sizeof expect)) {
        w64_log("[heap] texture block patch: ds.exe layout differs, not patched");
        return;
    }
    uintptr_t pg = (uintptr_t)slot & ~(uintptr_t)4095;
    mprotect((void *)pg, 4096, PROT_READ | PROT_WRITE);
    *slot = w64_hostfn("ds_heap_block_size", ds_heap_block_size_);
    {   /* 8 GB devices only: with the game's 1536 MB Android closed it for low memory. More RAM keeps the game's budget. */
        const char *p = getenv("W64_DS_TEX_POOL_MB");

        atomic_store(&g_tex_pool_mb, p && *p ? atoi(p) : 0);   /* off: 1024 made rocks flat and cured nothing (2026-12-24) */
    }
    if (slot[-4] == 0x1419aaf70ull) slot[-4] = w64_hostfn("ds_heap_init", ds_heap_init_);
    mprotect((void *)pg, 4096, PROT_READ);
    w64_log("[heap] texture heap blocks capped at %d MB, pool budget cap %d MB", g_tex_block_mb, atomic_load(&g_tex_pool_mb));
}
#endif
