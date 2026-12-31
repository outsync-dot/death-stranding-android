/*
 * native_call.c - guest calls into native objects, and the d3d11/dxgi entry points.
 *
 * The guest is identity-mapped, so the COM objects DXVK creates are directly usable by the
 * recompiled game: same memory, and the COM layout (vtable pointer first, methods in declaration
 * order, `this` first) is the same in the Win64 and the native ABI. Only the call itself differs:
 * the guest's `call [rax+N]` lands in dispatch() with a host code address, which forwards it here.
 *
 * Arguments are moved from the Win64 registers/stack to native ones. Integer and pointer
 * arguments map positionally (the native callee ignores surplus ones), so every method is called
 * through one 14-argument prototype - except the few with float arguments or a float result, and
 * the DXGI descriptions whose WCHAR strings are 4 bytes wide in DXVK native. Those are found once
 * per method address (hp_native_classify in gfx/hp_d3d11.cpp) and remembered.
 */
#define _GNU_SOURCE
#include "w64.h"
#include <dlfcn.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

/* W64_NCALL_STATS=<seconds>: count native COM calls per function and log the busiest ones every
 * <seconds> (black-screen diagnosis: does the game record draws, or only clear and present?).
 * Offsets are into the library that holds the function: resolve with nm. */


/* HP_D3D12_PSDUMP=1: for every pipeline created, log "[pso] <pso> ps <hash> len <n>" and save each
 * distinct pixel shader as <user>/ps/<hash>.dxil, to look at the shader of a draw found in the
 * frame log. The bytecode is found by its "DXBC" container magic. */
extern uint64_t hp_d3d12_fn_cgps __attribute__((weak)), hp_d3d12_fn_cps __attribute__((weak));
extern char w64_userdir[1024];
static void d3d12_pso_capture(CPU *c, uint64_t fn)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("HP_D3D12_PSDUMP"); on = e && atoi(e); }
    if (!on || !&hp_d3d12_fn_cgps || (int32_t)c->rax < 0) return;
    const uint8_t *ps = NULL; uint64_t len = 0;
    uint64_t ppso;
    if (fn == hp_d3d12_fn_cgps) {
        const uint8_t *d = (const uint8_t *)(uintptr_t)A(1);
        ps = *(const uint8_t *const *)(d + 24); len = *(const uint64_t *)(d + 32);
        ppso = A(3);
    } else if (fn == hp_d3d12_fn_cps && hp_d3d12_fn_cps) {
        /* D3D12_PIPELINE_STATE_STREAM_DESC { SIZE_T SizeInBytes; void *pStream }: subobjects are
         * {u32 type; pad; payload} aligned to 8; PS is type 2 with a D3D12_SHADER_BYTECODE payload */
        const uint8_t *sd = (const uint8_t *)(uintptr_t)A(1);
        uint64_t sz = *(const uint64_t *)sd;
        const uint8_t *st = *(const uint8_t *const *)(sd + 8);
        for (uint64_t o = 0; o + 24 <= sz; o += 8)
            if (*(const uint32_t *)(st + o) == 2) {
                const uint8_t *p = *(const uint8_t *const *)(st + o + 8);
                uint64_t n = *(const uint64_t *)(st + o + 16);
                if (p && n >= 32 && n < (16u << 20) && !memcmp(p, "DXBC", 4)) { ps = p; len = n; break; }
            }
        ppso = A(3);
    } else return;
    uint64_t pso = ppso ? *(const uint64_t *)(uintptr_t)ppso : 0;
    if (!ps || !len || memcmp(ps, "DXBC", 4)) { w64_log("[pso] %#llx ps none", (unsigned long long)pso); return; }
    uint64_t h = 1469598103934665603ull;
    for (uint64_t i = 0; i < len; i++) { h ^= ps[i]; h *= 1099511628211ull; }
    w64_log("[pso] %#llx ps %016llx len %llu", (unsigned long long)pso, (unsigned long long)h, (unsigned long long)len);
    char path[1200];
    snprintf(path, sizeof path, "%s/ps", w64_userdir);
    mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/ps/%016llx.dxil", w64_userdir, (unsigned long long)h);
    if (access(path, F_OK) == 0) return;
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(ps, 1, len, f); fclose(f); }
}

/* ---- D3D12 frame log and per-draw skipping (black-screen diagnosis) ----
 * HP_D3D12_FRAMELOG=1: every 900 presents, log the next frame's command-list calls in recording
 * order (pipeline, render targets with descriptor handle, clears, draws, dispatches, copies,
 * barriers). CreateRenderTargetView is always logged (resource -> descriptor handle).
 * HP_D3D12_SKIP_DRAW_N=k: skip the k-th draw (0-based) after each present. */
extern uint64_t hp_d3d12_draw_fn __attribute__((weak)), hp_d3d12_draw_idx_fn __attribute__((weak)),
    hp_d3d12_clear_rtv_fn __attribute__((weak)),
    hp_d3d12_fn_setpso __attribute__((weak)), hp_d3d12_fn_omset __attribute__((weak)), hp_d3d12_fn_dispatch __attribute__((weak)),
    hp_d3d12_fn_barrier __attribute__((weak)), hp_d3d12_fn_copytex __attribute__((weak)), hp_d3d12_fn_copyres __attribute__((weak)),
    hp_d3d12_fn_creatertv __attribute__((weak)), hp_d3d12_fn_clearuav_f __attribute__((weak)), hp_d3d12_fn_clearuav_u __attribute__((weak)),
    hp_d3d12_fn_execind __attribute__((weak)),
    hp_d3d12_fn_g32c __attribute__((weak)), hp_d3d12_fn_g32cs __attribute__((weak)), hp_d3d12_fn_gcbv __attribute__((weak)),
    hp_d3d12_fn_gtable __attribute__((weak)), hp_d3d12_fn_c32cs __attribute__((weak)), hp_d3d12_fn_ctable __attribute__((weak)),
    hp_d3d12_fn_ccbv __attribute__((weak)), hp_d3d12_fn_grs __attribute__((weak));
extern unsigned long hp_present_count(void);
static int d3d12_frame_hooks(CPU *c, uint64_t fn)
{
    static int inited, flog, skipn = -1;
    if (!inited) {
        const char *e = getenv("HP_D3D12_FRAMELOG"); flog = e && atoi(e);
        e = getenv("HP_D3D12_SKIP_DRAW_N"); skipn = e && *e ? atoi(e) : -1;
        inited = 1;
    }
    if (!&hp_d3d12_draw_fn || !hp_d3d12_draw_fn) return 0;
    {   /* fence waits: ID3D12Fence::SetEventOnCompletion(value, event) with the value already reached? */
        extern uint64_t hp_d3d12_fn_fence_seoc __attribute__((weak)), hp_d3d12_fn_fence_done __attribute__((weak));
        if (flog && &hp_d3d12_fn_fence_seoc && fn == hp_d3d12_fn_fence_seoc && hp_d3d12_fn_fence_done) {
            static int nf;
            uint64_t done = ((uint64_t (*)(uint64_t))(uintptr_t)hp_d3d12_fn_fence_done)(A(0));
            if (nf++ < 400 || A(1) > done)
                w64_log("[fence] #%d SetEventOnCompletion fence %#llx value %llu (completed %llu) event %#llx", nf, (unsigned long long)A(0),
                        (unsigned long long)A(1), (unsigned long long)done, (unsigned long long)A(2));
            return 0;
        }
    }
    {   /* big heaps: log size and the guest call stack (texture pool sizing hunt) */
        extern uint64_t hp_d3d12_fn_createheap __attribute__((weak));
        if (&hp_d3d12_fn_createheap && fn == hp_d3d12_fn_createheap && A(1)) {
            uint64_t sz = rd64(A(1));
            if (sz >= (8ull << 20)) {
                char buf[512]; int n = 0;
                for (int i = 0, k = 0; i < 400 && k < 12; i++) {
                    uint64_t v = rd64(c->rsp + 8 * (uint64_t)i);
                    if (v >= 0x140001000ull && v < 0x150000000ull) n += snprintf(buf + n, sizeof buf - n, " %#llx", (unsigned long long)v), k++;
                }
                w64_log("[heap] CreateHeap %llu MB flags %#x ret%s", (unsigned long long)(sz >> 20), rd32(A(1) + 40), buf);
            }
        }
    }
    {   /* big committed resources: heap type, flags, size and guest call stack (memory hunt) */
        extern uint64_t hp_d3d12_fn_ccr[4] __attribute__((weak));
        if (&hp_d3d12_fn_ccr && fn && (fn == hp_d3d12_fn_ccr[0] || fn == hp_d3d12_fn_ccr[1] ||
                                       fn == hp_d3d12_fn_ccr[2] || fn == hp_d3d12_fn_ccr[3]) && A(1) && A(3)) {
            uint32_t dim = rd32(A(3)), heap_type = rd32(A(1));
            uint64_t w = rd64(A(3) + 16), h = rd32(A(3) + 24);
            uint32_t depth = rd32(A(3) + 28) & 0xffff, fmt = rd32(A(3) + 32), rflags = rd32(A(3) + 48);
            uint64_t approx = dim == 1 ? w : w * h * 4;
            if (approx >= (16ull << 20) || (dim == 1 && heap_type == 2 && w == 4194304 && getenv("W64_LOG_UPLOADS"))) {
                char buf[1024]; int n = 0;
                for (int i = 0, k = 0; i < 600 && k < 40; i++) {
                    uint64_t v = rd64(c->rsp + 8 * (uint64_t)i);
                    if (v >= 0x140001000ull && v < 0x150000000ull) n += snprintf(buf + n, sizeof buf - n, " %#llx", (unsigned long long)v), k++;
                }
                w64_log("[res] CreateCommittedResource%s dim %u %llux%llux%u fmt %u heap type %u heap flags %#x res flags %#x ret%s",
                        fn == hp_d3d12_fn_ccr[0] ? "" : fn == hp_d3d12_fn_ccr[1] ? "1" : fn == hp_d3d12_fn_ccr[2] ? "2" : "3",
                        dim, (unsigned long long)w, (unsigned long long)h, depth, fmt, heap_type, (unsigned)A(2), rflags, buf);
            }
        }
    }
    if (fn == hp_d3d12_fn_creatertv) {
        static int nrtv;
        if (nrtv++ < 64) w64_log("[frame] CreateRenderTargetView res %#llx desc %#llx -> handle %#llx", (unsigned long long)A(1),
                                 (unsigned long long)A(2), (unsigned long long)A(3));
        return 0;
    }
    unsigned long pc = hp_present_count();
    static unsigned long log_frame = (unsigned long)-1, draw_frame = (unsigned long)-1;
    static int draw_idx, nlog;
    int isdraw = fn == hp_d3d12_draw_fn || fn == hp_d3d12_draw_idx_fn;
    static int cyc = -1;
    if (cyc < 0) { const char *e = getenv("HP_D3D12_SKIP_CYCLE"); cyc = e && *e ? atoi(e) : 0; }
    if (cyc > 0 && isdraw) {
        /* skip draw k for 5 s (150 presents), k = 0..cyc-1 in turn; log each switch with wall time */
        int k = (int)((pc / 150) % (unsigned long)cyc);
        if (k != skipn) {
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            w64_log("[frame] skip cycle: draw #%d from t=%lld.%03ld (present %lu)", k, (long long)ts.tv_sec, ts.tv_nsec / 1000000, pc);
            skipn = k;
        }
    }
    if (isdraw) {
        if (pc != draw_frame) { draw_frame = pc; draw_idx = 0; }
        int k = draw_idx++;
        if (k == skipn) {
            if (pc == log_frame) w64_log("[frame]   draw #%d SKIPPED", k);
            return 1;
        }
    }
    if (!flog) return 0;
    if (pc % 900 == 1 && pc != log_frame && pc > 900) { log_frame = pc; nlog = 0; w64_log("[frame] ==== frame after present %lu ====", pc); }
    if (pc != log_frame || nlog > 300) return 0;
    nlog++;
    if (fn == hp_d3d12_fn_setpso) w64_log("[frame] SetPipelineState %#llx (list %#llx)", (unsigned long long)A(1), (unsigned long long)A(0));
    else if (fn == hp_d3d12_fn_omset) {
        uint64_t h0 = A(2) ? *(const uint64_t *)(uintptr_t)A(2) : 0, dsv = A(4) ? *(const uint64_t *)(uintptr_t)A(4) : 0;
        w64_log("[frame] OMSetRenderTargets n %u rt0 %#llx single %u dsv %#llx (list %#llx)", (unsigned)A(1), (unsigned long long)h0,
                (unsigned)A(3), (unsigned long long)dsv, (unsigned long long)A(0));
    } else if (fn == hp_d3d12_clear_rtv_fn) {
        const float *col = (const float *)(uintptr_t)A(2);
        w64_log("[frame] ClearRenderTargetView %#llx color %.3f %.3f %.3f %.3f", (unsigned long long)A(1), col[0], col[1], col[2], col[3]);
    } else if (fn == hp_d3d12_draw_fn)
        w64_log("[frame] DrawInstanced #%d verts %u inst %u start %u (list %#llx)", draw_idx - 1, (unsigned)A(1), (unsigned)A(2), (unsigned)A(3), (unsigned long long)A(0));
    else if (fn == hp_d3d12_draw_idx_fn)
        w64_log("[frame] DrawIndexedInstanced #%d idx %u inst %u", draw_idx - 1, (unsigned)A(1), (unsigned)A(2));
    else if (fn == hp_d3d12_fn_dispatch)
        w64_log("[frame] Dispatch %u %u %u (list %#llx)", (unsigned)A(1), (unsigned)A(2), (unsigned)A(3), (unsigned long long)A(0));
    else if (fn == hp_d3d12_fn_barrier) {
        /* D3D12_RESOURCE_BARRIER: Type u32, Flags u32, then Transition {pResource, Subresource, Before, After} */
        unsigned n = (unsigned)A(1);
        const uint8_t *b = (const uint8_t *)(uintptr_t)A(2);
        for (unsigned i = 0; i < n && i < 8; i++, b += 32) {
            uint32_t ty = *(const uint32_t *)b;
            if (ty == 0)
                w64_log("[frame] Barrier transition res %#llx %#x -> %#x", (unsigned long long)*(const uint64_t *)(b + 8),
                        *(const uint32_t *)(b + 20), *(const uint32_t *)(b + 24));
            else w64_log("[frame] Barrier type %u res %#llx", ty, (unsigned long long)*(const uint64_t *)(b + 8));
        }
    }
    else if (fn == hp_d3d12_fn_copytex) w64_log("[frame] CopyTextureRegion");
    else if (fn == hp_d3d12_fn_copyres) w64_log("[frame] CopyResource dst %#llx src %#llx", (unsigned long long)A(1), (unsigned long long)A(2));
    else if (fn == hp_d3d12_fn_clearuav_f || fn == hp_d3d12_fn_clearuav_u) w64_log("[frame] ClearUnorderedAccessView");
    else if (fn == hp_d3d12_fn_execind) w64_log("[frame] ExecuteIndirect");
    else if (fn == hp_d3d12_fn_g32c)
        w64_log("[frame] SetGraphicsRoot32BitConstant [%u] = %#x (%g) at %u", (unsigned)A(1), (unsigned)A(2), (double)*(const float *)&c->r8, (unsigned)A(3));
    else if (fn == hp_d3d12_fn_g32cs || fn == hp_d3d12_fn_c32cs) {
        unsigned n = (unsigned)A(2);
        const uint32_t *v = (const uint32_t *)(uintptr_t)A(3);
        char b[512]; size_t o = 0;
        for (unsigned i = 0; i < n && i < 24 && o < sizeof b - 32; i++)
            o += (size_t)snprintf(b + o, sizeof b - o, " %g", (double)*(const float *)&v[i]);
        w64_log("[frame] Set%sRoot32BitConstants [%u] n %u at %u:%s", fn == hp_d3d12_fn_g32cs ? "Graphics" : "Compute", (unsigned)A(1), n, (unsigned)A(4), b);
    }
    else if (fn == hp_d3d12_fn_gcbv || fn == hp_d3d12_fn_ccbv)
        w64_log("[frame] Set%sRootConstantBufferView [%u] va %#llx", fn == hp_d3d12_fn_gcbv ? "Graphics" : "Compute", (unsigned)A(1), (unsigned long long)A(2));
    else if (fn == hp_d3d12_fn_gtable || fn == hp_d3d12_fn_ctable)
        w64_log("[frame] Set%sRootDescriptorTable [%u] gpu %#llx", fn == hp_d3d12_fn_gtable ? "Graphics" : "Compute", (unsigned)A(1), (unsigned long long)A(2));
    else if (fn == hp_d3d12_fn_grs) w64_log("[frame] SetGraphicsRootSignature %#llx", (unsigned long long)A(1));
    else nlog--;
    return 0;
}

#define NCS_N 4096
static struct { uint64_t fn; uint64_t n; } g_ncs[NCS_N];
static void ncall_stat(uint64_t fn)
{
    static int period = -1;
    static uint64_t last, calls;
    if (period < 0) { const char *e = getenv("W64_NCALL_STATS"); period = e ? atoi(e) : 0; }
    if (!period) return;
    unsigned h = (unsigned)((fn >> 4) * 2654435761u) & (NCS_N - 1);
    for (int i = 0; i < NCS_N; i++, h = (h + 1) & (NCS_N - 1)) {
        if (g_ncs[h].fn == fn) { __atomic_add_fetch(&g_ncs[h].n, 1, __ATOMIC_RELAXED); break; }
        if (!g_ncs[h].fn) {
            uint64_t z = 0;
            if (__atomic_compare_exchange_n(&g_ncs[h].fn, &z, fn, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) || z == fn) {
                __atomic_add_fetch(&g_ncs[h].n, 1, __ATOMIC_RELAXED); break;
            }
        }
    }
    if ((__atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED) & 1023) != 0) return;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec;
    if (!last) { last = now; return; }
    if (now - last < (uint64_t)period) return;
    last = now;
    /* top 40 since the last report */
    uint64_t top_fn[120] = { 0 }, top_n[120] = { 0 };
    for (int i = 0; i < NCS_N; i++) {
        uint64_t n = __atomic_exchange_n(&g_ncs[i].n, 0, __ATOMIC_RELAXED);
        if (!n) continue;
        for (int k = 0; k < 120; k++)
            if (n > top_n[k]) {
                memmove(&top_n[k + 1], &top_n[k], sizeof top_n[0] * (119 - k));
                memmove(&top_fn[k + 1], &top_fn[k], sizeof top_fn[0] * (119 - k));
                top_n[k] = n; top_fn[k] = g_ncs[i].fn; break;
            }
    }
    w64_log("[ncstat] ---- native calls in the last %d s ----", period);
    for (int k = 0; k < 120 && top_n[k]; k++) {
        Dl_info di; memset(&di, 0, sizeof di);
        dladdr((void *)(uintptr_t)top_fn[k], &di);
        w64_log("[ncstat] %8llu %s+%#llx %s", (unsigned long long)top_n[k], di.dli_fname ? strrchr(di.dli_fname, '/') + 1 : "?",
                (unsigned long long)(top_fn[k] - (uintptr_t)di.dli_fbase), di.dli_sname ? di.dli_sname : "");
    }
}
#include <link.h>
#include <pthread.h>

int hp_native_classify(void *self, uint64_t fn);                       /* gfx/hp_d3d11.cpp */
int32_t hp_native_desc_call(int kind, void *self, uint64_t fn, void *out);
uint64_t hp_native_trace(int kind, uint64_t fn, const uint64_t *a);
int32_t hp_native_present(int kind, void *self, uint64_t fn, uint32_t sync, uint32_t flags, const void *params);
int32_t hp_d3d11_create_device(void *adapter, uint32_t driver, uint32_t flags, const void *levels, uint32_t nlevels,
                               uint32_t sdk, void **device, void *level, void **context);
int32_t hp_dxgi_create_factory(uint32_t flags, const void *riid, void **out);
int hp_dxgi_create_swapchain_d3d12(void *factory, void *device, uint64_t hwnd, const void *desc, const void *fs, void **out, int32_t *hr);
#if defined(W64_GAME_DS)
/* gfx/hp_d3d12.c (vkd3d-proton) */
int hp_d3d12_classify(void *self, uint64_t fn);
void hp_d3d12_clear_dsv(uint64_t fn, void *self, uint64_t dsv, uint32_t flags, float depth, uint8_t stencil, uint32_t n, const void *rects);
void hp_d3d12_depth_bounds(uint64_t fn, void *self, float lo, float hi);
int32_t hp_d3d12_create_device(void *adapter, uint32_t level, const void *riid, void **out);
int32_t hp_d3d12_serialize_root_signature(const void *desc, uint32_t version, void **blob, void **error_blob);
int32_t hp_d3d12_serialize_versioned_root_signature(const void *desc, void **blob, void **error_blob);
int32_t hp_d3d12_create_root_signature_deserializer(const void *data, uint64_t size, const void *riid, void **out);
int32_t hp_d3d12_create_versioned_root_signature_deserializer(const void *data, uint64_t size, const void *riid, void **out);
enum { NK_D12_CLEAR_DSV = 100, NK_D12_DEPTH_BOUNDS = 101 };
#endif

enum { NK_UNKNOWN = 0, NK_GENERIC, NK_CLEAR_DSV, NK_SET_MINLOD, NK_GET_MINLOD, NK_PRESENT, NK_PRESENT1, NK_CREATE_SC, NK_CREATE_SC_HWND, NK_RESIZE_BUFFERS, NK_REG4, NK_REG8, NK_DESC_FIRST = 16 };

/* ---- the native image: code range (call targets) and whole range (vtables) ---- */
static uint64_t g_code_lo, g_code_hi, g_img_lo, g_img_hi;
static int phdr_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    uint64_t me = (uint64_t)(uintptr_t)data;
    uint64_t lo = ~0ull, hi = 0, clo = ~0ull, chi = 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *p = &info->dlpi_phdr[i];
        if (p->p_type != PT_LOAD) continue;
        uint64_t a = info->dlpi_addr + p->p_vaddr, b = a + p->p_memsz;
        if (a < lo) lo = a;
        if (b > hi) hi = b;
        if (p->p_flags & PF_X) { if (a < clo) clo = a; if (b > chi) chi = b; }
    }
    if (me >= clo && me < chi) { g_img_lo = lo; g_img_hi = hi; g_code_lo = clo; g_code_hi = chi; return 1; }
    return 0;
}
static void range_init(void)
{
    dl_iterate_phdr(phdr_cb, (void *)(uintptr_t)&range_init);
    if (!g_code_hi) w64_fatal(NULL, "native_call: own image not found");
}
int w64_native_code(uint64_t va)
{
    if (!g_code_hi) range_init();
    /* lifted guest code never shares addresses with the host image */
    return va >= g_code_lo && va < g_code_hi;
}
int w64_native_image(uint64_t va) { if (!g_code_hi) range_init(); return va >= g_img_lo && va < g_img_hi; }

/* ---- method address -> kind, filled on first call ---- */
#define KBITS 14
static struct { uint64_t key; int kind; } g_kinds[1 << KBITS];
static pthread_mutex_t g_kmu = PTHREAD_MUTEX_INITIALIZER;
static __thread struct { uint64_t fn; int kind; } t_kcache[64];
static int kind_of(CPU *c, uint64_t fn)
{
    uint32_t ci = (uint32_t)((fn >> 4) ^ (fn >> 10)) & 63u;
    if (__builtin_expect(t_kcache[ci].fn == fn, 1)) return t_kcache[ci].kind;
    uint32_t h = (uint32_t)((fn * 0x9E3779B97F4A7C15ull) >> (64 - KBITS));
    for (uint32_t k = 0; k < (1u << KBITS); k++, h = (h + 1) & ((1u << KBITS) - 1)) {
        uint64_t key = __atomic_load_n(&g_kinds[h].key, __ATOMIC_ACQUIRE);
        if (key == fn) { int kd = g_kinds[h].kind; t_kcache[ci].fn = fn; t_kcache[ci].kind = kd; return kd; }
        if (!key) break;
    }
    /* first call of this method: `this` is the object it is called on */
    int kind = NK_GENERIC;
    void *self = (void *)(uintptr_t)c->rcx;
    if (self && c->rcx > 0x10000 && w64_native_image(rd64(c->rcx))) {
#if defined(W64_GAME_DS)
        kind = hp_d3d12_classify(self, fn);
        if (kind <= 0)
#endif
        kind = hp_native_classify(self, fn);
    }
    if (kind <= 0) kind = NK_GENERIC;
    pthread_mutex_lock(&g_kmu);
    h = (uint32_t)((fn * 0x9E3779B97F4A7C15ull) >> (64 - KBITS));
    for (uint32_t k = 0; k < (1u << KBITS); k++, h = (h + 1) & ((1u << KBITS) - 1)) {
        if (g_kinds[h].key == fn) break;
        if (!g_kinds[h].key) {
            g_kinds[h].kind = kind;
            __atomic_store_n(&g_kinds[h].key, fn, __ATOMIC_RELEASE);
            break;
        }
    }
    pthread_mutex_unlock(&g_kmu);
    t_kcache[ci].fn = fn; t_kcache[ci].kind = kind;
    if (kind != NK_GENERIC && w64_trace) w64_log("[native] %#llx kind %d", (unsigned long long)fn, kind);
    return kind;
}

typedef uint64_t (*ncall4_t)(uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*ncall8_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
typedef uint64_t (*ncall_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                            uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);

/* Zero-copy fast path for hot DXVK COM calls directly on SeCpu.r[16] (NK_REG4 / NK_REG8),
 * avoiding 768-byte SeCpu<->CPU + XMM copy on thousands of per-frame D3D11 calls. */
int w64_native_call_fast_r(uint64_t *r, uint64_t fn)
{
    if (__builtin_expect(!g_code_hi || fn < g_code_lo || fn >= g_code_hi, 0))
        return 0;
    uint32_t ci = (uint32_t)((fn >> 4) ^ (fn >> 10)) & 63u;
    int kind = 0;
    if (__builtin_expect(t_kcache[ci].fn == fn, 1)) {
        kind = t_kcache[ci].kind;
    } else {
        uint32_t h = (uint32_t)((fn * 0x9E3779B97F4A7C15ull) >> (64 - KBITS));
        for (uint32_t k = 0; k < (1u << KBITS); k++, h = (h + 1) & ((1u << KBITS) - 1)) {
            uint64_t key = __atomic_load_n(&g_kinds[h].key, __ATOMIC_ACQUIRE);
            if (key == fn) { kind = g_kinds[h].kind; t_kcache[ci].fn = fn; t_kcache[ci].kind = kind; break; }
            if (!key) return 0; /* first call of this method: classify on full path */
        }
    }
    if (__builtin_expect(kind == NK_REG4, 1)) {
        r[0] = ((ncall4_t)(uintptr_t)fn)(r[1], r[2], r[8], r[9]);
        r[4] += 8;
        return 1;
    }
    if (__builtin_expect(kind == NK_REG8, 0)) {
        uint64_t sp = r[4];
        r[0] = ((ncall8_t)(uintptr_t)fn)(r[1], r[2], r[8], r[9],
                                         rd64(sp + 0x28), rd64(sp + 0x30), rd64(sp + 0x38), rd64(sp + 0x40));
        r[4] += 8;
        return 1;
    }
    return 0;
}

void w64_native_call(CPU *c, uint64_t fn)
{
    int kind = kind_of(c, fn);
    if (__builtin_expect(kind == NK_REG4, 1)) {
        c->rax = ((ncall4_t)(uintptr_t)fn)(c->rcx, c->rdx, c->r8, c->r9);
        c->rsp += 8;
        return;
    }
    if (__builtin_expect(kind == NK_REG8, 0)) {
        uint64_t sp = c->rsp;
        c->rax = ((ncall8_t)(uintptr_t)fn)(c->rcx, c->rdx, c->r8, c->r9,
                                           rd64(sp + 0x28), rd64(sp + 0x30), rd64(sp + 0x38), rd64(sp + 0x40));
        c->rsp += 8;
        return;
    }
    switch (kind) {
    case NK_CLEAR_DSV:          /* (this, dsv, UINT flags, FLOAT depth, UINT8 stencil) */
        ((void (*)(void *, void *, uint32_t, float, uint8_t))(uintptr_t)fn)(AP(0), AP(1), AU(2), c->xmm[3].f32[0], (uint8_t)A(4));
        break;
    case NK_SET_MINLOD:         /* (this, resource, FLOAT) */
        ((void (*)(void *, void *, float))(uintptr_t)fn)(AP(0), AP(1), c->xmm[2].f32[0]);
        break;
    case NK_GET_MINLOD: {       /* FLOAT (this, resource) */
        float r = ((float (*)(void *, void *))(uintptr_t)fn)(AP(0), AP(1));
        c->xmm[0].u64[0] = 0; c->xmm[0].u64[1] = 0; c->xmm[0].f32[0] = r;
        break;
    }
    case NK_PRESENT:
    case NK_PRESENT1:
        c->rax = (uint64_t)(uint32_t)hp_native_present(kind, AP(0), fn, AU(1), AU(2), AP(3));
        break;
    case NK_CREATE_SC:          /* (this, device, DXGI_SWAP_CHAIN_DESC*, out) */
        w64_log("[dxgi] CreateSwapChain %ux%u fmt %u, %u buffers, effect %u, flags %#x, windowed %u, hwnd %#llx",
                rd32(A(2)), rd32(A(2) + 4), rd32(A(2) + 16), rd32(A(2) + 40), rd32(A(2) + 64), rd32(A(2) + 68), rd32(A(2) + 56),
                (unsigned long long)rd64(A(2) + 48));
        goto generic;
    case NK_CREATE_SC_HWND: {   /* (this, device, hwnd, DXGI_SWAP_CHAIN_DESC1*, fullscreen desc*, output, out) */
        int32_t hr12;
        void *sc12 = NULL;
        if (hp_dxgi_create_swapchain_d3d12(AP(0), AP(1), A(2), AP(3), AP(4), &sc12, &hr12)) {
            if (A(6)) wr64(A(6), (uint64_t)(uintptr_t)sc12);
            c->rax = (uint64_t)(uint32_t)hr12;
            break;
        }
    }

        w64_log("[dxgi] CreateSwapChainForHwnd %#llx: %ux%u fmt %u, %u buffers, scaling %u, effect %u, flags %#x, fullscreen desc %s windowed %u",
                (unsigned long long)A(2), rd32(A(3)), rd32(A(3) + 4), rd32(A(3) + 8), rd32(A(3) + 24), rd32(A(3) + 28),
                rd32(A(3) + 32), rd32(A(3) + 40), A(4) ? "yes" : "no", A(4) ? rd32(A(4) + 16) : 1);
        goto generic;
#if defined(W64_GAME_DS)
    case NK_D12_CLEAR_DSV:      /* (this, dsv handle, flags, FLOAT depth, UINT8 stencil, UINT n, rects) */
        hp_d3d12_clear_dsv(fn, AP(0), A(1), AU(2), c->xmm[3].f32[0], (uint8_t)A(4), AU(5), AP(6));
        break;
    case NK_D12_DEPTH_BOUNDS:   /* (this, FLOAT min, FLOAT max) */
        hp_d3d12_depth_bounds(fn, AP(0), c->xmm[1].f32[0], c->xmm[2].f32[0]);
        break;
#endif
    case NK_RESIZE_BUFFERS:     /* (this, count, w, h, fmt, flags) */
        w64_log("[dxgi] ResizeBuffers(%u, %ux%u, fmt %u, flags %#x)", AU(1), AU(2), AU(3), AU(4), AU(5));
        goto generic;
    generic:
    default:
        if (kind >= 40) {
            uint64_t a[14];
            for (int i = 0; i < 14; i++) a[i] = A(i);
            c->rax = hp_native_trace(kind, fn, a);
            break;
        }
        if (kind >= NK_DESC_FIRST) { c->rax = (uint64_t)(uint32_t)hp_native_desc_call(kind, AP(0), fn, AP(1)); break; }
        {
            /* HP_D3D12_CLEAR_MAGENTA=1: every render-target clear becomes magenta (black-screen test) */
            extern uint64_t hp_d3d12_clear_rtv_fn __attribute__((weak));
            static int mag = -1;
            static const float magenta[4] = { 1.0f, 0.0f, 1.0f, 1.0f };
            if (mag < 0) { const char *e = getenv("HP_D3D12_CLEAR_MAGENTA"); mag = e && atoi(e); }
            if (mag && &hp_d3d12_clear_rtv_fn && hp_d3d12_clear_rtv_fn && (uint64_t)(uintptr_t)fn == hp_d3d12_clear_rtv_fn)
                c->r8 = (uint64_t)(uintptr_t)magenta;   /* arg 2: const FLOAT color[4] */
            /* HP_D3D12_SKIP_DRAWS=1: draws do nothing (with the magenta clears: does the image reach the screen?) */
            extern uint64_t hp_d3d12_draw_fn __attribute__((weak)), hp_d3d12_draw_idx_fn __attribute__((weak));
            static int skipd = -1;
            if (skipd < 0) { const char *e = getenv("HP_D3D12_SKIP_DRAWS"); skipd = e && atoi(e); }
            if (skipd && &hp_d3d12_draw_fn && ((uint64_t)(uintptr_t)fn == hp_d3d12_draw_fn || (uint64_t)(uintptr_t)fn == hp_d3d12_draw_idx_fn))
                break;
            if (d3d12_frame_hooks(c, (uint64_t)(uintptr_t)fn)) break;
        }
        c->rax = ((ncall_t)(uintptr_t)fn)(A(0), A(1), A(2), A(3), A(4), A(5), A(6), A(7), A(8), A(9), A(10), A(11), A(12), A(13));
        ncall_stat((uint64_t)(uintptr_t)fn);
        d3d12_pso_capture(c, (uint64_t)(uintptr_t)fn);
        /* failing HRESULTs (0x8xxxxxxx in eax) from native COM: a few, with the function's offset
         * in its module (resolve with nm on the unstripped library) */
        if ((c->rax >> 31) == 1) {
            static int nbad;
            if (nbad < 40) {
                Dl_info di;
                nbad++;
                if (dladdr((void *)(uintptr_t)fn, &di) && di.dli_fbase)
                    w64_log("[ncall] %s+%#llx(%#llx, %#llx, %#llx) -> %#x", di.dli_sname ? di.dli_sname : "?",
                            (unsigned long long)((uintptr_t)fn - (uintptr_t)di.dli_fbase), (unsigned long long)A(0),
                            (unsigned long long)A(1), (unsigned long long)A(2), (unsigned)c->rax);
                if (A(1) > 0x10000 && !(A(1) & 3)) {
                    const uint32_t *d = (const uint32_t *)(uintptr_t)A(1);
                    w64_log("[ncall]   *arg1 = %#x %#x %#x %#x %#x %#x", d[0], d[1], d[2], d[3], d[4], d[5]);
                }
            }
        }
        /* W64_TRACE>=2: every forwarded native COM call (resolve fn with nm on the binary) */
        if (w64_trace >= 2)
            w64_log("[ncall] %#llx(%#llx, %#llx, %#llx, %#llx) -> %#llx", (unsigned long long)fn, (unsigned long long)A(0),
                    (unsigned long long)A(1), (unsigned long long)A(2), (unsigned long long)A(3), (unsigned long long)c->rax);
        break;
    }
    c->rsp += 8;
}

/* ---- d3d11.dll / dxgi.dll ---- */
static void D3D11CreateDevice_(CPU *c)
{
    /* (pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion,
     *  ppDevice, pFeatureLevel, ppImmediateContext) */
    if (AU(3) & 0x800u /* D3D11_CREATE_DEVICE_VIDEO_SUPPORT */) {
        if (AP(7)) *(void **)AP(7) = NULL;
        if (AP(9)) *(void **)AP(9) = NULL;
        w64_log("[d3d11] D3D11CreateDevice(flags=0x%x VIDEO_SUPPORT) -> DXGI_ERROR_UNSUPPORTED", AU(3));
        RET(0x887A0004u);
    }
    int32_t hr = hp_d3d11_create_device(AP(0), AU(1), AU(3), AP(4), AU(5), AU(6), (void **)AP(7), AP(8), (void **)AP(9));
    /* who creates devices (Unity creates more than one): stay strictly below TEB StackBase */
    extern __thread uint8_t *w64_teb;
    uint64_t stack_top = w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + 8) : (c->rsp + 0x200);
    uint64_t scan_end = c->rsp + 0x1000;
    if (stack_top > c->rsp && stack_top < scan_end) scan_end = stack_top;
    char who[256]; int n = 0, k = 0;
    who[0] = 0;
    for (uint64_t p = c->rsp; k < 8 && p + 8 <= scan_end; p += 8) {
        uint64_t v = rd64(p);
        w64_module_t *m = w64_module_by_va(v);
        if (m && v > m->base + 0x1000) { n += snprintf(who + n, sizeof who - (size_t)n, " %#llx", (unsigned long long)v); k++; }
    }
    w64_log("[d3d11] device created from%s", who);
    RET((uint32_t)hr);
}
static void D3D11CreateDeviceAndSwapChain_(CPU *c) { w64_log("[d3d11] D3D11CreateDeviceAndSwapChain not supported"); RET(0x80004001u); }
static void CreateDXGIFactory_(CPU *c) { RET((uint32_t)hp_dxgi_create_factory(0, AP(0), (void **)AP(1))); }
static void CreateDXGIFactory2_(CPU *c) { RET((uint32_t)hp_dxgi_create_factory(AU(0), AP(1), (void **)AP(2))); }
static void DXGIGetDebugInterface1_(CPU *c) { RET(0x80004002u); }      /* E_NOINTERFACE */
static void D3DPerf_(CPU *c) { RET(0); }

/* DXVK waitable objects as guest handles (gfx/dxvk/prepare.py) */
uint64_t w64_sem_create(int32_t initial, int32_t max);
void w64_sem_release(uint64_t h);
void *hp_dxvk_sem_create(uint32_t initial, uint32_t max)
{
    uint64_t h = w64_sem_create((int32_t)initial, (int32_t)max);
    w64_log("[dxgi] frame latency waitable object %#llx (initial %u)", (unsigned long long)h, initial);
    return (void *)(uintptr_t)h;
}
void hp_dxvk_sem_release(void *h) { w64_sem_release((uint64_t)(uintptr_t)h); }
void hp_dxvk_event_set(void *h) { w64_sem_release((uint64_t)(uintptr_t)h); }
void hp_dxvk_handle_close(void *h) { w64_handle_close((uint64_t)(uintptr_t)h); }
/* DXVK also writes every line to stderr itself; on Android that goes nowhere, so the runtime log
 * (logcat) gets warnings and errors. */
void hp_dxvk_log(int level, const char *line)
{
#ifdef __ANDROID__
    static int min = -1;
    if (min < 0) { const char *e = getenv("HP_DXVK_LOG"); min = e && *e ? atoi(e) : 3; }   /* 2 = info */
    if (level >= min) w64_log("[dxvk] %s", line);
#else
    (void)level; (void)line;
#endif
}

#if defined(W64_GAME_DS)
/* ---- d3d12.dll (vkd3d-proton) ---- */
static void D3D12CreateDevice_vk(CPU *c) { RET((uint32_t)hp_d3d12_create_device(AP(0), AU(1), AP(2), (void **)AP(3))); }
static void D3D12GetDebugInterface_vk(CPU *c) { if (A(1)) *(uint64_t *)AP(1) = 0; RET(0x80004002u); }
static void D3D12SerializeRootSignature_vk(CPU *c) { RET((uint32_t)hp_d3d12_serialize_root_signature(AP(0), AU(1), (void **)AP(2), (void **)AP(3))); }
static void D3D12SerializeVersionedRootSignature_vk(CPU *c) { RET((uint32_t)hp_d3d12_serialize_versioned_root_signature(AP(0), (void **)AP(1), (void **)AP(2))); }
static void D3D12CreateRootSignatureDeserializer_vk(CPU *c) { RET((uint32_t)hp_d3d12_create_root_signature_deserializer(AP(0), A(1), AP(2), (void **)AP(3))); }
static void D3D12CreateVersionedRootSignatureDeserializer_vk(CPU *c) { RET((uint32_t)hp_d3d12_create_versioned_root_signature_deserializer(AP(0), A(1), AP(2), (void **)AP(3))); }
static void D3D12EnableExperimentalFeatures_vk(CPU *c) { RET(0x80004002u); }
static const w64_export_t d3d12_exports[] = {
    { "d3d12.dll", "D3D12CreateDevice", D3D12CreateDevice_vk },
    { "d3d12.dll", "#101", D3D12CreateDevice_vk },
    { "d3d12.dll", "D3D12GetDebugInterface", D3D12GetDebugInterface_vk },
    { "d3d12.dll", "#102", D3D12GetDebugInterface_vk },
    { "d3d12.dll", "D3D12SerializeRootSignature", D3D12SerializeRootSignature_vk },
    { "d3d12.dll", "D3D12SerializeVersionedRootSignature", D3D12SerializeVersionedRootSignature_vk },
    { "d3d12.dll", "D3D12CreateRootSignatureDeserializer", D3D12CreateRootSignatureDeserializer_vk },
    { "d3d12.dll", "D3D12CreateVersionedRootSignatureDeserializer", D3D12CreateVersionedRootSignatureDeserializer_vk },
    { "d3d12.dll", "D3D12EnableExperimentalFeatures", D3D12EnableExperimentalFeatures_vk },
    { 0 }
};
/* Before win_more.c's stubs (constructor 102): w64_find() returns the first match. */
__attribute__((constructor(101))) static void d3d12_init(void) { w64_register(d3d12_exports); }
#endif

static const w64_export_t d3d_exports[] = {
    { "d3d11.dll", "D3D11CreateDevice", D3D11CreateDevice_ },
    { "d3d11.dll", "D3D11CreateDeviceAndSwapChain", D3D11CreateDeviceAndSwapChain_ },
    { "dxgi.dll", "CreateDXGIFactory", CreateDXGIFactory_ },
    { "dxgi.dll", "CreateDXGIFactory1", CreateDXGIFactory_ },
    { "dxgi.dll", "CreateDXGIFactory2", CreateDXGIFactory2_ },
    { "dxgi.dll", "DXGIGetDebugInterface1", DXGIGetDebugInterface1_ },
    { "d3d9.dll", "D3DPERF_BeginEvent", D3DPerf_ }, { "d3d9.dll", "D3DPERF_EndEvent", D3DPerf_ },
    { 0 }
};
__attribute__((constructor(102))) static void native_call_init(void) { w64_register(d3d_exports); }

/* DXVK (gfx/dxvk/prepare.py): what to do when the game changes render targets.
 *   0 = DXVK's own timer-driven implicit flush, 1 = end the render pass + full barrier,
 *   2 = a submission (Flush). Adreno drivers draw some passes wrongly when several render
 *   passes sharing attachments sit in one command buffer (see trackmania-port-android). */
int hp_rp_mode(void)
{
    static int m = -1;
    if (m < 0) {
        const char *e = getenv("HP_RP_MODE");
        m = e && *e ? atoi(e) : 0;
        w64_log("[d3d11] render-target change: %s", m == 2 ? "flush" : m == 1 ? "barrier" : "DXVK default");
    }
    return m;
}

const char *hp_userdir(void) { return w64_userdir; }
