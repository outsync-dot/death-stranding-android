/*
 * core.c - loader, dispatch, host-function registry, TEB/TLS, host->guest calls.
 */
#define _GNU_SOURCE
#include <sys/prctl.h>
#include "w64.h"
#include <dlfcn.h>
#include "game_profile.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

int64_t g_image_delta;
__thread uint8_t *w64_teb;
uint64_t w64_image_base, w64_image_size, w64_entry;
int w64_trace;
extern uint64_t es3_eh_image_base;

/* ------------------------------------------------------------------ logging */
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static FILE *g_logf;

void w64_log(const char *fmt, ...)
{
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_log_mu);
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_INFO, "WDRecomp", buf);
#endif
    fputs(buf, stderr);
    if (buf[0] && buf[strlen(buf) - 1] != '\n') fputc('\n', stderr);
    if (!g_logf) {
        const char *p = getenv("W64_LOGFILE");
        if (p && *p) g_logf = fopen(p, "a");
    }
    if (g_logf) { fputs(buf, g_logf); if (buf[0] && buf[strlen(buf) - 1] != '\n') fputc('\n', g_logf); fflush(g_logf); }
    pthread_mutex_unlock(&g_log_mu);
}

/* Return addresses on the guest stack, filtered to the image: an approximate
 * guest call chain (no frame pointers needed). */
void w64_backtrace(CPU *c)
{
    w64_boot_end("backtrace");
    if (!c) return;
    w64_log("  rip %#llx rsp %#llx rax %#llx rcx %#llx rdx %#llx r8 %#llx r9 %#llx",
            (unsigned long long)c->rip, (unsigned long long)c->rsp, (unsigned long long)c->rax,
            (unsigned long long)c->rcx, (unsigned long long)c->rdx, (unsigned long long)c->r8,
            (unsigned long long)c->r9);
    w64_log("  rsi %#llx rdi %#llx", (unsigned long long)c->rsi, (unsigned long long)c->rdi);
    uint64_t base = w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + TEB_STACK_BASE) : 0;
    int n = 0, max = getenv("W64_BT") ? atoi(getenv("W64_BT")) : 24;     /* W64_BT=<entries> for a longer trace */
    for (uint64_t p = c->rsp; p + 8 <= base && n < max && p < c->rsp + 0x20000; p += 8) {
        uint64_t v = rd64(p);
        if (w64_module_by_va(v) && v > w64_module_by_va(v)->base + 0x1000) {
            w64_log("  [rsp+%#llx] %#llx", (unsigned long long)(p - c->rsp), (unsigned long long)v);
            n++;
        }
    }
}

void w64_fatal(CPU *c, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    w64_log("FATAL: %s", buf);
    w64_backtrace(c);
    fflush(stderr);
    _exit(3);
}

static pthread_mutex_t g_todo_mu = PTHREAD_MUTEX_INITIALIZER;
void w64_todo(uint64_t va, const char *text)
{
    static uint64_t seen[8192];
    pthread_mutex_lock(&g_todo_mu);
    int dup = 0;
    uint32_t h = (uint32_t)((va * 0x9E3779B97F4A7C15ull) >> 51);
    for (uint32_t k = 0; k < 8192; k++, h = (h + 1) & 8191) {
        if (seen[h] == va) { dup = 1; break; }
        if (!seen[h]) { seen[h] = va; break; }
    }
    pthread_mutex_unlock(&g_todo_mu);
    if (!dup) w64_log("[todo] %#llx: %s", (unsigned long long)va, text);
    if (getenv("W64_TODO_FATAL")) w64_fatal(w64_cpu(), "untranslated instruction at %#llx", (unsigned long long)va);
}

/* ------------------------------------------------------------------ strings */
size_t w16len(const uint16_t *s) { size_t n = 0; if (s) while (s[n]) n++; return n; }

char *w16_to_utf8(const uint16_t *s, int len)
{
    if (!s) return strdup("");
    if (len < 0) len = (int)w16len(s);
    char *o = malloc((size_t)len * 3 + 1), *p = o;
    for (int i = 0; i < len; i++) {
        uint32_t u = s[i];
        if (u >= 0xD800 && u < 0xDC00 && i + 1 < len && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) {
            u = 0x10000 + ((u - 0xD800) << 10) + (s[i + 1] - 0xDC00); i++;
        }
        if (u < 0x80) *p++ = (char)u;
        else if (u < 0x800) { *p++ = (char)(0xC0 | (u >> 6)); *p++ = (char)(0x80 | (u & 63)); }
        else if (u < 0x10000) { *p++ = (char)(0xE0 | (u >> 12)); *p++ = (char)(0x80 | ((u >> 6) & 63)); *p++ = (char)(0x80 | (u & 63)); }
        else { *p++ = (char)(0xF0 | (u >> 18)); *p++ = (char)(0x80 | ((u >> 12) & 63)); *p++ = (char)(0x80 | ((u >> 6) & 63)); *p++ = (char)(0x80 | (u & 63)); }
    }
    *p = 0;
    return o;
}

/* writes at most cap units (incl. NUL when it fits); returns units needed incl. NUL */
int utf8_to_w16(const char *s, uint16_t *out, int cap)
{
    const unsigned char *p = (const unsigned char *)s;
    int n = 0;
    while (*p) {
        uint32_t u = *p++;
        if (u >= 0xF0 && p[0] && p[1] && p[2]) { u = ((u & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63); p += 3; }
        else if (u >= 0xE0 && p[0] && p[1]) { u = ((u & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
        else if (u >= 0xC0 && p[0]) { u = ((u & 31) << 6) | (p[0] & 63); p += 1; }
        if (u >= 0x10000) {
            u -= 0x10000;
            if (out && n < cap) out[n] = (uint16_t)(0xD800 + (u >> 10));
            n++;
            if (out && n < cap) out[n] = (uint16_t)(0xDC00 + (u & 0x3FF));
            n++;
        } else {
            if (out && n < cap) out[n] = (uint16_t)u;
            n++;
        }
    }
    if (out && n < cap) out[n] = 0;
    return n + 1;
}

uint16_t *utf8_to_w16_dup(const char *s)
{
    int n = utf8_to_w16(s, NULL, 0);
    uint16_t *o = malloc((size_t)n * 2);
    utf8_to_w16(s, o, n);
    return o;
}

uint64_t w64_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ------------------------------------------------------------------ registry */
#define REG_MAX 8192
static const w64_export_t *g_reg[REG_MAX];
static int g_nreg;

/* #9: only the traced PROCESS_ATTACH thread. Keep function identities,
 * never guest strings, and report only image-relative locations. */
enum { BOOT_HISTORY = 6 };
static __thread struct {
    const w64_module_t *module;
    w64_fn calls[BOOT_HISTORY];
    unsigned next, count;
    uint64_t offset, bytes;
    uint32_t prot;
    int have_protect;
} boot;

void w64_boot_begin(const w64_module_t *module)
{
    memset(&boot, 0, sizeof boot);
    boot.module = module;
}

static inline void boot_import(w64_fn fn)
{
    if (!boot.module) return;
    boot.calls[boot.next] = fn;
    boot.next = (boot.next + 1) % BOOT_HISTORY;
    if (boot.count < BOOT_HISTORY) boot.count++;
}

void w64_boot_protect(uint64_t addr, uint64_t size, uint32_t prot)
{
    if (!boot.module) return;
    boot.offset = addr - boot.module->base;
    boot.bytes = size;
    boot.prot = prot;
    boot.have_protect = 1;
}

void w64_boot_end(const char *result)
{
    const w64_module_t *m = boot.module;
    if (!m) return;
    boot.module = NULL;
    w64_log("[mod-start] %s entry_rva=%#llx imports=%u", result,
            (unsigned long long)(m->entry - m->base), boot.count);
    for (unsigned i = 0; i < boot.count; ++i) {
        w64_fn fn = boot.calls[(boot.next + BOOT_HISTORY - boot.count + i) % BOOT_HISTORY];
        const char *name = "unknown";
        for (int j = 0; fn && j < g_nreg; ++j) {
            if (g_reg[j]->fn == fn) { name = g_reg[j]->name; break; }
        }
        w64_log("[wd-start] import[%u]=%.64s", i, name);
    }
    if (boot.have_protect) {
        char where[32] = "outside-image";
        if (boot.offset < m->size)
            snprintf(where, sizeof where, "rva=%#llx", (unsigned long long)boot.offset);
        w64_log("[wd-start] VirtualProtect %s bytes=%llu prot=%#x", where,
                (unsigned long long)boot.bytes, boot.prot);
    }
}

void w64_register(const w64_export_t *tab)
{
    for (; tab->name; tab++) if (g_nreg < REG_MAX) g_reg[g_nreg++] = tab;
}
void w64_register_fallback(const w64_export_t *tab)
{
    for (; tab->name; tab++)
        if (g_nreg < REG_MAX && !w64_find(tab->dll, tab->name))
            g_reg[g_nreg++] = tab;
}

static int dll_eq(const char *a, const char *b)
{
    /* "KERNEL32.dll" == "kernel32" == "kernel32.DLL" */
    for (;; a++, b++) {
        char x = *a, y = *b;
        if (x == '.' ) x = 0;
        if (y == '.') y = 0;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
        if (!x) return 1;
    }
}

w64_fn w64_find(const char *dll, const char *name)
{
    for (int i = 0; i < g_nreg; i++)
        if (!strcmp(g_reg[i]->name, name) && (!dll || !g_reg[i]->dll || dll_eq(g_reg[i]->dll, dll)))
            return g_reg[i]->fn;
    if (dll && (!strncasecmp(dll, "api-ms-win-", 11) || !strncasecmp(dll, "ext-ms-win-", 11))) {
        for (int i = 0; i < g_nreg; i++)
            if (!strcmp(g_reg[i]->name, name) && g_reg[i]->dll && dll_eq(g_reg[i]->dll, "kernel32.dll"))
                return g_reg[i]->fn;
    }
    /* Alias legacy MSVC CRTs (MSVCR100/110/120/msvcrt) -> ucrtbase / vcruntime140 / api-ms-win-crt-* */
    if (dll && (!strncasecmp(dll, "msvcr", 5) || !strncasecmp(dll, "ucrtbase", 8) || !strncasecmp(dll, "vcruntime", 9))) {
        for (int i = 0; i < g_nreg; i++)
            if (!strcmp(g_reg[i]->name, name) && g_reg[i]->dll &&
                (!strncasecmp(g_reg[i]->dll, "api-ms-win-crt-", 15) ||
                 !strncasecmp(g_reg[i]->dll, "ucrtbase", 8) ||
                 !strncasecmp(g_reg[i]->dll, "vcruntime", 9) ||
                 !strncasecmp(g_reg[i]->dll, "msvcrt", 6)))
                return g_reg[i]->fn;
    }
    /* Alias legacy MSVC C++ CRTs (MSVCP100/110/120) -> MSVCP140 */
    if (dll && !strncasecmp(dll, "msvcp", 5)) {
        for (int i = 0; i < g_nreg; i++)
            if (!strcmp(g_reg[i]->name, name) && g_reg[i]->dll && !strncasecmp(g_reg[i]->dll, "msvcp", 5))
                return g_reg[i]->fn;
    }
    return NULL;
}

typedef struct { const char *name; w64_fn fn; } exp_pair_t;
static int cmp_exp_pair(const void *a, const void *b)
{
    return strcmp(((const exp_pair_t *)a)->name, ((const exp_pair_t *)b)->name);
}

int w64_list_exports(const char *dll, const char **names_out, w64_fn *fns_out, int cap)
{
    if (!dll || cap <= 0) return 0;
    exp_pair_t *tmp = malloc((size_t)g_nreg * sizeof *tmp);
    if (!tmp) return 0;
    int n = 0;
    int is_crt = (!strncasecmp(dll, "msvcr", 5) || !strncasecmp(dll, "ucrtbase", 8) || !strncasecmp(dll, "vcruntime", 9));
    int is_cpp = !strncasecmp(dll, "msvcp", 5);
    int is_kbase = dll_eq(dll, "kernelbase.dll");
    for (int i = 0; i < g_nreg; i++) {
        const char *d = g_reg[i]->dll;
        if (!d) continue;
        int match = dll_eq(d, dll);
        if (!match && is_kbase && (dll_eq(d, "kernel32.dll") || dll_eq(d, "advapi32.dll"))) match = 1;
        if (!match && is_crt && (!strncasecmp(d, "api-ms-win-crt-", 15) || !strncasecmp(d, "ucrtbase", 8) ||
                                 !strncasecmp(d, "vcruntime", 9) || !strncasecmp(d, "msvcrt", 6))) match = 1;
        if (!match && is_cpp && !strncasecmp(d, "msvcp", 5)) match = 1;
        if (!match) continue;
        tmp[n].name = g_reg[i]->name;
        tmp[n].fn = g_reg[i]->fn;
        n++;
    }
    qsort(tmp, (size_t)n, sizeof *tmp, cmp_exp_pair);
    int out = 0;
    for (int i = 0; i < n && out < cap; i++) {
        if (out > 0 && !strcmp(tmp[i].name, names_out[out - 1])) continue;
        names_out[out] = tmp[i].name;
        fns_out[out] = tmp[i].fn;
        out++;
    }
    free(tmp);
    return out;
}

typedef struct { w64_fn fn; const char *dll, *name; } slot_t;
static slot_t g_slots[W64_SENT_SLOTS];
static uint32_t g_nslots;
static pthread_mutex_t g_slot_mu = PTHREAD_MUTEX_INITIALIZER;

static void unimpl_import(CPU *c);

uint64_t w64_hostfn(const char *name, w64_fn fn)
{
    pthread_mutex_lock(&g_slot_mu);
    for (uint32_t i = 0; i < g_nslots; i++)
        if (g_slots[i].fn == fn && g_slots[i].name == name) { pthread_mutex_unlock(&g_slot_mu); return HLE_SENTINEL(i); }
    if (g_nslots >= W64_SENT_SLOTS) { pthread_mutex_unlock(&g_slot_mu); w64_fatal(NULL, "out of host-function slots"); }
    uint32_t i = g_nslots++;
    g_slots[i].fn = fn; g_slots[i].name = name; g_slots[i].dll = "host";
    pthread_mutex_unlock(&g_slot_mu);
    return HLE_SENTINEL(i);
}

/* An IAT slot of a lifted module that goes to the host: its own sentinel, named after the import
 * (fn NULL when the runtime does not implement it). */
uint32_t w64_import_slot(const char *dll, const char *name)
{
    pthread_mutex_lock(&g_slot_mu);
    if (g_nslots >= W64_SENT_SLOTS) { pthread_mutex_unlock(&g_slot_mu); w64_fatal(NULL, "out of host-function slots"); }
    uint32_t i = g_nslots++;
    g_slots[i].fn = w64_find(dll, name); g_slots[i].name = name; g_slots[i].dll = dll;
    pthread_mutex_unlock(&g_slot_mu);
    {   /* W64_IMPORT_LOG=1: which host function each import is bound to (offset in its library:
         * resolve with nm, to find imports that only reach a stub) */
        static int il = -1;
        if (il < 0) il = getenv("W64_IMPORT_LOG") != NULL;
        if (il) {
            Dl_info di;
            uint64_t off = 0;
            if (g_slots[i].fn && dladdr((void *)g_slots[i].fn, &di) && di.dli_fbase) off = (uint64_t)((uintptr_t)g_slots[i].fn - (uintptr_t)di.dli_fbase);
            w64_log("[imp] %s!%s -> %#llx", dll ? dll : "?", name ? name : "?", (unsigned long long)off);
        }
    }
    return i;
}

uint64_t w64_hostfn_named(const char *dll, const char *name)
{
    w64_fn f = w64_find(dll, name);
    if (!f) return 0;
    pthread_mutex_lock(&g_slot_mu);
    for (uint32_t i = 0; i < g_nslots; i++)
        if (g_slots[i].fn == f && g_slots[i].name && !strcmp(g_slots[i].name, name)) { pthread_mutex_unlock(&g_slot_mu); return HLE_SENTINEL(i); }
    pthread_mutex_unlock(&g_slot_mu);
    char *nm = strdup(name);
    return w64_hostfn(nm, f);
}

const char *w64_hostfn_name(uint64_t va)
{
    if (!W64_IS_SENTINEL(va)) return NULL;
    uint64_t i = (va - HLE_BASE) / HLE_STRIDE;
    return i < g_nslots ? g_slots[i].name : NULL;
}

static __thread uint64_t t_cur_slot;
/* thread registry for the watchdog (W64_WATCH=<seconds>) */
typedef struct { CPU *c; uint8_t *teb; volatile int64_t slot; uint64_t tid; volatile int suspend, parked;
                 pthread_t th; volatile uintptr_t hostpc; /* prof2: guest pc for FEX code, else host pc */ } treg_t;
static treg_t g_threads[256];
static int g_nthreads, g_live_threads;
static __thread treg_t *t_reg;
const char *w64_current_hostfn(void) { return g_slots[t_cur_slot].name ? g_slots[t_cur_slot].name : "?"; }
/* Not implemented: by default log it (once per import) and return 0 like a failed call, so a
 * bring-up run shows every missing function it reaches; W64_HARD_IMPORTS=1 stops instead. */
static void unimpl_import(CPU *c)
{
    slot_t *s = &g_slots[t_cur_slot];
    static int hard = -1;
    if (hard < 0) hard = getenv("W64_HARD_IMPORTS") != NULL;
    if (hard) w64_fatal(c, "unimplemented import %s!%s", s->dll ? s->dll : "?", s->name ? s->name : "?");
    static uint8_t seen[W64_SENT_SLOTS];
    if (!seen[t_cur_slot]) { seen[t_cur_slot] = 1; w64_log("[missing] %s!%s", s->dll ? s->dll : "?", s->name ? s->name : "?"); }
    c->rax = 0;
    c->rip = pop64(c);
}

/* ------------------------------------------------------------------ dispatch */
#define HT_BITS 20                     /* ~210k lifted functions over all modules */
#define HT_SIZE (1u << HT_BITS)
static struct { uint64_t va; void (*fn)(CPU *); } *g_ht;

static inline uint32_t ht_hash(uint64_t va) { return (uint32_t)((va * 0x9E3779B97F4A7C15ull) >> (64 - HT_BITS)); }

/* Host replacements for guest functions (runtime/src/hle_libs.c). The address must also be
 * listed in config/keep_dispatch.txt so callers go through dispatch(). */
typedef struct { uint64_t va; w64_fn fn; const char *name; } override_t;
static override_t g_ovr[64];
static int g_novr;
void w64_add_override(uint64_t va, w64_fn fn, const char *name)
{
    if (g_novr < 64) { g_ovr[g_novr].va = va; g_ovr[g_novr].fn = fn; g_ovr[g_novr].name = name; g_novr++; }
}

static void ht_build(void)
{
    g_ht = calloc(HT_SIZE, sizeof *g_ht);
    for (int m = 0; m < w64_nmodspecs; m++) {
        const recomp_entry_t *t = w64_modspecs[m].disp;
        for (uint32_t i = 0; i < *w64_modspecs[m].ndisp; i++) {
            uint32_t h = ht_hash(t[i].va);
            while (g_ht[h].va) h = (h + 1) & (HT_SIZE - 1);
            g_ht[h].va = t[i].va;
            g_ht[h].fn = t[i].fn;
        }
    }
    int off = getenv("W64_NO_OVERRIDES") != NULL;
    for (int k = 0; k < g_novr && !off; k++) {
        uint32_t h = ht_hash(g_ovr[k].va);
        while (g_ht[h].va && g_ht[h].va != g_ovr[k].va) h = (h + 1) & (HT_SIZE - 1);
        g_ht[h].va = g_ovr[k].va;
        g_ht[h].fn = g_ovr[k].fn;
        w64_log("[ovr] %#llx -> host %s", (unsigned long long)g_ovr[k].va, g_ovr[k].name);
    }
}

static void (*ht_lookup(uint64_t va))(CPU *)
{
    uint32_t h = ht_hash(va);
    while (g_ht[h].va) {
        if (g_ht[h].va == va) return g_ht[h].fn;
        h = (h + 1) & (HT_SIZE - 1);
    }
    return NULL;
}

/* W64_GLSTAT=1: calls per import/host function, reported per frame from SDL_GL_SwapWindow */
static uint32_t *g_slot_calls;
static int g_slot_stat = -1;
void w64_slotstat_report(uint64_t frames)
{
    if (!g_slot_calls || !frames) return;
    int top[64] = { 0 }; uint32_t topn[64] = { 0 };
    for (int i = 0; i < (int)W64_SENT_SLOTS; i++) {
        uint32_t n = g_slot_calls[i];
        if (!n) continue;
        for (int k = 0; k < 64; k++)
            if (n > topn[k]) {
                memmove(&top[k + 1], &top[k], (63 - k) * sizeof top[0]); memmove(&topn[k + 1], &topn[k], (63 - k) * sizeof topn[0]);
                top[k] = i; topn[k] = n; break;
            }
    }
    char buf[4096]; size_t o = 0;
    for (int k = 0; k < 64 && topn[k]; k++)
        o += (size_t)snprintf(buf + o, sizeof buf - o, " %s=%u", g_slots[top[k]].name ? g_slots[top[k]].name : "?", topn[k]);
    w64_log("[glstat] calls:%s", buf);
    memset(g_slot_calls, 0, W64_SENT_SLOTS * sizeof *g_slot_calls);
}

/* Count every import call for `sec` seconds and log the busiest (live switch in zzz_ds_compat.c). */
void w64_slot_census(int sec)
{
    if (!g_slot_calls) g_slot_calls = calloc(W64_SENT_SLOTS, sizeof *g_slot_calls);
    if (!g_slot_calls) return;
    memset(g_slot_calls, 0, W64_SENT_SLOTS * sizeof *g_slot_calls);
    __atomic_store_n(&g_slot_stat, 1, __ATOMIC_RELEASE);
    sleep((unsigned)sec);
    __atomic_store_n(&g_slot_stat, 0, __ATOMIC_RELEASE);
    w64_log("[glstat] import calls in %d s:", sec);
    w64_slotstat_report(1);
}

/* ---- cooperative SuspendThread (the IL2CPP Boehm GC stops the world with it) ----
 * Lifted code keeps registers in host locals between calls, so another thread's guest state is
 * only exact at a call into the runtime. A suspended thread therefore stops at its next import
 * call (before or after it); a thread that is inside an import already counts as stopped. */
static pthread_mutex_t g_susp_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_susp_cv = PTHREAD_COND_INITIALIZER;
static void w64_park(void)
{
    pthread_mutex_lock(&g_susp_mu);
    t_reg->parked = 1;
    pthread_cond_broadcast(&g_susp_cv);
    while (t_reg->suspend) pthread_cond_wait(&g_susp_cv, &g_susp_mu);
    t_reg->parked = 0;
    pthread_mutex_unlock(&g_susp_mu);
}
static treg_t *treg_of(uint64_t tid)
{
    for (int i = 0; i < g_nthreads; i++) if (g_threads[i].c && g_threads[i].tid == tid) return &g_threads[i];
    return NULL;
}
extern void hp_stutter_add_susp(uint64_t us) __attribute__((weak));
int w64_thread_suspend(uint64_t tid)            /* previous suspend count, -1 if unknown */
{
    treg_t *t = treg_of(tid);
    if (!t) return -1;
    if (t == t_reg) { w64_log("[thread] SuspendThread on itself ignored"); return 0; }
    pthread_mutex_lock(&g_susp_mu);
    int prev = t->suspend++;
    uint64_t t0 = w64_now_ns(), warned = 0;
    while (!t->parked && t->slot < 0 && t->c) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 2000000;
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&g_susp_cv, &g_susp_mu, &ts);
        if (!warned && w64_now_ns() - t0 > 2000000000ull) {
            warned = 1;
            w64_log("[thread] SuspendThread(%#llx): still running guest code at %#llx after 2 s",
                    (unsigned long long)tid, (unsigned long long)t->c->rip);
        }
    }
    if (hp_stutter_add_susp) hp_stutter_add_susp((w64_now_ns() - t0) / 1000ull);
    pthread_mutex_unlock(&g_susp_mu);
    return prev;
}
int w64_thread_resume(uint64_t tid)
{
    treg_t *t = treg_of(tid);
    if (!t) return -1;
    pthread_mutex_lock(&g_susp_mu);
    int prev = t->suspend;
    if (t->suspend > 0) t->suspend--;
    pthread_cond_broadcast(&g_susp_cv);
    pthread_mutex_unlock(&g_susp_mu);
    return prev;
}
CPU *w64_thread_cpu(uint64_t tid) { treg_t *t = treg_of(tid); return t ? t->c : NULL; }

void dispatch(CPU *c, uint64_t target)
{
    /* Export stubs of the synthetic system DLLs: neither an import sentinel nor our own code, so the
     * walk over all of them (it was ~5% of all CPU time) is only needed for what is left. */
    if (!W64_IS_SENTINEL(target) && !w64_native_code(target)) {
        uint64_t synth = w64_synth_trampoline_sentinel(target);
        if (synth) target = synth;
    }
    uint64_t k = target - HLE_BASE;
    if (k < (uint64_t)W64_SENT_SLOTS * HLE_STRIDE) {
        uint64_t i = k / HLE_STRIDE;
        slot_t *s = &g_slots[i];
        if (g_slot_stat) {
            if (g_slot_stat < 0) { g_slot_stat = getenv("W64_GLSTAT") != NULL; if (g_slot_stat) g_slot_calls = calloc(W64_SENT_SLOTS, sizeof *g_slot_calls); }
            if (g_slot_calls) __atomic_fetch_add(&g_slot_calls[i], 1, __ATOMIC_RELAXED);
        }
        boot_import(s->fn);
        if (w64_trace) w64_log("[imp] %s", s->name);
        {   /* W64_MODTRACE=<module>: log the imports that module's code calls (first 600) */
            static const char *mt = (const char *)1;
            static int nmt;
            if (mt == (const char *)1) mt = getenv("W64_MODTRACE");
            if (mt && nmt < 600) {
                uint64_t ra = rd64(c->rsp);
                w64_module_t *m = w64_module_by_va(ra);
                if (m && m->spec && m->spec->name && !strncmp(m->spec->name, mt, strlen(mt))) {
                    nmt++;
                    w64_log("[modtrace] %s from +%#llx (rcx %#llx rdx %#llx)", s->name ? s->name : "?", (unsigned long long)(ra - m->base),
                            (unsigned long long)c->rcx, (unsigned long long)c->rdx);
                }
            }
        }
        t_cur_slot = i;
        if (!s->fn) { unimpl_import(c); return; }
        if (t_reg) {
            int64_t sv = t_reg->slot;
            if (t_reg->suspend) w64_park();
            t_reg->slot = (int64_t)i; s->fn(c); t_reg->slot = sv;
            if (t_reg->suspend) w64_park();
        } else s->fn(c);
        return;
    }
    /* Fast path for native COM methods (DXVK D3D11/DXGI): host code never overlaps
     * guest PE VAs, so check before probing the 16 MB guest function hash table. */
    if (w64_native_code(target)) {
        static uint32_t ncslot = (uint32_t)-1;
        if (ncslot == (uint32_t)-1) ncslot = w64_import_slot("native", "COM method");
        t_cur_slot = ncslot;
        if (t_reg) {
            int64_t sv = t_reg->slot;
            if (t_reg->suspend) w64_park();
            t_reg->slot = (int64_t)ncslot; w64_native_call(c, target); t_reg->slot = sv;
            if (t_reg->suspend) w64_park();
        } else w64_native_call(c, target);
        return;
    }
    void (*fn)(CPU *) = ht_lookup(target);
    if (fn) { fn(c); return; }
    /* An import/dynapi thunk (`jmp [rip+disp]`) that is only ever used through
     * its address never made it into the catalog: follow the pointer. */
    w64_module_t *tm = w64_module_by_va(target);
    if (tm && target + 7 < tm->base + tm->size) {
        const uint8_t *b = (const uint8_t *)(uintptr_t)target;
        int rex = b[0] == 0x48;
        if (b[rex] == 0xFF && b[rex + 1] == 0x25) {
            int32_t disp;
            memcpy(&disp, b + rex + 2, 4);
            uint64_t slot = target + (uint64_t)(rex + 6) + (uint64_t)(int64_t)disp;
            dispatch(c, rd64(slot));
            return;
        }
    }
#ifdef W64_LAZY_JIT
    extern int w64_jit_dispatch(CPU *c, uint64_t target);
    if (tm && w64_jit_dispatch(c, target)) return;
#endif
    if (target == 0) w64_fatal(c, "call to NULL");
    w64_fatal(c, "dispatch to unknown guest address %#llx", (unsigned long long)target);
}

void dispatch_jmp(CPU *c, uint64_t target) { dispatch(c, target); }

/* eh64.c bookkeeping: the shadow call-stack depth is not tracked here. */
int  es3_cs_depth_get(void) { return 0; }
void es3_cs_depth_set(int d) { (void)d; }

/* ------------------------------------------------------------------ handles */
typedef struct { int type; void *obj; } hent_t;
#define HMAX 65536
static hent_t g_handles[HMAX];
static pthread_mutex_t g_h_mu = PTHREAD_MUTEX_INITIALIZER;

uint64_t w64_handle_new(int type, void *obj)
{
    pthread_mutex_lock(&g_h_mu);
    for (int i = 16; i < HMAX; i++)
        if (g_handles[i].type == H_FREE) {
            g_handles[i].type = type; g_handles[i].obj = obj;
            pthread_mutex_unlock(&g_h_mu);
            return (uint64_t)i * 4;
        }
    pthread_mutex_unlock(&g_h_mu);
    return 0;
}

static int h_index(uint64_t h) { return (h & 3) || h / 4 >= HMAX ? -1 : (int)(h / 4); }

void *w64_handle_get(uint64_t h, int type)
{
    int i = h_index(h);
    if (i < 0 || g_handles[i].type == H_FREE) return NULL;
    if (type && g_handles[i].type != type) return NULL;
    return g_handles[i].obj;
}

int w64_handle_type(uint64_t h) { int i = h_index(h); return i < 0 ? H_FREE : g_handles[i].type; }

void w64_handle_close(uint64_t h)
{
    int i = h_index(h);
    if (i < 0) return;
    pthread_mutex_lock(&g_h_mu);
    g_handles[i].type = H_FREE; g_handles[i].obj = NULL;
    pthread_mutex_unlock(&g_h_mu);
}

/* ------------------------------------------------------------------ TEB / TLS */
static uint8_t *g_peb;
static __thread CPU *t_cpu;
static atomic_uint g_next_tid = 0x1000;
__thread uint64_t w64_preset_tid;
uint64_t w64_alloc_tid(void) { return atomic_fetch_add(&g_next_tid, 4); }

void w64_set_last_error(uint32_t e) { if (w64_teb) memcpy(w64_teb + TEB_LAST_ERROR, &e, 4); }
uint32_t w64_get_last_error(void) { uint32_t e = 0; if (w64_teb) memcpy(&e, w64_teb + TEB_LAST_ERROR, 4); return e; }


/* Guest stack + TEB + implicit TLS block for the calling host thread. */
void w64_thread_attach(CPU *c)
{
    size_t stack_sz = 16u << 20;
    uint8_t *stk = mmap(NULL, stack_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (stk == MAP_FAILED) w64_fatal(NULL, "guest stack mmap failed");
    uint8_t *teb = calloc(1, TEB_SIZE);
    uint64_t hi = (uint64_t)(uintptr_t)(stk + stack_sz), lo = (uint64_t)(uintptr_t)stk;
    memcpy(teb + TEB_STACK_BASE, &hi, 8);
    memcpy(teb + TEB_STACK_LIMIT, &lo, 8);
    uint64_t self = (uint64_t)(uintptr_t)teb, peb = (uint64_t)(uintptr_t)g_peb;
    memcpy(teb + TEB_SELF, &self, 8);
    memcpy(teb + TEB_PEB, &peb, 8);
    uint64_t pid = 0x100, tid = w64_preset_tid ? w64_preset_tid : atomic_fetch_add(&g_next_tid, 4);
    memcpy(teb + TEB_PID, &pid, 8);
    memcpy(teb + TEB_TID, &tid, 8);
    { uint64_t ap = w64_tls_array_new(); memcpy(teb + TEB_TLS_PTR, &ap, 8); }
    w64_teb = teb;
    memset(c, 0, sizeof *c);
    c->rsp = hi - 0x100;
    c->mxcsr = 0x1F80;
    t_cpu = c;
    pthread_mutex_lock(&g_slot_mu);
    t_reg = NULL;
    for (int i = 0; i < g_nthreads && !t_reg; i++) if (!g_threads[i].c) t_reg = &g_threads[i];   /* entry of an exited thread */
    if (!t_reg && g_nthreads < 256) t_reg = &g_threads[g_nthreads++];
    if (t_reg) { t_reg->c = c; t_reg->teb = teb; t_reg->slot = -1; t_reg->tid = tid; t_reg->th = pthread_self(); t_reg->hostpc = 0; }
    g_live_threads++;
    pthread_mutex_unlock(&g_slot_mu);
}

CPU *w64_cpu(void)
{
    if (!t_cpu) {
        CPU *c = calloc(1, sizeof(CPU));
        w64_thread_attach(c);
        w64_modules_thread_attach(c);       /* TLS callbacks + DllMain(DLL_THREAD_ATTACH) */
    }
    return t_cpu;
}

/* Undo w64_thread_attach when a guest thread ends (CreateThread / thread pool work): guest stack,
 * TEB (+ TLS expansion slots), implicit TLS block and the CPU struct. The game starts short-lived
 * threads all the time; keeping them would grow memory for as long as the game runs. */
void w64_thread_detach(void)
{
    CPU *c = t_cpu;
    uint8_t *teb = w64_teb;
    if (!c || !teb) return;
    pthread_mutex_lock(&g_slot_mu);
    if (t_reg) { t_reg->c = NULL; t_reg->teb = NULL; t_reg->slot = -1; t_reg->tid = 0; }
    g_live_threads--;
    pthread_mutex_unlock(&g_slot_mu);
    t_reg = NULL;
    uint64_t hi, lo, tlsp, ex;
    memcpy(&hi, teb + TEB_STACK_BASE, 8);
    memcpy(&lo, teb + TEB_STACK_LIMIT, 8);
    memcpy(&tlsp, teb + TEB_TLS_PTR, 8);
    memcpy(&ex, teb + TEB_TLS_EXP, 8);
    w64_tls_array_free(tlsp);
    if (ex) free((void *)(uintptr_t)ex);
    w64_teb = NULL;
    t_cpu = NULL;
    munmap((void *)(uintptr_t)lo, (size_t)(hi - lo));
    free(teb);
    free(c);
}

uint64_t w64_thread_id(void) { return w64_teb ? rd64((uint64_t)(uintptr_t)w64_teb + TEB_TID) : 0; }

/* ------------------------------------------------------------------ host -> guest */
#define W64_RET_MAGIC 0x00000000E5E2FFF0ull

uint64_t w64_callv(CPU *c, uint64_t fn, int n, const uint64_t *args, unsigned float_mask)
{
    uint64_t save_rsp = c->rsp, save_rip = c->rip;
    uint64_t sp = (c->rsp - 0x40) & ~15ull;
    int nst = n > 4 ? n - 4 : 0;
    sp -= (uint64_t)(0x20 + 8 * nst);
    sp &= ~15ull;
    for (int k = 0; k < nst; k++) wr64(sp + 0x20 + 8 * (uint64_t)k, args[4 + k]);
    uint64_t *r[4] = { &c->rcx, &c->rdx, &c->r8, &c->r9 };
    for (int k = 0; k < n && k < 4; k++) {
        *r[k] = args[k];
        if (float_mask & (1u << k)) { c->xmm[k].u64[0] = args[k]; c->xmm[k].u64[1] = 0; }
    }
    c->rsp = sp;
    push64(c, W64_RET_MAGIC);
    dispatch(c, fn);
    if (c->rsp != sp)
        w64_log("[call] %#llx returned with rsp off by %lld", (unsigned long long)fn, (long long)(c->rsp - sp));
    c->rsp = save_rsp;
    c->rip = save_rip;
    return c->rax;
}

uint64_t w64_call(CPU *c, uint64_t fn, int n, ...)
{
    uint64_t a[16] = { 0 };
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n && i < 16; i++) a[i] = va_arg(ap, uint64_t);
    va_end(ap);
    return w64_callv(c, fn, n, a, 0);
}

/* ------------------------------------------------------------------ loader */
static uint32_t u32at(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t u16at(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint64_t u64at(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

int w64_load(const char *gamedir)
{
    /* Reserve W64_RET_MAGIC (0xE5E2FFF0) + sentinel range as readable non-hooked stub bytes so
     * anti-breakpoint / anti-hook checks reading IAT targets or caller return addresses don't fault. */
    uint64_t sres_base = (HLE_BASE - 0x10000ull) & ~0xFFFFull;
    size_t sres_sz = (size_t)W64_SENT_SLOTS * HLE_STRIDE + 0x20000;
    void *sres = mmap((void *)(uintptr_t)sres_base, sres_sz,
                      PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (sres == MAP_FAILED) {
        w64_log("warning: could not reserve the sentinel range (%s)", strerror(errno));
    } else {
        static const uint8_t stub8[8] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0xC3, 0x90, 0x90 };
        uint8_t *p = (uint8_t *)sres;
        for (size_t off = 0; off < sres_sz; off += 8) memcpy(p + off, stub8, 8);
        mprotect(sres, sres_sz, PROT_READ);
    }
    { void w64_fonts_init(void); w64_fonts_init(); }
    { char td[1200]; snprintf(td, sizeof td, "%s/C", w64_userdir); mkdir(td, 0777); snprintf(td, sizeof td, "%s/C/Temp", w64_userdir); mkdir(td, 0777); }
    { void w64_memreport_start(void); w64_memreport_start(); }
    if (w64_modules_init(gamedir)) return -1;
    w64_module_t *exe = &g_mods[0];
    uint64_t base = exe->base;
    w64_image_base = base;
    w64_image_size = exe->size;
    w64_entry = exe->entry;
    es3_eh_image_base = base;
    { extern void w64_game_post_load(void) __attribute__((weak)); if (w64_game_post_load) w64_game_post_load(); }
    g_image_delta = 0;

    /* PEB: the fields the static CRT and common library code read directly */
    g_peb = calloc(1, 0x1000);
    memcpy(g_peb + 0x10, &base, 8);          /* ImageBaseAddress */
    {
        uint8_t *pp = calloc(1, 0x800);      /* RTL_USER_PROCESS_PARAMETERS */
        uint32_t ml = 0x800;
        memcpy(pp, &ml, 4); memcpy(pp + 4, &ml, 4);
        static uint16_t img[] = W64_GAME_IMG_W, cmd[] = W64_GAME_CMD_W, cwd[] = W64_GAME_CWD_W;
        uint16_t l;
        uint64_t q;
        l = (uint16_t)(sizeof img - 2); memcpy(pp + 0x60, &l, 2); l += 2; memcpy(pp + 0x62, &l, 2); q = (uint64_t)(uintptr_t)img; memcpy(pp + 0x68, &q, 8);
        l = (uint16_t)(sizeof cmd - 2); memcpy(pp + 0x70, &l, 2); l += 2; memcpy(pp + 0x72, &l, 2); q = (uint64_t)(uintptr_t)cmd; memcpy(pp + 0x78, &q, 8);
        l = (uint16_t)(sizeof cwd - 2); memcpy(pp + 0x38, &l, 2); l += 2; memcpy(pp + 0x3A, &l, 2); q = (uint64_t)(uintptr_t)cwd; memcpy(pp + 0x40, &q, 8);
        q = (uint64_t)(uintptr_t)pp; memcpy(g_peb + 0x20, &q, 8);
        uint8_t *ldr = calloc(1, 0x100);     /* PEB_LDR_DATA with empty module lists */
        uint32_t len = 0x58, init = 1;
        memcpy(ldr, &len, 4); memcpy(ldr + 4, &init, 4);
        for (int k = 0; k < 3; k++) { q = (uint64_t)(uintptr_t)(ldr + 0x10 + 16 * k); memcpy(ldr + 0x10 + 16 * k, &q, 8); memcpy(ldr + 0x18 + 16 * k, &q, 8); }
        q = (uint64_t)(uintptr_t)ldr; memcpy(g_peb + 0x18, &q, 8);
        q = 0x150000ull; memcpy(g_peb + 0x30, &q, 8);   /* ProcessHeap */
        uint32_t v;
        v = 10; memcpy(g_peb + 0x118, &v, 4);           /* OSMajorVersion */
        v = 0; memcpy(g_peb + 0x11C, &v, 4);
        uint16_t b = 19045; memcpy(g_peb + 0x120, &b, 2);
        v = 2; memcpy(g_peb + 0x124, &v, 4);            /* OSPlatformId */
        v = 8; memcpy(g_peb + 0xB8, &v, 4);             /* NumberOfProcessors */
    }
    ht_build();
#ifdef W64_LAZY_JIT
    { extern int w64_jit_setup(const char *userdir); if (w64_jit_setup(w64_userdir)) return -1; }
#endif
    return 0;
}

static void *watchdog(void *arg)
{
    int secs = (int)(intptr_t)arg;
    for (;;) {
        sleep((unsigned)secs);
        { void w64_live_dump(void); if (getenv("W64_ALLOCLOG")) w64_live_dump(); }
        pthread_mutex_lock(&g_slot_mu);
#ifdef W64_LAZY_JIT
        {
            extern void w64_jit_stats(uint64_t *compiled_out, uint64_t *cached_out);
            extern unsigned long hp_present_count(void);
            uint64_t jc = 0, jh = 0;
            w64_jit_stats(&jc, &jh);
            w64_log("[watch] ---- %d threads | jit compiled=%llu cached=%llu | presents=%lu ----",
                    g_live_threads, (unsigned long long)jc, (unsigned long long)jh, hp_present_count());
        }
#else
        w64_log("[watch] ---- %d threads ----", g_live_threads);
#endif
        if (g_slot_calls) w64_slotstat_report(1);
        for (int i = 0; i < g_nthreads; i++) {
            treg_t *t = &g_threads[i];
            CPU *c = t->c;
            if (!c) continue;
            char buf[512];
            size_t o = 0;
            uint64_t base = rd64((uint64_t)(uintptr_t)t->teb + TEB_STACK_BASE);
            int n = 0;
            for (uint64_t p = c->rsp; p + 8 <= base && n < 8 && p < c->rsp + 0x4000; p += 8) {
                uint64_t v = rd64(p);
                if (w64_module_by_va(v) && v > w64_module_by_va(v)->base + 0x1000) {
                    o += (size_t)snprintf(buf + o, sizeof buf - o, " %llx", (unsigned long long)v); n++;
                }
            }
            buf[o] = 0;
            const char *nm = t->slot >= 0 ? (g_slots[t->slot].name ? g_slots[t->slot].name : "?") : "-";
            char wd[160] = "";
            if (!strcmp(nm, "WaitForSingleObject") || !strcmp(nm, "WaitForSingleObjectEx")) {
                void w64_wobj_desc(uint64_t h, char *b, size_t n);
                w64_wobj_desc(c->rcx, wd, sizeof wd);
            } else if (!strcmp(nm, "WaitForMultipleObjects") || !strcmp(nm, "WaitForMultipleObjectsEx")) {
                void w64_wobj_desc(uint64_t h, char *b, size_t n);
                uint32_t cnt = (uint32_t)c->rcx;
                size_t wo = (size_t)snprintf(wd, sizeof wd, "%u handles, all=%d: ", cnt, (int)(uint32_t)c->r8);
                if (cnt && cnt < 64 && c->rdx) w64_wobj_desc(rd64(c->rdx), wd + wo, sizeof wd - wo);
            }
            w64_log("[watch] tid %#llx rip %#llx in %s |%s%s%s", (unsigned long long)t->tid, (unsigned long long)c->rip,
                    nm, buf, wd[0] ? " || " : "", wd);
        }
        pthread_mutex_unlock(&g_slot_mu);
    }
    return NULL;
}

/* ---- sampling profiler (W64_PROF=1): guest rip of every thread at ~1 kHz ---- */
static uint64_t func_of(uint64_t rip)
{
    for (int m = 0; m < w64_nmodspecs; m++) {
        const recomp_entry_t *t = w64_modspecs[m].disp;
        int n = (int)*w64_modspecs[m].ndisp;
        if (!n || rip < t[0].va || rip > t[n - 1].va + 0x100000) continue;
        int lo = 0, hi = n - 1, best = -1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (t[mid].va <= rip) { best = mid; lo = mid + 1; } else hi = mid - 1;
        }
        if (best >= 0) return t[best].va;
    }
    return 0;
}
#define PROF_N 8192
static struct { uint64_t va; uint64_t n; } g_prof[PROF_N];
static void prof_add(uint64_t f)
{
    uint32_t h = (uint32_t)((f * 0x9E3779B97F4A7C15ull) >> 51) & (PROF_N - 1);
    for (int k = 0; k < PROF_N; k++, h = (h + 1) & (PROF_N - 1)) {
        if (g_prof[h].va == f) { g_prof[h].n++; return; }
        if (!g_prof[h].va) { g_prof[h].va = f; g_prof[h].n = 1; return; }
    }
}
/* W64_PROF=2: per-thread host-PC sampling. Every ms each guest thread that is not inside an
 * import gets SIGURG; the handler stores the ARM pc it interrupted. PCs are bucketed per thread
 * (64-byte granular) and, every 20 s, the hottest buckets are resolved to guest function + offset
 * (JIT code) or to a runtime symbol (dladdr) - so "which thread is the bottleneck and where". */
#include <signal.h>
#include <ucontext.h>
extern uint64_t w64_jit_lookup_host_pc(uintptr_t host_pc, uintptr_t *off_out) __attribute__((weak));
extern uint64_t w64_fex_lookup_host_pc(uintptr_t host_pc, uintptr_t *off_out) __attribute__((weak));
extern uint64_t w64_fex_sample_pc(uintptr_t host_pc) __attribute__((weak));
extern int w64_eh_module(uint64_t va, uint64_t *base, uint32_t *pdata_rva, uint32_t *pdata_n);   /* modules.c */
/* start of the guest function holding va, from the module's .pdata (va itself if it has no entry) */
static uint64_t guest_fn_start(uint64_t va)
{
    uint64_t base; uint32_t rva, n;
    if (!w64_eh_module(va, &base, &rva, &n) || !rva) return 0;
    uint32_t lo = 0, hi = n, x = (uint32_t)(va - base);
    while (lo < hi) {
        uint32_t m = (lo + hi) / 2, b, e;
        memcpy(&b, (const void *)(uintptr_t)(base + rva + m * 12ull), 4);
        memcpy(&e, (const void *)(uintptr_t)(base + rva + m * 12ull + 4), 4);
        if (x < b) hi = m;
        else if (x >= e) lo = m + 1;
        else return base + b;
    }
    return va;
}
/* sample buckets: 16 bytes of guest code (functions are 16-byte aligned) or 64 of host code */
static uint64_t pc_bucket(uintptr_t pc) { return pc & ~(uint64_t)(w64_module_by_va(pc) ? 15 : 63); }
static uint64_t jit_h2g(uintptr_t pc, uintptr_t *off)
{
    uint64_t f = guest_fn_start(pc);        /* FEX samples are guest addresses already */
    if (f) { *off = pc - f; return f; }
    uint64_t va = w64_jit_lookup_host_pc ? w64_jit_lookup_host_pc(pc, off) : 0;
    if (!va && w64_fex_lookup_host_pc) va = w64_fex_lookup_host_pc(pc, off);
    return va;
}
static void prof_sig(int sig, siginfo_t *si, void *uc_)
{
    (void)sig; (void)si;
    ucontext_t *uc = uc_;
#if defined(__aarch64__)
    uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
#elif defined(__x86_64__)
    uintptr_t pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
#else
    uintptr_t pc = 0;
#endif
    if (w64_fex_sample_pc) {
        uint64_t g = w64_fex_sample_pc(pc);
        if (g) pc = (uintptr_t)g;
    }
    if (t_reg) t_reg->hostpc = pc;
}
#define PT_MAX 64
#define PT_N 8192
typedef struct { uint64_t k, n; } pbk_t;
static pbk_t *g_pt[PT_MAX];
static uint64_t g_pt_tid[PT_MAX], g_pt_tot[PT_MAX], g_pt_busy[PT_MAX];
static void pt_add(int ti, uint64_t k)
{
    pbk_t *t = g_pt[ti];
    uint32_t h = (uint32_t)((k * 0x9E3779B97F4A7C15ull) >> 51) & (PT_N - 1);
    for (int j = 0; j < PT_N; j++, h = (h + 1) & (PT_N - 1)) {
        if (t[h].k == k) { t[h].n++; return; }
        if (!t[h].k) { t[h].k = k; t[h].n = 1; return; }
    }
}
static void pt_name(uint64_t k, char *out, size_t n)
{
    if (k >> 62 == 1) { const char *nm = g_slots[k & 0xffff].name; snprintf(out, n, "WAIT in [%s]", nm ? nm : "?"); return; }
    if (k >> 61 == 1) { snprintf(out, n, "WAIT called from guest %#llx", (unsigned long long)(k & ((1ull << 48) - 1))); return; }
    if (k >> 58 && !(k >> 61)) { snprintf(out, n, "WAIT caller+%d guest %#llx", (int)((k >> 52) & 7) + 1, (unsigned long long)(k & ((1ull << 48) - 1))); return; }
    if (k >= HLE_SENTINEL(0) && k < HLE_SENTINEL(W64_SENT_SLOTS)) {
        const char *nm = g_slots[(k - HLE_SENTINEL(0)) / 8].name;
        snprintf(out, n, "[%s]", nm ? nm : "import"); return;
    }
    uintptr_t off = 0;
    uint64_t va = jit_h2g((uintptr_t)k, &off);
    if (va) { snprintf(out, n, "guest %#llx +%#lx", (unsigned long long)va, (unsigned long)off); return; }
    Dl_info di;
    if (dladdr((void *)(uintptr_t)k, &di) && di.dli_sname) { snprintf(out, n, "host %s+%#lx", di.dli_sname, (unsigned long)(k - (uintptr_t)di.dli_saddr)); return; }
    snprintf(out, n, "pc %#llx", (unsigned long long)k);
}
/* Critical path (W64_PROF=2): samples of busy guest threads taken while the main thread (0x1000)
 * is blocked in the job system's join (event wait helper returning to 0x141a0413b) - "what the
 * main thread is waiting for". Keyed by host-pc bucket and by return addresses up the stack. */
#define CR_N 8192
static pbk_t g_cr[CR_N];
static uint64_t g_cr_samples, g_cr_ticks, g_cr_wait_ticks;
static void cr_add(uint64_t k)
{
    uint32_t h = (uint32_t)((k * 0x9E3779B97F4A7C15ull) >> 51) & (CR_N - 1);
    for (int j = 0; j < CR_N; j++, h = (h + 1) & (CR_N - 1)) {
        if (g_cr[h].k == k) { g_cr[h].n++; return; }
        if (!g_cr[h].k) { g_cr[h].k = k; g_cr[h].n = 1; return; }
    }
}
static int stack_callers(treg_t *t, uint64_t rsp, uint64_t *out, int max)
{
    uint64_t top = 0; int lvl = 0;
    if (rsp < 0x10000) return 0;
    if (t->teb) memcpy(&top, t->teb + 8, 8);
    if (top <= rsp || top - rsp > (64ull << 20)) return 0;
    if (top > rsp + 0x1000) top = rsp + 0x1000;
    for (uint64_t a = rsp; a + 8 <= top && lvl < max; a += 8) {
        uint64_t v = rd64(a);
        if (v < w64_image_base + 0x1000 || v >= w64_image_base + w64_image_size) continue;
        const uint8_t *q = (const uint8_t *)(uintptr_t)v;
        if (q[-5] != 0xE8 && !(q[-6] == 0xFF && q[-5] == 0x15) && !(q[-3] == 0xFF && (q[-2] & 0x38) == 0x10)
            && !(q[-2] == 0xFF && (q[-1] & 0x38) == 0x10)) continue;
        out[lvl++] = v;
    }
    return lvl;
}
static void cr_report(void)
{
    if (!g_cr_samples) return;
    w64_log("[crit] main thread in job join %.0f%% of ticks; %llu busy-worker samples during it", g_cr_ticks ? 100.0 * g_cr_wait_ticks / g_cr_ticks : 0.0,
            (unsigned long long)g_cr_samples);
    /* resolve pc buckets to guest functions, keep callers as they are; aggregate */
    static pbk_t agg[CR_N]; int na = 0;
    for (int h = 0; h < CR_N; h++) {
        pbk_t e = g_cr[h]; if (!e.k) continue;
        uint64_t key = e.k;
        if (!(key >> 56)) {
            uintptr_t off = 0;
            uint64_t va = jit_h2g((uintptr_t)key, &off);
            if (va) key = va | (1ull << 63);
            else if (key >= HLE_SENTINEL(0) && key < HLE_SENTINEL(W64_SENT_SLOTS)) {}
            else { Dl_info di; if (dladdr((void *)(uintptr_t)key, &di) && di.dli_saddr) key = (uint64_t)(uintptr_t)di.dli_saddr; }
        }
        int j = 0; for (; j < na; j++) if (agg[j].k == key) break;
        if (j == na) { agg[na].k = key; agg[na].n = 0; na++; }
        agg[j].n += e.n;
    }
    for (int pass = 0; pass < 2; pass++) {
        pbk_t top[30] = { 0 };
        for (int j = 0; j < na; j++) {
            int isc = (agg[j].k >> 56) == 1;
            if (isc != pass) continue;
            for (int k = 0; k < 30; k++) if (agg[j].n > top[k].n) { memmove(&top[k + 1], &top[k], (29 - k) * sizeof(pbk_t)); top[k] = agg[j]; break; }
        }
        w64_log("[crit] %s", pass ? "return addresses on the busy workers' stacks (share of samples):" : "where the busy workers are (share of samples):");
        for (int k = 0; k < 30 && top[k].k; k++) {
            char nm[200];
            if (pass) snprintf(nm, sizeof nm, "guest ret %#llx", (unsigned long long)(top[k].k & ((1ull << 48) - 1)));
            else if (top[k].k >> 63) snprintf(nm, sizeof nm, "guest fn %#llx", (unsigned long long)(top[k].k & ~(1ull << 63)));
            else pt_name(top[k].k, nm, sizeof nm);
            w64_log("[crit]   %5.1f%% %s", 100.0 * top[k].n / g_cr_samples, nm);
        }
    }
    memset(g_cr, 0, sizeof g_cr); g_cr_samples = g_cr_ticks = g_cr_wait_ticks = 0;
}
static void pt_report(void)
{
    cr_report();
    for (int ti = 0; ti < PT_MAX; ti++) {
        if (!g_pt[ti] || !g_pt_tot[ti]) continue;
        uint64_t busy = g_pt_busy[ti], tot = g_pt_tot[ti];
        if (busy * 100 < tot * 5) { memset(g_pt[ti], 0, PT_N * sizeof(pbk_t)); g_pt_tot[ti] = g_pt_busy[ti] = 0; continue; }
        w64_log("[prof2] tid %#llx: running %.0f%% of the time", (unsigned long long)g_pt_tid[ti], 100.0 * busy / tot);
        pbk_t top[12] = { 0 };
        for (int h = 0; h < PT_N; h++) {
            pbk_t e = g_pt[ti][h];
            if (!e.k) continue;
            for (int k = 0; k < 12; k++) if (e.n > top[k].n) { memmove(&top[k + 1], &top[k], (11 - k) * sizeof(pbk_t)); top[k] = e; break; }
        }
        for (int k = 0; k < 12 && top[k].k; k++) {
            char nm[200]; pt_name(top[k].k, nm, sizeof nm);
            w64_log("[prof2]    %5.1f%% %s", 100.0 * top[k].n / tot, nm);
        }
        /* the same samples summed per guest function (or per import / host symbol) */
        {
            static pbk_t fn[PT_N];
            int nf = 0;
            memset(fn, 0, sizeof fn);
            for (int h = 0; h < PT_N; h++) {
                pbk_t e = g_pt[ti][h];
                if (!e.k) continue;
                uint64_t key = e.k;
                if (!(key >> 58) && !(key >= HLE_SENTINEL(0) && key < HLE_SENTINEL(W64_SENT_SLOTS))) {
                    uintptr_t off = 0;
                    uint64_t va = jit_h2g((uintptr_t)key, &off);
                    if (va) key = va | (1ull << 63);
                    else { Dl_info di; if (dladdr((void *)(uintptr_t)key, &di) && di.dli_saddr) key = (uint64_t)(uintptr_t)di.dli_saddr; }
                }
                int j = 0;
                for (; j < nf; j++) if (fn[j].k == key) break;
                if (j == nf) { if (nf == PT_N) continue; fn[nf].k = key; fn[nf].n = 0; nf++; }
                fn[j].n += e.n;
            }
            {   /* category totals over ALL samples of this thread */
                uint64_t cg = 0, ci = 0, cw = 0, ch = 0, co = 0; char hn[8][48]; uint64_t hc[8] = { 0 }; int nh = 0;
                for (int j = 0; j < nf; j++) {
                    uint64_t k2 = fn[j].k, n2 = fn[j].n;
                    if (k2 >> 63) cg += n2;
                    else if (k2 >> 58) cw += n2;
                    else if (k2 >= HLE_SENTINEL(0) && k2 < HLE_SENTINEL(W64_SENT_SLOTS)) ci += n2;
                    else {
                        Dl_info di; const char *lib = "?";
                        if (dladdr((void *)(uintptr_t)k2, &di) && di.dli_fname) { lib = strrchr(di.dli_fname, '/'); lib = lib ? lib + 1 : di.dli_fname; }
                        if (!strcmp(lib, "libmain.so")) ch += n2; else co += n2;
                        int q = 0; for (; q < nh; q++) if (!strcmp(hn[q], lib)) break;
                        if (q == nh && nh < 8) { snprintf(hn[nh], 48, "%s", lib); nh++; }
                        if (q < nh) hc[q] += n2;
                    }
                }
                char lb[400]; int lo = 0;
                for (int q = 0; q < nh; q++) lo += snprintf(lb + lo, sizeof lb - lo, " %s=%.1f%%", hn[q], 100.0 * hc[q] / tot);
                w64_log("[prof2]  cat guest %.1f%% imports %.1f%% runtime(libmain) %.1f%% other %.1f%% |%s",
                        100.0 * cg / tot, 100.0 * ci / tot, 100.0 * ch / tot, 100.0 * co / tot, lb);
                (void)cw;
            }
            pbk_t ft[28] = { 0 };
            for (int j = 0; j < nf; j++)
                for (int k = 0; k < 28; k++) if (fn[j].n > ft[k].n) { memmove(&ft[k + 1], &ft[k], (27 - k) * sizeof(pbk_t)); ft[k] = fn[j]; break; }
            for (int k = 0; k < 28 && ft[k].k; k++) {
                char nm[200];
                if (ft[k].k >> 63) snprintf(nm, sizeof nm, "guest fn %#llx", (unsigned long long)(ft[k].k & ~(1ull << 63)));
                else pt_name(ft[k].k, nm, sizeof nm);
                w64_log("[prof2]  fn %5.1f%% %s", 100.0 * ft[k].n / tot, nm);
            }
        }
        memset(g_pt[ti], 0, PT_N * sizeof(pbk_t)); g_pt_tot[ti] = g_pt_busy[ti] = 0;
    }
}
static void *profiler(void *arg)
{
    /* every 20 s: top guest functions and host imports (by name) of that window, per mille of
     * the samples of all threads; idle waits inside imports count too, so read them as "where
     * the threads are", not only "what burns CPU" */
    (void)arg;
    const char *pe = getenv("W64_PROF");
    int mode2 = pe && atoi(pe) >= 2;
    if (mode2) {
        struct sigaction sa; memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = prof_sig; sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGURG, &sa, NULL);
    }
    uint64_t last = w64_now_ns(), total = 0;
    for (;;) {
        usleep(1000);
        pthread_mutex_lock(&g_slot_mu);
        int crit = 0;
        if (mode2) {
            g_cr_ticks++;
            for (int i = 0; i < g_nthreads; i++) {
                treg_t *t = &g_threads[i];
                if (!t->c || t->tid != 0x1000) continue;
                int64_t sl = t->slot;
                if (sl >= 0 && t->c->rsp > 0x10000 && rd64(t->c->rsp) == 0x141a0413bull) { crit = 1; g_cr_wait_ticks++; }
                break;
            }
        }
        for (int i = 0; i < g_nthreads; i++) {
            treg_t *t = &g_threads[i];
            if (!t->c) continue;
            int64_t sl = t->slot;
            if (mode2 && crit && t->tid != 0x1000) {
                /* busy = not in a wait import */
                const char *nm = sl >= 0 ? g_slots[sl].name : NULL;
                int idle = nm && (strstr(nm, "Wait") || strstr(nm, "Sleep") || strstr(nm, "SignalObjectAndWait"));
                if (!idle && (sl >= 0 || t->hostpc)) {
                    g_cr_samples++;
                    cr_add(sl >= 0 ? HLE_SENTINEL(sl) : pc_bucket(t->hostpc));
                    uint64_t cs[8]; int nc = stack_callers(t, t->c->rsp, cs, 8);
                    for (int q = 0; q < nc; q++) {
                        int dup = 0; for (int r = 0; r < q; r++) if (cs[r] == cs[q]) dup = 1;
                        if (!dup) cr_add((1ull << 56) | cs[q]);
                    }
                }
            }
            if (mode2 && i < PT_MAX) {
                if (!g_pt[i]) g_pt[i] = calloc(PT_N, sizeof(pbk_t));
                if (g_pt_tid[i] != t->tid) { memset(g_pt[i], 0, PT_N * sizeof(pbk_t)); g_pt_tot[i] = g_pt_busy[i] = 0; g_pt_tid[i] = t->tid; }
                g_pt_tot[i]++;
                if (sl >= 0) {
                    /* inside an import: waits are idle time, anything else counts as running */
                    const char *nm = g_slots[sl].name;
                    int idle = nm && (strstr(nm, "Wait") || strstr(nm, "Sleep") || strstr(nm, "SignalObjectAndWait"));
                    if (!idle) { g_pt_busy[i]++; pt_add(i, HLE_SENTINEL(sl)); }
                    else {
                        /* waits: which import (bit 62) and the guest code that called it (bit 61) */
                        pt_add(i, (1ull << 62) | (uint64_t)sl);
                        uint64_t rsp = t->c->rsp;
                        if (rsp > 0x10000) {
                            pt_add(i, (1ull << 61) | (rd64(rsp) & ((1ull << 48) - 1)));
                            /* callers further up: stack words that point just past a call in the exe */
                            int lvl = 0;
                            uint64_t top = 0;
                            if (t->teb) memcpy(&top, t->teb + 8, 8);          /* NT_TIB.StackBase */
                            if (top <= rsp || top - rsp > (64ull << 20)) top = rsp;   /* unknown: no scan */
                            if (top > rsp + 0x400) top = rsp + 0x400;
                            for (uint64_t a = rsp + 8; a + 8 <= top && lvl < 3; a += 8) {
                                uint64_t v = rd64(a);
                                if (v < w64_image_base + 0x1000 || v >= w64_image_base + w64_image_size) continue;
                                const uint8_t *q = (const uint8_t *)(uintptr_t)v;
                                if (q[-5] != 0xE8 && !(q[-6] == 0xFF && q[-5] == 0x15) && !(q[-3] == 0xFF && (q[-2] & 0x38) == 0x10)
                                    && !(q[-2] == 0xFF && (q[-1] & 0x38) == 0x10)) continue;
                                pt_add(i, (1ull << (60 - lvl)) | (v & ((1ull << 48) - 1)) | ((uint64_t)lvl << 52));
                                lvl++;
                            }
                        }
                    }
                    t->hostpc = 0;
                } else {
                    uintptr_t pc = t->hostpc;
                    g_pt_busy[i]++;
                    if (pc) pt_add(i, pc_bucket(pc));
                    pthread_kill(t->th, SIGURG);
                }
                continue;
            }
            if (sl >= 0) { prof_add(HLE_SENTINEL(sl)); total++; continue; }   /* inside an import */
            uint64_t rip = t->c->rip;
            if (!rip) continue;
            /* lazy JIT: no dispatch table, so func_of() finds nothing - keep the rip itself (16-byte
             * granular) and map it to a function offline with the exe's .pdata */
            uint64_t f = func_of(rip);
            prof_add(f ? f : (rip & ~0xFull)); total++;
        }
        pthread_mutex_unlock(&g_slot_mu);
        if (w64_now_ns() - last > 20000000000ull) {
            last = w64_now_ns();
            if (mode2) { pthread_mutex_lock(&g_slot_mu); pt_report(); pthread_mutex_unlock(&g_slot_mu); continue; }
            uint64_t top[40] = { 0 }, topn[40] = { 0 };
            for (int h = 0; h < PROF_N; h++) {
                if (!g_prof[h].va) continue;
                for (int k = 0; k < 40; k++)
                    if (g_prof[h].n > topn[k]) {
                        memmove(&top[k + 1], &top[k], (39 - k) * 8); memmove(&topn[k + 1], &topn[k], (39 - k) * 8);
                        top[k] = g_prof[h].va; topn[k] = g_prof[h].n; break;
                    }
            }
            w64_log("[prof] %llu samples (%d threads live, %d registry entries)", (unsigned long long)total, g_live_threads, g_nthreads);
            for (int k = 0; k < 40 && top[k]; k++) {
                uint64_t va = top[k];
                const char *nm = NULL;
                if (va >= HLE_SENTINEL(0) && va < HLE_SENTINEL(W64_SENT_SLOTS)) nm = g_slots[(va - HLE_SENTINEL(0)) / 8].name;
                w64_log("[prof] %5.1f%% %#llx %s", 100.0 * (double)topn[k] / (double)(total ? total : 1),
                        (unsigned long long)va, nm ? nm : "");
            }
            memset(g_prof, 0, sizeof g_prof);
            total = 0;
        }
    }
    return NULL;
}

/* W64_PIN (default 1 on Android): the guest main thread is the frame-time limit (it runs one core at
 * 100%), and on big.LITTLE phones the scheduler keeps moving it onto little cores. Every 2 s, pin it to
 * the fastest core(s) and every other thread of the process to the remaining cores (re-applied because
 * threads inherit their creator's mask and new threads keep appearing). */
#include <sched.h>
#include <dirent.h>
#include <sys/syscall.h>
#include <sys/resource.h>
static pid_t g_pin_main_tid;
/* 1 and 2 as described at pinner(); 3 = the main thread alone on the fastest core(s), the other game threads on the remaining
 * big cores, everything else anywhere but the fastest; 0 = no pinning. Can change while the game runs. */
volatile int w64_pin_mode;
/* Priority (nice value) of the guest main thread. The launcher starts it at -4 while the game asks for "above normal" (-6 here)
 * for its job workers, so the workers would go first whenever cores are short. W64_MAIN_NICE; live main=N. */
int w64_main_nice(int nice)
{
    return g_pin_main_tid ? setpriority(PRIO_PROCESS, (id_t)g_pin_main_tid, nice) : -1;
}
static void *pinner(void *arg)
{
    (void)arg;
    int ncpu = (int)sysconf(_SC_NPROCESSORS_CONF), best = 0;
    long fmax[64] = { 0 };
    if (ncpu > 64) ncpu = 64;
    for (int i = 0; i < ncpu; i++) {
        char pth[96]; snprintf(pth, sizeof pth, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
        FILE *f = fopen(pth, "r"); if (f) { if (fscanf(f, "%ld", &fmax[i]) != 1) fmax[i] = 0; fclose(f); }
        if (fmax[i] > fmax[best]) best = i;
    }
    int mode = (int)(intptr_t)arg, low = 0, shown = -1;
    for (int i = 0; i < ncpu; i++) if (fmax[i] && (!fmax[low] || fmax[i] < fmax[low])) low = i;
    cpu_set_t top, slower, big, mid, all;
    CPU_ZERO(&top); CPU_ZERO(&slower); CPU_ZERO(&big); CPU_ZERO(&mid); CPU_ZERO(&all);
    for (int i = 0; i < ncpu; i++) {
        CPU_SET(i, &all);
        if (fmax[i] == fmax[best]) CPU_SET(i, &top); else CPU_SET(i, &slower);
        if (fmax[i] > fmax[low]) { CPU_SET(i, &big); if (fmax[i] != fmax[best]) CPU_SET(i, &mid); }
    }
    if (!fmax[best] || !CPU_COUNT(&slower) || !CPU_COUNT(&big)) { w64_log("[pin] no big.LITTLE split found, not pinning"); return NULL; }
    w64_pin_mode = mode;
    for (;;) {
        mode = w64_pin_mode;
        if (mode == 3 && !CPU_COUNT(&mid)) mode = 2;
        if (mode != shown) {
            shown = mode;
            w64_log("[pin] mode %d: main thread %d on %d core(s), game threads on %d, the rest on %d", mode, (int)g_pin_main_tid,
                    CPU_COUNT(mode == 1 || mode == 3 ? &top : mode == 2 ? &big : &all),
                    CPU_COUNT(mode == 1 ? &slower : mode == 2 ? &big : mode == 3 ? &mid : &all),
                    CPU_COUNT(mode == 1 || mode == 3 ? &slower : &all));
        }
        DIR *d = opendir("/proc/self/task");
        struct dirent *e;
        while (d && (e = readdir(d))) {
            pid_t t = (pid_t)atoi(e->d_name);
            if (t <= 0) continue;
            if (mode == 0) { sched_setaffinity(t, sizeof(cpu_set_t), &all); continue; }
            if (mode == 1 || (mode == 3 && t == g_pin_main_tid)) { sched_setaffinity(t, sizeof(cpu_set_t), t == g_pin_main_tid ? &top : &slower); continue; }
            /* modes 2 and 3: guest threads are named g_* */
            char pth[64], nm[32] = ""; snprintf(pth, sizeof pth, "/proc/self/task/%d/comm", (int)t);
            FILE *f = fopen(pth, "r"); if (f) { if (!fgets(nm, sizeof nm, f)) nm[0] = 0; fclose(f); }
            int game = t == g_pin_main_tid || (nm[0] == 'g' && nm[1] == '_');
            sched_setaffinity(t, sizeof(cpu_set_t), mode == 3 ? (game ? &mid : &slower) : (game ? &big : &all));
        }
        if (d) closedir(d);
        sleep(2);
    }
    return NULL;
}
int w64_run_entry(void)
{
    {
        /* Timer slack for the game thread and every thread it creates (inherited). Android apps
         * default to 50 us; Machlator uses 10 us for its game threads. W64_TIMERSLACK_NS=10000. */
        const char *e = getenv("W64_TIMERSLACK_NS");
        if (e && *e) {
            long ns = atol(e);
            if (ns > 0 && !prctl(PR_SET_TIMERSLACK, (unsigned long)ns, 0, 0, 0))
                w64_log("[thr] timer slack %ld ns (game thread and its children)", ns);
        }
    }
    {
        const char *e = getenv("W64_PIN");
#ifdef __ANDROID__
        int on = e && *e ? atoi(e) : 2;
#else
        int on = e && *e ? atoi(e) : 0;
#endif
        g_pin_main_tid = (pid_t)syscall(SYS_gettid);
        const char *mn = getenv("W64_MAIN_NICE");
        if (mn && *mn) w64_log("[thr] main thread priority %d%s", atoi(mn), w64_main_nice(atoi(mn)) ? " refused" : "");
        if (on) { pthread_t th; pthread_create(&th, NULL, pinner, (void *)(intptr_t)on); pthread_detach(th); }
    }
    if (getenv("W64_PROF")) { pthread_t th; pthread_create(&th, NULL, profiler, NULL); }
    if (getenv("W64_WATCH")) { pthread_t th; pthread_create(&th, NULL, watchdog, (void *)(intptr_t)atoi(getenv("W64_WATCH"))); }
    CPU *c = calloc(1, sizeof(CPU));
    w64_thread_attach(c);
    if (w64_module_attach(&g_mods[0])) w64_fatal(c, "module initialisation failed");
    w64_log("[run] entry %#llx", (unsigned long long)w64_entry);
    uint64_t r = w64_call(c, w64_entry, 0);
    w64_log("[run] entry returned %#llx", (unsigned long long)r);
    return (int)r;
}
