/* Busy leaf imports as x86-64 guest code: FEX translates these like the game's own functions, so a call does not
 * leave the JIT. Built into runtime/src/fex_stubs.inc by build.sh here. Windows ABI, no CRT, position fixed.
 * powf/logf: table + polynomial in double precision, the method of the public ARM/bionic routines; every input that
 * is not a plain positive normal number, or whose result is not, goes to the host function through D.
 * SRW locks: the layout and protocol of srw_t in k32_sync.c. FEX runs with TSO off, so plain loads and stores have
 * no order: taking and releasing the lock must stay locked instructions (CASAL/SWPAL, full barriers). */
#include "tables.h"
typedef unsigned int u32; typedef unsigned long long u64; typedef long long i64;
#define W __attribute__((ms_abi, used, section(".stub")))
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
enum { H_POWF, H_LOGF, H_ROUNDF, H_ACQX, H_ACQS, H_RELX, H_RELS, H_TRYX, H_TRYS, H_WAKE, H_N };
extern volatile struct { u64 host[16]; u32 off; } D __attribute__((visibility("hidden")));
typedef __attribute__((ms_abi)) float (*ff1)(float);
typedef __attribute__((ms_abi)) float (*ff2)(float, float);
typedef __attribute__((ms_abi)) u32 (*fp1)(void *);
static inline u32 asu(float f) { u32 u; __builtin_memcpy(&u, &f, 4); return u; }
static inline float asf(u32 u) { float f; __builtin_memcpy(&f, &u, 4); return f; }
static inline double asd(u64 u) { double f; __builtin_memcpy(&f, &u, 8); return f; }
static inline u64 asq(double f) { u64 u; __builtin_memcpy(&u, &f, 8); return u; }

W float s_powf(float x, float y)
{
    u32 ix = asu(x), iy = asu(y);
    if (UNLIKELY(D.off | (ix - 0x00800000u >= 0x7f000000u) | (2 * iy - 1 >= 2u * 0x7f800000u - 1)))
        return ((ff2)D.host[H_POWF])(x, y);
    u32 tmp = ix - 0x3f330000u, i = (tmp >> 19) & 15, top = tmp & 0xff800000u;
    double z = (double)asf(ix - top), k = (double)((int)top >> 23);
    double r = z * T_log[i][0] - 1.0, y0 = T_log[i][1] + k, r2 = r * r;
    double a = 0x1.27616c9496e0bp-2 * r + -0x1.71969a075c67ap-2;
    double p = 0x1.ec70a6ca7baddp-2 * r + -0x1.7154748bef6c8p-1;
    double q = 0x1.71547652ab82bp0 * r + y0;
    q = p * r2 + q;
    double e = (double)y * (a * (r2 * r2) + q);
    if (UNLIKELY(((asq(e) >> 47) & 0xffff) >= 0x80bf)) return ((ff2)D.host[H_POWF])(x, y);   /* |e| >= 126 */
    double kd = e + 0x1.8p+47;
    u64 ki = asq(kd);
    kd -= 0x1.8p+47;
    r = e - kd;
    double s = asd(T_exp[ki & 31] + (ki << 47));
    z = 0x1.c6af84b912394p-5 * r + 0x1.ebfce50fac4f3p-3;
    r2 = r * r;
    double t = 0x1.62e42ff0c52d6p-1 * r + 1.0;
    return (float)((z * r2 + t) * s);
}

W float s_logf(float x)
{
    u32 ix = asu(x);
    if (UNLIKELY(D.off | (ix - 0x00800000u >= 0x7f000000u))) return ((ff1)D.host[H_LOGF])(x);
    if (UNLIKELY(ix == 0x3f800000u)) return 0.0f;
    u32 tmp = ix - 0x3f330000u, i = (tmp >> 19) & 15, top = tmp & 0xff800000u;
    double z = (double)asf(ix - top), r = z * T_log[i][0] - 1.0;
    double y0 = T_log[i][2] + (double)((int)top >> 23) * LN2_D, r2 = r * r;
    double y = 0x1.5575b0be00b6ap-2 * r + -0x1.ffffef20a4123p-2;
    y = -0x1.00ea348b88334p-2 * r2 + y;
    return (float)(y * r2 + (y0 + r));
}

W float s_roundf(float x)
{
    if (UNLIKELY(D.off)) return ((ff1)D.host[H_ROUNDF])(x);
    float h = asf((asu(x) & 0x80000000u) | 0x3effffffu);     /* the float below 0.5, with the sign of x */
    x += h;
    __asm__("roundss $0xb, %0, %0" : "+x"(x));
    return x;
}

typedef struct { u32 state, waiters, wwait; } srw_t;
#define WRITER 0x80000000u
#define LD(p) __atomic_load_n(&(p), __ATOMIC_RELAXED)
#define CAS(p, o, n) __atomic_compare_exchange_n(&(p), &(o), n, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)
static inline srw_t *of(void *p) { return *(srw_t *volatile *)p; }
#define SLOW(h) return ((fp1)D.host[h])(p)

W u32 s_acqx(void *p)
{
    srw_t *s = of(p); u32 z = 0;
    if (UNLIKELY(D.off || !s || !CAS(s->state, z, WRITER))) SLOW(H_ACQX);
    return 0;
}
W u32 s_acqs(void *p)
{
    srw_t *s = of(p);
    if (UNLIKELY(D.off || !s)) SLOW(H_ACQS);
    u32 cur = LD(s->state);
    if (UNLIKELY((cur & WRITER) || LD(s->wwait) || !CAS(s->state, cur, cur + 1))) SLOW(H_ACQS);
    return 0;
}
W u32 s_tryx(void *p)
{
    srw_t *s = of(p); u32 z = 0;
    if (UNLIKELY(D.off || !s)) SLOW(H_TRYX);
    return CAS(s->state, z, WRITER);
}
W u32 s_trys(void *p)
{
    srw_t *s = of(p);
    if (UNLIKELY(D.off || !s)) SLOW(H_TRYS);
    u32 cur = LD(s->state);
    while (!(cur & WRITER) && !LD(s->wwait))
        if (CAS(s->state, cur, cur + 1)) return 1;
    return 0;
}
/* The waiter count is read after the locked release: a waiter raises it before it looks at the state again. The wake
 * gets the host lock object, not the game's lock, which its owner may free as soon as it is released. */
W u32 s_relx(void *p)
{
    srw_t *s = of(p);
    if (UNLIKELY(D.off || !s)) SLOW(H_RELX);
    __atomic_exchange_n(&s->state, 0, __ATOMIC_SEQ_CST);
    if (UNLIKELY(LD(s->waiters))) return ((fp1)D.host[H_WAKE])(s);
    return 0;
}
W u32 s_rels(void *p)
{
    srw_t *s = of(p);
    if (UNLIKELY(D.off || !s)) SLOW(H_RELS);
    u32 cur = LD(s->state);
    while (!(cur & WRITER) && cur) {
        if (!CAS(s->state, cur, cur - 1)) continue;
        if (cur == 1 && UNLIKELY(LD(s->waiters))) return ((fp1)D.host[H_WAKE])(s);
        return 0;
    }
    return 0;
}
