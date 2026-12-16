// SSE2/SSE4.1 -> WebAssembly SIMD128 shim for the 64klang3 engine.
// Only the intrinsics the engine uses (engine/sample_t.*, SynthNode.cpp) are mapped, with x86 semantics kept
// where they differ from the obvious wasm op (min/max NaN order, blendv sign-bit select, cvtpd round-to-nearest).
#ifndef K64_WASM_IMMINTRIN_H
#define K64_WASM_IMMINTRIN_H

#include <wasm_simd128.h>

// Three distinct vector types as on x86, so sample_t's overloaded constructors stay distinct.
typedef double    __m128d __attribute__((__vector_size__(16), __aligned__(16)));
typedef float     __m128  __attribute__((__vector_size__(16), __aligned__(16)));
typedef long long __m128i __attribute__((__vector_size__(16), __aligned__(16)));

#define K64_V(x)  ((v128_t)(x))
#define K64_D(x)  ((__m128d)(x))
#define K64_I(x)  ((__m128i)(x))
#define K64_S(x)  ((__m128)(x))
#define K64_INL   static inline __attribute__((always_inline))

// ---- packed double arithmetic ----
K64_INL __m128d _mm_add_pd(__m128d a, __m128d b)  { return K64_D(wasm_f64x2_add(K64_V(a), K64_V(b))); }
K64_INL __m128d _mm_sub_pd(__m128d a, __m128d b)  { return K64_D(wasm_f64x2_sub(K64_V(a), K64_V(b))); }
K64_INL __m128d _mm_mul_pd(__m128d a, __m128d b)  { return K64_D(wasm_f64x2_mul(K64_V(a), K64_V(b))); }
K64_INL __m128d _mm_div_pd(__m128d a, __m128d b)  { return K64_D(wasm_f64x2_div(K64_V(a), K64_V(b))); }
K64_INL __m128d _mm_sqrt_pd(__m128d a)            { return K64_D(wasm_f64x2_sqrt(K64_V(a))); }
// x86 minpd: a < b ? a : b (b on NaN). wasm pmin(x, y) = y < x ? y : x, so pmin(b, a).
K64_INL __m128d _mm_min_pd(__m128d a, __m128d b)  { return K64_D(wasm_f64x2_pmin(K64_V(b), K64_V(a))); }
// x86 maxpd: a > b ? a : b. wasm pmax(x, y) = x < y ? y : x, so pmax(b, a).
K64_INL __m128d _mm_max_pd(__m128d a, __m128d b)  { return K64_D(wasm_f64x2_pmax(K64_V(b), K64_V(a))); }

// ---- bitwise ----
K64_INL __m128d _mm_and_pd(__m128d a, __m128d b)    { return K64_D(wasm_v128_and(K64_V(a), K64_V(b))); }
K64_INL __m128d _mm_or_pd(__m128d a, __m128d b)     { return K64_D(wasm_v128_or(K64_V(a), K64_V(b))); }
K64_INL __m128d _mm_xor_pd(__m128d a, __m128d b)    { return K64_D(wasm_v128_xor(K64_V(a), K64_V(b))); }
// x86 andnot(a, b) = ~a & b; wasm andnot(x, y) = x & ~y.
K64_INL __m128d _mm_andnot_pd(__m128d a, __m128d b) { return K64_D(wasm_v128_andnot(K64_V(b), K64_V(a))); }

// ---- compares (all-ones lanes) ----
K64_INL __m128d _mm_cmpeq_pd(__m128d a, __m128d b)  { return K64_D(wasm_f64x2_eq(K64_V(a), K64_V(b))); }
K64_INL __m128d _mm_cmpneq_pd(__m128d a, __m128d b) { return K64_D(wasm_f64x2_ne(K64_V(a), K64_V(b))); }
K64_INL __m128d _mm_cmplt_pd(__m128d a, __m128d b)  { return K64_D(wasm_f64x2_lt(K64_V(a), K64_V(b))); }
K64_INL __m128d _mm_cmple_pd(__m128d a, __m128d b)  { return K64_D(wasm_f64x2_le(K64_V(a), K64_V(b))); }
K64_INL __m128d _mm_cmpgt_pd(__m128d a, __m128d b)  { return K64_D(wasm_f64x2_gt(K64_V(a), K64_V(b))); }
K64_INL __m128d _mm_cmpge_pd(__m128d a, __m128d b)  { return K64_D(wasm_f64x2_ge(K64_V(a), K64_V(b))); }

// SSE4.1 blendv: per lane, take b where the mask's sign bit is set.
K64_INL __m128d _mm_blendv_pd(__m128d a, __m128d b, __m128d mask)
{
	v128_t m = wasm_i64x2_shr(K64_V(mask), 63);
	return K64_D(wasm_v128_bitselect(K64_V(b), K64_V(a), m));
}

// SSE4.1 round
#define _MM_FROUND_TO_NEAREST_INT 0x00
#define _MM_FROUND_TO_NEG_INF     0x01
#define _MM_FROUND_TO_POS_INF     0x02
#define _MM_FROUND_TO_ZERO        0x03
#define _MM_FROUND_FLOOR          _MM_FROUND_TO_NEG_INF
#define _MM_FROUND_CEIL           _MM_FROUND_TO_POS_INF
K64_INL __m128d _mm_round_pd(__m128d a, int mode)
{
	switch (mode & 3)
	{
	case 1:  return K64_D(wasm_f64x2_floor(K64_V(a)));
	case 2:  return K64_D(wasm_f64x2_ceil(K64_V(a)));
	case 3:  return K64_D(wasm_f64x2_trunc(K64_V(a)));
	default: return K64_D(wasm_f64x2_nearest(K64_V(a)));
	}
}

// ---- set / load / store ----
K64_INL __m128d _mm_set1_pd(double x)           { return K64_D(wasm_f64x2_splat(x)); }
K64_INL __m128d _mm_set_pd(double hi, double lo) { return K64_D(wasm_f64x2_make(lo, hi)); }
K64_INL __m128d _mm_setzero_pd(void)            { return K64_D(wasm_f64x2_const(0.0, 0.0)); }
K64_INL __m128d _mm_load_pd(const double* p)    { return K64_D(wasm_v128_load(p)); }
K64_INL __m128d _mm_loadu_pd(const double* p)   { return K64_D(wasm_v128_load(p)); }
K64_INL void    _mm_store_pd(double* p, __m128d a)  { wasm_v128_store(p, K64_V(a)); }
K64_INL void    _mm_storeu_pd(double* p, __m128d a) { wasm_v128_store(p, K64_V(a)); }
K64_INL __m128i _mm_set_epi32(int e3, int e2, int e1, int e0) { return K64_I(wasm_i32x4_make(e0, e1, e2, e3)); }

// ---- casts / conversions ----
K64_INL __m128d _mm_castsi128_pd(__m128i a) { return K64_D(a); }
// cvtpd_epi32 rounds by MXCSR into lanes 0,1 (lanes 2,3 = 0). _64klang_Render sets MXCSR to round-toward-zero
// (plus FTZ/DAZ), and the upstream NEON path truncates too, so truncate here. x86 returns 0x80000000 on overflow,
// wasm saturates: only differs for |x| >= 2^31.
// Build with -DK64_CVT_NEAREST to round-to-nearest instead: that build is bit-identical to an x86 SSE4.1 build whose
// MXCSR is left at round-to-nearest without FTZ/DAZ (checked by test/test.sh against a native x86 build).
#ifdef K64_CVT_NEAREST
K64_INL __m128i _mm_cvtpd_epi32(__m128d a)  { return K64_I(wasm_i32x4_trunc_sat_f64x2_zero(wasm_f64x2_nearest(K64_V(a)))); }
#else
K64_INL __m128i _mm_cvtpd_epi32(__m128d a)  { return K64_I(wasm_i32x4_trunc_sat_f64x2_zero(K64_V(a))); }
#endif
K64_INL __m128d _mm_cvtepi32_pd(__m128i a)  { return K64_D(wasm_f64x2_convert_low_i32x4(K64_V(a))); }

// ---- 64-bit lane moves (used through the __m128 view) ----
// movelh(a, b) = [a.lo64, b.lo64]; movehl(a, b) = [b.hi64, a.hi64]
K64_INL __m128 _mm_movelh_ps(__m128 a, __m128 b) { return K64_S(wasm_i64x2_shuffle(K64_V(a), K64_V(b), 0, 2)); }
K64_INL __m128 _mm_movehl_ps(__m128 a, __m128 b) { return K64_S(wasm_i64x2_shuffle(K64_V(a), K64_V(b), 3, 1)); }
// shufpd(a, b, imm) = [a[imm&1], b[(imm>>1)&1]]
#define _mm_shuffle_pd(a, b, imm) \
	K64_D(wasm_i64x2_shuffle(K64_V(a), K64_V(b), ((imm) & 1), 2 + (((imm) >> 1) & 1)))

// ---- integer ----
#define _MM_SHUFFLE(z, y, x, w) (((z) << 6) | ((y) << 4) | ((x) << 2) | (w))
#define _mm_shuffle_epi32(a, imm) \
	K64_I(wasm_i32x4_shuffle(K64_V(a), K64_V(a), ((imm) & 3), (((imm) >> 2) & 3), (((imm) >> 4) & 3), (((imm) >> 6) & 3)))
K64_INL __m128i _mm_add_epi32(__m128i a, __m128i b) { return K64_I(wasm_i32x4_add(K64_V(a), K64_V(b))); }
K64_INL __m128i _mm_sub_epi64(__m128i a, __m128i b) { return K64_I(wasm_i64x2_sub(K64_V(a), K64_V(b))); }
K64_INL __m128i _mm_slli_epi32(__m128i a, int n)    { return K64_I(n > 31 ? wasm_i32x4_splat(0) : wasm_i32x4_shl(K64_V(a), n)); }
K64_INL __m128i _mm_slli_epi64(__m128i a, int n)    { return K64_I(n > 63 ? wasm_i64x2_splat(0) : wasm_i64x2_shl(K64_V(a), n)); }
K64_INL __m128i _mm_srli_epi64(__m128i a, int n)    { return K64_I(n > 63 ? wasm_i64x2_splat(0) : wasm_u64x2_shr(K64_V(a), n)); }
// SSE4.1 mul_epi32: signed 32x32->64 of lanes 0 and 2.
K64_INL __m128i _mm_mul_epi32(__m128i a, __m128i b)
{
	v128_t sa = wasm_i64x2_shr(wasm_i64x2_shl(K64_V(a), 32), 32);
	v128_t sb = wasm_i64x2_shr(wasm_i64x2_shl(K64_V(b), 32), 32);
	return K64_I(wasm_i64x2_mul(sa, sb));
}
// SSE4.1 testz: 1 if (a & b) == 0
K64_INL int _mm_testz_si128(__m128i a, __m128i b) { return !wasm_v128_any_true(wasm_v128_and(K64_V(a), K64_V(b))); }

// ---- aligned allocation (platform.h calls these on non-Windows, non-NEON targets) ----
#ifdef __cplusplus
extern "C" {
#endif
void* _mm_malloc(unsigned long size, unsigned long align);
void  _mm_free(void* p);
#ifdef __cplusplus
}
#endif

#endif
