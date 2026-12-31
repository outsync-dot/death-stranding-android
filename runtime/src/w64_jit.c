/*
 * w64_jit.c - Clean-room bridge between the Win64 runtime (CPU / eh64 / HLE / DXVK COM)
 * and the on-device Cranelift ARM64/x86-64 JIT backend (libre2jit.a / jit/).
 *
 * Compiled when W64_LAZY_JIT=1 (zero statically lifted game code in the APK).
 */
#ifdef W64_LAZY_JIT
#define _GNU_SOURCE
#include "w64.h"
#include "eh64.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <pthread.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>

/* ---- exact C ABI matching jit/src/cpu.rs ---- */
#define SE_OK 0
#define SE_RETURN_PREDICTION_CAP64 256

typedef struct {
    uint64_t base, size;
    uint8_t *data;
    int32_t writable, _pad;
} SeRegion;

typedef struct {
    uint64_t guest_return, guest_rsp_after;
    void *host_continuation;
} SeReturnPrediction64;

typedef struct SeCpu SeCpu;
typedef int32_t (*SeDispatchFn64)(SeCpu *, uint64_t);
typedef int32_t (*SeNtFn64)(SeCpu *);
typedef int32_t (*SeCpuidFn64)(void *, uint32_t, uint32_t, uint32_t *);
typedef int32_t (*SeXgetbvFn64)(void *, uint32_t, uint64_t *);

struct SeCpu {
    uint64_t r[16];
    uint64_t rip;
    uint64_t flags;
    uint64_t defined_flags;
    uint8_t  xmm[16][16];
    SeRegion *regions;
    size_t   region_count;
    uint64_t steps;
    uint64_t step_limit;
    int32_t  error;
    int32_t  _pad0;
    SeDispatchFn64 dispatch;
    uint32_t call_depth;
    uint32_t call_limit;
    uint64_t gs_base;
    void    *platform_context;
    SeCpuidFn64  cpuid;
    SeXgetbvFn64 xgetbv;
    uint32_t last_error;
    uint32_t mxcsr;
    void    *execution_context;
    void    *safepoint;
    SeReturnPrediction64 return_predictions[SE_RETURN_PREDICTION_CAP64];
    uint32_t return_prediction_depth;
    uint32_t return_prediction_overflow;
    uint64_t return_prediction_hits;
    uint64_t return_prediction_misses;
    void    *region_gate;
    size_t  *region_count_shared;
    uint8_t  ymm_hi[16][16];      /* upper halves of YMM0..15 (appended; see jit/src/cpu.rs) */
};

_Static_assert(sizeof(SeCpu) == 6960, "SeCpu size mismatch with jit/src/cpu.rs");
_Static_assert(offsetof(SeCpu, ymm_hi) == 6704, "SeCpu.ymm_hi offset mismatch");
_Static_assert(offsetof(SeCpu, rip) == 128, "SeCpu.rip offset mismatch");
_Static_assert(offsetof(SeCpu, xmm) == 152, "SeCpu.xmm offset mismatch");
_Static_assert(offsetof(SeCpu, dispatch) == 448, "SeCpu.dispatch offset mismatch");
_Static_assert(offsetof(SeCpu, gs_base) == 464, "SeCpu.gs_base offset mismatch");
_Static_assert(offsetof(SeCpu, mxcsr) == 500, "SeCpu.mxcsr offset mismatch");

/* Rust exports from jit/src/lib.rs */
extern void w64_jit_set_eh_hook(void *eh_call_fn);
extern void w64_jit_set_trap_hook(void *trap_fn);
extern int32_t w64_jit_init(uint64_t image_base, const uint8_t *image_bytes, size_t image_size, const char *cache_dir);
extern int32_t w64_jit_add_image(uint64_t image_base, const uint8_t *image_bytes, size_t image_size);
extern int32_t w64_jit_call(SeCpu *c, uint64_t target);
extern int32_t w64_jit_call_raw(SeCpu *c, uint64_t target);
extern void w64_jit_stats(uint64_t *compiled_out, uint64_t *cached_out);

extern void dispatch(CPU *c, uint64_t target);
extern int w64_native_call_fast_r(uint64_t *r, uint64_t fn);

/* ---- register sync between w64 CPU and Cranelift SeCpu ---- */
static inline void sync_w64_to_se(SeCpu *sc, const CPU *c)
{
    memcpy(sc->r, &c->rax, 16 * sizeof(uint64_t));
    sc->rip = c->rip;
    uint64_t fl = 2;
    if (c->cf) fl |= 1;
    if (c->pf) fl |= 4;
    if (c->af) fl |= 16;
    if (c->zf) fl |= 64;
    if (c->sf) fl |= 128;
    if (c->of) fl |= 2048;
    sc->flags = fl;
    sc->defined_flags = 0x8D5;
    memcpy(sc->xmm, c->xmm, 16 * 16);
    memcpy(sc->ymm_hi, c->ymm_hi, 16 * 16);
    sc->mxcsr = c->mxcsr ? c->mxcsr : 0x1F80u;
    sc->gs_base = (uint64_t)(uintptr_t)w64_teb;
}

static inline void sync_se_to_w64(CPU *c, const SeCpu *sc)
{
    memcpy(&c->rax, sc->r, 16 * sizeof(uint64_t));
    c->rip = sc->rip;
    uint64_t fl = sc->flags;
    c->cf = (fl & 1) != 0;
    c->pf = (fl & 4) != 0;
    c->af = (fl & 16) != 0;
    c->zf = (fl & 64) != 0;
    c->sf = (fl & 128) != 0;
    c->of = (fl & 2048) != 0;
    memcpy(c->xmm, sc->xmm, 16 * 16);
    memcpy(c->ymm_hi, sc->ymm_hi, 16 * 16);
    c->mxcsr = sc->mxcsr;
}

/* Match AOT do_cpuid() in cpu64.h (baseline x86-64 + SSE2, ECX=0) so Unity 6, IL2CPP,
 * CRT, and Burst take the exact verified baseline 128-bit SSE2 paths without SSE4.2/AVX. */
static int32_t se_cpuid_cb(void *ctx, uint32_t leaf, uint32_t subleaf, uint32_t *out)
{
    (void)ctx; (void)subleaf;
    if (w64_trace) w64_log("[cpuid] leaf=%#x sub=%#x", leaf, subleaf);
    out[0] = out[1] = out[2] = out[3] = 0;
    switch (leaf) {
    case 0:
        out[0] = 1;
        out[1] = 0x756e6547u; /* "Genu" */
        out[3] = 0x49656e69u; /* "ineI" */
        out[2] = 0x6c65746eu; /* "ntel" */
        break;
    case 1:
        out[0] = 0x000306A9u;
        out[1] = 0x00040800u;
        /* UE5.4 checks CPUID leaf 1 ECX bit 20 (SSE4.2) in FWindowsPlatformMisc::PlatformPreInit.
         * Keep SSSE3/SSE4.1/AVX disabled so libpng/zlib/CRT stay on verified SSE2 paths. */
        out[2] = (1u << 13) | (1u << 20);
#if defined(W64_GAME_DS)
        /* Decima refuses to start without SSE4.1 and AVX; the JIT lowers VEX-128/256
         * (jit/src/lower_vex.rs). Advertise SSE3/SSSE3/SSE4.1/SSE4.2/POPCNT/OSXSAVE/AVX;
         * FMA, F16C and AVX2 (leaf 7) stay hidden. XGETBV reports XCR0 = x87|SSE|AVX. */
        out[2] |= (1u << 0) | (1u << 9) | (1u << 19) | (1u << 23) | (1u << 27) | (1u << 28);
#endif
        out[3] = (1u << 0) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 8) | (1u << 11)
               | (1u << 15) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26);
        break;
    case 0x80000000u:
        out[0] = 0x80000001u;
        break;
    case 0x80000001u:
        out[2] = 1u;
        out[3] = (1u << 29) | (1u << 20) | (1u << 11);
        break;
    default:
        break;
    }
    return 1;
}

static int32_t se_xgetbv_cb(void *ctx, uint32_t xcr, uint64_t *out)
{
    (void)ctx;
#if defined(W64_GAME_DS)
    *out = (xcr == 0) ? 0x7ull : 0ull; /* x87 + SSE + AVX (YMM state is saved by the JIT) */
#else
    *out = (xcr == 0) ? 0x3ull : 0ull; /* x87 + SSE */
#endif
    return 1;
}

/* Imports that need only a few registers: the busiest run right here, the others without copying the whole state.
 * Same lists as the FEX path. g_se_kind: 0 = not looked up, 1 = full state, 2 = integer registers, 3 = plus xmm0/1,
 * 16 + i = g_se_direct[i]. */
int w64_srw_op(int op, uint64_t p);
static uint8_t *g_se_kind;
static const char *const g_se_direct[] = { "memcpy", "memmove", "memset", "AcquireSRWLockExclusive", "AcquireSRWLockShared",
    "ReleaseSRWLockExclusive", "ReleaseSRWLockShared", "TryAcquireSRWLockExclusive", "TryAcquireSRWLockShared",
    "floorf", "ceilf", "truncf", "roundf", "sqrtf", "powf", "logf", "floor", "ceil", "trunc", "sqrt" };
static int light_kind_of(uint8_t *kinds, uint64_t target);
static int se_light_import(SeCpu *sc, uint64_t target)
{
    if (!g_se_kind || (target - HLE_BASE) % HLE_STRIDE) return 0;
    uint32_t i = (uint32_t)((target - HLE_BASE) / HLE_STRIDE);
    int k = g_se_kind[i];
    if (__builtin_expect(!k, 0)) {
        const char *nm = w64_hostfn_name(target);
        for (size_t j = 0; nm && j < sizeof g_se_direct / sizeof *g_se_direct; j++)
            if (!strcmp(nm, g_se_direct[j])) g_se_kind[i] = (uint8_t)(16 + j);
        k = g_se_kind[i] ? g_se_kind[i] : light_kind_of(g_se_kind, target);
    }
    if (k == 1) return 0;
    uint64_t *r = sc->r;
    if (k < 16) {
        CPU *c = (CPU *)sc->execution_context;
        if (!c) c = w64_cpu();
        memcpy(&c->rax, r, 16 * 8);
        if (k == 3) memcpy(&c->xmm[0], sc->xmm, 32);
        c->rip = target;
        dispatch(c, target);
        memcpy(r, &c->rax, 16 * 8);
        if (k == 3) memcpy(sc->xmm, &c->xmm[0], 16);
        return 1;
    }
    float f, g; double d;
    memcpy(&f, sc->xmm[0], 4); memcpy(&g, sc->xmm[1], 4); memcpy(&d, sc->xmm[0], 8);
    int fl = 0;
    switch (k - 16) {
    case 0: case 1: if (r[8]) memmove((void *)(uintptr_t)r[1], (const void *)(uintptr_t)r[2], (size_t)r[8]); r[0] = r[1]; break;
    case 2: if (r[8]) memset((void *)(uintptr_t)r[1], (int)r[2], (size_t)r[8]); r[0] = r[1]; break;
    case 3: case 4: case 5: case 6: case 7: case 8: r[0] = (uint64_t)w64_srw_op(k - 19, r[1]); break;
    case 9: f = floorf(f); fl = 4; break;
    case 10: f = ceilf(f); fl = 4; break;
    case 11: f = truncf(f); fl = 4; break;
    case 12: f = roundf(f); fl = 4; break;
    case 13: f = sqrtf(f); fl = 4; break;
    case 14: f = powf(f, g); fl = 4; break;
    case 15: f = logf(f); fl = 4; break;
    case 16: d = floor(d); fl = 8; break;
    case 17: d = ceil(d); fl = 8; break;
    case 18: d = trunc(d); fl = 8; break;
    case 19: d = sqrt(d); fl = 8; break;
    }
    if (fl == 4) memcpy(sc->xmm[0], &f, 4); else if (fl) memcpy(sc->xmm[0], &d, 8);
    r[4] += 8;
    return 1;
}

/* Called by Cranelift JIT when a guest CALL/JMP lands outside PE images
 * (HLE sentinels 0xE5E3xxxx, DXVK native COM vtables, or return sentinel 0). */
static int32_t se_dispatch_bridge(SeCpu *sc, uint64_t target)
{
    uint64_t ret_addr = rd64(sc->r[4]);
    if (__builtin_expect(w64_native_call_fast_r(sc->r, target), 1)) {
        sc->rip = ret_addr;
        return SE_OK;
    }
    if (W64_IS_SENTINEL(target) && se_light_import(sc, target)) {
        sc->rip = ret_addr;
        return SE_OK;
    }
    CPU *c = (CPU *)sc->execution_context;
    if (!c) c = w64_cpu();
    sync_se_to_w64(c, sc);
    if (__builtin_expect(target - w64_image_base < 0x1000, 0)) w64_fatal(c, "call to %#llx, inside the exe header", (unsigned long long)target);   /* used to recurse until the stack ran out */
    dispatch(c, target);
    sync_w64_to_se(sc, c);
    sc->rip = ret_addr;
    return SE_OK;
}

/* Imports whose host code needs only the integer registers (kind 2), or those plus xmm0/xmm1 in and
 * xmm0 out (kind 3): no flags, mxcsr or full vector-file copy around the call. Everything else
 * (kind 1) gets the full state. */
static const char *const g_fex_gpr_names[] = {
    "SRW wake (host)", "AcquireSRWLockExclusive (host)", "AcquireSRWLockShared (host)", "ReleaseSRWLockExclusive (host)",
    "ReleaseSRWLockShared (host)", "TryAcquireSRWLockExclusive (host)", "TryAcquireSRWLockShared (host)",
    "AcquireSRWLockExclusive", "AcquireSRWLockShared", "ReleaseSRWLockExclusive", "ReleaseSRWLockShared",
    "TryAcquireSRWLockExclusive", "TryAcquireSRWLockShared", "InitializeSRWLock",
    "EnterCriticalSection", "LeaveCriticalSection", "TryEnterCriticalSection",
    "TlsGetValue", "TlsSetValue", "FlsGetValue", "FlsSetValue", "GetLastError", "SetLastError",
    "memcmp", "memchr", "strncmp", "strcmp", "strlen", "strchr", "wcslen", "strnlen",
    "QueryPerformanceCounter", "QueryPerformanceFrequency", "GetTickCount", "GetTickCount64",
    "GetCurrentThreadId", "GetCurrentThread", "GetCurrentProcess", "GetCurrentProcessId", "GetProcessHeap",
    "HeapAlloc", "HeapFree", "malloc", "free", "_time64", "SetEvent", "ResetEvent", "ReleaseSemaphore",
    "WakeConditionVariable", "WakeAllConditionVariable", "SteamInternal_ContextInit", "CoCreateGuid",
    NULL };
static const char *const g_fex_flt_names[] = {
    "powf (host)", "logf (host)", "roundf (host)", "roundf", "round", "powf", "pow", "logf", "log", "log10f", "log10", "log2f", "expf", "exp", "exp2f",
    "fmodf", "fmod", "cosf", "cos", "sinf", "sin", "tanf", "tan", "asinf", "asin", "acosf", "acos",
    "atanf", "atan", "atan2f", "atan2", "hypotf", "cbrtf", "lroundf", "lround", "ldexpf", "ldexp",
    NULL };

static int light_kind_of(uint8_t *kinds, uint64_t target)
{
    uint32_t i = (uint32_t)((target - HLE_BASE) / HLE_STRIDE);
    int k = kinds[i];
    if (k) return k;
    const char *nm = w64_hostfn_name(target);
    k = 1;
    for (int j = 0; nm && g_fex_gpr_names[j]; j++) if (!strcmp(nm, g_fex_gpr_names[j])) k = 2;
    for (int j = 0; nm && k == 1 && g_fex_flt_names[j]; j++) if (!strcmp(nm, g_fex_flt_names[j])) k = 3;
    kinds[i] = (uint8_t)k;
    return k;
}

/* C++ EH3/EH4 landing-pad wrapper invoked by Cranelift JIT ONLY for functions whose .pdata
 * unwind info has UNW_FLAG_EHANDLER or UNW_FLAG_UHANDLER (~3% of functions). */
static int32_t w64_jit_eh_call(SeCpu *sc, uint64_t func_va, SeNtFn64 func)
{
    es3_ehframe_t ef;
    jmp_buf jb;
    uint32_t saved_depth = sc->call_depth;
    uint64_t resume_pc = 0;
    es3_eh_push(&ef, func_va, &jb);
    for (;;) {
        if (_setjmp(jb) == 0) {
            int32_t rc = resume_pc ? w64_jit_call_raw(sc, resume_pc) : func(sc);
            es3_eh_pop(&ef);
            return rc;
        }
        /* es3_eh_throw caught an exception in func_va and unwound w64 CPU *c! */
        CPU *c = (CPU *)sc->execution_context;
        if (!c) c = w64_cpu();
        sc->call_depth = saved_depth;
        sc->error = SE_OK;
        sync_w64_to_se(sc, c);
        resume_pc = ef.resume;
    }
}

static int32_t w64_jit_single_step(SeCpu *sc, uint64_t trap_rip)
{
    sc->flags &= ~0x100ull;
    CPU *c = (CPU *)sc->execution_context;
    if (!c) c = w64_cpu();
    sync_se_to_w64(c, sc);
    uint64_t target = trap_rip;
    int caught = es3_seh_dispatch(c, trap_rip, 0x80000004u /* STATUS_SINGLE_STEP */, sc->flags, &target);
    if (w64_trace)
        w64_log("[seh] single-step rip=%#llx caught=%d -> %#llx",
                (unsigned long long)trap_rip, caught, (unsigned long long)target);
    sync_w64_to_se(sc, c);
    sc->rip = target;
    sc->error = SE_OK;
    return 257 /* SE_TAIL_PENDING */;
}

static int g_jit_ready;

#ifdef W64_FEX
/* ======================================================================================
 * FEX-Emu (FEXCore, MIT) as the x86-64 translator instead of Cranelift. Chosen at start
 * with W64_FEX=1 (debug.wdrecomp.env). Bridge: FEX's Source/Tools/DsBridge (fexb_*).
 *
 *  - guest -> host: FEX is patched so a branch to an address outside the guest PE images
 *    compiles to "store RIP, syscall". fex_on_exit() then runs the native function
 *    (fast path) or the HLE dispatch, pops the return address and continues there.
 *  - host -> guest (w64_jit_dispatch): one FEX thread object per nesting level and host
 *    thread. The return address slot is swapped for a sentinel; returning to it leaves
 *    ExecuteThread by _longjmp back into w64_fex_dispatch.
 *  - guest longjmp / C++ catch: _longjmp to the level that owns the target frame and
 *    re-enter FEX there with the restored registers.
 * ====================================================================================== */
extern int   fexb_init(int (*host_exit)(uint64_t), void (*on_exit)(void *), void (*log)(const char *), int tso, int multiblock);
extern void *fexb_thread_new(void);
extern void  fexb_thread_free(void *t);
extern void  fexb_execute(void *t);
extern uint64_t *fexb_gregs(void *t);
extern uint64_t *fexb_rip(void *t);
extern uint64_t *fexb_callret_sp(void *t);
extern void  fexb_set_gs(void *t, uint64_t base);
extern uint8_t *fexb_xmm(void *t, uint32_t *stride);
extern void fexb_set_cpuid(_Bool (*fn)(uint32_t, uint32_t, uint32_t *));
/* FEX's own CPUID reports a modern CPU (AVX2, FMA, BMI, leaf 7 ...), which sends Decima down its
 * 256-bit paths that FEX splits into two 128-bit halves on this device. Report what the Cranelift
 * path always reported (se_cpuid_cb: Ivy Bridge, SSE4.2 + AVX, no FMA/F16C/AVX2).
 * W64_FEX_CPUID=fex keeps FEX's own. */
static _Bool fex_cpuid_override(uint32_t leaf, uint32_t sub, uint32_t *out)
{
    se_cpuid_cb(NULL, leaf, sub, out);
    return 1;
}
extern void  fexb_get_state(void *t, uint32_t *eflags, uint32_t *mxcsr, uint8_t (*xmm)[16], uint8_t (*ymm_hi)[16]);
extern void  fexb_set_state(void *t, uint32_t eflags, uint32_t mxcsr, const uint8_t (*xmm)[16], const uint8_t (*ymm_hi)[16]);
extern uint64_t fexb_guest_pc(void *t, uint64_t host_pc);
extern uint64_t fexb_guest_pc_exact(void *t, uint64_t host_pc);
extern void fexb_set_user(void *t, void *user);
extern int (*es3_eh_resume_hook)(CPU *c, uint64_t pc);

int g_fex_on;
static const uint8_t g_fex_ret_sentinel[16] __attribute__((aligned(16)));
#define FEX_RET ((uint64_t)(uintptr_t)g_fex_ret_sentinel)
#define FEX_MAX_LEVELS 96

typedef struct {
    void    *t;               /* FEX InternalThreadState of this level */
    uint64_t callret0;        /* its call-return stack pointer when fresh */
    uint64_t *gregs, *rip;    /* its register file and RIP (fixed for its life) */
    CPU     *c;
    uint64_t entry_slot;      /* guest rsp at entry: holds the return address */
    es3_ehframe_t *saved_eh;
    jmp_buf  jb;
    int      resume;          /* 1: re-enter at resume_pc with registers from c */
    uint64_t resume_pc;
} fex_level_t;

static __thread fex_level_t *t_fl;     /* FEX_MAX_LEVELS, allocated per thread */
static __thread int t_fdepth;          /* current level, 0 = none */
static pthread_key_t g_fex_key;

static void fex_thread_end(void *p)
{
    fex_level_t *fl = p;
    for (int i = 0; i < FEX_MAX_LEVELS; i++)
        if (fl[i].t) fexb_thread_free(fl[i].t);
    free(fl);
}

/* Leaf imports the game calls millions of times a second (floorf, ceilf, memcpy, sqrtf ...) would
 * each leave FEX's JIT for the host. Instead they become guest x86 code FEX translates inline: the
 * import's sentinel slot (8 readable bytes, core.c w64_load) gets the instruction itself, or a jmp to
 * a longer routine in the free part of that reservation below HLE_BASE. W64_FEX_STUBS=0 turns it off.
 * The bytes are tools-assembled x86-64 (roundss/roundsd/sqrtss/sqrtsd; rep movs/stos with the
 * Windows non-volatile rdi/rsi kept in r9/r10). */
#include <sys/mman.h>
#define FEX_STUB_AREA (HLE_BASE - 0x8000ull)
static const uint8_t g_fex_stub_bin[] = { 0x66,0x0f,0x3a,0x0a,0xc0,0x09,0xc3,0x66,0x0f,0x3a,0x0a,0xc0,0x0a,0xc3,0x66,0x0f,0x3a,0x0a,0xc0,0x0b,0xc3,0x66,0x0f,0x3a,0x0b,0xc0,0x09,0xc3,0x66,0x0f,0x3a,0x0b,0xc0,0x0a,0xc3,0x66,0x0f,0x3a,0x0b,0xc0,0x0b,0xc3,0xf3,0x0f,0x51,0xc0,0xc3,0xf2,0x0f,0x51,0xc0,0xc3,0x66,0x2e,0x0f,0x1f,0x84,0x00,0x00,0x00,0x00,0x00,0x66,0x90,0x48,0x89,0xc8,0x49,0x89,0xf9,0x49,0x89,0xf2,0x48,0x89,0xcf,0x48,0x89,0xd6,0x49,0x89,0xcb,0x49,0x29,0xd3,0x4d,0x39,0xc3,0x72,0x19,0x4c,0x89,0xc1,0x48,0xc1,0xe9,0x03,0xf3,0x48,0xa5,0x4c,0x89,0xc1,0x83,0xe1,0x07,0xf3,0xa4,0x4c,0x89,0xcf,0x4c,0x89,0xd6,0xc3,0x4a,0x8d,0x74,0x06,0xff,0x4a,0x8d,0x7c,0x07,0xff,0x4c,0x89,0xc1,0xfd,0xf3,0xa4,0xfc,0x4c,0x89,0xcf,0x4c,0x89,0xd6,0xc3,0x0f,0x1f,0x44,0x00,0x00,0x49,0x89,0xf9,0x48,0x89,0xcf,0x49,0x89,0xca,0x0f,0xb6,0xc2,0x49,0xbb,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x49,0x0f,0xaf,0xc3,0x4c,0x89,0xc1,0x48,0xc1,0xe9,0x03,0xf3,0x48,0xab,0x4c,0x89,0xc1,0x83,0xe1,0x07,0xf3,0xaa,0x4c,0x89,0xd0,0x4c,0x89,0xcf,0xc3 };
enum { FS_FLOORF = 0x00, FS_CEILF = 0x07, FS_TRUNCF = 0x0e, FS_FLOOR = 0x15, FS_CEIL = 0x1c, FS_TRUNC = 0x23,
       FS_SQRTF = 0x2a, FS_SQRT = 0x2f, FS_MEMMOVE = 0x40, FS_MEMSET = 0x90 };
static const struct { const char *name; int off, inl, len; } g_fex_stubs[] = {
    { "floorf", FS_FLOORF, 1, 7 }, { "ceilf", FS_CEILF, 1, 7 }, { "truncf", FS_TRUNCF, 1, 7 },
    { "floor", FS_FLOOR, 1, 7 }, { "ceil", FS_CEIL, 1, 7 }, { "trunc", FS_TRUNC, 1, 7 },
    { "sqrtf", FS_SQRTF, 1, 5 }, { "sqrt", FS_SQRT, 1, 5 },
    { "memcpy", FS_MEMMOVE, 0, 0 }, { "memmove", FS_MEMMOVE, 0, 0 }, { "memset", FS_MEMSET, 0, 0 },
};
/* Second set: powf, logf, roundf and the SRW locks, compiled from runtime/fexstub/stubs.c (W64_FEX_STUBS2=0: not used;
 * live `inline=0`: each call goes on to the host function, for comparing). Data page: host sentinels, then the switch. */
#include "fex_stubs.inc"
#define FEX_STUB2_AREA (HLE_BASE - 0x10000ull)
#define FEX_STUB2_DATA (FEX_STUB2_AREA + 0x4000)
_Static_assert(FEX_STUB2_AREA == 0xE5E20000ull && sizeof g_fex_stub2_bin <= 0x4000, "fexstub/build.sh links for this address");
static const struct { const char *name, *host; int off; } g_fex_stubs2[] = {      /* order: the H_ enum in stubs.c */
    { "powf", "powf (host)", FX_POWF }, { "logf", "logf (host)", FX_LOGF }, { "roundf", "roundf (host)", FX_ROUNDF },
    { "AcquireSRWLockExclusive", "AcquireSRWLockExclusive (host)", FX_ACQX },
    { "AcquireSRWLockShared", "AcquireSRWLockShared (host)", FX_ACQS },
    { "ReleaseSRWLockExclusive", "ReleaseSRWLockExclusive (host)", FX_RELX },
    { "ReleaseSRWLockShared", "ReleaseSRWLockShared (host)", FX_RELS },
    { "TryAcquireSRWLockExclusive", "TryAcquireSRWLockExclusive (host)", FX_TRYX },
    { "TryAcquireSRWLockShared", "TryAcquireSRWLockShared (host)", FX_TRYS },
};
#define FEX_N_STUBS2 (sizeof g_fex_stubs2 / sizeof g_fex_stubs2[0])
static int g_fex_stubs2_on, g_fex_inline_off;
void w64_srw_wake(CPU *c);
void w64_fex_inline_set(int on)
{
    g_fex_inline_off = !on;
    if (g_fex_stubs2_on) __atomic_store_n((uint32_t *)(uintptr_t)(FEX_STUB2_DATA + 0x80), (uint32_t)!on, __ATOMIC_RELEASE);
}
static int g_fex_stubs_on = -1;
static pthread_mutex_t g_fex_stub_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_fex_stubbed;

static int fex_stub_write(uint64_t va, const void *bytes, size_t n)
{
    uintptr_t pg = (uintptr_t)va & ~(uintptr_t)4095, end = ((uintptr_t)va + n + 4095) & ~(uintptr_t)4095;
    if (mprotect((void *)pg, end - pg, PROT_READ | PROT_WRITE)) return 0;
    memcpy((void *)(uintptr_t)va, bytes, n);
    mprotect((void *)pg, end - pg, PROT_READ);
    return 1;
}

/* Once, before any guest code runs */
static void fex_stubs2_setup(void)
{
    uint64_t host[16] = { 0 };
    for (size_t i = 0; i < FEX_N_STUBS2; i++) {
        w64_fn fn = w64_find(i < 3 ? "api-ms-win-crt-math-l1-1-0.dll" : "KERNEL32.dll", g_fex_stubs2[i].name);
        if (!fn) { w64_log("[fex] no host %s: second stub set off", g_fex_stubs2[i].name); return; }
        host[i] = w64_hostfn(g_fex_stubs2[i].host, fn);
    }
    host[FEX_N_STUBS2] = w64_hostfn("SRW wake (host)", w64_srw_wake);
    if (!fex_stub_write(FEX_STUB2_AREA, g_fex_stub2_bin, sizeof g_fex_stub2_bin)) return;
    if (mprotect((void *)(uintptr_t)FEX_STUB2_DATA, 4096, PROT_READ | PROT_WRITE)) return;
    memset((void *)(uintptr_t)FEX_STUB2_DATA, 0, 4096);
    memcpy((void *)(uintptr_t)FEX_STUB2_DATA, host, sizeof host);
    g_fex_stubs2_on = 1;
    w64_fex_inline_set(!g_fex_inline_off);
}

static int fex_try_stub2(uint64_t rip, const char *nm)
{
    for (size_t i = 0; g_fex_stubs2_on && i < FEX_N_STUBS2; i++) {
        if (strcmp(nm, g_fex_stubs2[i].name)) continue;
        uint8_t j[5] = { 0xE9 };
        int32_t d = (int32_t)(int64_t)(FEX_STUB2_AREA + (uint64_t)g_fex_stubs2[i].off - (rip + 5));
        memcpy(j + 1, &d, 4);
        pthread_mutex_lock(&g_fex_stub_mu);
        int ok = fex_stub_write(rip, j, 5);
        pthread_mutex_unlock(&g_fex_stub_mu);
        if (ok) w64_log("[fex] %s runs inline as x86 code (set 2)", nm);
        return ok;
    }
    return 0;
}

/* rip is the sentinel of an import that has a stub: install it and let FEX translate it */
static int fex_try_stub(uint64_t rip)
{
    const char *nm = w64_hostfn_name(rip);
    if (!nm || (rip - HLE_BASE) % HLE_STRIDE) return 0;
    for (size_t i = 0; i < sizeof g_fex_stubs / sizeof g_fex_stubs[0]; i++) {
        if (strcmp(nm, g_fex_stubs[i].name)) continue;
        int ok = 1;
        pthread_mutex_lock(&g_fex_stub_mu);
        static int area;
        if (!area) area = fex_stub_write(FEX_STUB_AREA, g_fex_stub_bin, sizeof g_fex_stub_bin) ? 1 : -1;
        if (area < 0) ok = 0;
        else if (g_fex_stubs[i].inl) {
            ok = fex_stub_write(rip, g_fex_stub_bin + g_fex_stubs[i].off, (size_t)g_fex_stubs[i].len);
        } else {
            uint8_t j[5] = { 0xE9 };
            int32_t d = (int32_t)(int64_t)(FEX_STUB_AREA + (uint64_t)g_fex_stubs[i].off - (rip + 5));
            memcpy(j + 1, &d, 4);
            ok = fex_stub_write(rip, j, 5);
        }
        pthread_mutex_unlock(&g_fex_stub_mu);
        if (ok && __atomic_fetch_add(&g_fex_stubbed, 1, __ATOMIC_RELAXED) < 16)
            w64_log("[fex] %s runs inline as x86 code", nm);
        return ok;
    }
    return fex_try_stub2(rip, nm);
}

static int fex_host_exit(uint64_t rip)
{
    if (w64_module_by_va(rip)) return 0;
    if (g_fex_stubs_on) {
        if (rip - FEX_STUB_AREA < sizeof g_fex_stub_bin) return 0;
        if (rip - FEX_STUB2_AREA < sizeof g_fex_stub2_bin) return 0;
        if (W64_IS_SENTINEL(rip) && fex_try_stub(rip)) return 0;
    }
    return 1;
}

static uint8_t *g_fex_kind;
static int fex_kind_of(uint64_t target)
{
    if (!W64_IS_SENTINEL(target) || (target - HLE_BASE) % HLE_STRIDE) return 1;
    return light_kind_of(g_fex_kind, target);
}

static void fex_log(const char *m) { w64_log("%s", m); }

static inline void fex_from_cpu(void *t, const CPU *c)
{
    memcpy(fexb_gregs(t), &c->rax, 16 * 8);
    uint32_t fl = 2;
    if (c->cf) fl |= 1;
    if (c->pf) fl |= 4;
    if (c->af) fl |= 16;
    if (c->zf) fl |= 64;
    if (c->sf) fl |= 128;
    if (c->of) fl |= 2048;
    fexb_set_state(t, fl, c->mxcsr ? c->mxcsr : 0x1F80u, (const uint8_t (*)[16])c->xmm, (const uint8_t (*)[16])c->ymm_hi);
    fexb_set_gs(t, (uint64_t)(uintptr_t)w64_teb);
}

static inline void fex_to_cpu(CPU *c, void *t)
{
    memcpy(&c->rax, fexb_gregs(t), 16 * 8);
    uint32_t fl = 0, mx = 0;
    fexb_get_state(t, &fl, &mx, (uint8_t (*)[16])c->xmm, (uint8_t (*)[16])c->ymm_hi);
    c->cf = (fl & 1) != 0;
    c->pf = (fl & 4) != 0;
    c->af = (fl & 16) != 0;
    c->zf = (fl & 64) != 0;
    c->sf = (fl & 128) != 0;
    c->of = (fl & 2048) != 0;
    c->mxcsr = mx;
}

static uint64_t g_fex_exits, g_fex_slow, g_fex_entries, g_fex_threads;
/* The counters above are shared by every thread; bumping them on each call out of the game costs ~2% CPU. */
static int g_fex_stats;
static void *g_fex_any;

static void *fex_stats_thread(void *arg)
{
    (void)arg;
    uint64_t le = 0, ls = 0, ln = 0;
    for (;;) {
        sleep(10);
        uint64_t e = __atomic_load_n(&g_fex_exits, __ATOMIC_RELAXED), sl = __atomic_load_n(&g_fex_slow, __ATOMIC_RELAXED);
        uint64_t n = __atomic_load_n(&g_fex_entries, __ATOMIC_RELAXED);
        w64_log("[fex] 10s: %llu exits to host/s (%llu via HLE dispatch), %llu host->guest entries/s, %llu FEX thread objects",
                (unsigned long long)(e - le) / 10, (unsigned long long)(sl - ls) / 10, (unsigned long long)(n - ln) / 10,
                (unsigned long long)__atomic_load_n(&g_fex_threads, __ATOMIC_RELAXED));
        le = e; ls = sl; ln = n;
    }
    return NULL;
}

uint64_t w64_fex_lookup_host_pc(uintptr_t host_pc, uintptr_t *off_out)
{
    /* FEX can only map a host PC inside a thread's current block; samples come from other threads */
    (void)host_pc;
    if (off_out) *off_out = 0;
    return 0;
}

/* The guest CALL that brought us here pushed {return address, host continuation} on FEX's
 * call-ret stack (it grows down, 16-byte entries). The host function returns straight to
 * that address, so the guest RET that would pop it never runs: pop it here. A tail JMP to
 * the import pushed nothing, and the top entry is then the caller's - also never returned
 * through, so it goes as well. */
static inline void fex_pop_callret(void *t, uint64_t ret)
{
    uint64_t *csp = fexb_callret_sp(t);
    if (rd64(*csp) == ret) *csp += 16;
}

/* FEX syscall handler: the guest branched to *rip, an address outside the guest images.
 * user is the level (fexb_set_user), so the common path needs no thread-local lookups here. */
static void fex_on_exit(void *user)
{
    fex_level_t *L = user;
    void *t = L->t;
    uint64_t *r = L->gregs;
    uint64_t *rip = L->rip;
    uint64_t target = *rip;
    if (target == FEX_RET) {
        if (__builtin_expect(L != &t_fl[t_fdepth], 0))
            w64_fatal(L->c, "[fex] return sentinel reached on level %d by another FEX thread", t_fdepth);
        _longjmp(L->jb, 1);
    }
    uint64_t ret = rd64(r[4]);
    if (__builtin_expect(g_fex_stats, 0)) __atomic_fetch_add(&g_fex_exits, 1, __ATOMIC_RELAXED);
    if (__builtin_expect(w64_native_call_fast_r(r, target), 1)) {
        *rip = ret;
        fex_pop_callret(t, ret);
        return;
    }
    CPU *c = L->c;
    if (__builtin_expect(g_fex_stats, 0)) __atomic_fetch_add(&g_fex_slow, 1, __ATOMIC_RELAXED);
    int kind = g_fex_kind ? fex_kind_of(target) : 1;
    if (kind != 1) {
        uint32_t st = 16;
        uint8_t *xr = kind == 3 ? fexb_xmm(t, &st) : NULL;
        memcpy(&c->rax, r, 16 * 8);
        if (xr) { memcpy(&c->xmm[0], xr, 16); memcpy(&c->xmm[1], xr + st, 16); }
        c->rip = target;
        dispatch(c, target);
        memcpy(r, &c->rax, 16 * 8);
        if (xr) memcpy(xr, &c->xmm[0], 16);
        *rip = ret;
        fex_pop_callret(t, ret);
        return;
    }
    fex_to_cpu(c, t);
    c->rip = target;
    dispatch(c, target);
    fex_from_cpu(t, c);
    *rip = ret;
    fex_pop_callret(t, ret);
}

/* Continue the guest at pc with the registers in c, on the level that owns the frame c->rsp. */
static int fex_resume(CPU *c, uint64_t pc)
{
    int k = t_fdepth;
    while (k > 1 && t_fl[k].entry_slot <= c->rsp) k--;
    if (k < 1) return 0;
    fex_level_t *L = &t_fl[k];
    L->c = c;
    L->resume = 1;
    L->resume_pc = pc;
    t_fdepth = k;
    _longjmp(L->jb, 2);
    return 1;
}

static int fex_eh_resume(CPU *c, uint64_t pc) { return fex_resume(c, pc); }

static int fex_setup(void)
{
    const char *e = getenv("W64_FEX_TSO");
    int tso = e ? atoi(e) : 0;
    {
        const char *st = getenv("W64_FEX_STUBS");
        g_fex_stubs_on = !(st && *st == '0');
        const char *lt = getenv("W64_FEX_LIGHT");
        if (!(lt && *lt == '0')) g_fex_kind = calloc(W64_SENT_SLOTS, 1);
    }
    e = getenv("W64_FEX_MULTIBLOCK");
    int mb = e ? atoi(e) : 1;
    {
        const char *cp = getenv("W64_FEX_CPUID");
        if (!(cp && !strcmp(cp, "fex"))) fexb_set_cpuid(fex_cpuid_override);
    }
    if (fexb_init(fex_host_exit, fex_on_exit, fex_log, tso, mb) != 0) {
        w64_log("[fex] FEXCore init failed");
        return -1;
    }
    {
        const char *s2 = getenv("W64_FEX_STUBS2");
        if (g_fex_stubs_on && !(s2 && *s2 == '0')) fex_stubs2_setup();
    }
    pthread_key_create(&g_fex_key, fex_thread_end);
    es3_eh_resume_hook = fex_eh_resume;
    g_fex_on = 1;
    g_jit_ready = 1;
    /* W64_FEX_STATS=1 (or a profiling run): count exits to the host and log them every 10 s */
    g_fex_stats = getenv("W64_FEX_STATS") || getenv("W64_PROF");
    if (g_fex_stats) { pthread_t th; pthread_create(&th, NULL, fex_stats_thread, NULL); }
    w64_log("[jit] FEX-Emu translator active (%d PE images)", g_nmods);
    return 0;
}

static int w64_fex_dispatch(CPU *c, uint64_t target)
{
    if (!t_fl) {
        t_fl = calloc(FEX_MAX_LEVELS, sizeof(fex_level_t));
        pthread_setspecific(g_fex_key, t_fl);
    }
    int d = t_fdepth + 1;
    if (d >= FEX_MAX_LEVELS) w64_fatal(c, "[fex] host->guest nesting too deep");
    fex_level_t *L = &t_fl[d];
    if (!L->t) {
        __atomic_fetch_add(&g_fex_threads, 1, __ATOMIC_RELAXED);
        L->t = fexb_thread_new();
        if (!g_fex_any) g_fex_any = L->t;
        L->callret0 = *fexb_callret_sp(L->t);
        L->gregs = fexb_gregs(L->t);
        L->rip = fexb_rip(L->t);
        fexb_set_user(L->t, L);
    }
    int saved_depth = t_fdepth;
    if (__builtin_expect(g_fex_stats, 0)) __atomic_fetch_add(&g_fex_entries, 1, __ATOMIC_RELAXED);
    t_fdepth = d;
    L->c = c;
    L->entry_slot = c->rsp;
    L->saved_eh = es3_eh_get_top();
    L->resume = 0;
    uint64_t entry_ret = rd64(c->rsp);
    wr64(c->rsp, FEX_RET);

    *fexb_callret_sp(L->t) = L->callret0;
    fex_from_cpu(L->t, c);
    *fexb_rip(L->t) = target;
    for (;;) {
        if (_setjmp(L->jb) == 0) {
            fexb_execute(L->t);
            w64_fatal(c, "[fex] ExecuteThread returned (target %#llx)", (unsigned long long)target);
        }
        /* back here by _longjmp: the return sentinel, or a resume on this level */
        L = &t_fl[d];
        if (!L->resume) break;
        L->resume = 0;
        t_fdepth = d;
        es3_eh_set_top(L->saved_eh);
        *fexb_callret_sp(L->t) = L->callret0;
        fex_from_cpu(L->t, L->c);
        *fexb_rip(L->t) = L->resume_pc;
    }
    c = L->c;
    fex_to_cpu(c, L->t);
    wr64(L->entry_slot, entry_ret);
    c->rip = entry_ret;
    t_fdepth = saved_depth;
    return 1;
}

uint64_t w64_fex_guest_pc(uintptr_t host_pc)
{
    if (!g_fex_on || !t_fl || !t_fdepth) return 0;
    return fexb_guest_pc(t_fl[t_fdepth].t, host_pc);
}

/* Profiler signal handler, on the sampled thread: guest address host_pc was translated from, 0 if not in JIT code. */
uint64_t w64_fex_sample_pc(uintptr_t host_pc)
{
    if (!g_fex_on || !t_fl || !t_fdepth) return 0;
    return fexb_guest_pc_exact(t_fl[t_fdepth].t, host_pc);
}
#endif /* W64_FEX */

int w64_jit_is_fex(void)
{
#ifdef W64_FEX
    return g_fex_on;
#else
    return 0;
#endif
}

/* W64_RECOMP=<private folder>: the game and its DLLs recompiled to ARM code ahead of time (jit/src/bin/llvm_aot.rs), put
 * by the user's PC into <user folder>/recomp: librecomp.so, and recomp_<dll>.so for the others. Android only loads code
 * from the app's own folder, so they are copied there when they changed. Anything they do not hold is translated by the
 * Cranelift JIT ("[jit] compiled count=" in stderr.log). */
extern int32_t w64_jit_load_aot(const char *path);
extern void w64_jit_native_only(void);
static int recomp_load(const char *priv, const char *userdir, const char *lib, const char *what)
{
    char src[1200], dst[1200], tmp[1216];
    snprintf(src, sizeof src, "%s/recomp/%s", userdir && *userdir ? userdir : ".", lib);
    snprintf(dst, sizeof dst, "%s/%s", priv, lib);
    snprintf(tmp, sizeof tmp, "%s.tmp", dst);
    struct stat a, b;
    if (stat(src, &a) == 0 && (stat(dst, &b) || a.st_size != b.st_size || a.st_mtime > b.st_mtime)) {
        FILE *i = fopen(src, "rb"), *o = fopen(tmp, "wb");
        size_t n, cap = 4u << 20; int ok = i && o; char *buf = malloc(cap);
        while (ok && buf && (n = fread(buf, 1, cap, i)) > 0) ok = fwrite(buf, 1, n, o) == n;
        if (!buf || (i && ferror(i))) ok = 0;
        free(buf);
        if (i) fclose(i);
        if (o && fclose(o)) ok = 0;
        chmod(tmp, 0500);
        if (!ok || rename(tmp, dst)) { w64_log("[recomp] cannot copy %s to %s", lib, dst); unlink(tmp); return -1; }
        w64_log("[recomp] %s copied (%lld MB)", lib, (long long)(a.st_size >> 20));
    }
    int n = w64_jit_load_aot(dst);
    if (n > 0) w64_log("[recomp] %s: %d functions run as recompiled ARM code", what, n);
    else w64_log("[recomp] %s: library not usable (%d), it runs on the Cranelift JIT", what, n);
    return n;
}

static int jit_images(const char *cdir)
{
    if (w64_jit_init(g_mods[0].base, (const uint8_t *)(uintptr_t)g_mods[0].base,
                     (size_t)g_mods[0].size, cdir) != 0) {
        w64_log("[jit] w64_jit_init failed");
        return -1;
    }
    for (int i = 1; i < g_nmods; i++) {
        if (w64_jit_add_image(g_mods[i].base, (const uint8_t *)(uintptr_t)g_mods[i].base,
                              (size_t)g_mods[i].size) != 0) {
            w64_log("[jit] w64_jit_add_image failed for %s", g_mods[i].spec->name);
            return -1;
        }
    }
    return 0;
}

int w64_jit_setup(const char *userdir)
{
    if (g_nmods <= 0) return -1;
    const char *rc = getenv("W64_RECOMP");
    if (rc && !*rc) rc = NULL;
#ifdef W64_FEX
    { const char *fx = getenv("W64_FEX"); if (!rc && fx && atoi(fx) > 0) return fex_setup(); }
#endif
    char cdir[1200];
    snprintf(cdir, sizeof cdir, "%s/jit_cache", userdir && *userdir ? userdir : ".");
    mkdir(cdir, 0777);
    w64_jit_set_eh_hook((void *)(uintptr_t)w64_jit_eh_call);
    w64_jit_set_trap_hook((void *)(uintptr_t)w64_jit_single_step);
    /* recompiled: the cache of live translations (130 MB) is not needed, unless the game's own library is unusable */
    if (jit_images(rc ? NULL : cdir)) return -1;
    if (rc) {
        if (recomp_load(rc, userdir, "librecomp.so", "the game") <= 0) { if (jit_images(cdir)) return -1; }
        else for (int i = 1; i < g_nmods; i++) {
            char lib[128]; snprintf(lib, sizeof lib, "recomp_%s.so", g_mods[i].spec->name);
            recomp_load(rc, userdir, lib, g_mods[i].spec->name);
        }
    }
#if defined(W64_GAME_E33) && defined(__ANDROID__)
    /* no translation while the game runs: a gap in the recompiled code stops it with a message */
    if (!rc) { w64_log("[recomp] this app needs the recompiled code"); return -1; }
    w64_jit_native_only();
    w64_log("[recomp] recompiled code only, the JIT is off");
#endif
    g_se_kind = calloc(W64_SENT_SLOTS, 1);
    uint64_t comp = 0, cached = 0;
    w64_jit_stats(&comp, &cached);
    w64_log("[jit] Lazy JIT ready (%d PE images, %llu cached functions from %s)",
            g_nmods, (unsigned long long)cached, cdir);
    g_jit_ready = 1;
    return 0;
}

static __thread SeCpu *t_secpu;
static __thread SeCpu *t_active_secpu;

typedef struct w64_sj_frame {
    struct w64_sj_frame *prev;
    jmp_buf jb;
    es3_ehframe_t *saved_eh;
    uint64_t resume_pc;
} w64_sj_frame_t;
static __thread w64_sj_frame_t *t_sj_frame;

int w64_jit_longjmp(CPU *c, uint64_t target_rip)
{
#ifdef W64_FEX
    if (g_fex_on) return fex_resume(c, target_rip);
#endif
    (void)c;
    if (!t_sj_frame) return 0;
    t_sj_frame->resume_pc = target_rip;
    _longjmp(t_sj_frame->jb, 1);
    return 1;
}

void w64_jit_sync_fault(CPU *c)
{
#ifdef W64_FEX
    if (g_fex_on) { if (c && t_fl && t_fdepth) fex_to_cpu(c, t_fl[t_fdepth].t); return; }
#endif
    if (c && t_active_secpu) sync_se_to_w64(c, t_active_secpu);
}

int w64_jit_dispatch(CPU *c, uint64_t target)
{
    if (!g_jit_ready) return 0;
#ifdef W64_FEX
    if (g_fex_on) return w64_fex_dispatch(c, target);
#endif
    SeCpu *sc = t_secpu;
    SeCpu *volatile prev_active = t_active_secpu;
    int nested = (sc != NULL);
    SeCpu local_sc;
    if (!sc) {
        sc = calloc(1, sizeof(SeCpu));
        t_secpu = sc;
    } else {
        /* Nested host->guest callback (e.g. WndProc, TLS callback, catch funclet):
         * use a fresh frame-local SeCpu so outer SeCpu call_depth/error stay intact. */
        memset(&local_sc, 0, sizeof local_sc);
        sc = &local_sc;
    }
    SeCpu *volatile sc_v = sc;
    CPU *volatile c_v = c;
    volatile uint64_t entry_ret = c->rsp ? rd64(c->rsp) : 0;

    sc->dispatch = se_dispatch_bridge;
    sc->cpuid = se_cpuid_cb;
    sc->xgetbv = se_xgetbv_cb;
    sc->call_limit = 16384;
    sc->step_limit = UINT64_MAX;
    sc->error = SE_OK;
    sc->execution_context = c;
    sync_w64_to_se(sc, c);
    t_active_secpu = sc;

    w64_sj_frame_t sj;
    sj.prev = t_sj_frame;
    sj.saved_eh = es3_eh_get_top();
    sj.resume_pc = 0;
    t_sj_frame = &sj;

    int32_t rc;
    if (_setjmp(sj.jb) == 0) {
        rc = w64_jit_call(sc_v, target);
    } else {
        /* Guest longjmp() unwound across host/JIT stack frames: restore EH top,
         * sync restored Win64 regs into SeCpu, and resume guest execution cleanly
         * (including stepping back up guest callers on RET until entry_ret). */
        es3_eh_set_top(sj.saved_eh);
        sc_v->call_depth = 0;
        sc_v->error = SE_OK;
        sc_v->return_prediction_depth = 0;
        sync_w64_to_se(sc_v, c_v);
        t_active_secpu = sc_v;
        uint64_t next_pc = sj.resume_pc;
        rc = SE_OK;
        while (rc == SE_OK && next_pc != entry_ret && next_pc != 0) {
            rc = w64_jit_call_raw(sc_v, next_pc);
            next_pc = sc_v->rip;
        }
    }

    t_sj_frame = sj.prev;
    t_active_secpu = prev_active;
    sync_se_to_w64(c_v, sc_v);
    (void)nested;
    if (rc != SE_OK) {
        w64_fatal(c_v, "[jit] execution error rc=%d err=%d target=%#llx rip=%#llx",
                  rc, sc_v->error, (unsigned long long)target, (unsigned long long)sc_v->rip);
    }
    return 1;
}
#endif /* W64_LAZY_JIT */
