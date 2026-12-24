/* Race workload: built as a Win64 .exe (the guest) and as plain ARM64 (the ceiling). Own code, no game code. */
typedef unsigned long long u64; typedef unsigned u32; typedef unsigned char u8;
#include <xmmintrin.h>
#ifdef _WIN32
int _fltused;
#endif
#define NI __attribute__((noinline))
/* 0: small calls */
NI static u64 fib(u64 n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
/* 1: virtual calls on small objects */
typedef struct Obj Obj; struct Obj { u64 (*const *vt)(Obj *, u64); u64 a, b; Obj *next; float f[4]; };
NI static u64 m0(Obj *o, u64 x) { o->a += x; return o->a ^ o->b; }
NI static u64 m1(Obj *o, u64 x) { o->b = (o->b << 1) + x; return o->b + (o->a >> 3); }
NI static u64 m2(Obj *o, u64 x) { return o->next ? o->next->vt[0](o->next, x + 1) : x; }
NI static u64 m3(Obj *o, u64 x) { o->f[x & 3] += 1.5f; return (u64)o->f[1] + x; }
static u64 (*const VT[4][2])(Obj *, u64) = { { m0, m1 }, { m1, m2 }, { m2, m3 }, { m3, m0 } };
static Obj objs[512];
NI static u64 virt(u64 n) {
    for (int i = 0; i < 512; i++) { objs[i].vt = VT[(i * 7) & 3]; objs[i].a = i; objs[i].b = i * 3; objs[i].next = i ? &objs[(i * 4) & 255] : 0; objs[i].f[0] = objs[i].f[1] = objs[i].f[2] = objs[i].f[3] = 0; }
    u64 s = 0;
    for (u64 k = 0; k < n; k++) for (int i = 0; i < 512; i++) s += objs[i].vt[(k + i) & 1](&objs[i], s & 0xff);
    return s;
}
/* 2: 4x4 matrices with SSE, called per object */
typedef struct { __m128 r[4]; } M;
static M ms[256], mo[256];
NI static void mul(M *o, const M *a, const M *b) {
    for (int i = 0; i < 4; i++) {
        __m128 v = a->r[i];
        __m128 x = _mm_mul_ps(_mm_shuffle_ps(v, v, 0x00), b->r[0]);
        x = _mm_add_ps(x, _mm_mul_ps(_mm_shuffle_ps(v, v, 0x55), b->r[1]));
        x = _mm_add_ps(x, _mm_mul_ps(_mm_shuffle_ps(v, v, 0xaa), b->r[2]));
        o->r[i] = _mm_add_ps(x, _mm_mul_ps(_mm_shuffle_ps(v, v, 0xff), b->r[3]));
    }
}
NI static u64 mats(u64 n) {
    for (int i = 0; i < 256; i++) for (int j = 0; j < 4; j++) ms[i].r[j] = _mm_set_ps(i * .001f, j * .1f, .5f, j == 0 ? 1.f : .01f * i);
    for (u64 k = 0; k < n; k++) for (int i = 0; i < 256; i++) mul(&mo[i], &ms[i], &ms[(i + k) & 255]);
    u64 s = 0; const u32 *p = (const u32 *)mo; for (int i = 0; i < 4096; i++) s = s * 31 + p[i];
    return s;
}
/* 3: scalar float physics with branches */
typedef struct { float x, y, z, vx, vy, vz, r, m; } P; static P ps[256];
NI static float len2(float x, float y, float z) { return x * x + y * y + z * z; }
NI static u64 phys(u64 n) {
    for (int i = 0; i < 256; i++) { P p = { i * .5f, (i * 37 % 64) * .3f, (i * 11 % 32) * .7f, .1f, -.2f, .05f, .4f, 1.f + i * .01f }; ps[i] = p; }
    for (u64 k = 0; k < n; k++) for (int i = 0; i < 255; i++) {
        P *a = &ps[i], *b = &ps[i + 1]; float dx = b->x - a->x, dy = b->y - a->y, dz = b->z - a->z, d = len2(dx, dy, dz), rr = a->r + b->r;
        if (d < rr * rr && d > 1e-6f) { float q = _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(d))), f = (rr - q) / q * .1f; a->vx -= dx * f / a->m; b->vx += dx * f / b->m; a->vy -= dy * f; b->vz += dz * f; }
        a->vy -= 9.8f * .001f; a->x += a->vx * .001f; a->y += a->vy * .001f; a->z += a->vz * .001f;
        if (a->y < 0) { a->y = -a->y; a->vy *= -.6f; }
    }
    u64 s = 0; const u32 *p = (const u32 *)ps; for (int i = 0; i < 2048; i++) s = s * 31 + p[i];
    return s;
}
/* 4: hash table lookups */
static u64 hk[8192], hv[8192];
NI static u64 hget(u64 k) { u64 h = (k * 0x9E3779B97F4A7C15ull) >> 51; while (hk[h] && hk[h] != k) h = (h + 1) & 8191; return hk[h] ? hv[h] : 0; }
NI static u64 hash(u64 n) {
    for (int i = 0; i < 8192; i++) hk[i] = hv[i] = 0;
    for (u64 i = 1; i < 5000; i++) { u64 k = i * 7919, h = (k * 0x9E3779B97F4A7C15ull) >> 51; while (hk[h]) h = (h + 1) & 8191; hk[h] = k; hv[h] = i; }
    u64 s = 0; for (u64 i = 0; i < n * 256; i++) s += hget((i % 6000) * 7919) ^ i;
    return s;
}
/* 5: sort with a comparison callback */
static u32 ar[4096];
NI static int lt(const u32 *a, const u32 *b) { return *a < *b; }
NI static void qs(u32 *a, long long l, long long r, int (*f)(const u32 *, const u32 *)) {
    while (l < r) { u32 p = a[(l + r) >> 1]; long long i = l, j = r; while (i <= j) { while (f(&a[i], &p)) i++; while (f(&p, &a[j])) j--; if (i <= j) { u32 t = a[i]; a[i++] = a[j]; a[j--] = t; } } qs(a, l, j, f); l = i; }
}
NI static u64 sort(u64 n) { u64 s = 0; for (u64 k = 0; k < n; k++) { u32 x = (u32)k + 1; for (int i = 0; i < 4096; i++) { x = x * 1103515245 + 12345; ar[i] = x >> 4; } qs(ar, 0, 4095, lt); s = s * 31 + ar[2048]; } return s; }
/* 6: byte parsing */
static u8 tx[4096];
NI static u64 text(u64 n) {
    u32 x = 7; for (int i = 0; i < 4096; i++) { x = x * 1103515245 + 12345; tx[i] = "0123456789 ,abcdef{}"[(x >> 16) % 20]; }
    u64 s = 0; for (u64 k = 0; k < n; k++) { u64 v = 0; int in = 0; for (int i = 0; i < 4096; i++) { u8 c = tx[i]; if (c >= '0' && c <= '9') { v = v * 10 + c - '0'; in = 1; } else { if (in) s += v; v = in = 0; if (c == '{') s ^= k; else if (c == ',') s += 3; } } } return s;
}
#ifdef _WIN32
u64 bench(u64 id, u64 n)
#else
u64 bench_native(u64 id, u64 n)
#endif
{ switch (id) { case 0: return fib(n); case 1: return virt(n); case 2: return mats(n); case 3: return phys(n); case 4: return hash(n); case 5: return sort(n); default: return text(n); } }
