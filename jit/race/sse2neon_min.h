#ifdef __aarch64__
#define _XMMINTRIN_H_INCLUDED
#define __XMMINTRIN_H
#include <arm_neon.h>
typedef float32x4_t __m128;
#define _mm_mul_ps vmulq_f32
#define _mm_add_ps vaddq_f32
#define _mm_shuffle_ps(a, b, i) vdupq_laneq_f32(a, (i) & 3)
static inline __m128 _mm_set_ps(float d, float c, float b, float a) { __m128 r = { a, b, c, d }; return r; }
static inline __m128 _mm_set_ss(float a) { __m128 r = { a, 0, 0, 0 }; return r; }
static inline __m128 _mm_sqrt_ss(__m128 a) { a[0] = __builtin_sqrtf(a[0]); return a; }
static inline float _mm_cvtss_f32(__m128 a) { return a[0]; }
#endif
