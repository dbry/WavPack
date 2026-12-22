////////////////////////////////////////////////////////////////////////////
//                           **** WAVPACK ****                            //
//                  Hybrid Lossless Wavefile Compressor                   //
//                Copyright (c) 1998 - 2026 David Bryant.                 //
//                          All Rights Reserved.                          //
//      Distributed under the BSD Software License (see license.txt)      //
////////////////////////////////////////////////////////////////////////////

// log2_simd.h

// SIMD (SSE2, AVX2 or NEON) log2 of each lane of a vector, exactly as log2buffer() and the
// assembly versions compute it for each sample (see entropy_utils.c), for log2buffer_simd() and
// the "extra" mode search kernels.

#ifndef LOG2_SIMD_H
#define LOG2_SIMD_H

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#ifdef __AVX2__
#include <immintrin.h>
#endif
#else
#define L2_NEON
#include <arm_neon.h>
#endif

#define L2_C0 0.553930402f
#define L2_C1 112.696121f
#define L2_C2 -181.460754f
#define L2_C3 110.994659f
#define L2_C4 -58.5483551f
#define L2_C5 16.3529549f


#if defined(L2_NEON)

#define L2_W 4
#define L2_T int32x4_t
#define L2_F float32x4_t
#define L2_LOAD(p) vld1q_s32 ((const int32_t *) (p))
#define L2_STORE(p,x) vst1q_s32 ((int32_t *) (p), x)
#define L2_SET1(x) vdupq_n_s32 (x)
#define L2_SET1F(x) vdupq_n_f32 (x)
#define L2_ZERO() vdupq_n_s32 (0)
#define L2_ADD vaddq_s32
#define L2_SUB vsubq_s32
#define L2_OR vorrq_s32
#define L2_AND vandq_s32
#define L2_ANDNOT(a,b) vbicq_s32 (b, a)
#define L2_XOR veorq_s32
#define L2_SRLI(x,n) vreinterpretq_s32_u32 (vshrq_n_u32 (vreinterpretq_u32_s32 (x), n))
#define L2_SRAI vshrq_n_s32
#define L2_CMPEQ(a,b) vreinterpretq_s32_u32 (vceqq_s32 (a, b))
#define L2_CMPGT(a,b) vreinterpretq_s32_u32 (vcgtq_s32 (a, b))
#define L2_ABS vabsq_s32
#define L2_CVT vcvtq_f32_s32
#define L2_CVTT vcvtq_s32_f32
#define L2_CASTI vreinterpretq_s32_f32
#define L2_MULF vmulq_f32
#define L2_ADDF vaddq_f32
#define L2_BLEND(a,b,m) vbslq_s32 (vreinterpretq_u32_s32 (m), b, a)
#define L2_MAX vmaxq_s32
#define L2_MAX0(x) vmaxq_s32 (x, vdupq_n_s32 (0))

#if defined(__aarch64__) || defined(_M_ARM64)
#define L2_FMA(a,b,c) vfmaq_f32 (c, a, b)
#define L2_ANY(x) (vmaxvq_u32 (vreinterpretq_u32_s32 (x)) != 0)
#define L2_HSUM(x) ((uint32_t) vaddvq_s32 (x))
#else
#define L2_FMA(a,b,c) vmlaq_f32 (c, a, b)
#define L2_ANY(x) (vget_lane_u32 (vreinterpret_u32_s32 (vorr_s32 (vget_low_s32 (x), vget_high_s32 (x))), 0) | \
                   vget_lane_u32 (vreinterpret_u32_s32 (vorr_s32 (vget_low_s32 (x), vget_high_s32 (x))), 1))

static __inline uint32_t L2_HSUM (int32x4_t x)
{
    int32x2_t s = vadd_s32 (vget_low_s32 (x), vget_high_s32 (x));
    return (uint32_t) vget_lane_s32 (vpadd_s32 (s, s), 0);
}
#endif

#elif defined(__AVX2__)

#define L2_W 8
#define L2_T __m256i
#define L2_F __m256
#define L2_LOAD(p) _mm256_loadu_si256 ((const __m256i *) (p))
#define L2_STORE(p,x) _mm256_storeu_si256 ((__m256i *) (p), x)
#define L2_SET1(x) _mm256_set1_epi32 (x)
#define L2_SET1F(x) _mm256_set1_ps (x)
#define L2_ZERO() _mm256_setzero_si256 ()
#define L2_ADD _mm256_add_epi32
#define L2_SUB _mm256_sub_epi32
#define L2_OR _mm256_or_si256
#define L2_AND _mm256_and_si256
#define L2_ANDNOT _mm256_andnot_si256
#define L2_XOR _mm256_xor_si256
#define L2_SRLI _mm256_srli_epi32
#define L2_SRAI _mm256_srai_epi32
#define L2_CMPEQ _mm256_cmpeq_epi32
#define L2_CMPGT _mm256_cmpgt_epi32
#define L2_ABS(x) _mm256_abs_epi32 (x)
#define L2_CVT _mm256_cvtepi32_ps
#define L2_CVTT _mm256_cvttps_epi32
#define L2_CASTI _mm256_castps_si256
#define L2_MULF _mm256_mul_ps
#define L2_ADDF _mm256_add_ps
#define L2_ANY(x) (!_mm256_testz_si256 (x, x))
#define L2_BLEND(a,b,m) _mm256_blendv_epi8 (a, b, m)
#define L2_MAX _mm256_max_epi32
#define L2_MAX0(x) _mm256_max_epi32 (x, _mm256_setzero_si256 ())

static __inline uint32_t L2_HSUM (__m256i x)
{
    __m128i s = _mm_add_epi32 (_mm256_castsi256_si128 (x), _mm256_extracti128_si256 (x, 1));
    s = _mm_add_epi32 (s, _mm_shuffle_epi32 (s, 0x4e));
    s = _mm_add_epi32 (s, _mm_shuffle_epi32 (s, 0xb1));
    return (uint32_t) _mm_cvtsi128_si32 (s);
}

#else

#define L2_W 4
#define L2_T __m128i
#define L2_F __m128
#define L2_LOAD(p) _mm_loadu_si128 ((const __m128i *) (p))
#define L2_STORE(p,x) _mm_storeu_si128 ((__m128i *) (p), x)
#define L2_SET1(x) _mm_set1_epi32 (x)
#define L2_SET1F(x) _mm_set1_ps (x)
#define L2_ZERO() _mm_setzero_si128 ()
#define L2_ADD _mm_add_epi32
#define L2_SUB _mm_sub_epi32
#define L2_OR _mm_or_si128
#define L2_AND _mm_and_si128
#define L2_ANDNOT _mm_andnot_si128
#define L2_XOR _mm_xor_si128
#define L2_SRLI _mm_srli_epi32
#define L2_SRAI _mm_srai_epi32
#define L2_CMPEQ _mm_cmpeq_epi32
#define L2_CMPGT _mm_cmpgt_epi32
#define L2_ABS(x) _mm_sub_epi32 (_mm_xor_si128 (x, _mm_srai_epi32 (x, 31)), _mm_srai_epi32 (x, 31))
#define L2_CVT _mm_cvtepi32_ps
#define L2_CVTT _mm_cvttps_epi32
#define L2_CASTI _mm_castps_si128
#define L2_MULF _mm_mul_ps
#define L2_ADDF _mm_add_ps
#define L2_ANY(x) (_mm_movemask_epi8 (x) != 0)
#define L2_BLEND(a,b,m) _mm_or_si128 (_mm_andnot_si128 (m, a), _mm_and_si128 (m, b))
#define L2_MAX(a,b) _mm_or_si128 (_mm_andnot_si128 (_mm_cmpgt_epi32 (b, a), a), _mm_and_si128 (_mm_cmpgt_epi32 (b, a), b))
#define L2_MAX0(x) _mm_andnot_si128 (_mm_srai_epi32 (x, 31), x)

static __inline uint32_t L2_HSUM (__m128i s)
{
    s = _mm_add_epi32 (s, _mm_shuffle_epi32 (s, 0x4e));
    s = _mm_add_epi32 (s, _mm_shuffle_epi32 (s, 0xb1));
    return (uint32_t) _mm_cvtsi128_si32 (s);
}

#endif

// On AArch64, the log2 of 16 values at once with the table itself: the integer part from the
// leading zero count, and the 8 fraction bits (the ones after the leading 1) gathered from the
// four vectors with one TBL and looked up in log2_table [] (four 64-byte TBL / TBX lookups).

#if defined(L2_NEON) && (defined(__aarch64__) || defined(_M_ARM64))
#define L2_TBL16

typedef struct {
    uint8x16x4_t t [4];             // log2_table [], in four 64-byte parts
    uint8x16_t narrow, widen [4];   // TBL indexes: the top byte of each lane; a byte to a lane
} L2Table;

static __inline void log2_table_init (L2Table *tb)
{
    static const uint8_t narrow [16] = { 3, 7, 11, 15, 19, 23, 27, 31, 35, 39, 43, 47, 51, 55, 59, 63 };
    uint8_t widen [16];
    int i, k;

    for (i = 0; i < 4; ++i)
        tb->t [i] = vld1q_u8_x4 (log2_table + i * 64);

    tb->narrow = vld1q_u8 (narrow);

    for (k = 0; k < 4; ++k) {
        for (i = 0; i < 16; ++i)
            widen [i] = (i & 3) ? 255 : k * 4 + (i >> 2);

        tb->widen [k] = vld1q_u8 (widen);
    }
}

#define L2_TOP(k) uint32x4_t u##k = vreinterpretq_u32_s32 (vabsq_s32 (x##k)), c##k;                    \
    u##k = vsraq_n_u32 (u##k, u##k, 9);                                                             \
    c##k = vclzq_u32 (u##k);                                                                        \
    u##k = vshlq_u32 (u##k, vreinterpretq_s32_u32 (vaddq_u32 (c##k, one)));    /* (fraction on top) */

#define L2_OUT(k) (*l##k = vreinterpretq_s32_u32 (vsliq_n_u32 (vreinterpretq_u32_u8 (vqtbl1q_u8 (e, tb->widen [k])), \
                                                               vsubq_u32 (n32, c##k), 8)))

#if defined(__GNUC__)
static __inline__ __attribute__ ((always_inline))
#else
static __inline
#endif
void log2_x16 (const L2Table *tb, int32x4_t x0, int32x4_t x1, int32x4_t x2, int32x4_t x3,
               int32x4_t *l0, int32x4_t *l1, int32x4_t *l2, int32x4_t *l3)
{
    const uint32x4_t one = vdupq_n_u32 (1), n32 = vdupq_n_u32 (32);
    const uint8x16_t n64 = vdupq_n_u8 (64);
    L2_TOP (0) L2_TOP (1) L2_TOP (2) L2_TOP (3)
    uint8x16x4_t tops = { { vreinterpretq_u8_u32 (u0), vreinterpretq_u8_u32 (u1), vreinterpretq_u8_u32 (u2), vreinterpretq_u8_u32 (u3) } };
    uint8x16_t i = vqtbl4q_u8 (tops, tb->narrow), e = vqtbl4q_u8 (tb->t [0], i);

    e = vqtbx4q_u8 (e, tb->t [1], i = vsubq_u8 (i, n64));
    e = vqtbx4q_u8 (e, tb->t [2], i = vsubq_u8 (i, n64));
    e = vqtbx4q_u8 (e, tb->t [3], vsubq_u8 (i, n64));
    L2_OUT (0); L2_OUT (1); L2_OUT (2); L2_OUT (3);
}

#endif

#if defined(__AVX2__) && defined(__FMA__)
#define L2_FMA(a,b,c) _mm256_fmadd_ps (a, b, c)
#elif !defined(L2_NEON)
#define L2_FMA(a,b,c) L2_ADDF (L2_MULF (a, b), c)
#endif

// The log2 (as in log2buffer) of each lane, or 0 for zero lanes. Magnitudes below 2^24
// convert to float exactly; larger ones are halved and their low 7 bits cleared first (which
// leaves at most 24 significant bits, and doesn't touch the 9 that matter), and get 256 back.

#if defined(__GNUC__)
static __inline__ __attribute__ ((always_inline)) L2_T log2_lanes (L2_T v)
#elif defined(_MSC_VER)
static __forceinline L2_T log2_lanes (L2_T v)
#else
static L2_T log2_lanes (L2_T v)
#endif
{
    L2_T a = L2_ABS (v), below24, x, e8;
    L2_F xf, f;

    a = L2_ADD (a, L2_SRLI (a, 9));                         // (as unsigned; can't carry out)
    below24 = L2_CMPEQ (L2_SRLI (a, 24), L2_ZERO ());
    x = L2_BLEND (L2_ANDNOT (L2_SET1 (0x7f), L2_SRLI (a, 1)), a, below24);
    e8 = L2_SRLI (L2_CASTI (L2_CVT (x)), 15);               // (biased exponent << 8) | index
    xf = L2_MULF (L2_CVT (L2_AND (e8, L2_SET1 (0xff))), L2_SET1F (1.0f / 256.0f));
    f = L2_FMA (xf, L2_SET1F (L2_C5), L2_SET1F (L2_C4));
    f = L2_FMA (f, xf, L2_SET1F (L2_C3));
    f = L2_FMA (f, xf, L2_SET1F (L2_C2));
    f = L2_FMA (f, xf, L2_SET1F (L2_C1));
    f = L2_FMA (f, xf, L2_SET1F (L2_C0));
    e8 = L2_ADD (e8, L2_CVTT (f));                          // + (log2_table [index] - index)
    e8 = L2_SUB (e8, L2_ADD (L2_AND (below24, L2_SET1 (256)), L2_SET1 ((126 << 8) - 256)));
    return L2_MAX0 (e8);                                    // (zero lanes are negative here)
}

#endif
