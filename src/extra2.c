////////////////////////////////////////////////////////////////////////////
//                           **** WAVPACK ****                            //
//                  Hybrid Lossless Wavefile Compressor                   //
//                Copyright (c) 1998 - 2025 David Bryant.                 //
//               MMX optimizations (c) 2006 Joachim Henke                 //
//                          All Rights Reserved.                          //
//      Distributed under the BSD Software License (see license.txt)      //
////////////////////////////////////////////////////////////////////////////

// extra2.c

// This module handles the "extra" mode for stereo files.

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

//#define EXTRA_DUMP        // dump generated filter data to error_line()

#ifdef OPT_ASM_X86
    #define PACK_DECORR_STEREO_PASS_CONT pack_decorr_stereo_pass_cont_x86
    #define PACK_DECORR_STEREO_PASS_CONT_REV pack_decorr_stereo_pass_cont_rev_x86
    #define PACK_DECORR_STEREO_PASS_CONT_AVAILABLE pack_cpu_has_feature_x86(CPU_FEATURE_MMX)
#elif defined(OPT_ASM_X64) && (defined (_WIN64) || defined(__CYGWIN__) || defined(__MINGW64__) || defined(__midipix__))
    #define PACK_DECORR_STEREO_PASS_CONT pack_decorr_stereo_pass_cont_x64win
    #define PACK_DECORR_STEREO_PASS_CONT_REV pack_decorr_stereo_pass_cont_rev_x64win
    #define PACK_DECORR_STEREO_PASS_CONT_AVAILABLE 1
#elif defined(OPT_ASM_X64)
    #define PACK_DECORR_STEREO_PASS_CONT pack_decorr_stereo_pass_cont_x64
    #define PACK_DECORR_STEREO_PASS_CONT_REV pack_decorr_stereo_pass_cont_rev_x64
    #define PACK_DECORR_STEREO_PASS_CONT_AVAILABLE 1
#endif

#ifdef PACK_DECORR_STEREO_PASS_CONT
    void ASMCALL PACK_DECORR_STEREO_PASS_CONT (struct decorr_pass *dpp, int32_t *in_buffer, int32_t *out_buffer, int32_t sample_count);
    void ASMCALL PACK_DECORR_STEREO_PASS_CONT_REV (struct decorr_pass *dpp, int32_t *in_buffer, int32_t *out_buffer, int32_t sample_count);
#endif

typedef struct {
    int32_t *sampleptrs [MAX_NTERMS+2];
    struct decorr_pass dps [MAX_NTERMS];
    int nterms, log_limit;
    uint32_t best_bits;
} WavpackExtraInfo;

static void decorr_stereo_pass (int32_t *in_samples, int32_t *out_samples, int32_t num_samples, struct decorr_pass *dpp, int dir)
{
    int32_t cont_samples = 0;
    int m = 0, i;

#ifdef PACK_DECORR_STEREO_PASS_CONT
    if (num_samples > 16 && PACK_DECORR_STEREO_PASS_CONT_AVAILABLE) {
        int32_t pre_samples = (dpp->term < 0 || dpp->term > MAX_TERM) ? 2 : dpp->term;
        cont_samples = num_samples - pre_samples;
        num_samples = pre_samples;
    }
#endif

    dpp->sum_A = dpp->sum_B = 0;

    if (dir < 0) {
        out_samples += (num_samples + cont_samples - 1) * 2;
        in_samples += (num_samples + cont_samples - 1) * 2;
        dir = -2;
    }
    else
        dir = 2;

    dpp->weight_A = restore_weight (store_weight (dpp->weight_A));
    dpp->weight_B = restore_weight (store_weight (dpp->weight_B));

    for (i = 0; i < 8; ++i) {
        dpp->samples_A [i] = wp_exp2s (wp_log2s (dpp->samples_A [i]));
        dpp->samples_B [i] = wp_exp2s (wp_log2s (dpp->samples_B [i]));
    }

    switch (dpp->term) {

        case 2:
            while (num_samples--) {
                int32_t sam, tmp;

                sam = dpp->samples_A [0];
                dpp->samples_A [0] = dpp->samples_A [1];
                out_samples [0] = tmp = (dpp->samples_A [1] = in_samples [0]) - apply_weight (dpp->weight_A, sam);
                update_weight (dpp->weight_A, dpp->delta, sam, tmp);
                dpp->sum_A += dpp->weight_A;

                sam = dpp->samples_B [0];
                dpp->samples_B [0] = dpp->samples_B [1];
                out_samples [1] = tmp = (dpp->samples_B [1] = in_samples [1]) - apply_weight (dpp->weight_B, sam);
                update_weight (dpp->weight_B, dpp->delta, sam, tmp);
                dpp->sum_B += dpp->weight_B;

                in_samples += dir;
                out_samples += dir;
            }

            break;

        case 17:
            while (num_samples--) {
                int32_t sam, tmp;

                sam = 2 * dpp->samples_A [0] - dpp->samples_A [1];
                dpp->samples_A [1] = dpp->samples_A [0];
                out_samples [0] = tmp = (dpp->samples_A [0] = in_samples [0]) - apply_weight (dpp->weight_A, sam);
                update_weight (dpp->weight_A, dpp->delta, sam, tmp);
                dpp->sum_A += dpp->weight_A;

                sam = 2 * dpp->samples_B [0] - dpp->samples_B [1];
                dpp->samples_B [1] = dpp->samples_B [0];
                out_samples [1] = tmp = (dpp->samples_B [0] = in_samples [1]) - apply_weight (dpp->weight_B, sam);
                update_weight (dpp->weight_B, dpp->delta, sam, tmp);
                dpp->sum_B += dpp->weight_B;

                in_samples += dir;
                out_samples += dir;
            }

            break;

        case 18:
            while (num_samples--) {
                int32_t sam, tmp;

                sam = dpp->samples_A [0] + ((dpp->samples_A [0] - dpp->samples_A [1]) >> 1);
                dpp->samples_A [1] = dpp->samples_A [0];
                out_samples [0] = tmp = (dpp->samples_A [0] = in_samples [0]) - apply_weight (dpp->weight_A, sam);
                update_weight (dpp->weight_A, dpp->delta, sam, tmp);
                dpp->sum_A += dpp->weight_A;

                sam = dpp->samples_B [0] + ((dpp->samples_B [0] - dpp->samples_B [1]) >> 1);
                dpp->samples_B [1] = dpp->samples_B [0];
                out_samples [1] = tmp = (dpp->samples_B [0] = in_samples [1]) - apply_weight (dpp->weight_B, sam);
                update_weight (dpp->weight_B, dpp->delta, sam, tmp);
                dpp->sum_B += dpp->weight_B;

                in_samples += dir;
                out_samples += dir;
            }

            break;

        default: {
            int k = dpp->term & (MAX_TERM - 1);

            while (num_samples--) {
                int32_t sam, tmp;

                sam = dpp->samples_A [m];
                out_samples [0] = tmp = (dpp->samples_A [k] = in_samples [0]) - apply_weight (dpp->weight_A, sam);
                update_weight (dpp->weight_A, dpp->delta, sam, tmp);
                dpp->sum_A += dpp->weight_A;

                sam = dpp->samples_B [m];
                out_samples [1] = tmp = (dpp->samples_B [k] = in_samples [1]) - apply_weight (dpp->weight_B, sam);
                update_weight (dpp->weight_B, dpp->delta, sam, tmp);
                dpp->sum_B += dpp->weight_B;

                in_samples += dir;
                out_samples += dir;
                m = (m + 1) & (MAX_TERM - 1);
                k = (k + 1) & (MAX_TERM - 1);
            }

            if (m) {
                int32_t temp_A [MAX_TERM], temp_B [MAX_TERM];
                int k;

                memcpy (temp_A, dpp->samples_A, sizeof (dpp->samples_A));
                memcpy (temp_B, dpp->samples_B, sizeof (dpp->samples_B));

                for (k = 0; k < MAX_TERM; k++) {
                    dpp->samples_A [k] = temp_A [m];
                    dpp->samples_B [k] = temp_B [m];
                    m = (m + 1) & (MAX_TERM - 1);
                }
            }

            break;
        }

        case -1:
            while (num_samples--) {
                int32_t sam_A, sam_B, tmp;

                sam_A = dpp->samples_A [0];
                out_samples [0] = tmp = (sam_B = in_samples [0]) - apply_weight (dpp->weight_A, sam_A);
                update_weight_clip (dpp->weight_A, dpp->delta, sam_A, tmp);
                dpp->sum_A += dpp->weight_A;

                out_samples [1] = tmp = (dpp->samples_A [0] = in_samples [1]) - apply_weight (dpp->weight_B, sam_B);
                update_weight_clip (dpp->weight_B, dpp->delta, sam_B, tmp);
                dpp->sum_B += dpp->weight_B;

                in_samples += dir;
                out_samples += dir;
            }

            break;

        case -2:
            while (num_samples--) {
                int32_t sam_A, sam_B, tmp;

                sam_B = dpp->samples_B [0];
                out_samples [1] = tmp = (sam_A = in_samples [1]) - apply_weight (dpp->weight_B, sam_B);
                update_weight_clip (dpp->weight_B, dpp->delta, sam_B, tmp);
                dpp->sum_B += dpp->weight_B;

                out_samples [0] = tmp = (dpp->samples_B [0] = in_samples [0]) - apply_weight (dpp->weight_A, sam_A);
                update_weight_clip (dpp->weight_A, dpp->delta, sam_A, tmp);
                dpp->sum_A += dpp->weight_A;

                in_samples += dir;
                out_samples += dir;
            }

            break;

        case -3:
            while (num_samples--) {
                int32_t sam_A, sam_B, tmp;

                sam_A = dpp->samples_A [0];
                sam_B = dpp->samples_B [0];

                dpp->samples_A [0] = tmp = in_samples [1];
                out_samples [1] = tmp -= apply_weight (dpp->weight_B, sam_B);
                update_weight_clip (dpp->weight_B, dpp->delta, sam_B, tmp);
                dpp->sum_B += dpp->weight_B;

                dpp->samples_B [0] = tmp = in_samples [0];
                out_samples [0] = tmp -= apply_weight (dpp->weight_A, sam_A);
                update_weight_clip (dpp->weight_A, dpp->delta, sam_A, tmp);
                dpp->sum_A += dpp->weight_A;

                in_samples += dir;
                out_samples += dir;
            }

            break;
    }

#ifdef PACK_DECORR_STEREO_PASS_CONT
    if (cont_samples) {
        if (dir < 0)
            PACK_DECORR_STEREO_PASS_CONT_REV (dpp, in_samples, out_samples, cont_samples);
        else
            PACK_DECORR_STEREO_PASS_CONT (dpp, in_samples, out_samples, cont_samples);
    }
#endif
}

static void decorr_stereo_pass_reverse (int32_t *in_samples, int32_t *out_samples, int32_t num_samples, struct decorr_pass *dpp)
{
    if (num_samples < 2048) {
        int passes = (2048 + num_samples - 1) / num_samples;    // i.e., ceil (2048.0 / num_samples)

        while (passes--)
            decorr_stereo_pass (in_samples, out_samples, num_samples, dpp, -1);
    }
    else
        decorr_stereo_pass (in_samples, out_samples, 2048, dpp, -1);
}

static void reverse_decorr (struct decorr_pass *dpp)
{
    if (dpp->term > MAX_TERM) {
        int32_t sam_A, sam_B;

        if (dpp->term & 1) {
            sam_A = 2 * dpp->samples_A [0] - dpp->samples_A [1];
            sam_B = 2 * dpp->samples_B [0] - dpp->samples_B [1];
        }
        else {
            sam_A = (3 * dpp->samples_A [0] - dpp->samples_A [1]) >> 1;
            sam_B = (3 * dpp->samples_B [0] - dpp->samples_B [1]) >> 1;
        }

        dpp->samples_A [1] = dpp->samples_A [0];
        dpp->samples_B [1] = dpp->samples_B [0];
        dpp->samples_A [0] = sam_A;
        dpp->samples_B [0] = sam_B;

        if (dpp->term & 1) {
            sam_A = 2 * dpp->samples_A [0] - dpp->samples_A [1];
            sam_B = 2 * dpp->samples_B [0] - dpp->samples_B [1];
        }
        else {
            sam_A = (3 * dpp->samples_A [0] - dpp->samples_A [1]) >> 1;
            sam_B = (3 * dpp->samples_B [0] - dpp->samples_B [1]) >> 1;
        }

        dpp->samples_A [1] = sam_A;
        dpp->samples_B [1] = sam_B;
    }
    else if (dpp->term > 1) {
        int i = 0, j = dpp->term - 1, cnt = dpp->term / 2;

        while (cnt--) {
            i &= (MAX_TERM - 1);
            j &= (MAX_TERM - 1);
            dpp->samples_A [i] ^= dpp->samples_A [j];
            dpp->samples_A [j] ^= dpp->samples_A [i];
            dpp->samples_A [i] ^= dpp->samples_A [j];
            dpp->samples_B [i] ^= dpp->samples_B [j];
            dpp->samples_B [j] ^= dpp->samples_B [i];
            dpp->samples_B [i++] ^= dpp->samples_B [j--];
        }
    }
    else if (dpp->term == -1) {
    }
    else if (dpp->term == -2) {
    }
    else if (dpp->term == -3) {
    }
}

// Run pass tindex of info->dps over the block: prime it (as decorr_stereo_pass_reverse() does),
// store its starting state in info->dps [tindex], and run it forward over the first
// forward_samples samples (all of them in decorr_stereo_buffer()), leaving its state at that point
// in *state (if not NULL).

static void decorr_stereo_buffer_part (WavpackExtraInfo *info, int32_t *samples, int32_t *outsamples, int32_t num_samples, int tindex,
    int32_t forward_samples, struct decorr_pass *state)
{
    struct decorr_pass dp, *dppi = info->dps + tindex;
    int delta = dppi->delta, pre_delta;
    int term = dppi->term;

    if (delta == 7)
        pre_delta = 7;
    else if (delta < 2)
        pre_delta = 3;
    else
        pre_delta = delta + 1;

    CLEAR (dp);
    dp.term = term;
    dp.delta = pre_delta;
    decorr_stereo_pass_reverse (samples, outsamples, num_samples, &dp);
    dp.delta = delta;

    if (tindex == 0)
        reverse_decorr (&dp);
    else {
        CLEARA (dp.samples_A);
        CLEARA (dp.samples_B);
    }

    memcpy (dppi->samples_A, dp.samples_A, sizeof (dp.samples_A));
    memcpy (dppi->samples_B, dp.samples_B, sizeof (dp.samples_B));
    dppi->weight_A = dp.weight_A;
    dppi->weight_B = dp.weight_B;

    if (delta == 0) {
        dp.delta = 1;
        decorr_stereo_pass (samples, outsamples, num_samples, &dp, 1);
        dp.delta = 0;
        memcpy (dp.samples_A, dppi->samples_A, sizeof (dp.samples_A));
        memcpy (dp.samples_B, dppi->samples_B, sizeof (dp.samples_B));
        dppi->weight_A = dp.weight_A = dp.sum_A / num_samples;
        dppi->weight_B = dp.weight_B = dp.sum_B / num_samples;
    }

//    if (memcmp (dppi, &dp, sizeof (dp)))
//      error_line ("decorr_passes don't match, delta = %d", delta);

    decorr_stereo_pass (samples, outsamples, forward_samples, &dp, 1);

    if (state)
        *state = dp;
}

static void decorr_stereo_buffer (WavpackExtraInfo *info, int32_t *samples, int32_t *outsamples, int32_t num_samples, int tindex)
{
    decorr_stereo_buffer_part (info, samples, outsamples, num_samples, tindex, num_samples, NULL);
}

// Run passes first to last - 1 of info->dps over the block, from info->sampleptrs [first] to
// info->sampleptrs [last], as decorr_stereo_buffer() for each would (including the starting
// states stored in info->dps), except that the intermediate buffers are left incomplete (they're
// never used again without being redone). With SIMD, each pass is primed and run on its own only
// over the first PRIME_SAMPLES samples (all the next pass needs), and then all the passes are run
// together over the rest; a delta of 0 needs each pass's complete input (for its averaging pass),
// so then (and for short blocks) the passes are run one by one.

static void decorr_stereo_passes (WavpackExtraInfo *info, int first, int last, int32_t num_samples)
{
    int j;

#ifdef DECORR_PASSES_SIMD
    struct decorr_pass chain_passes [MAX_NTERMS];

    for (j = first; j < last && info->dps [j].delta; ++j);

    if (j == last && last > first && num_samples >= PRIME_SAMPLES * 2) {
        for (j = first; j < last; ++j)
            decorr_stereo_buffer_part (info, info->sampleptrs [j], info->sampleptrs [j+1], num_samples, j, PRIME_SAMPLES, chain_passes + j - first);

        memcpy (info->sampleptrs [last] + PRIME_SAMPLES * 2, info->sampleptrs [first] + PRIME_SAMPLES * 2, (num_samples - PRIME_SAMPLES) * 2 * sizeof (int32_t));
        decorr_passes_simd (chain_passes, last - first, info->sampleptrs [last] + PRIME_SAMPLES * 2, num_samples - PRIME_SAMPLES, 2);
        return;
    }
#endif

    for (j = first; j < last; ++j)
        decorr_stereo_buffer (info, info->sampleptrs [j], info->sampleptrs [j+1], num_samples, j);
}

#if (defined(__SSE2__) || defined(_M_X64) || defined(__ARM_NEON) || defined(__ARM_NEON__) || defined(_M_ARM64)) && \
    !defined(NO_SEARCH_SIMD)

// SIMD for the term search (recurse_stereo()): all the candidate terms are tried on the same
// input together, each in a pair of lanes (left, right): with AVX2, terms 1-4 in the first
// vector, 5-8 in the second, 17, 18, -3 and -2 in the third, and -1 in the fourth; with SSE2
// or NEON, two terms per vector in the same order, in two runs over the block (1-8, then the rest, so the
// vectors fit in the registers). Every step loads the last 8 frames and the current one, and
// each lane takes the value to predict from by permuting and blending those, so the lanes need
// no history of their own; the first 8 frames (where the history matters) are done by
// decorr_stereo_pass(). The arithmetic (16-bit weights, two PMADDWDs, the negative terms'
// weights clipped to +/-1024) is the same as the regular modes' SIMD and the assembly. The kernel
// also sums the log2 of each lane's outputs (as log2buffer() would) and notes any lane that
// reaches the limit, so the outputs themselves are never stored. (With NEON, the weights are 32
// bits and the arithmetic is apply_weight() exactly, as in the regular modes' NEON code, and the
// limit is checked as the C log2buffer() does it.)

#define SEARCH_SIMD
#include "log2_simd.h"

#ifdef SEARCH_SIMD_CHECK    // (checks the priming against decorr_stereo_pass_reverse())
#include <stdio.h>
#endif

#define SEARCH_TERMS 13

static const int search_terms [SEARCH_TERMS] = { 1, 2, 3, 4, 5, 6, 7, 8, 17, 18, -3, -2, -1 };

typedef struct {
    int32_t weight [32], over [32];     // (lane 2 * t is term search_terms [t] left, 2 * t + 1 right;
    uint32_t sum [32];                  //  over [lane] is non-zero if any log2 reached the limit)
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

#define SEARCH_CLIP(v) (w##v = vminq_s32 (vmaxq_s32 (w##v, wlo), whi))
#define SEARCH_NOCLIP(v) ((void) 0)

// one vector of a step (the result in r##v), and the log2 sums and maxima of the results: on
// AArch64, of four vectors at once (see log2_x16())

#define SEARCH_VEC(v,sam,CLIP) int32x4_t r##v = search_res (x, sam, w##v); SEARCH_UPDATE (w##v, sam, r##v); CLIP (v)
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

#define SEARCH_LOAD_W(v,i) int32x4_t w##v = vld1q_s32 (sl->weight + (i)), sum##v = zero, max##v = zero
#define SEARCH_STORE(v,i) do {                                                                      \
    vst1q_s32 (sl->weight + (i), w##v);                                                             \
    vst1q_s32 ((int32_t *) sl->sum + (i), sum##v);                                                  \
    vst1q_s32 (sl->over + (i), vreinterpretq_s32_u32 (vcgtq_s32 (max##v, lim)));                    \
} while (0)

#define SEARCH_LIMIT(limit) ((limit) && (limit) < (9 << 8) ? (9 << 8) : (limit))   // (as log2buffer() in C)
#define SEARCH_X(i) vcombine_s32 (vld1_s32 (in + (i) * 2), vld1_s32 (in + (i) * 2))
#define SEARCH_SWAPHALF(v) vextq_s32 (v, v, 2)

// the terms 1-8 (lanes 0-15), in four vectors, from two frames each

#if defined(__GNUC__)
static __inline__ __attribute__ ((always_inline))
#else
static
#endif
void search_stereo_lanes_a (const int32_t *in, int32_t start, int32_t end, SearchLanes *sl, int delta, int limit, int do_log2)
{
    const int32x4_t zero = vdupq_n_s32 (0), dlt = vdupq_n_s32 (delta), ndlt = vdupq_n_s32 (-delta);
    const int32x4_t lim = vdupq_n_s32 (SEARCH_LIMIT (limit) - 1);
    SEARCH_LOAD_W (0, 0); SEARCH_LOAD_W (1, 4); SEARCH_LOAD_W (2, 8); SEARCH_LOAD_W (3, 12);
    int32_t i;
    SEARCH_TABLE

    for (i = start; i < end; ++i) {
        int32x4_t x = SEARCH_X (i);
        int32x4_t sam0 = SEARCH_SWAPHALF (vld1q_s32 (in + i * 2 - 4));
        int32x4_t sam1 = SEARCH_SWAPHALF (vld1q_s32 (in + i * 2 - 8));
        int32x4_t sam2 = SEARCH_SWAPHALF (vld1q_s32 (in + i * 2 - 12));
        int32x4_t sam3 = SEARCH_SWAPHALF (vld1q_s32 (in + i * 2 - 16));

        SEARCH_VEC (0, sam0, SEARCH_NOCLIP);
        SEARCH_VEC (1, sam1, SEARCH_NOCLIP);
        SEARCH_VEC (2, sam2, SEARCH_NOCLIP);
        SEARCH_VEC (3, sam3, SEARCH_NOCLIP);

        if (do_log2)
            SEARCH_LOG2_4 (0, 1, 2, 3);
    }

    SEARCH_STORE (0, 0); SEARCH_STORE (1, 4); SEARCH_STORE (2, 8); SEARCH_STORE (3, 12);
}

// the terms 17, 18, -3, -2 and -1 (lanes 16-25, and 26-27 as dummies), in three vectors

#if defined(__GNUC__)
static __inline__ __attribute__ ((always_inline))
#else
static
#endif
void search_stereo_lanes_b (const int32_t *in, int32_t start, int32_t end, SearchLanes *sl, int delta, int limit, int do_log2)
{
    static const int32_t m2_ [4] = { 0, 0, -1, 0 }, modd_ [4] = { 0, -1, 0, -1 };
    const int32x4_t zero = vdupq_n_s32 (0), dlt = vdupq_n_s32 (delta), ndlt = vdupq_n_s32 (-delta);
    const int32x4_t lim = vdupq_n_s32 (SEARCH_LIMIT (limit) - 1);
    const int32x4_t wlo = vdupq_n_s32 (-1024), whi = vdupq_n_s32 (1024);
    const uint32x4_t m2 = vreinterpretq_u32_s32 (vld1q_s32 (m2_)), modd = vreinterpretq_u32_s32 (vld1q_s32 (modd_));
    SEARCH_LOAD_W (4, 16); SEARCH_LOAD_W (5, 20); SEARCH_LOAD_W (6, 24);
    int32_t i;
    SEARCH_TABLE

    for (i = start; i < end; ++i) {
        int32x4_t x = SEARCH_X (i);
        int32x4_t nearv = vld1q_s32 (in + i * 2 - 4);                              // frames i-2 and i-1
        int32x4_t p1 = vcombine_s32 (vget_high_s32 (nearv), vget_high_s32 (nearv)), xs = vrev64q_s32 (x);
        int32x4_t dd = vsubq_s32 (p1, vcombine_s32 (vget_low_s32 (nearv), vget_low_s32 (nearv))), xp = vrev64q_s32 (p1);
        int32x4_t sam4 = vcombine_s32 (vget_low_s32 (vaddq_s32 (p1, dd)), vget_high_s32 (vaddq_s32 (p1, vshrq_n_s32 (dd, 1))));
        int32x4_t sam5 = vbslq_s32 (m2, xs, xp);                    // -3: xp; -2: xs (L), xp (R)
        int32x4_t sam6 = vbslq_s32 (modd, xs, xp);                  // -1: xp (L), xs (R)

        SEARCH_VEC (4, sam4, SEARCH_NOCLIP);
        SEARCH_VEC (5, sam5, SEARCH_CLIP);
        SEARCH_VEC (6, sam6, SEARCH_CLIP);

        if (do_log2)
            SEARCH_LOG2_3 (4, 5, 6);
    }

    SEARCH_STORE (4, 16); SEARCH_STORE (5, 20); SEARCH_STORE (6, 24);
}

static void search_stereo_prime (const int32_t *in, int32_t end, SearchLanes *sl, int delta)
{
    search_stereo_lanes_a (in, MAX_TERM, end, sl, delta, 0, 0);
    search_stereo_lanes_b (in, MAX_TERM, end, sl, delta, 0, 0);
}

static void search_stereo_run (const int32_t *in, int32_t end, SearchLanes *sl, int delta, int limit)
{
    search_stereo_lanes_a (in, MAX_TERM, end, sl, delta, limit, 1);
    search_stereo_lanes_b (in, MAX_TERM, end, sl, delta, limit, 1);
}

#elif defined(__AVX2__)

#define SEARCH_RES(x,sam,w) _mm256_sub_epi32 (_mm256_sub_epi32 (x,                                  \
    _mm256_srai_epi32 (_mm256_madd_epi16 (_mm256_or_si256 (_mm256_slli_epi32 (_mm256_and_si256 (sam, \
        low15), 16), one), w), 10)),                                                                \
    _mm256_slli_epi32 (_mm256_madd_epi16 (_mm256_and_si256 (_mm256_slli_epi32 (sam, 1), himask), w), 5))

#define SEARCH_CLIP(v) (w##v = _mm256_min_epi16 (_mm256_max_epi16 (w##v, wlo##v), whi##v))
#define SEARCH_NOCLIP(v) ((void) 0)

#define SEARCH_VEC(v,sam,CLIP) do {                                                                 \
    __m256i res = SEARCH_RES (x, sam, w##v);                                                        \
    w##v = _mm256_add_epi32 (w##v, _mm256_sign_epi32 (_mm256_sign_epi32 (dlt, sam), res));          \
    CLIP (v);                                                                                       \
    if (do_log2) {                                                                                  \
        __m256i log = log2_lanes (res);                                                             \
        sum##v = _mm256_add_epi32 (sum##v, log);                                                    \
        max##v = _mm256_max_epi32 (max##v, log);                                                    \
    }                                                                                               \
} while (0)

#if defined(__GNUC__)
static __inline__ __attribute__ ((always_inline))
#elif defined(_MSC_VER)
static __forceinline
#else
static
#endif
void search_stereo_lanes (const int32_t *in, int32_t start, int32_t end, SearchLanes *sl, int delta, int limit, int do_log2)
{
    const __m256i himask = _mm256_set1_epi32 ((int32_t) 0xffff0000), low15 = _mm256_set1_epi32 (0x7fff);
    const __m256i one = _mm256_set1_epi32 (1), round = _mm256_set1_epi32 (512), dlt = _mm256_set1_epi32 (delta << 16);
    const __m256i lag_idx = _mm256_setr_epi32 (6, 7, 4, 5, 2, 3, 0, 1), p1_idx = _mm256_setr_epi32 (6, 7, 6, 7, 6, 7, 6, 7);
    const __m256i p2_idx = _mm256_setr_epi32 (4, 5, 4, 5, 4, 5, 4, 5), xp_idx = _mm256_setr_epi32 (7, 6, 7, 6, 7, 6, 7, 6);
    const __m256i lim_lo = _mm256_set1_epi32 ((int32_t) ((uint32_t) -1024 << 16) | 512), lim_hi = _mm256_set1_epi32 ((1024 << 16) | 512);
    const __m256i wlo2 = _mm256_blend_epi32 (_mm256_set1_epi32 ((int32_t) ((uint32_t) -32768 << 16) | 512), lim_lo, 0xf0);
    const __m256i whi2 = _mm256_blend_epi32 (_mm256_set1_epi32 ((32767 << 16) | 512), lim_hi, 0xf0), wlo3 = lim_lo, whi3 = lim_hi;
    __m256i w0 = _mm256_or_si256 (_mm256_slli_epi32 (_mm256_loadu_si256 ((__m256i *) sl->weight), 16), round);
    __m256i w1 = _mm256_or_si256 (_mm256_slli_epi32 (_mm256_loadu_si256 ((__m256i *) (sl->weight + 8)), 16), round);
    __m256i w2 = _mm256_or_si256 (_mm256_slli_epi32 (_mm256_loadu_si256 ((__m256i *) (sl->weight + 16)), 16), round);
    __m256i w3 = _mm256_or_si256 (_mm256_slli_epi32 (_mm256_loadu_si256 ((__m256i *) (sl->weight + 24)), 16), round);
    __m256i sum0 = _mm256_setzero_si256 (), sum1 = sum0, sum2 = sum0, sum3 = sum0;
    __m256i max0 = sum0, max1 = sum0, max2 = sum0, max3 = sum0;
    int32_t i;

    for (i = start; i < end; ++i) {
        __m256i nearv = _mm256_loadu_si256 ((const __m256i *) (in + i * 2 - 8));    // frames i-4 to i-1
        __m256i farv = _mm256_loadu_si256 ((const __m256i *) (in + i * 2 - 16));    // frames i-8 to i-5
        __m256i x = _mm256_castpd_si256 (_mm256_broadcast_sd ((const double *) (in + i * 2)));
        __m256i xs = _mm256_shuffle_epi32 (x, 0xb1), xp = _mm256_permutevar8x32_epi32 (nearv, xp_idx);
        __m256i p1 = _mm256_permutevar8x32_epi32 (nearv, p1_idx);
        __m256i dd = _mm256_sub_epi32 (p1, _mm256_permutevar8x32_epi32 (nearv, p2_idx));
        __m256i sam0 = _mm256_permutevar8x32_epi32 (nearv, lag_idx), sam1 = _mm256_permutevar8x32_epi32 (farv, lag_idx), sam2, sam3;

        sam2 = _mm256_blend_epi32 (_mm256_add_epi32 (p1, dd), _mm256_add_epi32 (p1, _mm256_srai_epi32 (dd, 1)), 0x0c);
        sam2 = _mm256_blend_epi32 (_mm256_blend_epi32 (sam2, xp, 0xb0), xs, 0x40);     // -3: xp; -2: xs (L), xp (R)
        sam3 = _mm256_blend_epi32 (xp, xs, 0xaa);                                       // -1: xp (L), xs (R)

        SEARCH_VEC (0, sam0, SEARCH_NOCLIP);
        SEARCH_VEC (1, sam1, SEARCH_NOCLIP);
        SEARCH_VEC (2, sam2, SEARCH_CLIP);
        SEARCH_VEC (3, sam3, SEARCH_CLIP);
    }

    _mm256_storeu_si256 ((__m256i *) sl->weight, _mm256_srai_epi32 (w0, 16));
    _mm256_storeu_si256 ((__m256i *) (sl->weight + 8), _mm256_srai_epi32 (w1, 16));
    _mm256_storeu_si256 ((__m256i *) (sl->weight + 16), _mm256_srai_epi32 (w2, 16));
    _mm256_storeu_si256 ((__m256i *) (sl->weight + 24), _mm256_srai_epi32 (w3, 16));
    _mm256_storeu_si256 ((__m256i *) sl->sum, sum0);
    _mm256_storeu_si256 ((__m256i *) (sl->sum + 8), sum1);
    _mm256_storeu_si256 ((__m256i *) (sl->sum + 16), sum2);
    _mm256_storeu_si256 ((__m256i *) (sl->sum + 24), sum3);
    _mm256_storeu_si256 ((__m256i *) sl->over, _mm256_cmpgt_epi32 (max0, _mm256_set1_epi32 (limit - 1)));
    _mm256_storeu_si256 ((__m256i *) (sl->over + 8), _mm256_cmpgt_epi32 (max1, _mm256_set1_epi32 (limit - 1)));
    _mm256_storeu_si256 ((__m256i *) (sl->over + 16), _mm256_cmpgt_epi32 (max2, _mm256_set1_epi32 (limit - 1)));
    _mm256_storeu_si256 ((__m256i *) (sl->over + 24), _mm256_cmpgt_epi32 (max3, _mm256_set1_epi32 (limit - 1)));
}

static void search_stereo_prime (const int32_t *in, int32_t end, SearchLanes *sl, int delta)
{
    search_stereo_lanes (in, MAX_TERM, end, sl, delta, 0, 0);
}

static void search_stereo_run (const int32_t *in, int32_t end, SearchLanes *sl, int delta, int limit)
{
    search_stereo_lanes (in, MAX_TERM, end, sl, delta, limit, 1);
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

#define SEARCH_CLIP(v) (w##v = _mm_min_epi16 (_mm_max_epi16 (w##v, wlo), whi))
#define SEARCH_NOCLIP(v) ((void) 0)
#define SEARCH_SEL(m,a,b) _mm_or_si128 (_mm_and_si128 (m, a), _mm_andnot_si128 (m, b))

#define SEARCH_VEC(v,sam,CLIP) do {                                                                 \
    __m128i res = SEARCH_RES (x, sam, w##v);                                                        \
    SEARCH_UPDATE (w##v, sam, res);                                                                 \
    CLIP (v);                                                                                       \
    if (do_log2) {                                                                                  \
        __m128i log = log2_lanes (res);                                                             \
        sum##v = _mm_add_epi32 (sum##v, log);                                                       \
        over = _mm_or_si128 (over, _mm_and_si128 (_mm_cmpgt_epi32 (log, lim), _mm_set1_epi32 (1 << v))); \
    }                                                                                               \
} while (0)

#define SEARCH_LOAD_W(v,i) __m128i w##v = _mm_or_si128 (_mm_slli_epi32 (_mm_loadu_si128 ((__m128i *) (sl->weight + (i))), 16), round)
#define SEARCH_STORE(v,i) do {                                                                      \
    _mm_storeu_si128 ((__m128i *) (sl->weight + (i)), _mm_srai_epi32 (w##v, 16));                   \
    _mm_storeu_si128 ((__m128i *) (sl->sum + (i)), sum##v);                                         \
} while (0)

// the terms 1-8 (lanes 0-15), in four vectors, from two frames each

#if defined(__GNUC__)
static __inline__ __attribute__ ((always_inline))
#elif defined(_MSC_VER)
static __forceinline
#else
static
#endif
void search_stereo_lanes_a (const int32_t *in, int32_t start, int32_t end, SearchLanes *sl, int delta, int limit, int do_log2)
{
    const __m128i himask = _mm_set1_epi32 ((int32_t) 0xffff0000), low15 = _mm_set1_epi32 (0x7fff);
    const __m128i one = _mm_set1_epi32 (1), round = _mm_set1_epi32 (512), dlt = _mm_set1_epi32 (delta << 16);
    const __m128i lim = _mm_set1_epi32 (limit - 1);
    __m128i sum0 = _mm_setzero_si128 (), sum1 = sum0, sum2 = sum0, sum3 = sum0, over = sum0;
    SEARCH_LOAD_W (0, 0); SEARCH_LOAD_W (1, 4); SEARCH_LOAD_W (2, 8); SEARCH_LOAD_W (3, 12);
    int32_t i, l;

    for (i = start; i < end; ++i) {
        __m128i x = _mm_shuffle_epi32 (_mm_loadl_epi64 ((const __m128i *) (in + i * 2)), 0x44);
        __m128i sam0 = _mm_shuffle_epi32 (_mm_loadu_si128 ((const __m128i *) (in + i * 2 - 4)), 0x4e);
        __m128i sam1 = _mm_shuffle_epi32 (_mm_loadu_si128 ((const __m128i *) (in + i * 2 - 8)), 0x4e);
        __m128i sam2 = _mm_shuffle_epi32 (_mm_loadu_si128 ((const __m128i *) (in + i * 2 - 12)), 0x4e);
        __m128i sam3 = _mm_shuffle_epi32 (_mm_loadu_si128 ((const __m128i *) (in + i * 2 - 16)), 0x4e);

        SEARCH_VEC (0, sam0, SEARCH_NOCLIP);
        SEARCH_VEC (1, sam1, SEARCH_NOCLIP);
        SEARCH_VEC (2, sam2, SEARCH_NOCLIP);
        SEARCH_VEC (3, sam3, SEARCH_NOCLIP);
    }

    SEARCH_STORE (0, 0); SEARCH_STORE (1, 4); SEARCH_STORE (2, 8); SEARCH_STORE (3, 12);
    _mm_storeu_si128 ((__m128i *) (sl->over + 28), over);

    for (l = 0; l < 16; ++l)
        sl->over [l] = sl->over [28 + (l & 3)] & (1 << (l >> 2));
}

// the terms 17, 18, -3, -2 and -1 (lanes 16-25, and 26-27 as dummies), in three vectors

#if defined(__GNUC__)
static __inline__ __attribute__ ((always_inline))
#elif defined(_MSC_VER)
static __forceinline
#else
static
#endif
void search_stereo_lanes_b (const int32_t *in, int32_t start, int32_t end, SearchLanes *sl, int delta, int limit, int do_log2)
{
    const __m128i himask = _mm_set1_epi32 ((int32_t) 0xffff0000), low15 = _mm_set1_epi32 (0x7fff);
    const __m128i one = _mm_set1_epi32 (1), round = _mm_set1_epi32 (512), dlt = _mm_set1_epi32 (delta << 16);
    const __m128i lim = _mm_set1_epi32 (limit - 1), m01 = _mm_setr_epi32 (-1, -1, 0, 0);
    const __m128i m2 = _mm_setr_epi32 (0, 0, -1, 0), modd = _mm_setr_epi32 (0, -1, 0, -1);
    const __m128i wlo = _mm_set1_epi32 ((int32_t) ((uint32_t) -1024 << 16) | 512), whi = _mm_set1_epi32 ((1024 << 16) | 512);
    __m128i sum4 = _mm_setzero_si128 (), sum5 = sum4, sum6 = sum4, over = sum4;
    SEARCH_LOAD_W (4, 16); SEARCH_LOAD_W (5, 20); SEARCH_LOAD_W (6, 24);
    int32_t i, l;

    for (i = start; i < end; ++i) {
        __m128i x = _mm_shuffle_epi32 (_mm_loadl_epi64 ((const __m128i *) (in + i * 2)), 0x44);
        __m128i nearv = _mm_loadu_si128 ((const __m128i *) (in + i * 2 - 4));       // frames i-2 and i-1
        __m128i p1 = _mm_shuffle_epi32 (nearv, 0xee), xs = _mm_shuffle_epi32 (x, 0xb1);
        __m128i dd = _mm_sub_epi32 (p1, _mm_shuffle_epi32 (nearv, 0x44)), xp = _mm_shuffle_epi32 (nearv, 0xbb);
        __m128i sam4 = SEARCH_SEL (m01, _mm_add_epi32 (p1, dd), _mm_add_epi32 (p1, _mm_srai_epi32 (dd, 1)));
        __m128i sam5 = SEARCH_SEL (m2, xs, xp);                     // -3: xp; -2: xs (L), xp (R)
        __m128i sam6 = SEARCH_SEL (modd, xs, xp);                   // -1: xp (L), xs (R)

        SEARCH_VEC (4, sam4, SEARCH_NOCLIP);
        SEARCH_VEC (5, sam5, SEARCH_CLIP);
        SEARCH_VEC (6, sam6, SEARCH_CLIP);
    }

    SEARCH_STORE (4, 16); SEARCH_STORE (5, 20); SEARCH_STORE (6, 24);
    _mm_storeu_si128 ((__m128i *) (sl->over + 28), over);

    for (l = 16; l < 28; ++l)
        sl->over [l] = sl->over [28 + (l & 3)] & (1 << (l >> 2));
}

static void search_stereo_prime (const int32_t *in, int32_t end, SearchLanes *sl, int delta)
{
    search_stereo_lanes_a (in, MAX_TERM, end, sl, delta, 0, 0);
    search_stereo_lanes_b (in, MAX_TERM, end, sl, delta, 0, 0);
}

static void search_stereo_run (const int32_t *in, int32_t end, SearchLanes *sl, int delta, int limit)
{
    search_stereo_lanes_a (in, MAX_TERM, end, sl, delta, limit, 1);
    search_stereo_lanes_b (in, MAX_TERM, end, sl, delta, limit, 1);
}

#endif

// the history of a pass after it's been run over 2048 frames, the last one being frame 0 of the
// samples (i.e., the priming pass, backwards)

static void search_stereo_history (struct decorr_pass *dp, const int32_t *samples)
{
    int k;

    if (dp->term > MAX_TERM) {
        dp->samples_A [0] = samples [0];
        dp->samples_B [0] = samples [1];
        dp->samples_A [1] = samples [2];
        dp->samples_B [1] = samples [3];
    }
    else if (dp->term > 0)      // (only the term's own samples, as the assembly leaves them)
        for (k = 0; k < dp->term; ++k) {
            dp->samples_A [k] = samples [(dp->term - 1 - k) * 2];
            dp->samples_B [k] = samples [(dp->term - 1 - k) * 2 + 1];
        }
    else if (dp->term == -1)
        dp->samples_A [0] = samples [1];
    else if (dp->term == -2)
        dp->samples_B [0] = samples [0];
    else if (dp->term == -3) {
        dp->samples_A [0] = samples [1];
        dp->samples_B [0] = samples [0];
    }
}

// Find what decorr_stereo_buffer() followed by LOG2BUFFER() would give for each of the terms
// (in bits [term + 3]), for pass tindex with the specified delta. Returns FALSE (and does nothing)
// for a delta of 0 or blocks shorter than 2048 samples, which the regular code handles.

static int search_stereo_terms (int32_t *samples, int32_t num_samples, int tindex, int delta, int limit, uint32_t *bits)
{
    int32_t rev_samples [2048 * 2], out_samples [MAX_TERM * 2];
    uint32_t pre_bits [SEARCH_TERMS];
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

    // the priming pass (as decorr_stereo_pass_reverse() does it), forwards on a copy with the
    // frames reversed

    for (i = 0; i < 2048; ++i) {
        rev_samples [i * 2] = samples [(2047 - i) * 2];
        rev_samples [i * 2 + 1] = samples [(2047 - i) * 2 + 1];
    }

    CLEAR (sl);

    for (t = 0; t < SEARCH_TERMS; ++t) {
        struct decorr_pass dp;

        CLEAR (dp);
        dp.term = search_terms [t];
        dp.delta = pre_delta;
        decorr_stereo_pass (rev_samples, out_samples, MAX_TERM, &dp, 1);
        sl.weight [t * 2] = dp.weight_A;
        sl.weight [t * 2 + 1] = dp.weight_B;
    }

    search_stereo_prime (rev_samples, 2048, &sl, pre_delta);

    // each term's history at the end of that pass, then the first 8 frames of the real pass

    for (t = 0; t < SEARCH_TERMS; ++t) {
        struct decorr_pass dp;

        CLEAR (dp);
        dp.term = search_terms [t];
        dp.delta = delta;
        dp.weight_A = sl.weight [t * 2];
        dp.weight_B = sl.weight [t * 2 + 1];
        search_stereo_history (&dp, samples);

#ifdef SEARCH_SIMD_CHECK
        {
            struct decorr_pass ref;
            static int32_t scratch [2048 * 2];

            CLEAR (ref);
            ref.term = dp.term;
            ref.delta = pre_delta;
            decorr_stereo_pass_reverse (samples, scratch, num_samples, &ref);

            if (ref.weight_A != dp.weight_A || ref.weight_B != dp.weight_B ||
                memcmp (ref.samples_A, dp.samples_A, sizeof (dp.samples_A)) ||
                memcmp (ref.samples_B, dp.samples_B, sizeof (dp.samples_B)))
                    fprintf (stderr, "search_stereo_terms(): term %d priming mismatch\n", dp.term);
        }
#endif

        if (tindex == 0)
            reverse_decorr (&dp);
        else {
            CLEARA (dp.samples_A);
            CLEARA (dp.samples_B);
        }

        decorr_stereo_pass (samples, out_samples, MAX_TERM, &dp, 1);
        sl.weight [t * 2] = dp.weight_A;
        sl.weight [t * 2 + 1] = dp.weight_B;
        pre_bits [t] = LOG2BUFFER (out_samples, MAX_TERM * 2, limit);
    }

    search_stereo_run (samples, num_samples, &sl, delta, limit);

    for (t = 0; t < SEARCH_TERMS; ++t) {
        uint32_t sum = sl.sum [t * 2] + sl.sum [t * 2 + 1];

        if (pre_bits [t] == (uint32_t) -1 || (limit && (sl.over [t * 2] || sl.over [t * 2 + 1])))
            bits [search_terms [t] + 3] = (uint32_t) -1;
        else
            bits [search_terms [t] + 3] = pre_bits [t] + sum;
    }

    return TRUE;
}

#endif

static int log2overhead (int first_term, int num_terms)
{
#ifdef USE_OVERHEAD
    if (first_term > MAX_TERM)
        return (8 + num_terms * 3) << 11;
    else
        return (4 + num_terms * 3) << 11;
#else
    return 0;
#endif
}

static void recurse_stereo (WavpackStream *wps, WavpackExtraInfo *info, int depth, int delta, uint32_t input_bits)
{
    int term, branches = ((wps->extra_flags & EXTRA_BRANCHES) >> 6) - depth;
    int32_t *samples, *outsamples;
    uint32_t term_bits [22], simd_bits [22], bits;
    int have_bits = FALSE;

    if (branches < 1 || depth + 1 == info->nterms)
        branches = 1;

    CLEARA (term_bits);
    samples = info->sampleptrs [depth];
    outsamples = info->sampleptrs [depth + 1];

#ifdef SEARCH_SIMD
    have_bits = search_stereo_terms (samples, wps->wphdr.block_samples, depth, delta, info->log_limit, simd_bits);
#endif

    for (term = -3; term <= 18; ++term) {
        if (!term || (term > 8 && term < 17))
            continue;

        if (term == 17 && branches == 1 && depth + 1 < info->nterms)
            continue;

        if (term == -1 || term == -2)
            if (!(wps->wphdr.flags & CROSS_DECORR))
                continue;

        if ((wps->wpc->config.flags & CONFIG_FAST_FLAG) && (term > 4 && term < 17))
            continue;

        info->dps [depth].term = term;
        info->dps [depth].delta = delta;

        if (have_bits)
            bits = simd_bits [term + 3];
        else {
            decorr_stereo_buffer (info, samples, outsamples, wps->wphdr.block_samples, depth);
            bits = LOG2BUFFER (outsamples, wps->wphdr.block_samples * 2, info->log_limit);
        }

        if (bits != (uint32_t) -1 && !(wps->wphdr.flags & HYBRID_FLAG))
            bits += log2overhead (info->dps [0].term, depth + 1);

        if (bits < info->best_bits) {
            if (have_bits)      // (we need this term's pass state and outputs)
                decorr_stereo_buffer (info, samples, outsamples, wps->wphdr.block_samples, depth);

            info->best_bits = bits;
            CLEARA (wps->decorr_passes);
            memcpy (wps->decorr_passes, info->dps, sizeof (info->dps [0]) * (depth + 1));
            memcpy (info->sampleptrs [info->nterms + 1], info->sampleptrs [depth + 1], wps->wphdr.block_samples * 8);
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
        decorr_stereo_buffer (info, samples, outsamples, wps->wphdr.block_samples, depth);

//      if (log2buffer (outsamples, wps->wphdr.block_samples * 2, 0) != local_best_bits)
//          error_line ("data doesn't match!");

        recurse_stereo (wps, info, depth + 1, delta, local_best_bits);
    }
}

static void delta_stereo (WavpackStream *wps, WavpackExtraInfo *info)
{
    int lower = FALSE;
    int delta, d;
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

        decorr_stereo_passes (info, 0, i, wps->wphdr.block_samples);

        bits = LOG2BUFFER (info->sampleptrs [i], wps->wphdr.block_samples * 2, info->log_limit);

        if (bits != (uint32_t) -1 && !(wps->wphdr.flags & HYBRID_FLAG))
            bits += log2overhead (wps->decorr_passes [0].term, i);

        if (bits < info->best_bits) {
            lower = TRUE;
            info->best_bits = bits;
            CLEARA (wps->decorr_passes);
            memcpy (wps->decorr_passes, info->dps, sizeof (info->dps [0]) * i);
            memcpy (info->sampleptrs [info->nterms + 1], info->sampleptrs [i], wps->wphdr.block_samples * 8);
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

        decorr_stereo_passes (info, 0, i, wps->wphdr.block_samples);

        bits = LOG2BUFFER (info->sampleptrs [i], wps->wphdr.block_samples * 2, info->log_limit);

        if (bits != (uint32_t) -1 && !(wps->wphdr.flags & HYBRID_FLAG))
            bits += log2overhead (wps->decorr_passes [0].term, i);

        if (bits < info->best_bits) {
            info->best_bits = bits;
            CLEARA (wps->decorr_passes);
            memcpy (wps->decorr_passes, info->dps, sizeof (info->dps [0]) * i);
            memcpy (info->sampleptrs [info->nterms + 1], info->sampleptrs [i], wps->wphdr.block_samples * 8);
        }
        else
            break;
    }
}

static void sort_stereo (WavpackStream *wps, WavpackExtraInfo *info)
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
                decorr_stereo_buffer (info, info->sampleptrs [ri], info->sampleptrs [ri+1], wps->wphdr.block_samples, ri);
                continue;
            }

            info->dps [ri] = wps->decorr_passes [ri+1];
            info->dps [ri+1] = wps->decorr_passes [ri];

            for (i = ri; i < info->nterms && wps->decorr_passes [i].term; ++i);

            decorr_stereo_buffer (info, info->sampleptrs [ri], info->sampleptrs [ri+1], wps->wphdr.block_samples, ri);
            decorr_stereo_passes (info, ri + 1, i, wps->wphdr.block_samples);

            bits = LOG2BUFFER (info->sampleptrs [i], wps->wphdr.block_samples * 2, info->log_limit);

            if (bits != (uint32_t) -1 && !(wps->wphdr.flags & HYBRID_FLAG))
                bits += log2overhead (wps->decorr_passes [0].term, i);

            if (bits < info->best_bits) {
                reversed = TRUE;
                info->best_bits = bits;
                CLEARA (wps->decorr_passes);
                memcpy (wps->decorr_passes, info->dps, sizeof (info->dps [0]) * i);
                memcpy (info->sampleptrs [info->nterms + 1], info->sampleptrs [i], wps->wphdr.block_samples * 8);
            }
            else {
                info->dps [ri] = wps->decorr_passes [ri];
                info->dps [ri+1] = wps->decorr_passes [ri+1];
                decorr_stereo_buffer (info, info->sampleptrs [ri], info->sampleptrs [ri+1], wps->wphdr.block_samples, ri);
            }
        }
    }
}

static const uint32_t xtable [] = { 91, 123, 187, 251 };

static void analyze_stereo (WavpackStream *wps, int32_t *samples, int32_t *best_buffer)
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
        info.sampleptrs [i] = malloc (wps->wphdr.block_samples * 8);

    memcpy (info.dps, wps->decorr_passes, sizeof (info.dps));
    memcpy (info.sampleptrs [0], samples, wps->wphdr.block_samples * 8);

    for (i = 0; i < info.nterms && info.dps [i].term; ++i)
        decorr_stereo_pass (info.sampleptrs [i], info.sampleptrs [i + 1], wps->wphdr.block_samples, info.dps + i, 1);

    info.best_bits = LOG2BUFFER (info.sampleptrs [info.nterms], wps->wphdr.block_samples * 2, 0) * 1;

    if (!(wps->wphdr.flags & HYBRID_FLAG))
        info.best_bits += log2overhead (info.dps [0].term, i);

    memcpy (info.sampleptrs [info.nterms + 1], info.sampleptrs [i], wps->wphdr.block_samples * 8);

    if (wps->extra_flags & EXTRA_BRANCHES) {
        int recurse_delta = 2;  // default delta

        if ((wps->extra_flags & EXTRA_TRY_DELTAS) && (wps->extra_flags & EXTRA_ADJUST_DELTAS))
            recurse_delta = (int) floor (wps->delta_decay + 0.5);

        recurse_stereo (wps, &info, 0, recurse_delta, LOG2BUFFER (info.sampleptrs [0], wps->wphdr.block_samples * 2, 0));
    }

    if (wps->extra_flags & EXTRA_SORT_FIRST)
        sort_stereo (wps, &info);

    if (wps->extra_flags & EXTRA_TRY_DELTAS)
        delta_stereo (wps, &info);

    if (wps->extra_flags & EXTRA_SORT_LAST)
        sort_stereo (wps, &info);

    if (best_buffer)
        memcpy (best_buffer, info.sampleptrs [info.nterms + 1], wps->wphdr.block_samples * 8);

    for (i = 0; i < info.nterms; ++i)
        if (!wps->decorr_passes [i].term)
            break;

    wps->num_terms = i;

    for (i = 0; i < info.nterms + 2; ++i)
        free (info.sampleptrs [i]);
}

static void stereo_add_noise (WavpackStream *wps, int32_t *lptr, int32_t *rptr)
{
    int shaping_weight, is_new = wps->wphdr.flags & NEW_SHAPING;
    short *shaping_array = wps->dc.shaping_array;
    int32_t error [2], temp, cnt;

    scan_word (wps, rptr, wps->wphdr.block_samples, -1);
    cnt = wps->wphdr.block_samples;
    error [0] = 0;
    error [1] = 0;

    if (wps->wphdr.flags & HYBRID_SHAPE) {
        while (cnt--) {
            if (shaping_array)
                shaping_weight = *shaping_array++;
            else
                shaping_weight = (wps->dc.shaping_acc [0] += wps->dc.shaping_delta [0]) >> 16;

            temp = -apply_weight (shaping_weight, error [0]);

            if (is_new && shaping_weight < 0 && temp) {
                if (temp == error [0])
                    temp = (temp < 0) ? temp + 1 : temp - 1;

                lptr [0] += (error [0] = nosend_word (wps, rptr [0], 0) - rptr [0] + temp);
            }
            else
                lptr [0] += (error [0] = nosend_word (wps, rptr [0], 0) - rptr [0]) + temp;

            if (!shaping_array)
                shaping_weight = (wps->dc.shaping_acc [1] += wps->dc.shaping_delta [1]) >> 16;

            temp = -apply_weight (shaping_weight, error [1]);

            if (is_new && shaping_weight < 0 && temp) {
                if (temp == error [1])
                    temp = (temp < 0) ? temp + 1 : temp - 1;

                lptr [1] += (error [1] = nosend_word (wps, rptr [1], 1) - rptr [1] + temp);
            }
            else
                lptr [1] += (error [1] = nosend_word (wps, rptr [1], 1) - rptr [1]) + temp;

            lptr += 2;
            rptr += 2;
        }

        if (!shaping_array) {
            wps->dc.shaping_acc [0] -= wps->dc.shaping_delta [0] * wps->wphdr.block_samples;
            wps->dc.shaping_acc [1] -= wps->dc.shaping_delta [1] * wps->wphdr.block_samples;
        }
    }
    else
        while (cnt--) {
            lptr [0] += nosend_word (wps, rptr [0], 0) - rptr [0];
            lptr [1] += nosend_word (wps, rptr [1], 1) - rptr [1];
            lptr += 2;
            rptr += 2;
        }
}

void execute_stereo (WavpackStream *wps, int32_t *samples, int no_history, int do_samples)
{
    int32_t *temp_buffer [2], *best_buffer, *noisy_buffer = NULL, *js_buffer = NULL;
    struct decorr_pass temp_decorr_pass, save_decorr_passes [MAX_NTERMS];
    int32_t num_samples = wps->wphdr.block_samples;
    int32_t buf_size = sizeof (int32_t) * num_samples * 2;
    uint32_t best_size = (uint32_t) -1, size;
    int log_limit, force_js = 0, force_ts = 0, pi, i;

#ifdef SKIP_DECORRELATION
    CLEAR (wps->decorr_passes);
    wps->num_terms = 0;
    return;
#endif

    for (i = 0; i < num_samples * 2; ++i)
        if (samples [i])
            break;

    if (i == num_samples * 2) {
        wps->wphdr.flags &= ~((uint32_t) JOINT_STEREO);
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

    if (wps->wpc->config.flags & CONFIG_JOINT_OVERRIDE) {
        if (wps->wphdr.flags & JOINT_STEREO)
            force_js = 1;
        else
            force_ts = 1;
    }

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
        decorr_stereo_pass_reverse (samples, temp_buffer [0], num_samples, &temp_decorr_pass);
        reverse_decorr (&temp_decorr_pass);
        decorr_stereo_pass (samples, temp_buffer [0], num_samples, &temp_decorr_pass, 1);

        CLEAR (temp_decorr_pass);
        temp_decorr_pass.delta = 2;
        temp_decorr_pass.term = 18;
        decorr_stereo_pass_reverse (temp_buffer [0], temp_buffer [1], num_samples, &temp_decorr_pass);
        reverse_decorr (&temp_decorr_pass);
        decorr_stereo_pass (temp_buffer [0], temp_buffer [1], num_samples, &temp_decorr_pass, 1);

        CLEAR (temp_decorr_pass);
        temp_decorr_pass.delta = 2;
        temp_decorr_pass.term = 2;
        decorr_stereo_pass_reverse (temp_buffer [1], temp_buffer [0], num_samples, &temp_decorr_pass);
        reverse_decorr (&temp_decorr_pass);
        decorr_stereo_pass (temp_buffer [1], temp_buffer [0], num_samples, &temp_decorr_pass, 1);

        CLEAR (temp_decorr_pass);
        temp_decorr_pass.delta = 2;
        temp_decorr_pass.term = 17;
        decorr_stereo_pass_reverse (temp_buffer [0], temp_buffer [1], num_samples, &temp_decorr_pass);
        reverse_decorr (&temp_decorr_pass);
        decorr_stereo_pass (temp_buffer [0], temp_buffer [1], num_samples, &temp_decorr_pass, 1);

        CLEAR (temp_decorr_pass);
        temp_decorr_pass.delta = 2;
        temp_decorr_pass.term = 3;
        decorr_stereo_pass_reverse (temp_buffer [1], temp_buffer [0], num_samples, &temp_decorr_pass);
        reverse_decorr (&temp_decorr_pass);
        decorr_stereo_pass (temp_buffer [1], temp_buffer [0], num_samples, &temp_decorr_pass, 1);

        stereo_add_noise (wps, noisy_buffer, temp_buffer [0]);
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
            if (force_js || (wpds->joint_stereo && !force_ts)) {
                if (!js_buffer) {
                    int32_t *lptr, cnt = num_samples;

                    lptr = js_buffer = malloc (buf_size);
                    memcpy (js_buffer, noisy_buffer ? noisy_buffer : samples, buf_size);

                    while (cnt--) {
                        lptr [1] += ((lptr [0] -= lptr [1]) >> 1);
                        lptr += 2;
                    }
                }

                memcpy (temp_buffer [0], js_buffer, buf_size);
            }
            else
                memcpy (temp_buffer [0], noisy_buffer ? noisy_buffer : samples, buf_size);

            CLEARA (save_decorr_passes);
            out_buffer = NULL;

#ifdef DECORR_PASSES_SIMD
            // With SIMD (and blocks long enough), each pass is primed and run pass-by-pass only over
            // the first PRIME_SAMPLES samples (all the next pass needs for its priming), and then
            // all the passes are done together over the rest of the block (from where each one
            // left off).

            if (nterms && num_samples >= PRIME_SAMPLES * 2) {
                struct decorr_pass chain_passes [MAX_NTERMS];

                for (j = 0; j < nterms; ++j) {
                    CLEAR (temp_decorr_pass);
                    temp_decorr_pass.delta = wpds->delta;
                    temp_decorr_pass.term = wpds->terms [j];

                    if (temp_decorr_pass.term < 0 && !(wps->wphdr.flags & CROSS_DECORR))
                        temp_decorr_pass.term = -3;

                    decorr_stereo_pass_reverse (temp_buffer [j&1], temp_buffer [~j&1], num_samples, &temp_decorr_pass);

                    if (j) {
                        CLEARA (temp_decorr_pass.samples_A);
                        CLEARA (temp_decorr_pass.samples_B);
                    }
                    else
                        reverse_decorr (&temp_decorr_pass);

                    memcpy (save_decorr_passes + j, &temp_decorr_pass, sizeof (struct decorr_pass));
                    decorr_stereo_pass (temp_buffer [j&1], temp_buffer [~j&1], PRIME_SAMPLES, &temp_decorr_pass, 1);
                    memcpy (chain_passes + j, &temp_decorr_pass, sizeof (struct decorr_pass));
                }

                // the first PRIME_SAMPLES outputs are in temp_buffer [nterms & 1], and the rest of
                // the first pass's input is still in temp_buffer [0]

                decorr_passes_simd (chain_passes, nterms, temp_buffer [0] + PRIME_SAMPLES * 2, num_samples - PRIME_SAMPLES, 2);

                if (nterms & 1)
                    memcpy (temp_buffer [0], temp_buffer [1], PRIME_SAMPLES * 2 * sizeof (int32_t));

                out_buffer = temp_buffer [0];
            }

            if (!out_buffer)
#endif
            {
            for (j = 0; j < nterms; ++j) {
                CLEAR (temp_decorr_pass);
                temp_decorr_pass.delta = wpds->delta;
                temp_decorr_pass.term = wpds->terms [j];

                if (temp_decorr_pass.term < 0 && !(wps->wphdr.flags & CROSS_DECORR))
                    temp_decorr_pass.term = -3;

                decorr_stereo_pass_reverse (temp_buffer [j&1], temp_buffer [~j&1], num_samples, &temp_decorr_pass);

                if (j) {
                    CLEARA (temp_decorr_pass.samples_A);
                    CLEARA (temp_decorr_pass.samples_B);
                }
                else
                    reverse_decorr (&temp_decorr_pass);

                memcpy (save_decorr_passes + j, &temp_decorr_pass, sizeof (struct decorr_pass));
                decorr_stereo_pass (temp_buffer [j&1], temp_buffer [~j&1], num_samples, &temp_decorr_pass, 1);
            }

            out_buffer = temp_buffer [j&1];
            }

            size = LOG2BUFFER (out_buffer, num_samples * 2, log_limit);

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

    if (force_js || (wps->decorr_specs [wps->best_decorr].joint_stereo && !force_ts))
        wps->wphdr.flags |= JOINT_STEREO;
    else
        wps->wphdr.flags &= ~((uint32_t) JOINT_STEREO);

    if (wps->wpc->config.xmode > 3) {
        if (wps->wphdr.flags & JOINT_STEREO)
            analyze_stereo (wps, js_buffer, best_buffer);
        else if (noisy_buffer)
            analyze_stereo (wps, noisy_buffer, best_buffer);
        else
            analyze_stereo (wps, samples, best_buffer);
    }

    if (do_samples)
        memcpy (samples, best_buffer, buf_size);

    if (wps->wpc->config.xmode > 3 || no_history || wps->joint_stereo != wps->decorr_specs [wps->best_decorr].joint_stereo) {
        wps->joint_stereo = wps->decorr_specs [wps->best_decorr].joint_stereo;
        scan_word (wps, best_buffer, num_samples, -1);
    }

    if (noisy_buffer)
        free (noisy_buffer);

    if (js_buffer)
        free (js_buffer);

    free (temp_buffer [1]);
    free (temp_buffer [0]);
    free (best_buffer);

#ifdef EXTRA_DUMP
    if (1) {
        char string [256], substring [20];
        int i;

        sprintf (string, "%s: terms =",
            (wps->wphdr.flags & JOINT_STEREO) ? "JS" : "TS");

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

