// race <guest.exe> <engine> [aot.so]: engine = fex | clif | llvm | native. Prints ms per workload and checksums.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csetjmp>
#include <ctime>
#include <sched.h>
#include <sys/mman.h>
#include <dlfcn.h>
#include <unistd.h>
extern "C" {
int fexb_init(int (*)(uint64_t), void (*)(void *), void (*)(const char *), int, int);
void *fexb_thread_new(); void fexb_execute(void *); uint64_t *fexb_gregs(void *); uint64_t *fexb_rip(void *);
uint64_t *fexb_callret_sp(void *); void fexb_set_user(void *, void *);
void fexb_set_state(void *, uint32_t, uint32_t, const uint8_t (*)[16], const uint8_t (*)[16]);
int w64_jit_init(uint64_t, const uint8_t *, size_t, const char *); int w64_jit_call(void *, uint64_t); int w64_jit_load_aot(const char *);
uint64_t bench_native(uint64_t, uint64_t);
}
static uint8_t sent[16]; static jmp_buf jb; static void *T; static uint64_t cr0; static uint8_t cpu[8192] __attribute__((aligned(64)));
static double now() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static int hx(uint64_t r) { return r == (uint64_t)sent; }
static void ox(void *) { _longjmp(jb, 1); }
static void lg(const char *m) { fprintf(stderr, "%s\n", m); }
static uint64_t entry, stk;
static uint64_t run(char e, uint64_t id, uint64_t n) {
    if (e == 'n') return bench_native(id, n);
    uint64_t sp = stk - 0x1000 - 8;
    *(uint64_t *)sp = (uint64_t)sent;
    if (e == 'f') {
        uint64_t *r = fexb_gregs(T); static uint8_t z[16][16];
        memset(r, 0, 128); r[1] = id; r[2] = n; r[4] = sp;
        fexb_set_state(T, 2, 0x1f80, z, z); *fexb_callret_sp(T) = cr0; *fexb_rip(T) = entry;
        if (!_setjmp(jb)) fexb_execute(T);
        return fexb_gregs(T)[0];
    }
    uint64_t *r = (uint64_t *)cpu; memset(cpu, 0, 512); r[1] = id; r[2] = n; r[4] = sp;
    *(uint64_t *)(cpu + 432) = ~0ull; *(uint32_t *)(cpu + 460) = 100000; *(uint32_t *)(cpu + 500) = 0x1f80;
    int rc = w64_jit_call(cpu, entry);
    if (rc) { printf("rc %d rip %llx\n", rc, (unsigned long long)*(uint64_t *)(cpu + 128)); exit(1); }
    return r[0];
}
int main(int c, char **v) {
    setvbuf(stdout, nullptr, _IOLBF, 0); alarm(20);
    cpu_set_t cs; CPU_ZERO(&cs); CPU_SET(7, &cs); sched_setaffinity(0, sizeof cs, &cs);
    FILE *f = fopen(v[1], "rb"); static uint8_t b[1 << 20]; size_t len = fread(b, 1, sizeof b, f); fclose(f); (void)len;
    uint32_t pe = *(uint32_t *)(b + 0x3c); uint16_t ns = *(uint16_t *)(b + pe + 6), os = *(uint16_t *)(b + pe + 20);
    uint32_t img = *(uint32_t *)(b + pe + 80); entry = 0x140000000ull + *(uint32_t *)(b + pe + 40);
    img = (img + 0xffff) & ~0xffffu;
    uint8_t *m = (uint8_t *)mmap((void *)0x140000000ull, img, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if ((uint64_t)m != 0x140000000ull) { puts("map failed"); return 1; }
    memcpy(m, b, 4096);
    for (int i = 0; i < ns; i++) { uint8_t *s = b + pe + 24 + os + 40 * i; memcpy(m + *(uint32_t *)(s + 12), b + *(uint32_t *)(s + 20), *(uint32_t *)(s + 16)); }
    stk = (uint64_t)mmap(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) + (1 << 20);
    char e = v[2][0];
    if (e == 'f') { if (fexb_init(hx, ox, lg, 0, 1)) return 1; T = fexb_thread_new(); cr0 = *fexb_callret_sp(T); fexb_set_user(T, T); }
    if (e == 'c' || e == 'l') { w64_jit_init(0x140000000ull, m, img, nullptr); if (e == 'l') { int n = w64_jit_load_aot(v[3]); if (n <= 0) { printf("aot %d %s\n", n, dlerror()); return 1; } } }
    static const uint64_t N[7] = { 30, 2000, 4000, 4000, 8000, 40, 800 }; static const char *nm[7] = { "calls", "virtual", "matrix", "physics", "hash", "sort", "text" };
    for (int i = 0; i < 7; i++) {
        uint64_t s = run(e, i, N[i]); double best = 1e9;
        for (int k = 0; k < 5; k++) { double t = now(); uint64_t s2 = run(e, i, N[i]); t = now() - t; if (t < best) best = t; if (s2 != s) puts("UNSTABLE"); }
        printf("%s %s %.2f %016llx\n", v[2], nm[i], best, (unsigned long long)s);
    }
    fflush(stdout); _exit(0);
}
