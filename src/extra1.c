////////////////////////////////////////////////////////////////////////////
//                           **** WAVPACK ****                            //
//                  Hybrid Lossless Wavefile Compressor                   //
//                Copyright (c) 1998 - 2025 David Bryant                  //
//                          All Rights Reserved.                          //
//      Distributed under the BSD Software License (see license.txt)      //
////////////////////////////////////////////////////////////////////////////

// extra1.c

// This module handles the "extra" mode for mono files.

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "wavpack_local.h"

// This flag causes this module to take into account the size of the header
// (which grows with more decorrelation passes) when making decisions about
// adding additional passes (as opposed to just considering the resulting
// magnitude of the residuals). With really long blocks it seems to actually
// hurt compression (for reasons I cannot explain), but with short blocks it
// works okay, so we're enabling it for now.

#define USE_OVERHEAD

// If the log2 value of any sample in a buffer being scanned exceeds this value,
// we abandon that configuration. This prevents us from going down paths that
// are wildly unstable.

#define LOG_LIMIT 6912
#define PRIME_SAMPLES 2048     // (the samples used to "prime" a pass, in reverse)

//#define EXTRA_DUMP        // dump generated filter data  error_line()

#ifdef OPT_ASM_X86
    #define PACK_DECORR_MONO_PASS_CONT pack_decorr_mono_pass_cont_x86
#elif defined(OPT_ASM_X64) && (defined (_WIN64) || defined(__CYGWIN__) || defined(__MINGW64__) || defined(__midipix__))
    #define PACK_DECORR_MONO_PASS_CONT pack_decorr_mono_pass_cont_x64win
#elif defined(OPT_ASM_X64)
    #define PACK_DECORR_MONO_PASS_CONT pack_decorr_mono_pass_cont_x64
#endif

#ifdef PACK_DECORR_MONO_PASS_CONT
    void ASMCALL PACK_DECORR_MONO_PASS_CONT (int32_t *out_buffer, int32_t *in_buffer,  struct decorr_pass *dpp, int32_t sample_count);
#endif

typedef struct {
    int32_t *sampleptrs [MAX_NTERMS+2];
    struct decorr_pass dps [MAX_NTERMS];
    int nterms, log_limit;
    uint32_t best_bits;
} WavpackExtraInfo;

static void decorr_mono_pass (int32_t *in_samples, int32_t *out_samples, uint32_t num_samples, struct decorr_pass *dpp, int dir)
{
    int32_t cont_samples = 0;
    int m = 0, i;

#ifdef PACK_DECORR_MONO_PASS_CONT
    if (num_samples > 16 && dir > 0) {
        int32_t pre_samples = (dpp->term > MAX_TERM) ? 2 : dpp->term;
        cont_samples = num_samples - pre_samples;
        num_samples = pre_samples;
    }
#endif

    dpp->sum_A = 0;

    if (dir < 0) {
        out_samples += (num_samples + cont_samples - 1);
        in_samples += (num_samples + cont_samples - 1);
        dir = -1;
    }
    else
        dir = 1;

    dpp->weight_A = restore_weight (store_weight (dpp->weight_A));

    for (i = 0; i < 8; ++i)
        dpp->samples_A [i] = wp_exp2s (wp_log2s (dpp->samples_A [i]));

    if (dpp->term > MAX_TERM) {
        while (num_samples--) {
            int32_t left, sam_A;

            if (dpp->term & 1)
                sam_A = 2 * dpp->samples_A [0] - dpp->samples_A [1];
            else
                sam_A = (3 * dpp->samples_A [0] - dpp->samples_A [1]) >> 1;

            dpp->samples_A [1] = dpp->samples_A [0];
            dpp->samples_A [0] = left = in_samples [0];

            left -= apply_weight (dpp->weight_A, sam_A);
            update_weight (dpp->weight_A, dpp->delta, sam_A, left);
            dpp->sum_A += dpp->weight_A;
            out_samples [0] = left;
            in_samples += dir;
            out_samples += dir;
        }
    }
    else if (dpp->term > 0) {
        while (num_samples--) {
            int k = (m + dpp->term) & (MAX_TERM - 1);
            int32_t left, sam_A;

            sam_A = dpp->samples_A [m];
            dpp->samples_A [k] = left = in_samples [0];
            m = (m + 1) & (MAX_TERM - 1);

            left -= apply_weight (dpp->weight_A, sam_A);
            update_weight (dpp->weight_A, dpp->delta, sam_A, left);
            dpp->sum_A += dpp->weight_A;
            out_samples [0] = left;
            in_samples += dir;
            out_samples += dir;
        }
    }

    if (m && dpp->term > 0 && dpp->term <= MAX_TERM) {
        int32_t temp_A [MAX_TERM];
        int k;

        memcpy (temp_A, dpp->samples_A, sizeof (dpp->samples_A));

        for (k = 0; k < MAX_TERM; k++) {
            dpp->samples_A [k] = temp_A [m];
            m = (m + 1) & (MAX_TERM - 1);
        }
    }

#ifdef PACK_DECORR_MONO_PASS_CONT
    if (cont_samples)
        PACK_DECORR_MONO_PASS_CONT (out_samples, in_samples, dpp, cont_samples);
#endif
}

static void decorr_mono_pass_reverse (int32_t *in_samples, int32_t *out_samples, uint32_t num_samples, struct decorr_pass *dpp)
{
    if (num_samples < 2048) {
        int passes = (2048 + num_samples - 1) / num_samples;    // i.e., ceil (2048.0 / num_samples)

        while (passes--)
            decorr_mono_pass (in_samples, out_samples, num_samples, dpp, -1);
    }
    else
        decorr_mono_pass (in_samples, out_samples, 2048, dpp, -1);
}

static void reverse_mono_decorr (struct decorr_pass *dpp)
{
    if (dpp->term > MAX_TERM) {
        int32_t sam_A;

        if (dpp->term & 1)
            sam_A = 2 * dpp->samples_A [0] - dpp->samples_A [1];
        else
            sam_A = (3 * dpp->samples_A [0] - dpp->samples_A [1]) >> 1;

        dpp->samples_A [1] = dpp->samples_A [0];
        dpp->samples_A [0] = sam_A;

        if (dpp->term & 1)
            sam_A = 2 * dpp->samples_A [0] - dpp->samples_A [1];
        else
            sam_A = (3 * dpp->samples_A [0] - dpp->samples_A [1]) >> 1;

        dpp->samples_A [1] = sam_A;
    }
    else if (dpp->term > 1) {
        int i = 0, j = dpp->term - 1, cnt = dpp->term / 2;

        while (cnt--) {
            i &= (MAX_TERM - 1);
            j &= (MAX_TERM - 1);
            dpp->samples_A [i] ^= dpp->samples_A [j];
            dpp->samples_A [j] ^= dpp->samples_A [i];
            dpp->samples_A [i++] ^= dpp->samples_A [j--];
        }

//      CLEAR (dpp->samples_A);
    }
}

// Run pass tindex of dpp over the block: prime it (as decorr_mono_pass_reverse() does), store its
// starting state in dpp [tindex], and run it forward over the first forward_samples samples (all
// of them in decorr_mono_buffer()), leaving its state at that point in *state (if not NULL).

static void decorr_mono_buffer_part (int32_t *samples, int32_t *outsamples, uint32_t num_samples, struct decorr_pass *dpp, int tindex,
    uint32_t forward_samples, struct decorr_pass *state)
{
    struct decorr_pass dp, *dppi = dpp + tindex;
    int delta = dppi->delta, pre_delta, term = dppi->term;

    if (delta == 7)
        pre_delta = 7;
    else if (delta < 2)
        pre_delta = 3;
    else
        pre_delta = delta + 1;

    CLEAR (dp);
    dp.term = term;
    dp.delta = pre_delta;
    decorr_mono_pass_reverse (samples, outsamples, num_samples, &dp);
    dp.delta = delta;

    if (tindex == 0)
        reverse_mono_decorr (&dp);
    else
        CLEARA (dp.samples_A);

    memcpy (dppi->samples_A, dp.samples_A, sizeof (dp.samples_A));
    dppi->weight_A = dp.weight_A;

    if (delta == 0) {
        dp.delta = 1;
        decorr_mono_pass (samples, outsamples, num_samples, &dp, 1);
        dp.delta = 0;
        memcpy (dp.samples_A, dppi->samples_A, sizeof (dp.samples_A));
        dppi->weight_A = dp.weight_A = dp.sum_A / num_samples;
    }

//    if (memcmp (dppi, &dp, sizeof (dp)))
//      error_line ("decorr_passes don't match, delta = %d", delta);

    decorr_mono_pass (samples, outsamples, forward_samples, &dp, 1);

    if (state)
        *state = dp;
}

static void decorr_mono_buffer (int32_t *samples, int32_t *outsamples, uint32_t num_samples, struct decorr_pass *dpp, int tindex)
{
    decorr_mono_buffer_part (samples, outsamples, num_samples, dpp, tindex, num_samples, NULL);
}

// Run passes first to last - 1 of info->dps over the block, from info->sampleptrs [first] to
// info->sampleptrs [last], as decorr_mono_buffer() for each would (including the starting states
// stored in info->dps), except that the intermediate buffers are left incomplete (they're never
// used again without being redone). With SIMD, each pass is primed and run on its own only over
// the first PRIME_SAMPLES samples (all the next pass needs), and then all the passes are run
// together over the rest; a delta of 0 needs each pass's complete input (for its averaging pass),
// so then (and for short blocks) the passes are run one by one.

static void decorr_mono_passes (WavpackExtraInfo *info, int first, int last, uint32_t num_samples)
{
    int j;

#ifdef DECORR_PASSES_SIMD
    struct decorr_pass chain_passes [MAX_NTERMS];

    for (j = first; j < last && info->dps [j].delta; ++j);

    if (j == last && last > first && num_samples >= PRIME_SAMPLES * 2) {
        for (j = first; j < last; ++j)
            decorr_mono_buffer_part (info->sampleptrs [j], info->sampleptrs [j+1], num_samples, info->dps, j, PRIME_SAMPLES, chain_passes + j - first);

        memcpy (info->sampleptrs [last] + PRIME_SAMPLES, info->sampleptrs [first] + PRIME_SAMPLES, (num_samples - PRIME_SAMPLES) * sizeof (int32_t));
        decorr_passes_simd (chain_passes, last - first, info->sampleptrs [last] + PRIME_SAMPLES, num_samples - PRIME_SAMPLES, 1);
        return;
    }
#endif

    for (j = first; j < last; ++j)
        decorr_mono_buffer (info->sampleptrs [j], info->sampleptrs [j+1], num_samples, info->dps, j);
}

#if (defined(__SSE2__) || defined(_M_X64) || defined(__ARM_NEON) || defined(__ARM_NEON__) || defined(_M_ARM64)) && \
    !defined(NO_SEARCH_SIMD)

// SIMD for the term search (recurse_mono()): all the candidate terms (1-8, 17 and 18) are tried
// on the same input together, one per lane: with AVX2, 1-8 in the first vector (lane l has term
// l + 1) and 17 and 18 in the first two lanes of the second; with SSE2 or NEON, 1-4, 5-8, and 17
// and 18 in three vectors. Every step loads the last 8 inputs once, and each lane takes the value to
// predict from by permuting them, so the lanes need no history of their own; the first 8
// samples (where the history matters) are done by decorr_mono_pass(). The arithmetic (16-bit
// weights, two PMADDWDs) is the same as the regular modes' SIMD and the assembly. The search
// kernel also sums the log2 of each lane's outputs (as log2buffer() would) and notes any lane
// that reaches the limit, so the outputs themselves are never stored. (With NEON, the weights
// are 32 bits and the arithmetic is apply_weight() exactly, as in the regular modes' NEON code,
// and the limit is checked as the C log2buffer() does it.)

#define SEARCH_SIMD
#include "log2_simd.h"

#define SEARCH_LANE(term) ((term) <= MAX_TERM ? (term) - 1 : (term) - 9)    // (17 -> 8, 18 -> 9)

typedef struct {
    int32_t weight [16], over [16];     // (over [lane] is non-zero if any log2 reached the limit)
    uint32_t sum [16];
} SearchLanes;

#if defined(L2_NEON)

#if defined(__GNUC__)
static __inline__ __attribute__ ((always_inline))
#else
static __inline
#endif
int32x4_t search_res (int32x4_t x, int32x4_t sam, int32x4_t w)
{
#ifdef __aarch64__
    return vsubq_s32 (x, vrshrn_high_n_s64 (vrshrn_n_s64 (vmull_s32 (vget_low_s32 (w), vget_low_s32 (sam)), 10),
                                            vmull_high_s32 (w, sam), 10));
#else
    return vsubq_s32 (x, vcombine_s32 (vrshrn_n_s64 (vmull_s32 (vget_low_s32 (w), vget_low_s32 (sam)), 10),
                                       vrshrn_n_s64 (vmull_s32 (vget_high_s32 (w), vget_high_s32 (sam)), 10)));
#endif
}

// the weight update: delta signed by sam, then added or subtracted (or not) by the sign of res

#define SEARCH_UPDATE(w,sam,res) do {                                                               \
    int32x4_t d_ = vandq_s32 (vbslq_s32 (vcltq_s32 (sam, zero), ndlt, dlt), vreinterpretq_s32_u32 (vtstq_s32 (sam, sam))); \
    w = vbslq_s32 (vcltq_s32 (res, zero), vsubq_s32 (w, d_), vbslq_s32 (vcgtq_s32 (res, zero), vaddq_s32 (w, d_), w)); \
} while (0)

// one vector of a step (the result in r##v), and the log2 sums and maxima of the results: on
// AArch64, of four vectors at once (see log2_x16())

#define SEARCH_VEC(v,sam) int32x4_t r##v = search_res (x, sam, w##v); SEARCH_UPDATE (w##v, sam, r##v)
#define SEARCH_ACC(v,log) (sum##v = vaddq_s32 (sum##v, log), max##v = vmaxq_s32 (max##v, log))

#ifdef L2_TBL16
#define SEARCH_LOG2_4(a,b,c,d) do { int32x4_t la_, lb_, lc_, ld_;                                   \
    log2_x16 (&tb, r##a, r##b, r##c, r##d, &la_, &lb_, &lc_, &ld_);                                \
    SEARCH_ACC (a, la_); SEARCH_ACC (b, lb_); SEARCH_ACC (c, lc_); SEARCH_ACC (d, ld_); } while (0)
#define SEARCH_LOG2_3(a,b,c) do { int32x4_t la_, lb_, lc_, ld_;                                     \
    log2_x16 (&tb, r##a, r##b, r##c, zero, &la_, &lb_, &lc_, &ld_);                                \
    SEARCH_ACC (a, la_); SEARCH_ACC (b, lb_); SEARCH_ACC (c, lc_); (void) ld_; } while (0)
#define SEARCH_TABLE L2Table tb; log2_table_init (&tb);
#else
#define SEARCH_LOG2_4(a,b,c,d) do { SEARCH_ACC (a, log2_lanes (r##a)); SEARCH_ACC (b, log2_lanes (r##b)); \
    SEARCH_ACC (c, log2_lanes (r##c)); SEARCH_ACC (d, log2_lanes (r##d)); } while (0)
#define SEARCH_LOG2_3(a,b,c) do { SEARCH_ACC (a, log2_lanes (r##a)); SEARCH_ACC (b, log2_lanes (r##b)); \
    SEARCH_ACC (c, log2_lanes (r##c)); } while (0)
#define SEARCH_TABLE
#endif

#define SEARCH_LIMIT(limit) ((limit) && (limit) < (9 << 8) ? (9 << 8) : (limit))   // (as log2buffer() in C)

#if defined(__GNUC__)
static __inline__ __attribute__ ((always_inline))
#else
static
#endif
void search_mono_lanes (const int32_t *in, int32_t start, int32_t end, SearchLanes *sl, int delta, int limit, int do_log2)
{
    const int32x4_t zero = vdupq_n_s32 (0), dlt = vdupq_n_s32 (delta), ndlt = vdupq_n_s32 (-delta);
    const int32x4_t lim = vdupq_n_s32 (SEARCH_LIMIT (limit) - 1);
    const uint32x4_t m17 = vreinterpretq_u32_s32 (vsetq_lane_s32 (-1, zero, 0));
    int32x4_t w0 = vld1q_s32 (sl->weight), w1 = vld1q_s32 (sl->weight + 4), w2 = vld1q_s32 (sl->weight + 8);
    int32x4_t sum0 = zero, sum1 = zero, sum2 = zero, max0 = zero, max1 = zero, max2 = zero;
    int32_t i;
    SEARCH_TABLE

    for (i = start; i < end; ++i) {
        int32x4_t x = vdupq_n_s32 (in [i]), p1 = vdupq_n_s32 (in [i-1]);
        int32x4_t dd = vsubq_s32 (p1, vdupq_n_s32 (in [i-2]));
        int32x4_t q0 = vrev64q_s32 (vld1q_s32 (in + i - 4)), q1 = vrev64q_s32 (vld1q_s32 (in + i - 8));
        int32x4_t sam0 = vextq_s32 (q0, q0, 2), sam1 = vextq_s32 (q1, q1, 2);    // (the 4 inputs reversed)
        int32x4_t sam2 = vbslq_s32 (m17, vaddq_s32 (p1, dd), vaddq_s32 (p1, vshrq_n_s32 (dd, 1)));

        SEARCH_VEC (0, sam0);
        SEARCH_VEC (1, sam1);
        SEARCH_VEC (2, sam2);

        if (do_log2)
            SEARCH_LOG2_3 (0, 1, 2);
    }

    vst1q_s32 (sl->weight, w0);
    vst1q_s32 (sl->weight + 4, w1);
    vst1q_s32 (sl->weight + 8, w2);
    vst1q_s32 ((int32_t *) sl->sum, sum0);
    vst1q_s32 ((int32_t *) sl->sum + 4, sum1);
    vst1q_s32 ((int32_t *) sl->sum + 8, sum2);
    vst1q_s32 (sl->over, vreinterpretq_s32_u32 (vcgtq_s32 (max0, lim)));
    vst1q_s32 (sl->over + 4, vreinterpretq_s32_u32 (vcgtq_s32 (max1, lim)));
    vst1q_s32 (sl->over + 8, vreinterpretq_s32_u32 (vcgtq_s32 (max2, lim)));
}

#elif defined(__AVX2__)

#define SEARCH_RES(x,sam,w) _mm256_sub_epi32 (_mm256_sub_epi32 (x,                                  \
    _mm256_srai_epi32 (_mm256_madd_epi16 (_mm256_or_si256 (_mm256_slli_epi32 (_mm256_and_si256 (sam, \
        low15), 16), one), w), 10)),                                                                \
    _mm256_slli_epi32 (_mm256_madd_epi16 (_mm256_and_si256 (_mm256_slli_epi32 (sam, 1), himask), w), 5))

#if defined(__GNUC__)
static __inline__ __attribute__ ((always_inline))
#elif defined(_MSC_VER)
static __forceinline
#else
static
#endif
void search_mono_lanes (const int32_t *in, int32_t start, int32_t end, SearchLanes *sl, int delta, int limit, int do_log2)
{
    const __m256i himask = _mm256_set1_epi32 ((int32_t) 0xffff0000), low15 = _mm256_set1_epi32 (0x7fff);
    const __m256i one = _mm256_set1_epi32 (1), rev = _mm256_setr_epi32 (7, 6, 5, 4, 3, 2, 1, 0);
    const __m256i dlt = _mm256_set1_epi32 (delta << 16), round = _mm256_set1_epi32 (512);
    __m256i w0 = _mm256_or_si256 (_mm256_slli_epi32 (_mm256_loadu_si256 ((__m256i *) sl->weight), 16), round);
    __m256i w1 = _mm256_or_si256 (_mm256_slli_epi32 (_mm256_loadu_si256 ((__m256i *) (sl->weight + 8)), 16), round);
    __m256i sum0 = _mm256_setzero_si256 (), sum1 = sum0, max0 = sum0, max1 = sum0;
    int32_t i;

    for (i = start; i < end; ++i) {
        __m256i x = _mm256_set1_epi32 (in [i]), p1 = _mm256_set1_epi32 (in [i-1]);
        __m256i dd = _mm256_sub_epi32 (p1, _mm256_set1_epi32 (in [i-2]));
        __m256i sam0 = _mm256_permutevar8x32_epi32 (_mm256_loadu_si256 ((const __m256i *) (in + i - 8)), rev);
        __m256i sam1 = _mm256_blend_epi32 (_mm256_add_epi32 (p1, _mm256_srai_epi32 (dd, 1)), _mm256_add_epi32 (p1, dd), 0x01);
        __m256i res0 = SEARCH_RES (x, sam0, w0), res1 = SEARCH_RES (x, sam1, w1);

        w0 = _mm256_add_epi32 (w0, _mm256_sign_epi32 (_mm256_sign_epi32 (dlt, sam0), res0));
        w1 = _mm256_add_epi32 (w1, _mm256_sign_epi32 (_mm256_sign_epi32 (dlt, sam1), res1));

        if (do_log2) {
            __m256i log0 = log2_lanes (res0), log1 = log2_lanes (res1);

            sum0 = _mm256_add_epi32 (sum0, log0);
            sum1 = _mm256_add_epi32 (sum1, log1);
            max0 = _mm256_max_epi32 (max0, log0);
            max1 = _mm256_max_epi32 (max1, log1);
        }
    }

    _mm256_storeu_si256 ((__m256i *) sl->weight, _mm256_srai_epi32 (w0, 16));
    _mm256_storeu_si256 ((__m256i *) (sl->weight + 8), _mm256_srai_epi32 (w1, 16));
    _mm256_storeu_si256 ((__m256i *) sl->sum, sum0);
    _mm256_storeu_si256 ((__m256i *) (sl->sum + 8), sum1);
    _mm256_storeu_si256 ((__m256i *) sl->over, _mm256_cmpgt_epi32 (max0, _mm256_set1_epi32 (limit - 1)));
    _mm256_storeu_si256 ((__m256i *) (sl->over + 8), _mm256_cmpgt_epi32 (max1, _mm256_set1_epi32 (limit - 1)));
}

#else

#ifdef __SSSE3__
#include <tmmintrin.h>
#define SEARCH_UPDATE(w,sam,res) (w = _mm_add_epi32 (w, _mm_sign_epi32 (_mm_sign_epi32 (dlt, sam), res)))
#else
#define SEARCH_UPDATE(w,sam,res) do {                                                               \
    __m128i sign_ = _mm_srai_epi32 (_mm_xor_si128 (sam, res), 31), zero_ = _mm_setzero_si128 ();    \
    __m128i dlt_ = _mm_andnot_si128 (_mm_cmpeq_epi32 (res, zero_), _mm_andnot_si128 (_mm_cmpeq_epi32 (sam, zero_), dlt)); \
    w = _mm_add_epi32 (w, _mm_sub_epi32 (_mm_xor_si128 (dlt_, sign_), sign_));                      \
} while (0)
#endif

#define SEARCH_RES(x,sam,w) _mm_sub_epi32 (_mm_sub_epi32 (x,                                        \
    _mm_srai_epi32 (_mm_madd_epi16 (_mm_or_si128 (_mm_slli_epi32 (_mm_and_si128 (sam, low15), 16), one), w), 10)), \
    _mm_slli_epi32 (_mm_madd_epi16 (_mm_and_si128 (_mm_slli_epi32 (sam, 1), himask), w), 5))

#define SEARCH_VEC(v,sam) do {                                                                      \
    __m128i res = SEARCH_RES (x, sam, w##v);                                                        \
    SEARCH_UPDATE (w##v, sam, res);                                                                 \
    if (do_log2) {                                                                                  \
        __m128i log = log2_lanes (res);                                                             \
        sum##v = _mm_add_epi32 (sum##v, log);                                                       \
        over = _mm_or_si128 (over, _mm_and_si128 (_mm_cmpgt_epi32 (log, lim), _mm_set1_epi32 (1 << v))); \
    }                                                                                               \
} while (0)

#if defined(__GNUC__)
static __inline__ __attribute__ ((always_inline))
#elif defined(_MSC_VER)
static __forceinline
#else
static
#endif
void search_mono_lanes (const int32_t *in, int32_t start, int32_t end, SearchLanes *sl, int delta, int limit, int do_log2)
{
    const __m128i himask = _mm_set1_epi32 ((int32_t) 0xffff0000), low15 = _mm_set1_epi32 (0x7fff);
    const __m128i one = _mm_set1_epi32 (1), round = _mm_set1_epi32 (512), dlt = _mm_set1_epi32 (delta << 16);
    const __m128i lim = _mm_set1_epi32 (limit - 1), m17 = _mm_setr_epi32 (-1, 0, 0, 0);
    __m128i w0 = _mm_or_si128 (_mm_slli_epi32 (_mm_loadu_si128 ((__m128i *) sl->weight), 16), round);
    __m128i w1 = _mm_or_si128 (_mm_slli_epi32 (_mm_loadu_si128 ((__m128i *) (sl->weight + 4)), 16), round);
    __m128i w2 = _mm_or_si128 (_mm_slli_epi32 (_mm_loadu_si128 ((__m128i *) (sl->weight + 8)), 16), round);
    __m128i sum0 = _mm_setzero_si128 (), sum1 = sum0, sum2 = sum0, over = sum0;
    int32_t i, l;

    for (i = start; i < end; ++i) {
        __m128i x = _mm_set1_epi32 (in [i]), p1 = _mm_set1_epi32 (in [i-1]);
        __m128i dd = _mm_sub_epi32 (p1, _mm_set1_epi32 (in [i-2]));
        __m128i sam0 = _mm_shuffle_epi32 (_mm_loadu_si128 ((const __m128i *) (in + i - 4)), 0x1b);
        __m128i sam1 = _mm_shuffle_epi32 (_mm_loadu_si128 ((const __m128i *) (in + i - 8)), 0x1b);
        __m128i s17 = _mm_add_epi32 (p1, dd), s18 = _mm_add_epi32 (p1, _mm_srai_epi32 (dd, 1));
        __m128i sam2 = _mm_or_si128 (_mm_and_si128 (m17, s17), _mm_andnot_si128 (m17, s18));

        SEARCH_VEC (0, sam0);
        SEARCH_VEC (1, sam1);
        SEARCH_VEC (2, sam2);
    }

    _mm_storeu_si128 ((__m128i *) sl->weight, _mm_srai_epi32 (w0, 16));
    _mm_storeu_si128 ((__m128i *) (sl->weight + 4), _mm_srai_epi32 (w1, 16));
    _mm_storeu_si128 ((__m128i *) (sl->weight + 8), _mm_srai_epi32 (w2, 16));
    _mm_storeu_si128 ((__m128i *) sl->sum, sum0);
    _mm_storeu_si128 ((__m128i *) (sl->sum + 4), sum1);
    _mm_storeu_si128 ((__m128i *) (sl->sum + 8), sum2);
    _mm_storeu_si128 ((__m128i *) (sl->over + 12), over);

    for (l = 0; l < 12; ++l)
        sl->over [l] = sl->over [12 + (l & 3)] & (1 << (l >> 2));
}

#endif

static void search_mono_prime (const int32_t *in, int32_t end, SearchLanes *sl, int delta)
{
    search_mono_lanes (in, MAX_TERM, end, sl, delta, 0, 0);
}

static void search_mono_run (const int32_t *in, int32_t end, SearchLanes *sl, int delta, int limit)
{
    search_mono_lanes (in, MAX_TERM, end, sl, delta, limit, 1);
}

// Find what decorr_mono_buffer() followed by LOG2BUFFER() would give for each of the terms 1-8,
// 17 and 18 (in bits [term]), for pass tindex with the specified delta. Returns FALSE (and does
// nothing) for a delta of 0 or blocks shorter than 2048 samples, which the regular code handles.

static int search_mono_terms (int32_t *samples, int32_t num_samples, int tindex, int delta, int limit, uint32_t *bits)
{
    static const int terms [] = { 1, 2, 3, 4, 5, 6, 7, 8, 17, 18 };
    int32_t rev_samples [2048], out_samples [MAX_TERM];
    uint32_t pre_bits [10];
    int pre_delta, i, t;
    SearchLanes sl;

    if (!delta || num_samples < 2048)
        return FALSE;

    if (delta == 7)
        pre_delta = 7;
    else if (delta < 2)
        pre_delta = 3;
    else
        pre_delta = delta + 1;

    // the priming pass (as decorr_mono_pass_reverse() does it), forwards on a reversed copy

    for (i = 0; i < 2048; ++i)
        rev_samples [i] = samples [2047 - i];

    CLEAR (sl);

    for (t = 0; t < 10; ++t) {
        struct decorr_pass dp;

        CLEAR (dp);
        dp.term = terms [t];
        dp.delta = pre_delta;
        decorr_mono_pass (rev_samples, out_samples, MAX_TERM, &dp, 1);
        sl.weight [SEARCH_LANE (terms [t])] = dp.weight_A;
    }

    search_mono_prime (rev_samples, 2048, &sl, pre_delta);

    // each term's history at the end of that pass (2048 steps, so the ring position is 0), then
    // the first 8 samples of the real pass

    for (t = 0; t < 10; ++t) {
        int term = terms [t], lane = SEARCH_LANE (term), k;
        struct decorr_pass dp;

        CLEAR (dp);
        dp.term = term;
        dp.delta = delta;
        dp.weight_A = sl.weight [lane];

        if (term > MAX_TERM) {
            dp.samples_A [0] = samples [0];
            dp.samples_A [1] = samples [1];
        }
        else
            for (k = 0; k < MAX_TERM; ++k)
                dp.samples_A [k] = samples [(term - 1 - k) & (MAX_TERM - 1)];

        if (tindex == 0)
            reverse_mono_decorr (&dp);
        else
            CLEARA (dp.samples_A);

        decorr_mono_pass (samples, out_samples, MAX_TERM, &dp, 1);
        sl.weight [lane] = dp.weight_A;
        pre_bits [t] = LOG2BUFFER (out_samples, MAX_TERM, limit);
    }

    search_mono_run (samples, num_samples, &sl, delta, limit);

    for (t = 0; t < 10; ++t) {
        int lane = SEARCH_LANE (terms [t]);

        if (pre_bits [t] == (uint32_t) -1 || (limit && sl.over [lane]))
            bits [terms [t]] = (uint32_t) -1;
        else
            bits [terms [t]] = pre_bits [t] + sl.sum [lane];
    }

    return TRUE;
}

#endif

static int log2overhead (int first_term, int num_terms)
{
#ifdef USE_OVERHEAD
    if (first_term > MAX_TERM)
        return (4 + num_terms * 2) << 11;
    else
        return (2 + num_terms * 2) << 11;
#else
    return 0;
#endif
}

static void recurse_mono (WavpackStream *wps, WavpackExtraInfo *info, int depth, int delta, uint32_t input_bits)
{
    int term, branches = ((wps->extra_flags & EXTRA_BRANCHES) >> 6) - depth;
    int32_t *samples, *outsamples;
    uint32_t term_bits [22], simd_bits [19], bits;
    int have_bits = FALSE;

    if (branches < 1 || depth + 1 == info->nterms)
        branches = 1;

    CLEARA (term_bits);
    samples = info->sampleptrs [depth];
    outsamples = info->sampleptrs [depth + 1];

#ifdef SEARCH_SIMD
    have_bits = search_mono_terms (samples, wps->wphdr.block_samples, depth, delta, info->log_limit, simd_bits);
#endif

    for (term = 1; term <= 18; ++term) {
        if (term == 17 && branches == 1 && depth + 1 < info->nterms)
            continue;

        if (term > 8 && term < 17)
            continue;

        if ((wps->wpc->config.flags & CONFIG_FAST_FLAG) && (term > 4 && term < 17))
            continue;

        info->dps [depth].term = term;
        info->dps [depth].delta = delta;

        if (have_bits)
            bits = simd_bits [term];
        else {
            decorr_mono_buffer (samples, outsamples, wps->wphdr.block_samples, info->dps, depth);
            bits = LOG2BUFFER (outsamples, wps->wphdr.block_samples, info->log_limit);
        }

        if (bits != (uint32_t) -1 && !(wps->wphdr.flags & HYBRID_FLAG))
            bits += log2overhead (info->dps [0].term, depth + 1);

        if (bits < info->best_bits) {
            if (have_bits)      // (we need this term's pass state and outputs)
                decorr_mono_buffer (samples, outsamples, wps->wphdr.block_samples, info->dps, depth);

            info->best_bits = bits;
            CLEARA (wps->decorr_passes);
            memcpy (wps->decorr_passes, info->dps, sizeof (info->dps [0]) * (depth + 1));
            memcpy (info->sampleptrs [info->nterms + 1], info->sampleptrs [depth + 1], wps->wphdr.block_samples * 4);
        }

        term_bits [term + 3] = bits;
    }

    while (depth + 1 < info->nterms && branches--) {
        uint32_t local_best_bits = input_bits;
        int best_term = 0, i;

        for (i = 0; i < 22; ++i)
            if (term_bits [i] && term_bits [i] < local_best_bits) {
                local_best_bits = term_bits [i];
//              term_bits [i] = 0;
                best_term = i - 3;
            }

        if (!best_term)
            break;

        term_bits [best_term + 3] = 0;

        info->dps [depth].term = best_term;
        info->dps [depth].delta = delta;
        decorr_mono_buffer (samples, outsamples, wps->wphdr.block_samples, info->dps, depth);

//      if (log2buffer (outsamples, wps->wphdr.block_samples * 2, 0) != local_best_bits)
//          error_line ("data doesn't match!");

        recurse_mono (wps, info, depth + 1, delta, local_best_bits);
    }
}

static void delta_mono (WavpackStream *wps, WavpackExtraInfo *info)
{
    int lower = FALSE, delta, d;
    uint32_t bits;

    if (wps->decorr_passes [0].term)
        delta = wps->decorr_passes [0].delta;
    else
        return;

    for (d = delta - 1; d >= 0; --d) {
        int i;

        if (!d && (wps->wphdr.flags & HYBRID_FLAG))
            break;

        for (i = 0; i < info->nterms && wps->decorr_passes [i].term; ++i) {
            info->dps [i].term = wps->decorr_passes [i].term;
            info->dps [i].delta = d;
        }

        decorr_mono_passes (info, 0, i, wps->wphdr.block_samples);

        bits = LOG2BUFFER (info->sampleptrs [i], wps->wphdr.block_samples, info->log_limit);

        if (bits != (uint32_t) -1 && !(wps->wphdr.flags & HYBRID_FLAG))
            bits += log2overhead (wps->decorr_passes [0].term, i);

        if (bits < info->best_bits) {
            lower = TRUE;
            info->best_bits = bits;
            CLEARA (wps->decorr_passes);
            memcpy (wps->decorr_passes, info->dps, sizeof (info->dps [0]) * i);
            memcpy (info->sampleptrs [info->nterms + 1], info->sampleptrs [i], wps->wphdr.block_samples * 4);
        }
        else
            break;
    }

    for (d = delta + 1; !lower && d <= 7; ++d) {
        int i;

        for (i = 0; i < info->nterms && wps->decorr_passes [i].term; ++i) {
            info->dps [i].term = wps->decorr_passes [i].term;
            info->dps [i].delta = d;
        }

        decorr_mono_passes (info, 0, i, wps->wphdr.block_samples);

        bits = LOG2BUFFER (info->sampleptrs [i], wps->wphdr.block_samples, info->log_limit);

        if (bits != (uint32_t) -1 && !(wps->wphdr.flags & HYBRID_FLAG))
            bits += log2overhead (wps->decorr_passes [0].term, i);

        if (bits < info->best_bits) {
            info->best_bits = bits;
            CLEARA (wps->decorr_passes);
            memcpy (wps->decorr_passes, info->dps, sizeof (info->dps [0]) * i);
            memcpy (info->sampleptrs [info->nterms + 1], info->sampleptrs [i], wps->wphdr.block_samples * 4);
        }
        else
            break;
    }
}

static void sort_mono (WavpackStream *wps, WavpackExtraInfo *info)
{
    int reversed = TRUE;
    uint32_t bits;

    while (reversed) {
        int ri, i;

        memcpy (info->dps, wps->decorr_passes, sizeof (wps->decorr_passes));
        reversed = FALSE;

        for (ri = 0; ri < info->nterms && wps->decorr_passes [ri].term; ++ri) {

            if (ri + 1 >= info->nterms || !wps->decorr_passes [ri+1].term)
                break;

            if (wps->decorr_passes [ri].term == wps->decorr_passes [ri+1].term) {
                decorr_mono_buffer (info->sampleptrs [ri], info->sampleptrs [ri+1], wps->wphdr.block_samples, info->dps, ri);
                continue;
            }

            info->dps [ri] = wps->decorr_passes [ri+1];
            info->dps [ri+1] = wps->decorr_passes [ri];

            for (i = ri; i < info->nterms && wps->decorr_passes [i].term; ++i);

            decorr_mono_buffer (info->sampleptrs [ri], info->sampleptrs [ri+1], wps->wphdr.block_samples, info->dps, ri);
            decorr_mono_passes (info, ri + 1, i, wps->wphdr.block_samples);

            bits = LOG2BUFFER (info->sampleptrs [i], wps->wphdr.block_samples, info->log_limit);

            if (bits != (uint32_t) -1 && !(wps->wphdr.flags & HYBRID_FLAG))
                bits += log2overhead (wps->decorr_passes [0].term, i);

            if (bits < info->best_bits) {
                reversed = TRUE;
                info->best_bits = bits;
                CLEARA (wps->decorr_passes);
                memcpy (wps->decorr_passes, info->dps, sizeof (info->dps [0]) * i);
                memcpy (info->sampleptrs [info->nterms + 1], info->sampleptrs [i], wps->wphdr.block_samples * 4);
            }
            else {
                info->dps [ri] = wps->decorr_passes [ri];
                info->dps [ri+1] = wps->decorr_passes [ri+1];
                decorr_mono_buffer (info->sampleptrs [ri], info->sampleptrs [ri+1], wps->wphdr.block_samples, info->dps, ri);
            }
        }
    }
}

static const uint32_t xtable [] = { 91, 123, 187, 251 };

static void analyze_mono (WavpackStream *wps, int32_t *samples, int32_t *best_buffer)
{
    WavpackExtraInfo info;
    int i;

#ifdef LOG_LIMIT
    info.log_limit = (((wps->wphdr.flags & MAG_MASK) >> MAG_LSB) + 4) * 256;

    if (info.log_limit > LOG_LIMIT)
        info.log_limit = LOG_LIMIT;
#else
    info.log_limit = 0;
#endif

    if (wps->wpc->config.flags & (CONFIG_HIGH_FLAG | CONFIG_VERY_HIGH_FLAG))
        wps->extra_flags = xtable [wps->wpc->config.xmode - 4];
    else
        wps->extra_flags = xtable [wps->wpc->config.xmode - 3];

    info.nterms = wps->num_terms;

    for (i = 0; i < info.nterms + 2; ++i)
        info.sampleptrs [i] = malloc (wps->wphdr.block_samples * 4);

    memcpy (info.dps, wps->decorr_passes, sizeof (info.dps));
    memcpy (info.sampleptrs [0], samples, wps->wphdr.block_samples * 4);

    for (i = 0; i < info.nterms && info.dps [i].term; ++i)
        decorr_mono_pass (info.sampleptrs [i], info.sampleptrs [i + 1], wps->wphdr.block_samples, info.dps + i, 1);

    info.best_bits = LOG2BUFFER (info.sampleptrs [info.nterms], wps->wphdr.block_samples, 0) * 1;

    if (!(wps->wphdr.flags & HYBRID_FLAG))
        info.best_bits += log2overhead (info.dps [0].term, i);

    memcpy (info.sampleptrs [info.nterms + 1], info.sampleptrs [i], wps->wphdr.block_samples * 4);

    if (wps->extra_flags & EXTRA_BRANCHES) {
        int recurse_delta = 2;  // default delta

        if ((wps->extra_flags & EXTRA_TRY_DELTAS) && (wps->extra_flags & EXTRA_ADJUST_DELTAS))
            recurse_delta = (int) floor (wps->delta_decay + 0.5);

        recurse_mono (wps, &info, 0, recurse_delta, LOG2BUFFER (info.sampleptrs [0], wps->wphdr.block_samples, 0));
    }

    if (wps->extra_flags & EXTRA_SORT_FIRST)
        sort_mono (wps, &info);

    if (wps->extra_flags & EXTRA_TRY_DELTAS)
        delta_mono (wps, &info);

    if (wps->extra_flags & EXTRA_SORT_LAST)
        sort_mono (wps, &info);

    if (best_buffer)
        memcpy (best_buffer, info.sampleptrs [info.nterms + 1], wps->wphdr.block_samples * 4);

    for (i = 0; i < info.nterms; ++i)
        if (!wps->decorr_passes [i].term)
            break;

    wps->num_terms = i;

    for (i = 0; i < info.nterms + 2; ++i)
        free (info.sampleptrs [i]);
}

static void mono_add_noise (WavpackStream *wps, int32_t *lptr, int32_t *rptr)
{
    int shaping_weight, is_new = wps->wphdr.flags & NEW_SHAPING;
    short *shaping_array = wps->dc.shaping_array;
    int32_t error = 0, temp, cnt;

    scan_word (wps, rptr, wps->wphdr.block_samples, -1);
    cnt = wps->wphdr.block_samples;

    if (wps->wphdr.flags & HYBRID_SHAPE) {
        while (cnt--) {
            if (shaping_array)
                shaping_weight = *shaping_array++;
            else
                shaping_weight = (wps->dc.shaping_acc [0] += wps->dc.shaping_delta [0]) >> 16;

            temp = -apply_weight (shaping_weight, error);

            if (is_new && shaping_weight < 0 && temp) {
                if (temp == error)
                    temp = (temp < 0) ? temp + 1 : temp - 1;

                *lptr++ += (error = nosend_word (wps, *rptr, 0) - *rptr + temp);
            }
            else
                *lptr++ += (error = nosend_word (wps, *rptr, 0) - *rptr) + temp;

            rptr++;
        }

        if (!shaping_array)
            wps->dc.shaping_acc [0] -= wps->dc.shaping_delta [0] * wps->wphdr.block_samples;
    }
    else
        while (cnt--) {
            *lptr++ += nosend_word (wps, *rptr, 0) - *rptr;
            rptr++;
        }
}

void execute_mono (WavpackStream *wps, int32_t *samples, int no_history, int do_samples)
{
    int32_t *temp_buffer [2], *best_buffer, *noisy_buffer = NULL;
    struct decorr_pass temp_decorr_pass, save_decorr_passes [MAX_NTERMS];
    int32_t num_samples = wps->wphdr.block_samples;
    int32_t buf_size = sizeof (int32_t) * num_samples;
    uint32_t best_size = (uint32_t) -1, size;
    int log_limit, pi, i;

#ifdef SKIP_DECORRELATION
    CLEAR (wps->decorr_passes);
    wps->num_terms = 0;
    return;
#endif

    for (i = 0; i < num_samples; ++i)
        if (samples [i])
            break;

    if (i == num_samples) {
        CLEARA (wps->decorr_passes);
        wps->num_terms = 0;
        init_words (wps);
        return;
    }

#ifdef LOG_LIMIT
    log_limit = (((wps->wphdr.flags & MAG_MASK) >> MAG_LSB) + 4) * 256;

    if (log_limit > LOG_LIMIT)
        log_limit = LOG_LIMIT;
#else
    log_limit = 0;
#endif

    CLEARA (save_decorr_passes);
    temp_buffer [0] = malloc (buf_size);
    temp_buffer [1] = malloc (buf_size);
    best_buffer = malloc (buf_size);

    if (wps->num_passes > 1 && (wps->wphdr.flags & HYBRID_FLAG)) {
        noisy_buffer = malloc (buf_size);
        memcpy (noisy_buffer, samples, buf_size);
        no_history = 1;

        // we generate residuals for noise estimation using the default decorrelation terms
        // (i.e., 18, 18, 2, 17, 3)

        CLEAR (temp_decorr_pass);
        temp_decorr_pass.delta = 2;
        temp_decorr_pass.term = 18;
        decorr_mono_pass_reverse (samples, temp_buffer [0], num_samples, &temp_decorr_pass);
        reverse_mono_decorr (&temp_decorr_pass);
        decorr_mono_pass (samples, temp_buffer [0], num_samples, &temp_decorr_pass, 1);

        CLEAR (temp_decorr_pass);
        temp_decorr_pass.delta = 2;
        temp_decorr_pass.term = 18;
        decorr_mono_pass_reverse (temp_buffer [0], temp_buffer [1], num_samples, &temp_decorr_pass);
        reverse_mono_decorr (&temp_decorr_pass);
        decorr_mono_pass (temp_buffer [0], temp_buffer [1], num_samples, &temp_decorr_pass, 1);

        CLEAR (temp_decorr_pass);
        temp_decorr_pass.delta = 2;
        temp_decorr_pass.term = 2;
        decorr_mono_pass_reverse (temp_buffer [1], temp_buffer [0], num_samples, &temp_decorr_pass);
        reverse_mono_decorr (&temp_decorr_pass);
        decorr_mono_pass (temp_buffer [1], temp_buffer [0], num_samples, &temp_decorr_pass, 1);

        CLEAR (temp_decorr_pass);
        temp_decorr_pass.delta = 2;
        temp_decorr_pass.term = 17;
        decorr_mono_pass_reverse (temp_buffer [0], temp_buffer [1], num_samples, &temp_decorr_pass);
        reverse_mono_decorr (&temp_decorr_pass);
        decorr_mono_pass (temp_buffer [0], temp_buffer [1], num_samples, &temp_decorr_pass, 1);

        CLEAR (temp_decorr_pass);
        temp_decorr_pass.delta = 2;
        temp_decorr_pass.term = 3;
        decorr_mono_pass_reverse (temp_buffer [1], temp_buffer [0], num_samples, &temp_decorr_pass);
        reverse_mono_decorr (&temp_decorr_pass);
        decorr_mono_pass (temp_buffer [1], temp_buffer [0], num_samples, &temp_decorr_pass, 1);

        mono_add_noise (wps, noisy_buffer, temp_buffer [0]);
    }

    if (no_history || wps->num_passes >= 7)
        wps->best_decorr = wps->mask_decorr = 0;

    for (pi = 0; pi < wps->num_passes;) {
        const WavpackDecorrSpec *wpds;
        int32_t *out_buffer;
        int nterms, c, j;

        if (!pi)
            c = wps->best_decorr;
        else {
            if (wps->mask_decorr == 0)
                c = 0;
            else
                c = (wps->best_decorr & (wps->mask_decorr - 1)) | wps->mask_decorr;

            if (c == wps->best_decorr) {
                wps->mask_decorr = wps->mask_decorr ? ((wps->mask_decorr << 1) & (wps->num_decorrs - 1)) : 1;
                continue;
            }
        }

        wpds = &wps->decorr_specs [c];
        nterms = (int) strlen ((char *) wpds->terms);

        while (1) {
        out_buffer = NULL;
        memcpy (temp_buffer [0], noisy_buffer ? noisy_buffer : samples, buf_size);
        CLEARA (save_decorr_passes);

#ifdef DECORR_PASSES_SIMD
        // With SIMD (and blocks long enough), each pass is primed and run pass-by-pass only over
        // the first PRIME_SAMPLES samples (all the next pass needs for its priming), and then all
        // the passes are done together over the rest of the block (from where each one left off).

        if (nterms && num_samples >= PRIME_SAMPLES * 2) {
            struct decorr_pass chain_passes [MAX_NTERMS];

            for (j = 0; j < nterms; ++j) {
                CLEAR (temp_decorr_pass);
                temp_decorr_pass.delta = wpds->delta;
                temp_decorr_pass.term = wpds->terms [j];

                if (temp_decorr_pass.term < 0)
                    temp_decorr_pass.term = 1;

                decorr_mono_pass_reverse (temp_buffer [j&1], temp_buffer [~j&1], num_samples, &temp_decorr_pass);

                if (j)
                    CLEARA (temp_decorr_pass.samples_A);
                else
                    reverse_mono_decorr (&temp_decorr_pass);

                memcpy (save_decorr_passes + j, &temp_decorr_pass, sizeof (struct decorr_pass));
                decorr_mono_pass (temp_buffer [j&1], temp_buffer [~j&1], PRIME_SAMPLES, &temp_decorr_pass, 1);
                memcpy (chain_passes + j, &temp_decorr_pass, sizeof (struct decorr_pass));
            }

            // the first PRIME_SAMPLES outputs are in temp_buffer [nterms & 1], and the rest of the
            // first pass's input is still in temp_buffer [0]

            decorr_passes_simd (chain_passes, nterms, temp_buffer [0] + PRIME_SAMPLES, num_samples - PRIME_SAMPLES, 1);

            if (nterms & 1)
                memcpy (temp_buffer [0], temp_buffer [1], PRIME_SAMPLES * sizeof (int32_t));

            out_buffer = temp_buffer [0];
        }

        if (!out_buffer)
#endif
        {
        for (j = 0; j < nterms; ++j) {
            CLEAR (temp_decorr_pass);
            temp_decorr_pass.delta = wpds->delta;
            temp_decorr_pass.term = wpds->terms [j];

            if (temp_decorr_pass.term < 0)
                temp_decorr_pass.term = 1;

            decorr_mono_pass_reverse (temp_buffer [j&1], temp_buffer [~j&1], num_samples, &temp_decorr_pass);

            if (j)
                CLEARA (temp_decorr_pass.samples_A);
            else
                reverse_mono_decorr (&temp_decorr_pass);

            memcpy (save_decorr_passes + j, &temp_decorr_pass, sizeof (struct decorr_pass));
            decorr_mono_pass (temp_buffer [j&1], temp_buffer [~j&1], num_samples, &temp_decorr_pass, 1);
        }

        out_buffer = temp_buffer [j&1];
        }

        size = LOG2BUFFER (out_buffer, num_samples, log_limit);

        if (size == (uint32_t) -1 && nterms)
            nterms >>= 1;
        else
            break;
        }

        if (!(wps->wphdr.flags & HYBRID_FLAG))
            size += log2overhead (wpds->terms [0], nterms);

        if (size < best_size) {
            memcpy (best_buffer, out_buffer, buf_size);
            memcpy (wps->decorr_passes, save_decorr_passes, sizeof (struct decorr_pass) * MAX_NTERMS);
            wps->num_terms = nterms;
            wps->best_decorr = c;
            best_size = size;
        }

        if (pi++)
            wps->mask_decorr = wps->mask_decorr ? ((wps->mask_decorr << 1) & (wps->num_decorrs - 1)) : 1;
    }

    if (wps->wpc->config.xmode > 3)
        analyze_mono (wps, noisy_buffer ? noisy_buffer : samples, best_buffer);

    if (do_samples)
        memcpy (samples, best_buffer, buf_size);

    if (no_history || wps->wpc->config.xmode > 3)
        scan_word (wps, best_buffer, num_samples, -1);

    if (noisy_buffer)
        free (noisy_buffer);

    free (temp_buffer [1]);
    free (temp_buffer [0]);
    free (best_buffer);

#ifdef EXTRA_DUMP
    if (1) {
        char string [256], substring [20];
        int i;

        sprintf (string, "M: terms =");

        for (i = 0; i < wps->num_terms; ++i) {
            if (wps->decorr_passes [i].term) {
                if (i && wps->decorr_passes [i-1].delta == wps->decorr_passes [i].delta)
                    sprintf (substring, " %d", wps->decorr_passes [i].term);
                else
                    sprintf (substring, " %d->%d", wps->decorr_passes [i].term,
                        wps->decorr_passes [i].delta);
            }
            else
                sprintf (substring, " *");

            strcat (string, substring);
        }

        error_line (string);
    }
#endif
}

