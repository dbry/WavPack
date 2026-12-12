////////////////////////////////////////////////////////////////////////////
//                           **** WAVPACK ****                            //
//                  Hybrid Lossless Wavefile Compressor                   //
//                Copyright (c) 1998 - 2026 David Bryant.                 //
//                          All Rights Reserved.                          //
//      Distributed under the BSD Software License (see license.txt)      //
////////////////////////////////////////////////////////////////////////////

// unpack.c

// This module actually handles the decompression of the audio data, except for
// the entropy decoding which is handled by the read_words.c module. For better
// efficiency, the conversion is isolated to tight loops that handle an entire
// buffer.

#include <stdlib.h>
#include <string.h>

#include "wavpack_local.h"

#ifdef OPT_ASM_X86
    #define DECORR_STEREO_PASS_CONT unpack_decorr_stereo_pass_cont_x86
    #define DECORR_STEREO_PASS_CONT_AVAILABLE unpack_cpu_has_feature_x86(CPU_FEATURE_MMX)
    #define DECORR_MONO_PASS_CONT unpack_decorr_mono_pass_cont_x86
#elif defined(OPT_ASM_X64) && (defined (_WIN64) || defined(__CYGWIN__) || defined(__MINGW64__) || defined(__midipix__))
    #define DECORR_STEREO_PASS_CONT unpack_decorr_stereo_pass_cont_x64win
    #define DECORR_STEREO_PASS_CONT_AVAILABLE 1
    #define DECORR_MONO_PASS_CONT unpack_decorr_mono_pass_cont_x64win
#elif defined(OPT_ASM_X64)
    #define DECORR_STEREO_PASS_CONT unpack_decorr_stereo_pass_cont_x64
    #define DECORR_STEREO_PASS_CONT_AVAILABLE 1
    #define DECORR_MONO_PASS_CONT unpack_decorr_mono_pass_cont_x64
#elif defined(OPT_ASM_ARM)
    #define DECORR_STEREO_PASS_CONT unpack_decorr_stereo_pass_cont_armv7
    #define DECORR_STEREO_PASS_CONT_AVAILABLE 1
    #define DECORR_MONO_PASS_CONT unpack_decorr_mono_pass_cont_armv7
#endif

#ifdef DECORR_STEREO_PASS_CONT
extern void ASMCALL DECORR_STEREO_PASS_CONT (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count, int32_t long_math);
extern void ASMCALL DECORR_MONO_PASS_CONT (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count, int32_t long_math);
#endif

// This flag provides the functionality of terminating the decoding and muting
// the output when a lossy sample appears to be corrupt. This is automatic
// for lossless files because a corrupt sample is unambiguous, but for lossy
// data it might be possible for this to falsely trigger (although I have never
// seen it).

#define LOSSY_MUTE

///////////////////////////// executable code ////////////////////////////////

// This monster actually unpacks the WavPack bitstream(s) into the specified
// buffer as 32-bit integers or floats (depending on original data). Lossy
// samples will be clipped to their original limits (i.e. 8-bit samples are
// clipped to -128/+127) but are still returned in longs. It is up to the
// caller to potentially reformat this for the final output including any
// multichannel distribution, block alignment or endian compensation. The
// function unpack_init() must have been called and the entire WavPack block
// must still be visible (although wps->blockbuff will not be accessed again).
// For maximum clarity, the function is broken up into segments that handle
// various modes. This makes for a few extra infrequent flag checks, but
// makes the code easier to follow because the nesting does not become so
// deep. For maximum efficiency, the conversion is isolated to tight loops
// that handle an entire buffer. The function returns the total number of
// samples unpacked, which can be less than the number requested if an error
// occurs or the end of the block is reached.

static void decorr_stereo_pass (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count);
static void decorr_mono_pass (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count);

// On x86-64 (where SSE2 is always available) two consecutive decorrelation passes with positive
// terms (1-8, 17 & 18) are executed together using SSE2. The four 32-bit lanes of each vector are
// [pass A left, pass A right, pass B left, pass B right], and pass B runs one sample behind pass A
// so that its input (pass A's output for the previous sample) is already available. The two
// passes are independent, so this reduces the instruction count per pass and also lets their
// dependency chains overlap. The arithmetic of each lane exactly matches the MMX assembly version
// (16-bit weights used with PMADDWD) and the C version in decorr_stereo_pass().
//
// Passes that can't be paired use decorr_stereo_single(), and mono uses decorr_mono_group() and
// decorr_mono_single() (below), so where SSE2 is available all decorrelation for decoding is done
// here and the assembly language code is not used (whether or not it's enabled).
//
// Each lane selects its "sam" value (the prediction input) based on its term. The vector prev
// holds the previous outputs of both passes ([A out (i-1), B out (i-2)]) and prev2 holds the outputs
// before those, so terms 1, 17 and 18 are computed from these registers directly. Terms 2-8 read
// from a ring buffer of each pass's last 8 outputs (indexed by sample index & 7) that is stored twice
// (at index j and j + 8) so that the read is always at a fixed offset (from pa or pb) without
// wrapping. There are two loops: a lean one for when both passes use the rings, and a generic one
// (see GEN_STEP) for when either pass is term 1, 17 or 18. Note that the ring reads always occur
// before the writes (which matters for term 8).

#if defined(__SSE2__) || defined(_M_X64)
#define DECORR_SSE2
#if (defined(OPT_ASM_X64) || defined(OPT_ASM_X86)) && !defined(DECORR_NO_ASM_SINGLES)
#define DECORR_ASM_SINGLES          // x86: some single passes in unpack_x64.S / unpack_x86.S (see below)
#endif
#elif defined(__ARM_NEON) || defined(__ARM_NEON__) || defined(_M_ARM64)
#define DECORR_NEON
#if (defined(__aarch64__) || defined(_M_ARM64)) && !defined(DECORR_NEON_SINGLES)
#define DECORR_SCALAR_SINGLES       // stereo singles of terms 1, 17, 18, -3 in scalar code (see below)
#endif
#if defined(OPT_ASM_ARM) && !defined(DECORR_NO_ASM_SINGLES)
#define DECORR_ASM_SINGLES          // 32-bit ARM: some single passes in unpack_armv7.S (see below)
#endif
#endif

#if defined(DECORR_SSE2) || defined(DECORR_NEON)
#define DECORR_STEREO_PAIR

// The SSE2 code keeps the weights in 16 bits (like the MMX assembly), so the scalar code that
// handles the skewed ends of the SIMD loops has to wrap them the same way; NEON keeps 32 bits.

#ifdef DECORR_SSE2
#define DECORR_WEIGHT(w) ((int16_t) (w))
#else
#define DECORR_WEIGHT(w) (w)
#endif

// scalar version of a single pass and channel for one sample (as in decorr_stereo_pass()),
// where "ring" points to the channel's ring, j is the ring slot of the sample (its index - 1), and
// "other" is the offset to the other channel in the ring (+1 for left, -1 for right; for term -3)

static __inline int32_t pair_scalar (struct decorr_pass *dpp, int32_t *ring, int j, int other, int32_t input, int32_t *weight)
{
    int32_t h1 = ring [((j - 1) & 7) * 2], h2 = ring [((j - 2) & 7) * 2], sam, result;

    if (dpp->term == 17)
        sam = 2 * h1 - h2;
    else if (dpp->term == 18)
        sam = h1 + ((h1 - h2) >> 1);
    else if (dpp->term == -3)
        sam = ring [((j - 1) & 7) * 2 + other];
    else
        sam = ring [((j - dpp->term) & 7) * 2];

    result = apply_weight (*weight, sam) + input;

    if (dpp->term < 0) {
        update_weight_clip (*weight, dpp->delta, sam, input);
    }
    else {
        update_weight (*weight, dpp->delta, sam, input);
    }

    ring [(j & 7) * 2] = ring [(j & 7) * 2 + 16] = result;
    return result;
}

#define apply_weight_64(weight, sample) ((int32_t) (((int64_t) (weight) * (sample) + 512) >> 10))

static __inline int32_t update_weight_clip_bf (int32_t weight, int32_t delta, int32_t source, int32_t result)
{
    int32_t s = (source ^ result) >> 31, d = (source && result) ? delta : 0;

    weight = ((weight ^ s) + d) ^ s;    // weight + d or weight - d, depending on s
    return weight > 1024 ? 1024 : (weight < -1024 ? -1024 : weight);
}

// Terms -1 and -2 can't be done in parallel because the second channel needs the first channel's
// result of the same sample, so these are scalar (using 64-bit multiplies, which give the same
// results as the assembly versions).

static void decorr_stereo_cross (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count)
{
    int32_t *bp = buffer;
    int term = dpp->term;

    {
        int32_t wa = dpp->weight_A, wb = dpp->weight_B, d = dpp->delta;
        int32_t *eptr = buffer + sample_count * 2;

        if (term == -1) {
            int32_t hist = dpp->samples_A [0];

            for (; bp < eptr; bp += 2) {
                int32_t left = bp [0] + apply_weight_64 (wa, hist), right;

                wa = update_weight_clip_bf (wa, d, hist, bp [0]);
                right = bp [1] + apply_weight_64 (wb, left);
                wb = update_weight_clip_bf (wb, d, left, bp [1]);
                bp [0] = left;
                bp [1] = hist = right;
            }

            dpp->samples_A [0] = hist;
        }
        else {
            int32_t hist = dpp->samples_B [0];

            for (; bp < eptr; bp += 2) {
                int32_t right = bp [1] + apply_weight_64 (wb, hist), left;

                wb = update_weight_clip_bf (wb, d, hist, bp [1]);
                left = bp [0] + apply_weight_64 (wa, right);
                wa = update_weight_clip_bf (wa, d, right, bp [0]);
                bp [1] = right;
                bp [0] = hist = left;
            }

            dpp->samples_B [0] = hist;
        }

        dpp->weight_A = wa;
        dpp->weight_B = wb;
    }
}

#define MONO_SLOT(j) (((j) - 3) & 7)    // ring slot of step j (so the unrolled loop starts at step 3)

// One sample of one lane in scalar code (step j = sample index + lane), with results identical to
// the SIMD version: with SSE2 the 16-bit weights wrap the same way (DECORR_WEIGHT), and the 64-bit
// multiply gives the same result as the split PMADDWD calculation (for any "sam" value where that
// is exact); NEON uses 32-bit weights and the same 64-bit multiply.

static __inline int32_t mono_lane_scalar (int32_t *ring, int p, int j, int term, int32_t in, int32_t *weight, int32_t delta)
{
    int32_t sam, out;

    if (term == 17)
        sam = (int32_t) (2U * (uint32_t) ring [MONO_SLOT (j - 1) * 4 + p] - (uint32_t) ring [MONO_SLOT (j - 2) * 4 + p]);
    else if (term == 18) {
        int32_t a = ring [MONO_SLOT (j - 1) * 4 + p], b = ring [MONO_SLOT (j - 2) * 4 + p];
        sam = (int32_t) ((uint32_t) a + (uint32_t) ((int32_t) ((uint32_t) a - (uint32_t) b) >> 1));
    }
    else
        sam = ring [MONO_SLOT (j - term) * 4 + p];

    out = (int32_t) ((uint32_t) in + (uint32_t) (int32_t) (((int64_t) *weight * sam + 512) >> 10));

    if (sam && in) {
        int32_t s = (sam ^ in) >> 31;
        *weight = DECORR_WEIGHT (((*weight ^ s) + delta) ^ s);
    }

    ring [MONO_SLOT (j) * 4 + p] = ring [MONO_SLOT (j) * 4 + p + 32] = out;
    return out;
}

// A single mono pass in scalar code, using 64-bit multiplies (the same results as the assembly).

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static void decorr_mono_single (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count)
{
    int32_t weight = dpp->weight_A, delta = dpp->delta, *bp = buffer, *eptr = buffer + sample_count;
    int32_t ring [16], term = dpp->term, j;

#define MONO_UPDATE(sam, in) do {                                                   \
    int32_t s_ = ((sam) ^ (in)) >> 31, d_ = ((sam) && (in)) ? delta : 0;            \
    weight = ((weight ^ s_) + d_) ^ s_;                                             \
} while (0)

    if (term > MAX_TERM) {
        int32_t sam_1 = dpp->samples_A [0], sam_2 = dpp->samples_A [1];

        for (; bp < eptr; bp++) {
            int32_t sam = (term == 17) ? (int32_t) (2U * (uint32_t) sam_1 - (uint32_t) sam_2) :
                (int32_t) ((uint32_t) sam_1 + (uint32_t) ((int32_t) ((uint32_t) sam_1 - (uint32_t) sam_2) >> 1));
            int32_t in = *bp;

            sam_2 = sam_1;
            *bp = sam_1 = (int32_t) ((uint32_t) in + (uint32_t) apply_weight_64 (weight, sam));
            MONO_UPDATE (sam, in);
        }

        dpp->samples_A [0] = sam_1;
        dpp->samples_A [1] = sam_2;
    }
    else if (term == 1) {       // (the previous output in a register, not through memory)
        int32_t sam = dpp->samples_A [0];

        for (; bp < eptr; bp++) {
            int32_t in = *bp, out = (int32_t) ((uint32_t) in + (uint32_t) apply_weight_64 (weight, sam));

            MONO_UPDATE (sam, in);
            *bp = sam = out;
        }

        dpp->samples_A [0] = sam;
    }
    else {
        for (j = 0; j < term; ++j)
            ring [(j - term) & 15] = dpp->samples_A [j];

        for (j = 0; bp < eptr; bp++, j++) {
            int32_t sam = ring [(j - term) & 15], in = *bp;

            *bp = ring [j & 15] = (int32_t) ((uint32_t) in + (uint32_t) apply_weight_64 (weight, sam));
            MONO_UPDATE (sam, in);
        }

        for (j = 0; j < term; ++j)
            dpp->samples_A [j] = ring [(sample_count - term + j) & 15];
    }

#undef MONO_UPDATE
    dpp->weight_A = weight;
}

// The SIMD loops are unrolled by 8 with constant ring offsets (the ring slot of stereo step i is
// (i - 1) & 7 and of mono step i is MONO_SLOT (i)), followed by any remaining single steps.

#define PAIR_LOOPS(STEP) do {                                                           \
    for (i = 1; i + 8 <= sample_count; i += 8) {                                        \
        STEP (0); STEP (1); STEP (2); STEP (3);                                         \
        STEP (4); STEP (5); STEP (6); STEP (7);                                         \
    }                                                                                   \
                                                                                        \
    for (; i < sample_count; ++i)                                                       \
        STEP ((i - 1) & 7);                                                             \
} while (0)

#define MONO_LOOPS(STEP) do {                                                           \
    for (i = 3; i + 8 <= sample_count; i += 8) {                                        \
        STEP (0); STEP (1); STEP (2); STEP (3);                                         \
        STEP (4); STEP (5); STEP (6); STEP (7);                                         \
    }                                                                                   \
                                                                                        \
    for (; i < sample_count; ++i)                                                       \
        STEP (MONO_SLOT (i));                                                           \
} while (0)

#endif

#ifdef DECORR_SSE2
#include <emmintrin.h>

// How each pass gets its "sam" (rs holds the values read from the rings): term 1 is the previous
// output, terms 17 and 18 are computed from the previous two outputs, and terms 2-8 come from the
// ring. Term 1 can't use the ring because its value would be stored and loaded back in the same
// step, which would put the store forwarding on the critical path (so term 1, 17 and 18 lanes
// read the oldest ring entry instead, which is never on the critical path).

#define SAMS_R_R(rs) (rs)

// The generic step for any pair that includes a term 1, 17 or 18 pass. Instead of "sam" it
// computes D = 2 * sam (+1 for some term 18 values, which doesn't matter because only sam = D >> 1
// is used), from which the low and high parts for PMADDWD can be extracted just as easily:
//
//   term 1:  D = 2 * prev
//   term 17: D = 4 * prev - 2 * prev2  =  2 * prev + c * (prev - prev2), c = 2
//   term 18: D = 3 * prev - prev2      =  2 * prev + c * (prev - prev2), c = 1
//   ring:    D = 2 * ring value
//
// with lane masks m_p (terms 1, 17, 18), m_c1 (term 18), m_c2 (term 17) and m_r (ring terms 2-8).
// The c * prev2 part is the c * prev of the previous step (cp_prev), so it's off the critical path.

#define GEN_STEP(k) do {                                                                            \
    __m128i in = _mm_unpacklo_epi64 (_mm_loadl_epi64 ((__m128i *) bp), prev), outb;                 \
    __m128i rs = _mm_unpacklo_epi64 (_mm_loadl_epi64 ((__m128i *) (pa + (k) * 2)),                  \
                                     _mm_loadl_epi64 ((__m128i *) (pb + (((k) - 1) & 7) * 2)));     \
    __m128i pp = _mm_add_epi32 (prev, prev);                                                        \
    __m128i cp = _mm_add_epi32 (_mm_and_si128 (prev, m_c1), _mm_and_si128 (pp, m_c2));              \
    __m128i kk = _mm_sub_epi32 (_mm_and_si128 (_mm_add_epi32 (rs, rs), m_r), cp_prev);              \
    __m128i dd = _mm_add_epi32 (_mm_add_epi32 (_mm_and_si128 (pp, m_p), kk), cp);                   \
    __m128i hi = _mm_slli_epi32 (_mm_madd_epi16 (_mm_srai_epi32 (dd, 16), w), 5);                   \
    __m128i lo = _mm_srai_epi32 (_mm_add_epi32 (_mm_madd_epi16 (_mm_srli_epi16 (dd, 1), w),         \
                    round_lo), 10);                                                                 \
    __m128i sign = _mm_cmpgt_epi32 (zero, _mm_xor_si128 (dd, in));                                  \
    __m128i dlt = _mm_andnot_si128 (_mm_or_si128 (_mm_cmpeq_epi32 (in, zero),                       \
                    _mm_cmpeq_epi32 (_mm_and_si128 (dd, not1), zero)), delta);                      \
    cp_prev = cp;                                                                                   \
    prev = _mm_add_epi32 (_mm_add_epi32 (hi, in), lo);                                              \
    w = _mm_xor_si128 (_mm_add_epi16 (_mm_xor_si128 (w, sign), dlt), sign);                         \
    _mm_storel_epi64 ((__m128i *) (ring_a + (k) * 2), prev);                                        \
    _mm_storel_epi64 ((__m128i *) (ring_a + (k) * 2 + 16), prev);                                   \
    outb = _mm_unpackhi_epi64 (prev, prev);                                                         \
    _mm_storel_epi64 ((__m128i *) (ring_b + (((k) - 1) & 7) * 2), outb);                            \
    _mm_storel_epi64 ((__m128i *) (ring_b + (((k) - 1) & 7) * 2 + 16), outb);                       \
    _mm_storel_epi64 ((__m128i *) (bp - 2), outb);                                                  \
    bp += 2;                                                                                        \
} while (0)

// The same with term -3 also allowed: each channel of a -3 pass predicts from the other channel's
// previous output (prev with the channels swapped, so D = 2 * swapped prev in the m_x lanes), and
// its weights are clipped to +/-1024 (w_lo and w_hi are +/-32767 in the other lanes). This is a
// separate loop only because it's a little slower.

#define GEN3_STEP(k) do {                                                                           \
    __m128i in = _mm_unpacklo_epi64 (_mm_loadl_epi64 ((__m128i *) bp), prev), outb;                 \
    __m128i rs = _mm_unpacklo_epi64 (_mm_loadl_epi64 ((__m128i *) (pa + (k) * 2)),                  \
                                     _mm_loadl_epi64 ((__m128i *) (pb + (((k) - 1) & 7) * 2)));     \
    __m128i pp = _mm_add_epi32 (prev, prev);                                                        \
    __m128i sp = _mm_shuffle_epi32 (pp, _MM_SHUFFLE (2, 3, 0, 1));                                  \
    __m128i cp = _mm_add_epi32 (_mm_and_si128 (prev, m_c1), _mm_and_si128 (pp, m_c2));              \
    __m128i kk = _mm_sub_epi32 (_mm_and_si128 (_mm_add_epi32 (rs, rs), m_r), cp_prev);              \
    __m128i dd = _mm_add_epi32 (_mm_add_epi32 (_mm_and_si128 (pp, m_p), kk),                        \
                    _mm_add_epi32 (cp, _mm_and_si128 (sp, m_x)));                                   \
    __m128i hi = _mm_slli_epi32 (_mm_madd_epi16 (_mm_srai_epi32 (dd, 16), w), 5);                   \
    __m128i lo = _mm_srai_epi32 (_mm_add_epi32 (_mm_madd_epi16 (_mm_srli_epi16 (dd, 1), w),         \
                    round_lo), 10);                                                                 \
    __m128i sign = _mm_cmpgt_epi32 (zero, _mm_xor_si128 (dd, in));                                  \
    __m128i dlt = _mm_andnot_si128 (_mm_or_si128 (_mm_cmpeq_epi32 (in, zero),                       \
                    _mm_cmpeq_epi32 (_mm_and_si128 (dd, not1), zero)), delta);                      \
    cp_prev = cp;                                                                                   \
    prev = _mm_add_epi32 (_mm_add_epi32 (hi, in), lo);                                              \
    w = _mm_xor_si128 (_mm_add_epi16 (_mm_xor_si128 (w, sign), dlt), sign);                         \
    w = _mm_min_epi16 (_mm_max_epi16 (w, w_lo), w_hi);                                              \
    _mm_storel_epi64 ((__m128i *) (ring_a + (k) * 2), prev);                                        \
    _mm_storel_epi64 ((__m128i *) (ring_a + (k) * 2 + 16), prev);                                   \
    outb = _mm_unpackhi_epi64 (prev, prev);                                                         \
    _mm_storel_epi64 ((__m128i *) (ring_b + (((k) - 1) & 7) * 2), outb);                            \
    _mm_storel_epi64 ((__m128i *) (ring_b + (((k) - 1) & 7) * 2 + 16), outb);                       \
    _mm_storel_epi64 ((__m128i *) (bp - 2), outb);                                                  \
    bp += 2;                                                                                        \
} while (0)

#define RR_STEP(k) PAIR_STEP (k, SAMS_R_R)

#define PAIR_STEP(k,SAMS) do {                                                                      \
    __m128i in = _mm_unpacklo_epi64 (_mm_loadl_epi64 ((__m128i *) bp), prev), outb;                 \
    __m128i rs = _mm_unpacklo_epi64 (_mm_loadl_epi64 ((__m128i *) (pa + (k) * 2)),                  \
                                     _mm_loadl_epi64 ((__m128i *) (pb + (((k) - 1) & 7) * 2)));     \
    __m128i sams = SAMS (rs);                                                                       \
    __m128i hi = _mm_slli_epi32 (_mm_madd_epi16 (_mm_srli_epi32 (sams, 15), w), 5);                 \
    __m128i lo = _mm_srai_epi32 (_mm_madd_epi16 (_mm_or_si128 (_mm_and_si128 (sams, low15), one_hi),\
                    _mm_or_si128 (w, round)), 10);                                                  \
    __m128i sign = _mm_cmpgt_epi32 (zero, _mm_xor_si128 (sams, in));                                \
    __m128i dlt = _mm_andnot_si128 (_mm_or_si128 (_mm_cmpeq_epi32 (in, zero),                       \
                    _mm_cmpeq_epi32 (sams, zero)), delta);                                          \
    prev2 = prev;                                                                                   \
    prev = _mm_add_epi32 (_mm_add_epi32 (hi, in), lo);                                              \
    w = _mm_xor_si128 (_mm_add_epi16 (_mm_xor_si128 (w, sign), dlt), sign);                         \
    _mm_storel_epi64 ((__m128i *) (ring_a + (k) * 2), prev);                                        \
    _mm_storel_epi64 ((__m128i *) (ring_a + (k) * 2 + 16), prev);                                   \
    outb = _mm_unpackhi_epi64 (prev, prev);                                                         \
    _mm_storel_epi64 ((__m128i *) (ring_b + (((k) - 1) & 7) * 2), outb);                            \
    _mm_storel_epi64 ((__m128i *) (ring_b + (((k) - 1) & 7) * 2 + 16), outb);                       \
    _mm_storel_epi64 ((__m128i *) (bp - 2), outb);                                                  \
    bp += 2;                                                                                        \
} while (0)

// (kept out of line so that it shows up separately in profiles; it's called once per pass pair)

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static void decorr_stereo_pair (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count)
{
    struct decorr_pass *dpa = dpp, *dpb = dpp + 1;
    int32_t ring_a [32], ring_b [32], wts [4], *pa, *pb, *bp;
    __m128i w, delta, round, round_lo, low15, one_hi, not1, zero, prev, prev2, cp_prev, m_p, m_c1, m_c2, m_r, m_x, w_lo, w_hi;
    int32_t ms [5] [2];
    int i, j, p;

    // Initialize the rings (indexed by (sample index - 1) & 7, so that the unrolled loop can start
    // right at sample 1) from the history in the decorr_pass structures. For terms 1-8, samples_X [j] holds the output of sample (j - term), and for
    // terms 17 & 18, samples_X [0] and samples_X [1] hold the outputs of samples -1 and -2.

    memset (ring_a, 0, sizeof (ring_a));
    memset (ring_b, 0, sizeof (ring_b));

    for (p = 0; p < 2; ++p) {
        struct decorr_pass *dp = dpp + p;
        int32_t *ring = p ? ring_b : ring_a;

        if (dp->term > MAX_TERM)
            for (j = 0; j < 2; ++j) {
                ring [((-2 - j) & 7) * 2] = ring [((-2 - j) & 7) * 2 + 16] = dp->samples_A [j];
                ring [((-2 - j) & 7) * 2 + 1] = ring [((-2 - j) & 7) * 2 + 17] = dp->samples_B [j];
            }
        else if (dp->term == -3) {      // samples_A [0] is the last right output, samples_B [0] the last left
            ring [6 * 2] = ring [6 * 2 + 16] = dp->samples_B [0];
            ring [6 * 2 + 1] = ring [6 * 2 + 17] = dp->samples_A [0];
        }
        else
            for (j = 0; j < dp->term; ++j) {
                ring [((j - dp->term - 1) & 7) * 2] = ring [((j - dp->term - 1) & 7) * 2 + 16] = dp->samples_A [j];
                ring [((j - dp->term - 1) & 7) * 2 + 1] = ring [((j - dp->term - 1) & 7) * 2 + 17] = dp->samples_B [j];
            }
    }

    // ring read pointers: lanes with terms 1, 17 or 18 read the oldest entry (which is never
    // on the critical path because it was stored 8 steps earlier)

    pa = ring_a + (dpa->term >= 2 && dpa->term <= MAX_TERM ? 8 - dpa->term : 0) * 2;
    pb = ring_b + (dpb->term >= 2 && dpb->term <= MAX_TERM ? 8 - dpb->term : 0) * 2;

    for (p = 0; p < 2; ++p) {
        int t = dpp [p].term;

        ms [0] [p] = (t == 1 || t > MAX_TERM) ? -1 : 0;     // m_p
        ms [1] [p] = (t == 18) ? -1 : 0;                    // m_c1
        ms [2] [p] = (t == 17) ? -1 : 0;                    // m_c2
        ms [3] [p] = (t >= 2 && t <= MAX_TERM) ? -1 : 0;    // m_r
        ms [4] [p] = (t == -3) ? -1 : 0;                    // m_x
    }

    m_x = _mm_set_epi32 (ms [4] [1], ms [4] [1], ms [4] [0], ms [4] [0]);
    w_lo = _mm_set_epi32 (ms [4] [1] ? -1024 & 0xffff : 0x8000, ms [4] [1] ? -1024 & 0xffff : 0x8000,
                          ms [4] [0] ? -1024 & 0xffff : 0x8000, ms [4] [0] ? -1024 & 0xffff : 0x8000);
    w_hi = _mm_set_epi32 (ms [4] [1] ? 1024 : 0x7fff, ms [4] [1] ? 1024 : 0x7fff, ms [4] [0] ? 1024 : 0x7fff, ms [4] [0] ? 1024 : 0x7fff);
    m_p = _mm_set_epi32 (ms [0] [1], ms [0] [1], ms [0] [0], ms [0] [0]);
    m_c1 = _mm_set_epi32 (ms [1] [1], ms [1] [1], ms [1] [0], ms [1] [0]);
    m_c2 = _mm_set_epi32 (ms [2] [1], ms [2] [1], ms [2] [0], ms [2] [0]);
    m_r = _mm_set_epi32 (ms [3] [1], ms [3] [1], ms [3] [0], ms [3] [0]);

    // pass A for sample 0 (scalar)

    buffer [0] = pair_scalar (dpa, ring_a, -1, 1, buffer [0], &dpa->weight_A);
    buffer [1] = pair_scalar (dpa, ring_a + 1, -1, -1, buffer [1], &dpa->weight_B);

    // the main loop: pass A for sample i and pass B for sample i - 1

    w = _mm_set_epi32 (dpb->weight_B & 0xffff, dpb->weight_A & 0xffff, dpa->weight_B & 0xffff, dpa->weight_A & 0xffff);
    delta = _mm_set_epi32 (dpb->delta, dpb->delta, dpa->delta, dpa->delta);
    round = _mm_set1_epi32 (512 << 16);
    low15 = _mm_set1_epi32 (0x7fff);
    one_hi = _mm_set1_epi32 (0x10000);
    round_lo = _mm_set1_epi32 (512);
    not1 = _mm_set1_epi32 (-2);
    zero = _mm_setzero_si128 ();
    prev = _mm_unpacklo_epi64 (_mm_loadl_epi64 ((__m128i *) (ring_a + 14)), _mm_loadl_epi64 ((__m128i *) (ring_b + 12)));
    prev2 = _mm_unpacklo_epi64 (_mm_loadl_epi64 ((__m128i *) (ring_a + 12)), _mm_loadl_epi64 ((__m128i *) (ring_b + 10)));
    bp = buffer + 2;
    cp_prev = _mm_add_epi32 (_mm_and_si128 (prev2, m_c1), _mm_and_si128 (_mm_add_epi32 (prev2, prev2), m_c2));

    // the lean loop when both passes use the rings (terms 2-8), otherwise the generic loop (with
    // a slightly slower version for when either pass is term -3)

    if (ms [3] [0] && ms [3] [1])
        PAIR_LOOPS (RR_STEP);
    else if (ms [4] [0] || ms [4] [1])
        PAIR_LOOPS (GEN3_STEP);
    else
        PAIR_LOOPS (GEN_STEP);

    // retrieve the weights (sign-extending the 16-bit values) and do the final sample of pass B
    // (note that the pass A output for this sample is only in its ring, not the buffer)

    _mm_storeu_si128 ((__m128i *) wts, w);
    dpa->weight_A = (int16_t) wts [0];
    dpa->weight_B = (int16_t) wts [1];
    dpb->weight_A = (int16_t) wts [2];
    dpb->weight_B = (int16_t) wts [3];

    i = sample_count - 1;
    buffer [i * 2] = pair_scalar (dpb, ring_b, i - 1, 1, ring_a [((i - 1) & 7) * 2], &dpb->weight_A);
    buffer [i * 2 + 1] = pair_scalar (dpb, ring_b + 1, i - 1, -1, ring_a [((i - 1) & 7) * 2 + 1], &dpb->weight_B);

    // store the histories back

    for (p = 0; p < 2; ++p) {
        struct decorr_pass *dp = dpp + p;
        int32_t *ring = p ? ring_b : ring_a;

        if (dp->term > MAX_TERM)
            for (j = 0; j < 2; ++j) {
                dp->samples_A [j] = ring [((sample_count - 2 - j) & 7) * 2];
                dp->samples_B [j] = ring [((sample_count - 2 - j) & 7) * 2 + 1];
            }
        else if (dp->term == -3) {
            dp->samples_A [0] = ring [((sample_count - 2) & 7) * 2 + 1];
            dp->samples_B [0] = ring [((sample_count - 2) & 7) * 2];
        }
        else
            for (j = 0; j < dp->term; ++j) {
                dp->samples_A [j] = ring [((sample_count - dp->term + j - 1) & 7) * 2];
                dp->samples_B [j] = ring [((sample_count - dp->term + j - 1) & 7) * 2 + 1];
            }
    }
}

// A single stereo decorrelation pass that is not paired with another (all terms). Terms 1-8,
// 17, 18 and -3 use SSE2 with the two channels in the lower two lanes, using the same arithmetic
// as the pairs. Term -3 is like term 1 except that each channel's input comes from the other
// channel, and its weights are clipped to +/-1024 (which is exactly what update_weight_clip()
// does because weights start within that range). Terms -1 and -2 can't be done in parallel because
// the second channel needs the first channel's result of the same sample, so these are scalar
// (using 64-bit multiplies, which give the same results as the assembly versions).

#define SINGLE_STEP(SAMS,CLAMP,RSTORE) do {                                                         \
    __m128i in = _mm_loadl_epi64 ((__m128i *) bp);                                                  \
    __m128i sams = SAMS;                                                                            \
    __m128i hi = _mm_slli_epi32 (_mm_madd_epi16 (_mm_srli_epi32 (sams, 15), w), 5);                 \
    __m128i lo = _mm_srai_epi32 (_mm_madd_epi16 (_mm_or_si128 (_mm_and_si128 (sams, low15), one_hi),\
                    _mm_or_si128 (w, round)), 10);                                                  \
    __m128i sign = _mm_cmpgt_epi32 (zero, _mm_xor_si128 (sams, in));                                \
    __m128i dlt = _mm_andnot_si128 (_mm_or_si128 (_mm_cmpeq_epi32 (in, zero),                       \
                    _mm_cmpeq_epi32 (sams, zero)), delta);                                          \
    prev2 = prev;                                                                                   \
    prev = _mm_add_epi32 (_mm_add_epi32 (hi, in), lo);                                              \
    w = _mm_xor_si128 (_mm_add_epi16 (_mm_xor_si128 (w, sign), dlt), sign);                         \
    CLAMP;                                                                                          \
    RSTORE;                                                                                         \
    _mm_storel_epi64 ((__m128i *) bp, prev);                                                        \
    bp += 2;                                                                                        \
} while (0)

#define SS_17 _mm_sub_epi32 (_mm_add_epi32 (prev, prev), prev2)
#define SS_18 _mm_add_epi32 (prev, _mm_srai_epi32 (_mm_sub_epi32 (prev, prev2), 1))
#define SS_1 prev
#define SS_M3 _mm_shuffle_epi32 (prev, _MM_SHUFFLE (3, 2, 0, 1))
#define SS_RING(k) _mm_loadl_epi64 ((__m128i *) (pr + (k) * 2))
#define NO_CLAMP ((void) 0)
#define WT_CLAMP (w = _mm_min_epi16 (_mm_max_epi16 (w, wmin), wmax))
#define NO_RSTORE ((void) 0)
#define RSTORE(k) (_mm_storel_epi64 ((__m128i *) (ring + (k) * 2), prev),                          \
                   _mm_storel_epi64 ((__m128i *) (ring + (k) * 2 + 16), prev))
#define RING_STEP(k) SINGLE_STEP (SS_RING (k), NO_CLAMP, RSTORE (k))

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static void decorr_stereo_single (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count)
{
    int32_t ring [32], wts [4], *pr = ring, *bp = buffer;
    __m128i w, delta, round, low15, one_hi, zero, wmin, wmax, prev, prev2;
    int i, j, term = dpp->term;

    if (term == -1 || term == -2) {
        decorr_stereo_cross (dpp, buffer, sample_count);
        return;
    }

    w = _mm_set_epi32 (0, 0, dpp->weight_B & 0xffff, dpp->weight_A & 0xffff);
    delta = _mm_set_epi32 (0, 0, dpp->delta, dpp->delta);
    round = _mm_set1_epi32 (512 << 16);
    low15 = _mm_set1_epi32 (0x7fff);
    one_hi = _mm_set1_epi32 (0x10000);
    wmin = _mm_set1_epi16 (-1024);
    wmax = _mm_set1_epi16 (1024);
    zero = _mm_setzero_si128 ();

    if (term >= 2 && term <= MAX_TERM) {
        // ring of the last 8 outputs indexed by sample index & 7, stored twice as in the pairs

        for (j = 0; j < term; ++j) {
            ring [((j - term) & 7) * 2] = ring [((j - term) & 7) * 2 + 16] = dpp->samples_A [j];
            ring [((j - term) & 7) * 2 + 1] = ring [((j - term) & 7) * 2 + 17] = dpp->samples_B [j];
        }

        pr = ring + (8 - term) * 2;
        prev = prev2 = zero;

        for (i = 0; i + 8 <= sample_count; i += 8) {
            RING_STEP (0); RING_STEP (1); RING_STEP (2); RING_STEP (3);
            RING_STEP (4); RING_STEP (5); RING_STEP (6); RING_STEP (7);
        }

        for (; i < sample_count; ++i)
            RING_STEP (i & 7);

        for (j = 0; j < term; ++j) {
            dpp->samples_A [j] = ring [((sample_count - term + j) & 7) * 2];
            dpp->samples_B [j] = ring [((sample_count - term + j) & 7) * 2 + 1];
        }
    }
    else {
        int32_t hist [4];

        if (term == -3)     // previous outputs [left, right], each channel predicts from the other
            prev = _mm_set_epi32 (0, 0, dpp->samples_A [0], dpp->samples_B [0]);
        else
            prev = _mm_set_epi32 (0, 0, dpp->samples_B [0], dpp->samples_A [0]);

        prev2 = _mm_set_epi32 (0, 0, dpp->samples_B [1], dpp->samples_A [1]);

        if (term == 17)
            for (i = 0; i < sample_count; ++i)
                SINGLE_STEP (SS_17, NO_CLAMP, NO_RSTORE);
        else if (term == 18)
            for (i = 0; i < sample_count; ++i)
                SINGLE_STEP (SS_18, NO_CLAMP, NO_RSTORE);
        else if (term == 1)
            for (i = 0; i < sample_count; ++i)
                SINGLE_STEP (SS_1, NO_CLAMP, NO_RSTORE);
        else
            for (i = 0; i < sample_count; ++i)
                SINGLE_STEP (SS_M3, WT_CLAMP, NO_RSTORE);

        _mm_storeu_si128 ((__m128i *) hist, _mm_unpacklo_epi64 (prev, prev2));

        if (term == -3) {
            dpp->samples_A [0] = hist [1];
            dpp->samples_B [0] = hist [0];
        }
        else {
            dpp->samples_A [0] = hist [0];
            dpp->samples_B [0] = hist [1];

            if (term > MAX_TERM) {
                dpp->samples_A [1] = hist [2];
                dpp->samples_B [1] = hist [3];
            }
        }
    }

    _mm_storeu_si128 ((__m128i *) wts, w);
    dpp->weight_A = (int16_t) wts [0];
    dpp->weight_B = (int16_t) wts [1];
}

// Mono decorrelation in groups of up to 4 consecutive passes, one pass per SSE2 lane. Lane p
// processes sample i - p at step i, so its input is the output of lane p - 1 from the previous step
// (lane 0 reads the buffer and lane 3 writes it). Groups of 2 or 3 passes are padded with
// "dummy" lanes (weight and delta zero) that just pass their input through. The arithmetic is
// the same as the stereo pairs (16-bit weights with PMADDWD), with terms 1, 17 and 18 computed
// from the previous two outputs of each lane (as D = 2 * sam, see GEN_STEP) and terms 2-8 read from
// a ring that holds the vector of all 4 lane outputs for each of the last 8 steps (stored twice
// for constant read offsets with the loop unrolled by 8). The first and last few samples of the
// skewed lanes are done with scalar code that uses the same ring and gives identical results.
// A single remaining pass is done with scalar code (decorr_mono_single), which is about twice as
// fast as a padded group with one pass.

#define MONO_LOADS(k)                                                                               \
    __m128i in = _mm_or_si128 (_mm_slli_si128 (prev, 4), _mm_cvtsi32_si128 (bp [0]));               \
    __m128i rs = _mm_unpacklo_epi64 (                                                               \
        _mm_unpacklo_epi32 (_mm_cvtsi32_si128 (rp0 [(k) * 4]), _mm_cvtsi32_si128 (rp1 [(k) * 4])),  \
        _mm_unpacklo_epi32 (_mm_cvtsi32_si128 (rp2 [(k) * 4]), _mm_cvtsi32_si128 (rp3 [(k) * 4])));

#define MONO_STORES(k)                                                                              \
    _mm_storeu_si128 ((__m128i *) (ring + (k) * 4), prev);                                          \
    _mm_storeu_si128 ((__m128i *) (ring + (k) * 4 + 32), prev);                                     \
    bp [-3] = _mm_cvtsi128_si32 (_mm_shuffle_epi32 (prev, _MM_SHUFFLE (3, 3, 3, 3)));               \
    bp++;

// all lanes are ring terms (or dummies)

#define MONO_RR_STEP(k) do {                                                                        \
    MONO_LOADS (k)                                                                                  \
    __m128i hi = _mm_slli_epi32 (_mm_madd_epi16 (_mm_srli_epi32 (rs, 15), w), 5);                   \
    __m128i lo = _mm_srai_epi32 (_mm_madd_epi16 (_mm_or_si128 (_mm_and_si128 (rs, low15), one_hi),  \
                    _mm_or_si128 (w, round)), 10);                                                  \
    __m128i sign = _mm_cmpgt_epi32 (zero, _mm_xor_si128 (rs, in));                                  \
    __m128i dlt = _mm_andnot_si128 (_mm_or_si128 (_mm_cmpeq_epi32 (in, zero),                       \
                    _mm_cmpeq_epi32 (rs, zero)), delta);                                            \
    prev = _mm_add_epi32 (_mm_add_epi32 (hi, in), lo);                                              \
    w = _mm_xor_si128 (_mm_add_epi16 (_mm_xor_si128 (w, sign), dlt), sign);                         \
    MONO_STORES (k)                                                                                 \
} while (0)

// any mix of terms (computing D = 2 * sam as in GEN_STEP)

#define MONO_GEN_STEP(k) do {                                                                       \
    MONO_LOADS (k)                                                                                  \
    __m128i pp = _mm_add_epi32 (prev, prev);                                                        \
    __m128i cp = _mm_add_epi32 (_mm_and_si128 (prev, m_c1), _mm_and_si128 (pp, m_c2));              \
    __m128i kk = _mm_sub_epi32 (_mm_and_si128 (_mm_add_epi32 (rs, rs), m_r), cp_prev);              \
    __m128i dd = _mm_add_epi32 (_mm_add_epi32 (_mm_and_si128 (pp, m_p), kk), cp);                   \
    __m128i hi = _mm_slli_epi32 (_mm_madd_epi16 (_mm_srai_epi32 (dd, 16), w), 5);                   \
    __m128i lo = _mm_srai_epi32 (_mm_add_epi32 (_mm_madd_epi16 (_mm_srli_epi16 (dd, 1), w),         \
                    round_lo), 10);                                                                 \
    __m128i sign = _mm_cmpgt_epi32 (zero, _mm_xor_si128 (dd, in));                                  \
    __m128i dlt = _mm_andnot_si128 (_mm_or_si128 (_mm_cmpeq_epi32 (in, zero),                       \
                    _mm_cmpeq_epi32 (_mm_and_si128 (dd, not1), zero)), delta);                      \
    cp_prev = cp;                                                                                   \
    prev = _mm_add_epi32 (_mm_add_epi32 (hi, in), lo);                                              \
    w = _mm_xor_si128 (_mm_add_epi16 (_mm_xor_si128 (w, sign), dlt), sign);                         \
    MONO_STORES (k)                                                                                 \
} while (0)

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static void decorr_mono_group (struct decorr_pass *dpp, int npasses, int32_t *buffer, int32_t sample_count)
{
    int32_t ring [64], terms [4], wts [4], deltas [4], ms [4] [4], *bp, *rp0, *rp1, *rp2, *rp3;
    __m128i w, delta, round, round_lo, low15, one_hi, not1, zero, prev, prev2, cp_prev, m_p, m_c1, m_c2, m_r;
    int i, j, p, all_ring = 1;

    memset (ring, 0, sizeof (ring));

    // lane setup: terms, weights and history (lane p's output of sample s is at step s + p)

    for (p = 0; p < 4; ++p) {
        if (p < npasses) {
            struct decorr_pass *dp = dpp + p;

            terms [p] = dp->term;
            wts [p] = (int16_t) dp->weight_A;
            deltas [p] = dp->delta;

            if (dp->term > MAX_TERM) {
                ring [MONO_SLOT (p - 1) * 4 + p] = ring [MONO_SLOT (p - 1) * 4 + p + 32] = dp->samples_A [0];
                ring [MONO_SLOT (p - 2) * 4 + p] = ring [MONO_SLOT (p - 2) * 4 + p + 32] = dp->samples_A [1];
            }
            else
                for (j = 0; j < dp->term; ++j)
                    ring [MONO_SLOT (j - dp->term + p) * 4 + p] = ring [MONO_SLOT (j - dp->term + p) * 4 + p + 32] = dp->samples_A [j];
        }
        else {
            terms [p] = MAX_TERM;       // dummy lane: reads the oldest ring entry, with zero weight
            wts [p] = deltas [p] = 0;
        }

        ms [0] [p] = (terms [p] == 1 || terms [p] > MAX_TERM) ? -1 : 0;     // m_p
        ms [1] [p] = (terms [p] == 18) ? -1 : 0;                            // m_c1
        ms [2] [p] = (terms [p] == 17) ? -1 : 0;                            // m_c2
        ms [3] [p] = (terms [p] >= 2 && terms [p] <= MAX_TERM) ? -1 : 0;    // m_r

        if (!ms [3] [p])
            all_ring = 0;
    }

    // first samples of the skewed lanes in scalar code (lane 0: samples 0-2, lane 1: 0-1, lane 2: 0)

    for (i = 0; i < 3; ++i)
        for (p = 0; p < 3 - i; ++p)
            mono_lane_scalar (ring, p, i + p, terms [p], p ? ring [MONO_SLOT (i + p - 1) * 4 + p - 1] : buffer [i],
                wts + p, deltas [p]);

    // the SSE2 loop for steps 3 to sample_count - 1

    rp0 = ring + (ms [3] [0] ? 8 - terms [0] : 0) * 4;
    rp1 = ring + (ms [3] [1] ? 8 - terms [1] : 0) * 4 + 1;
    rp2 = ring + (ms [3] [2] ? 8 - terms [2] : 0) * 4 + 2;
    rp3 = ring + (ms [3] [3] ? 8 - terms [3] : 0) * 4 + 3;

    w = _mm_set_epi32 (wts [3] & 0xffff, wts [2] & 0xffff, wts [1] & 0xffff, wts [0] & 0xffff);
    delta = _mm_loadu_si128 ((__m128i *) deltas);
    m_p = _mm_loadu_si128 ((__m128i *) ms [0]);
    m_c1 = _mm_loadu_si128 ((__m128i *) ms [1]);
    m_c2 = _mm_loadu_si128 ((__m128i *) ms [2]);
    m_r = _mm_loadu_si128 ((__m128i *) ms [3]);
    round = _mm_set1_epi32 (512 << 16);
    round_lo = _mm_set1_epi32 (512);
    low15 = _mm_set1_epi32 (0x7fff);
    one_hi = _mm_set1_epi32 (0x10000);
    not1 = _mm_set1_epi32 (-2);
    zero = _mm_setzero_si128 ();
    prev = _mm_loadu_si128 ((__m128i *) (ring + MONO_SLOT (2) * 4));
    prev2 = _mm_loadu_si128 ((__m128i *) (ring + MONO_SLOT (1) * 4));
    cp_prev = _mm_add_epi32 (_mm_and_si128 (prev2, m_c1), _mm_and_si128 (_mm_add_epi32 (prev2, prev2), m_c2));
    bp = buffer + 3;

    if (all_ring)
        MONO_LOOPS (MONO_RR_STEP);
    else
        MONO_LOOPS (MONO_GEN_STEP);

    _mm_storeu_si128 ((__m128i *) wts, w);

    for (p = 0; p < 4; ++p)
        wts [p] = (int16_t) wts [p];

    // last samples of the skewed lanes (lane 1: last sample, lane 2: last 2, lane 3: last 3)

    for (i = sample_count - 3; i < sample_count; ++i)
        for (p = sample_count - i; p < 4; ++p) {
            int32_t out = mono_lane_scalar (ring, p, i + p, terms [p], ring [MONO_SLOT (i + p - 1) * 4 + p - 1],
                wts + p, deltas [p]);

            if (p == 3)
                buffer [i] = out;
        }

    // store the weights and history back

    for (p = 0; p < npasses; ++p) {
        struct decorr_pass *dp = dpp + p;
        int last = sample_count - 1 + p;        // step of the lane's last sample

        dp->weight_A = wts [p];

        if (dp->term > MAX_TERM) {
            dp->samples_A [0] = ring [MONO_SLOT (last) * 4 + p];
            dp->samples_A [1] = ring [MONO_SLOT (last - 1) * 4 + p];
        }
        else
            for (j = 0; j < dp->term; ++j)
                dp->samples_A [j] = ring [MONO_SLOT (last + 1 - dp->term + j) * 4 + p];
    }
}

#ifdef __AVX2__
#include <immintrin.h>

// AVX2: stereo decorrelation in groups of 3 or 4 consecutive passes (positive terms or -3), with
// pass p in lanes 2p (left) and 2p + 1 (right), and pass p one sample behind pass p - 1 (so its
// input is the output of pass p - 1 from the previous step). A group of 3 gets a dummy fourth
// pass (weight and delta zero) that just passes its input through. The arithmetic is exactly the
// same as the SSE2 pairs (see GEN_STEP and GEN3_STEP); the ring holds the 8-lane output vector of
// each of the last 8 steps (stored twice for constant read offsets with the loop unrolled by 8),
// and the first and last 3 samples of the skewed passes are done with scalar code (quad_scalar)
// that uses the same ring and gives identical results.

#define QSLOT(j) (((j) - 3) & 7)    // ring slot of step j (so the unrolled loop starts at step 3)

#define QUAD_LOADS(k)                                                                               \
    __m256i in = _mm256_blend_epi32 (_mm256_permute4x64_epi64 (prev, _MM_SHUFFLE (2, 1, 0, 0)),     \
        _mm256_castsi128_si256 (_mm_loadl_epi64 ((__m128i *) bp)), 0x03);                           \
    __m256i rs = _mm256_inserti128_si256 (_mm256_castsi128_si256 (_mm_unpacklo_epi64 (              \
        _mm_loadl_epi64 ((__m128i *) (rp0 + (k) * 8)), _mm_loadl_epi64 ((__m128i *) (rp1 + (k) * 8)))), \
        _mm_unpacklo_epi64 (_mm_loadl_epi64 ((__m128i *) (rp2 + (k) * 8)),                          \
                            _mm_loadl_epi64 ((__m128i *) (rp3 + (k) * 8))), 1);

#define QUAD_STORES(k)                                                                              \
    _mm256_storeu_si256 ((__m256i *) (ring + (k) * 8), prev);                                       \
    _mm256_storeu_si256 ((__m256i *) (ring + (k) * 8 + 64), prev);                                  \
    _mm_storeh_pi ((__m64 *) (bp - 6), _mm_castsi128_ps (_mm256_extracti128_si256 (prev, 1)));      \
    bp += 2;

#define QUAD_RR_STEP(k) do {                                                                        \
    QUAD_LOADS (k)                                                                                  \
    __m256i hi = _mm256_slli_epi32 (_mm256_madd_epi16 (_mm256_srli_epi32 (rs, 15), w), 5);          \
    __m256i lo = _mm256_srai_epi32 (_mm256_madd_epi16 (_mm256_or_si256 (_mm256_and_si256 (rs, low15), \
                    one_hi), _mm256_or_si256 (w, round)), 10);                                      \
    __m256i sign = _mm256_cmpgt_epi32 (zero, _mm256_xor_si256 (rs, in));                            \
    __m256i dlt = _mm256_andnot_si256 (_mm256_or_si256 (_mm256_cmpeq_epi32 (in, zero),              \
                    _mm256_cmpeq_epi32 (rs, zero)), delta);                                         \
    prev = _mm256_add_epi32 (_mm256_add_epi32 (hi, in), lo);                                        \
    w = _mm256_xor_si256 (_mm256_add_epi16 (_mm256_xor_si256 (w, sign), dlt), sign);                \
    QUAD_STORES (k)                                                                                 \
} while (0)

#define QUAD_GEN_BODY(k,SWAP,CLAMP) do {                                                            \
    QUAD_LOADS (k)                                                                                  \
    __m256i pp = _mm256_add_epi32 (prev, prev);                                                     \
    __m256i cp = _mm256_add_epi32 (_mm256_and_si256 (prev, m_c1), _mm256_and_si256 (pp, m_c2));     \
    __m256i kk = _mm256_sub_epi32 (_mm256_and_si256 (_mm256_add_epi32 (rs, rs), m_r), cp_prev);     \
    __m256i dd = SWAP;                                                                              \
    __m256i hi = _mm256_slli_epi32 (_mm256_madd_epi16 (_mm256_srai_epi32 (dd, 16), w), 5);          \
    __m256i lo = _mm256_srai_epi32 (_mm256_add_epi32 (_mm256_madd_epi16 (_mm256_srli_epi16 (dd, 1), \
                    w), round_lo), 10);                                                             \
    __m256i sign = _mm256_cmpgt_epi32 (zero, _mm256_xor_si256 (dd, in));                            \
    __m256i dlt = _mm256_andnot_si256 (_mm256_or_si256 (_mm256_cmpeq_epi32 (in, zero),              \
                    _mm256_cmpeq_epi32 (_mm256_and_si256 (dd, not1), zero)), delta);                \
    cp_prev = cp;                                                                                   \
    prev = _mm256_add_epi32 (_mm256_add_epi32 (hi, in), lo);                                        \
    w = _mm256_xor_si256 (_mm256_add_epi16 (_mm256_xor_si256 (w, sign), dlt), sign);                \
    CLAMP;                                                                                          \
    QUAD_STORES (k)                                                                                 \
} while (0)

#define QUAD_DD _mm256_add_epi32 (_mm256_add_epi32 (_mm256_and_si256 (pp, m_p), kk), cp)
#define QUAD_DD3 _mm256_add_epi32 (_mm256_add_epi32 (_mm256_and_si256 (pp, m_p), kk),               \
    _mm256_add_epi32 (cp, _mm256_and_si256 (_mm256_shuffle_epi32 (pp, _MM_SHUFFLE (2, 3, 0, 1)), m_x)))
#define QUAD_CLAMP (w = _mm256_min_epi16 (_mm256_max_epi16 (w, w_lo), w_hi))

#define QUAD_GEN_STEP(k) QUAD_GEN_BODY (k, QUAD_DD, (void) 0)
#define QUAD_GEN3_STEP(k) QUAD_GEN_BODY (k, QUAD_DD3, QUAD_CLAMP)

#define QUAD_LOOPS(STEP) do {                                                           \
    for (i = 3; i + 8 <= sample_count; i += 8) {                                        \
        STEP (0); STEP (1); STEP (2); STEP (3);                                         \
        STEP (4); STEP (5); STEP (6); STEP (7);                                         \
    }                                                                                   \
                                                                                        \
    for (; i < sample_count; ++i)                                                       \
        STEP (QSLOT (i));                                                               \
} while (0)

// one sample of one channel (c) of one pass (p) in scalar code, at step j = sample index + p

static __inline int32_t quad_scalar (int32_t *ring, int p, int c, int j, int term, int32_t in, int32_t *weight, int32_t delta)
{
    int lane = p * 2 + c;
    int32_t sam, out;

    if (term == 17)
        sam = (int32_t) (2U * (uint32_t) ring [QSLOT (j - 1) * 8 + lane] - (uint32_t) ring [QSLOT (j - 2) * 8 + lane]);
    else if (term == 18) {
        int32_t a = ring [QSLOT (j - 1) * 8 + lane], b = ring [QSLOT (j - 2) * 8 + lane];
        sam = (int32_t) ((uint32_t) a + (uint32_t) ((int32_t) ((uint32_t) a - (uint32_t) b) >> 1));
    }
    else if (term == -3)
        sam = ring [QSLOT (j - 1) * 8 + (lane ^ 1)];
    else
        sam = ring [QSLOT (j - term) * 8 + lane];

    out = (int32_t) ((uint32_t) in + (uint32_t) (int32_t) (((int64_t) *weight * sam + 512) >> 10));

    if (sam && in) {
        int32_t s = (sam ^ in) >> 31;
        *weight = (int16_t) (((*weight ^ s) + delta) ^ s);

        if (term == -3)
            *weight = *weight > 1024 ? 1024 : (*weight < -1024 ? -1024 : *weight);
    }

    ring [QSLOT (j) * 8 + lane] = ring [QSLOT (j) * 8 + lane + 64] = out;
    return out;
}

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static void decorr_stereo_quad (struct decorr_pass *dpp, int npasses, int32_t *buffer, int32_t sample_count)
{
    int32_t ring [128], terms [4], wts [8], deltas [8], ms [5] [8], wlo [8], whi [8], *bp, *rp0, *rp1, *rp2, *rp3;
    __m256i w, delta, round, round_lo, low15, one_hi, not1, zero, prev, prev2, cp_prev;
    __m256i m_p, m_c1, m_c2, m_r, m_x, w_lo, w_hi;
    int i, j, p, c, all_ring = 1, any_m3 = 0;

    memset (ring, 0, sizeof (ring));

    // pass setup: terms, weights and history (pass p's output of sample s is at step s + p)

    for (p = 0; p < 4; ++p) {
        int t;

        if (p < npasses) {
            struct decorr_pass *dp = dpp + p;

            t = terms [p] = dp->term;
            wts [p * 2] = (int16_t) dp->weight_A;
            wts [p * 2 + 1] = (int16_t) dp->weight_B;
            deltas [p * 2] = deltas [p * 2 + 1] = dp->delta;

            if (t > MAX_TERM)
                for (j = 0; j < 2; ++j) {
                    ring [QSLOT (p - 1 - j) * 8 + p * 2] = ring [QSLOT (p - 1 - j) * 8 + p * 2 + 64] = dp->samples_A [j];
                    ring [QSLOT (p - 1 - j) * 8 + p * 2 + 1] = ring [QSLOT (p - 1 - j) * 8 + p * 2 + 65] = dp->samples_B [j];
                }
            else if (t == -3) {
                ring [QSLOT (p - 1) * 8 + p * 2] = ring [QSLOT (p - 1) * 8 + p * 2 + 64] = dp->samples_B [0];
                ring [QSLOT (p - 1) * 8 + p * 2 + 1] = ring [QSLOT (p - 1) * 8 + p * 2 + 65] = dp->samples_A [0];
            }
            else
                for (j = 0; j < t; ++j) {
                    ring [QSLOT (j - t + p) * 8 + p * 2] = ring [QSLOT (j - t + p) * 8 + p * 2 + 64] = dp->samples_A [j];
                    ring [QSLOT (j - t + p) * 8 + p * 2 + 1] = ring [QSLOT (j - t + p) * 8 + p * 2 + 65] = dp->samples_B [j];
                }
        }
        else {
            t = terms [p] = MAX_TERM;   // dummy pass: reads the oldest ring entry, with zero weight
            wts [p * 2] = wts [p * 2 + 1] = deltas [p * 2] = deltas [p * 2 + 1] = 0;
        }

        for (c = 0; c < 2; ++c) {
            ms [0] [p * 2 + c] = (t == 1 || t > MAX_TERM) ? -1 : 0;     // m_p
            ms [1] [p * 2 + c] = (t == 18) ? -1 : 0;                    // m_c1
            ms [2] [p * 2 + c] = (t == 17) ? -1 : 0;                    // m_c2
            ms [3] [p * 2 + c] = (t >= 2 && t <= MAX_TERM) ? -1 : 0;    // m_r
            ms [4] [p * 2 + c] = (t == -3) ? -1 : 0;                    // m_x
            wlo [p * 2 + c] = (t == -3) ? (-1024 & 0xffff) : 0x8000;
            whi [p * 2 + c] = (t == -3) ? 1024 : 0x7fff;
        }

        if (!(t >= 2 && t <= MAX_TERM))
            all_ring = 0;

        if (t == -3)
            any_m3 = 1;
    }

    // first samples of the skewed passes in scalar code (pass 0: samples 0-2, pass 1: 0-1, pass 2: 0)

    for (i = 0; i < 3; ++i)
        for (p = 0; p < 3 - i; ++p)
            for (c = 0; c < 2; ++c)
                quad_scalar (ring, p, c, i + p, terms [p],
                    p ? ring [QSLOT (i + p - 1) * 8 + p * 2 - 2 + c] : buffer [i * 2 + c], wts + p * 2 + c, deltas [p * 2 + c]);

    // the AVX2 loop for steps 3 to sample_count - 1

    rp0 = ring + (terms [0] >= 2 && terms [0] <= MAX_TERM ? 8 - terms [0] : 0) * 8;
    rp1 = ring + (terms [1] >= 2 && terms [1] <= MAX_TERM ? 8 - terms [1] : 0) * 8 + 2;
    rp2 = ring + (terms [2] >= 2 && terms [2] <= MAX_TERM ? 8 - terms [2] : 0) * 8 + 4;
    rp3 = ring + (terms [3] >= 2 && terms [3] <= MAX_TERM ? 8 - terms [3] : 0) * 8 + 6;

    for (j = 0; j < 8; ++j)
        wts [j] &= 0xffff;

    w = _mm256_loadu_si256 ((__m256i *) wts);
    delta = _mm256_loadu_si256 ((__m256i *) deltas);
    m_p = _mm256_loadu_si256 ((__m256i *) ms [0]);
    m_c1 = _mm256_loadu_si256 ((__m256i *) ms [1]);
    m_c2 = _mm256_loadu_si256 ((__m256i *) ms [2]);
    m_r = _mm256_loadu_si256 ((__m256i *) ms [3]);
    m_x = _mm256_loadu_si256 ((__m256i *) ms [4]);
    w_lo = _mm256_loadu_si256 ((__m256i *) wlo);
    w_hi = _mm256_loadu_si256 ((__m256i *) whi);
    round = _mm256_set1_epi32 (512 << 16);
    round_lo = _mm256_set1_epi32 (512);
    low15 = _mm256_set1_epi32 (0x7fff);
    one_hi = _mm256_set1_epi32 (0x10000);
    not1 = _mm256_set1_epi32 (-2);
    zero = _mm256_setzero_si256 ();
    prev = _mm256_loadu_si256 ((__m256i *) (ring + QSLOT (2) * 8));
    prev2 = _mm256_loadu_si256 ((__m256i *) (ring + QSLOT (1) * 8));
    cp_prev = _mm256_add_epi32 (_mm256_and_si256 (prev2, m_c1), _mm256_and_si256 (_mm256_add_epi32 (prev2, prev2), m_c2));
    bp = buffer + 6;

    if (all_ring)
        QUAD_LOOPS (QUAD_RR_STEP);
    else if (any_m3)
        QUAD_LOOPS (QUAD_GEN3_STEP);
    else
        QUAD_LOOPS (QUAD_GEN_STEP);

    _mm256_storeu_si256 ((__m256i *) wts, w);

    for (j = 0; j < 8; ++j)
        wts [j] = (int16_t) wts [j];

    // last samples of the skewed passes (pass 1: last sample, pass 2: last 2, pass 3: last 3)

    for (i = sample_count - 3; i < sample_count; ++i)
        for (p = sample_count - i; p < 4; ++p)
            for (c = 0; c < 2; ++c) {
                int32_t out = quad_scalar (ring, p, c, i + p, terms [p], ring [QSLOT (i + p - 1) * 8 + p * 2 - 2 + c],
                    wts + p * 2 + c, deltas [p * 2 + c]);

                if (p == 3)
                    buffer [i * 2 + c] = out;
            }

    // store the weights and history back

    for (p = 0; p < npasses; ++p) {
        struct decorr_pass *dp = dpp + p;
        int last = sample_count - 1 + p, t = dp->term;      // step of the pass's last sample

        dp->weight_A = wts [p * 2];
        dp->weight_B = wts [p * 2 + 1];

        if (t > MAX_TERM)
            for (j = 0; j < 2; ++j) {
                dp->samples_A [j] = ring [QSLOT (last - j) * 8 + p * 2];
                dp->samples_B [j] = ring [QSLOT (last - j) * 8 + p * 2 + 1];
            }
        else if (t == -3) {
            dp->samples_A [0] = ring [QSLOT (last) * 8 + p * 2 + 1];
            dp->samples_B [0] = ring [QSLOT (last) * 8 + p * 2];
        }
        else
            for (j = 0; j < t; ++j) {
                dp->samples_A [j] = ring [QSLOT (last + 1 - t + j) * 8 + p * 2];
                dp->samples_B [j] = ring [QSLOT (last + 1 - t + j) * 8 + p * 2 + 1];
            }
    }
}

#define DECORR_STEREO_QUAD

// AVX2 mono: groups of up to 8 passes, one per lane, pass p one sample behind pass p - 1 (the same
// scheme as decorr_mono_group() with twice the lanes; groups of 5 to 7 passes get dummy lanes)

#define OSLOT(j) (((j) - 7) & 7)    // ring slot of step j (so the unrolled loop starts at step 7)

#define OCT_LOADS(k)                                                                                \
    __m256i in = _mm256_blend_epi32 (_mm256_permutevar8x32_epi32 (prev, shift1),                    \
        _mm256_castsi128_si256 (_mm_cvtsi32_si128 (bp [0])), 0x01);                                 \
    __m256i rs = _mm256_inserti128_si256 (_mm256_castsi128_si256 (_mm_unpacklo_epi64 (              \
        _mm_unpacklo_epi32 (_mm_cvtsi32_si128 (rp [0] [(k) * 8]), _mm_cvtsi32_si128 (rp [1] [(k) * 8])),  \
        _mm_unpacklo_epi32 (_mm_cvtsi32_si128 (rp [2] [(k) * 8]), _mm_cvtsi32_si128 (rp [3] [(k) * 8])))), \
        _mm_unpacklo_epi64 (                                                                        \
        _mm_unpacklo_epi32 (_mm_cvtsi32_si128 (rp [4] [(k) * 8]), _mm_cvtsi32_si128 (rp [5] [(k) * 8])),  \
        _mm_unpacklo_epi32 (_mm_cvtsi32_si128 (rp [6] [(k) * 8]), _mm_cvtsi32_si128 (rp [7] [(k) * 8]))), 1);

#define OCT_STORES(k)                                                                               \
    _mm256_storeu_si256 ((__m256i *) (ring + (k) * 8), prev);                                       \
    _mm256_storeu_si256 ((__m256i *) (ring + (k) * 8 + 64), prev);                                  \
    bp [-7] = _mm256_extract_epi32 (prev, 7);                                                       \
    bp++;

#define OCT_RR_STEP(k) do {                                                                         \
    OCT_LOADS (k)                                                                                   \
    __m256i hi = _mm256_slli_epi32 (_mm256_madd_epi16 (_mm256_srli_epi32 (rs, 15), w), 5);          \
    __m256i lo = _mm256_srai_epi32 (_mm256_madd_epi16 (_mm256_or_si256 (_mm256_and_si256 (rs, low15), \
                    one_hi), _mm256_or_si256 (w, round)), 10);                                      \
    __m256i sign = _mm256_cmpgt_epi32 (zero, _mm256_xor_si256 (rs, in));                            \
    __m256i dlt = _mm256_andnot_si256 (_mm256_or_si256 (_mm256_cmpeq_epi32 (in, zero),              \
                    _mm256_cmpeq_epi32 (rs, zero)), delta);                                         \
    prev = _mm256_add_epi32 (_mm256_add_epi32 (hi, in), lo);                                        \
    w = _mm256_xor_si256 (_mm256_add_epi16 (_mm256_xor_si256 (w, sign), dlt), sign);                \
    OCT_STORES (k)                                                                                  \
} while (0)

#define OCT_GEN_STEP(k) do {                                                                        \
    OCT_LOADS (k)                                                                                   \
    __m256i pp = _mm256_add_epi32 (prev, prev);                                                     \
    __m256i cp = _mm256_add_epi32 (_mm256_and_si256 (prev, m_c1), _mm256_and_si256 (pp, m_c2));     \
    __m256i kk = _mm256_sub_epi32 (_mm256_and_si256 (_mm256_add_epi32 (rs, rs), m_r), cp_prev);     \
    __m256i dd = _mm256_add_epi32 (_mm256_add_epi32 (_mm256_and_si256 (pp, m_p), kk), cp);          \
    __m256i hi = _mm256_slli_epi32 (_mm256_madd_epi16 (_mm256_srai_epi32 (dd, 16), w), 5);          \
    __m256i lo = _mm256_srai_epi32 (_mm256_add_epi32 (_mm256_madd_epi16 (_mm256_srli_epi16 (dd, 1), \
                    w), round_lo), 10);                                                             \
    __m256i sign = _mm256_cmpgt_epi32 (zero, _mm256_xor_si256 (dd, in));                            \
    __m256i dlt = _mm256_andnot_si256 (_mm256_or_si256 (_mm256_cmpeq_epi32 (in, zero),              \
                    _mm256_cmpeq_epi32 (_mm256_and_si256 (dd, not1), zero)), delta);                \
    cp_prev = cp;                                                                                   \
    prev = _mm256_add_epi32 (_mm256_add_epi32 (hi, in), lo);                                        \
    w = _mm256_xor_si256 (_mm256_add_epi16 (_mm256_xor_si256 (w, sign), dlt), sign);                \
    OCT_STORES (k)                                                                                  \
} while (0)

#define OCT_LOOPS(STEP) do {                                                            \
    for (i = 7; i + 8 <= sample_count; i += 8) {                                        \
        STEP (0); STEP (1); STEP (2); STEP (3);                                         \
        STEP (4); STEP (5); STEP (6); STEP (7);                                         \
    }                                                                                   \
                                                                                        \
    for (; i < sample_count; ++i)                                                       \
        STEP (OSLOT (i));                                                               \
} while (0)

// one sample of one pass (lane p) in scalar code, at step j = sample index + p

static __inline int32_t oct_scalar (int32_t *ring, int p, int j, int term, int32_t in, int32_t *weight, int32_t delta)
{
    int32_t sam, out;

    if (term == 17)
        sam = (int32_t) (2U * (uint32_t) ring [OSLOT (j - 1) * 8 + p] - (uint32_t) ring [OSLOT (j - 2) * 8 + p]);
    else if (term == 18) {
        int32_t a = ring [OSLOT (j - 1) * 8 + p], b = ring [OSLOT (j - 2) * 8 + p];
        sam = (int32_t) ((uint32_t) a + (uint32_t) ((int32_t) ((uint32_t) a - (uint32_t) b) >> 1));
    }
    else
        sam = ring [OSLOT (j - term) * 8 + p];

    out = (int32_t) ((uint32_t) in + (uint32_t) (int32_t) (((int64_t) *weight * sam + 512) >> 10));

    if (sam && in) {
        int32_t s = (sam ^ in) >> 31;
        *weight = (int16_t) (((*weight ^ s) + delta) ^ s);
    }

    ring [OSLOT (j) * 8 + p] = ring [OSLOT (j) * 8 + p + 64] = out;
    return out;
}

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static void decorr_mono_oct (struct decorr_pass *dpp, int npasses, int32_t *buffer, int32_t sample_count)
{
    int32_t ring [128], terms [8], wts [8], deltas [8], ms [4] [8], *bp, *rp [8];
    __m256i w, delta, round, round_lo, low15, one_hi, not1, zero, prev, prev2, cp_prev, m_p, m_c1, m_c2, m_r, shift1;
    int i, j, p, all_ring = 1;

    memset (ring, 0, sizeof (ring));

    for (p = 0; p < 8; ++p) {
        if (p < npasses) {
            struct decorr_pass *dp = dpp + p;

            terms [p] = dp->term;
            wts [p] = (int16_t) dp->weight_A;
            deltas [p] = dp->delta;

            if (dp->term > MAX_TERM) {
                ring [OSLOT (p - 1) * 8 + p] = ring [OSLOT (p - 1) * 8 + p + 64] = dp->samples_A [0];
                ring [OSLOT (p - 2) * 8 + p] = ring [OSLOT (p - 2) * 8 + p + 64] = dp->samples_A [1];
            }
            else
                for (j = 0; j < dp->term; ++j)
                    ring [OSLOT (j - dp->term + p) * 8 + p] = ring [OSLOT (j - dp->term + p) * 8 + p + 64] = dp->samples_A [j];
        }
        else {
            terms [p] = MAX_TERM;       // dummy lane
            wts [p] = deltas [p] = 0;
        }

        ms [0] [p] = (terms [p] == 1 || terms [p] > MAX_TERM) ? -1 : 0;     // m_p
        ms [1] [p] = (terms [p] == 18) ? -1 : 0;                            // m_c1
        ms [2] [p] = (terms [p] == 17) ? -1 : 0;                            // m_c2
        ms [3] [p] = (terms [p] >= 2 && terms [p] <= MAX_TERM) ? -1 : 0;    // m_r

        if (!ms [3] [p])
            all_ring = 0;

        rp [p] = ring + (ms [3] [p] ? 8 - terms [p] : 0) * 8 + p;
    }

    // first samples of the skewed lanes (lane p: samples 0 to 6 - p)

    for (i = 0; i < 7; ++i)
        for (p = 0; p < 7 - i; ++p)
            oct_scalar (ring, p, i + p, terms [p], p ? ring [OSLOT (i + p - 1) * 8 + p - 1] : buffer [i], wts + p, deltas [p]);

    for (j = 0; j < 8; ++j)
        wts [j] &= 0xffff;

    w = _mm256_loadu_si256 ((__m256i *) wts);
    delta = _mm256_loadu_si256 ((__m256i *) deltas);
    m_p = _mm256_loadu_si256 ((__m256i *) ms [0]);
    m_c1 = _mm256_loadu_si256 ((__m256i *) ms [1]);
    m_c2 = _mm256_loadu_si256 ((__m256i *) ms [2]);
    m_r = _mm256_loadu_si256 ((__m256i *) ms [3]);
    shift1 = _mm256_set_epi32 (6, 5, 4, 3, 2, 1, 0, 0);
    round = _mm256_set1_epi32 (512 << 16);
    round_lo = _mm256_set1_epi32 (512);
    low15 = _mm256_set1_epi32 (0x7fff);
    one_hi = _mm256_set1_epi32 (0x10000);
    not1 = _mm256_set1_epi32 (-2);
    zero = _mm256_setzero_si256 ();
    prev = _mm256_loadu_si256 ((__m256i *) (ring + OSLOT (6) * 8));
    prev2 = _mm256_loadu_si256 ((__m256i *) (ring + OSLOT (5) * 8));
    cp_prev = _mm256_add_epi32 (_mm256_and_si256 (prev2, m_c1), _mm256_and_si256 (_mm256_add_epi32 (prev2, prev2), m_c2));
    bp = buffer + 7;

    if (all_ring)
        OCT_LOOPS (OCT_RR_STEP);
    else
        OCT_LOOPS (OCT_GEN_STEP);

    _mm256_storeu_si256 ((__m256i *) wts, w);

    for (j = 0; j < 8; ++j)
        wts [j] = (int16_t) wts [j];

    // last samples of the skewed lanes (lane p: the last p samples)

    for (i = sample_count - 7; i < sample_count; ++i)
        for (p = sample_count - i; p < 8; ++p) {
            int32_t out = oct_scalar (ring, p, i + p, terms [p], ring [OSLOT (i + p - 1) * 8 + p - 1], wts + p, deltas [p]);

            if (p == 7)
                buffer [i] = out;
        }

    for (p = 0; p < npasses; ++p) {
        struct decorr_pass *dp = dpp + p;
        int last = sample_count - 1 + p;

        dp->weight_A = wts [p];

        if (dp->term > MAX_TERM) {
            dp->samples_A [0] = ring [OSLOT (last) * 8 + p];
            dp->samples_A [1] = ring [OSLOT (last - 1) * 8 + p];
        }
        else
            for (j = 0; j < dp->term; ++j)
                dp->samples_A [j] = ring [OSLOT (last + 1 - dp->term + j) * 8 + p];
    }
}

#define DECORR_MONO_OCT
#endif
#endif

#ifdef DECORR_STEREO_QUAD

// The "planar" stereo version with AVX2: up to 8 passes as a group, one pass per lane (lane k one
// sample behind lane k - 1, as in the other groups), but with one vector for channel A (left) of
// all the passes and another for channel B (right), instead of both channels of each pass side by
// side. That way the cross-channel terms can be in a group too: each step does channel A of all
// the lanes, then channel B (where the term -1 lanes use this step's channel A results), and then
// redoes channel A of any term -2 lanes (which predict from this step's channel B results). This
// idea came from a "wavefront" experiment (all the terms in one AVX-512 vector) written by another
// instance of Claude. The weights here are 32 bits and apply_weight () is the exact 64-bit
// product (like the C code), and the history of each lane comes from a ring of its last outputs.
// Lanes that haven't started yet carry their stored history instead of outputs, so the start
// and end of the block need no scalar code, only per-lane "active" masks.

#define DECORR_STEREO_PLANAR
#define WF_RING 32

// ((int64) w * sam + 512) >> 10, low 32 bits (the odd lanes are moved into the even positions with
// shuffles, which on Haswell run on a different port than the shifts and multiplies)

static __inline __m256i wf_apply (__m256i w, __m256i sam)
{
    const __m256i r512 = _mm256_set1_epi64x (512);
    __m256i pe = _mm256_mul_epi32 (w, sam);
    __m256i po = _mm256_mul_epi32 (_mm256_shuffle_epi32 (w, 0xf5), _mm256_shuffle_epi32 (sam, 0xf5));

    pe = _mm256_srli_epi64 (_mm256_add_epi64 (pe, r512), 10);
    po = _mm256_slli_epi64 (_mm256_add_epi64 (po, r512), 22);
    return _mm256_blend_epi32 (pe, po, 0xAA);
}

// if sam and in are both nonzero (and the lane is active), add delta when their signs match,
// else subtract it

static __inline __m256i wf_update (__m256i w, __m256i delta, __m256i sam, __m256i in, __m256i act)
{
    const __m256i zero = _mm256_setzero_si256 ();
    __m256i s = _mm256_srai_epi32 (_mm256_xor_si256 (sam, in), 31);
    __m256i z = _mm256_or_si256 (_mm256_cmpeq_epi32 (sam, zero), _mm256_cmpeq_epi32 (in, zero));
    __m256i d = _mm256_andnot_si256 (z, _mm256_and_si256 (act, delta));

    return _mm256_add_epi32 (w, _mm256_sub_epi32 (_mm256_xor_si256 (d, s), s));
}

static __inline __m256i lane_mask (unsigned bits)
{
    const __m256i lanes = _mm256_setr_epi32 (1, 2, 4, 8, 16, 32, 64, 128);
    return _mm256_cmpeq_epi32 (_mm256_and_si256 (_mm256_set1_epi32 ((int) bits), lanes), lanes);
}

#define SEL(d,m,s) _mm256_blendv_epi8 (d, s, m)             // (only at the start and end of the block)
#define OR_IN(d,m,s) _mm256_or_si256 (d, _mm256_and_si256 (s, m))     // lanes of d in m are zero
#define REPLACE(d,m,s) _mm256_or_si256 (_mm256_andnot_si256 (m, d), _mm256_and_si256 (s, m))

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static void decorr_stereo_planar (struct decorr_pass *dpp, int n, int32_t *buffer, int N)
{
    int32_t ringA [WF_RING] [8] __attribute__ ((aligned (32))), ringB [WF_RING] [8] __attribute__ ((aligned (32)));
    int32_t hA [8] [8], hB [8] [8], preA [15] [8], preB [15] [8], tw [8], tb [8], td [8];
    unsigned lagbits [9] = { 0 }, b17 = 0, b18 = 0, bab = 0, bba = 0, bm1 = 0, bm2 = 0, bneg = 0;
    __m256i lagm [9], m17, m18, mab, mba, mm1, mm2, mneg, wA, wB, delta, prevA, prevB, prev2A, prev2B;
    int k, i, s, nlags = 0, lags [8];

    memset (hA, 0, sizeof (hA)); memset (hB, 0, sizeof (hB));

    for (k = 0; k < 8; ++k) {
        int t = k < n ? dpp [k].term : 0;

        tw [k] = k < n ? dpp [k].weight_A : 0;
        tb [k] = k < n ? dpp [k].weight_B : 0;
        td [k] = k < n ? dpp [k].delta : 0;

        if (t >= 1 && t <= MAX_TERM) {
            lagbits [t] |= 1u << k;
            for (i = 0; i < t; ++i) { hA [k] [i] = dpp [k].samples_A [t - 1 - i]; hB [k] [i] = dpp [k].samples_B [t - 1 - i]; }
        }
        else if (t == 17 || t == 18) {
            if (t == 17) b17 |= 1u << k; else b18 |= 1u << k;
            hA [k] [0] = dpp [k].samples_A [0]; hA [k] [1] = dpp [k].samples_A [1];
            hB [k] [0] = dpp [k].samples_B [0]; hB [k] [1] = dpp [k].samples_B [1];
        }
        else if (t == -1) { bab |= 1u << k; bm1 |= 1u << k; bneg |= 1u << k; hB [k] [0] = dpp [k].samples_A [0]; }
        else if (t == -2) { bba |= 1u << k; bm2 |= 1u << k; bneg |= 1u << k; hA [k] [0] = dpp [k].samples_B [0]; }
        else if (t == -3) { bab |= 1u << k; bba |= 1u << k; bneg |= 1u << k; hB [k] [0] = dpp [k].samples_A [0]; hA [k] [0] = dpp [k].samples_B [0]; }
    }

    // term -1: A from the previous B, and B from this sample's A (bm1 replaces bba for those)
    // term -2: B from the previous A, then A from this sample's B (fixed up after B)

    for (i = 1; i <= MAX_TERM; ++i)
        if (lagbits [i]) { lags [nlags] = i; lagm [nlags++] = lane_mask (lagbits [i]); }

    m17 = lane_mask (b17); m18 = lane_mask (b18); mab = lane_mask (bab); mba = lane_mask (bba);
    mm1 = lane_mask (bm1); mm2 = lane_mask (bm2); mneg = lane_mask (bneg);

    // pre [s + 8] [k]: lane k's output at step s before it starts (s < k), i.e. its history
    // for sample s - k

    for (s = -8; s < 7; ++s)
        for (k = 0; k < 8; ++k) {
            int d = k - s - 1;
            preA [s + 8] [k] = (d >= 0 && d < 8) ? hA [k] [d] : 0;
            preB [s + 8] [k] = (d >= 0 && d < 8) ? hB [k] [d] : 0;
        }

    for (s = -8; s < 0; ++s) {
        memcpy (ringA [s & (WF_RING - 1)], preA [s + 8], 32);
        memcpy (ringB [s & (WF_RING - 1)], preB [s + 8], 32);
    }

    wA = _mm256_loadu_si256 ((__m256i *) tw); wB = _mm256_loadu_si256 ((__m256i *) tb);
    delta = _mm256_loadu_si256 ((__m256i *) td);
    prevA = _mm256_loadu_si256 ((__m256i *) preA [7]); prevB = _mm256_loadu_si256 ((__m256i *) preB [7]);
    prev2A = _mm256_loadu_si256 ((__m256i *) preA [6]); prev2B = _mm256_loadu_si256 ((__m256i *) preB [6]);

// One step of all the lanes. The predictions are built with AND/OR because the lanes using each
// kind are separate (variable blends are slow on Haswell, where they compete with the shuffles).

#define WF_STEP(EDGE) do {                                                                          \
        __m256i inA, inB, samA, samB, outA, outB, h;                                                \
                                                                                                    \
        inA = _mm256_permutevar8x32_epi32 (prevA, rot);                                             \
        inB = _mm256_permutevar8x32_epi32 (prevB, rot);                                             \
                                                                                                    \
        if (!EDGE || s < N) {                                                                       \
            inA = _mm256_blend_epi32 (inA, _mm256_set1_epi32 (buffer [s * 2]), 1);                  \
            inB = _mm256_blend_epi32 (inB, _mm256_set1_epi32 (buffer [s * 2 + 1]), 1);              \
        }                                                                                           \
                                                                                                    \
        samA = _mm256_and_si256 (prevB, mab);                                                       \
        samB = _mm256_and_si256 (prevA, mba);                                                       \
                                                                                                    \
        for (i = 0; i < nlags; ++i) {                                                               \
            samA = OR_IN (samA, lagm [i], _mm256_load_si256 ((__m256i *) ringA [(s - lags [i]) & (WF_RING - 1)])); \
            samB = OR_IN (samB, lagm [i], _mm256_load_si256 ((__m256i *) ringB [(s - lags [i]) & (WF_RING - 1)])); \
        }                                                                                           \
                                                                                                    \
        if (b17 | b18) {                                                                            \
            h = _mm256_sub_epi32 (prevA, prev2A);                                                   \
            samA = OR_IN (samA, m17, _mm256_add_epi32 (prevA, h));                                  \
            samA = OR_IN (samA, m18, _mm256_add_epi32 (prevA, _mm256_srai_epi32 (h, 1)));           \
            h = _mm256_sub_epi32 (prevB, prev2B);                                                   \
            samB = OR_IN (samB, m17, _mm256_add_epi32 (prevB, h));                                  \
            samB = OR_IN (samB, m18, _mm256_add_epi32 (prevB, _mm256_srai_epi32 (h, 1)));           \
        }                                                                                           \
                                                                                                    \
        outA = _mm256_add_epi32 (wf_apply (wA, samA), inA);                                         \
                                                                                                    \
        if (bm1) samB = OR_IN (samB, mm1, outA);                                                    \
                                                                                                    \
        outB = _mm256_add_epi32 (wf_apply (wB, samB), inB);                                         \
                                                                                                    \
        if (bm2) {                                                                                  \
            samA = OR_IN (samA, mm2, outB);                                                         \
            outA = REPLACE (outA, mm2, _mm256_add_epi32 (wf_apply (wA, samA), inA));                \
        }                                                                                           \
                                                                                                    \
        wA = wf_update (wA, delta, samA, inA, EDGE ? act : allact);                                 \
        wB = wf_update (wB, delta, samB, inB, EDGE ? act : allact);                                 \
                                                                                                    \
        if (bneg) {                                                                                 \
            wA = _mm256_min_epi32 (_mm256_max_epi32 (wA, wlo), whi);                                \
            wB = _mm256_min_epi32 (_mm256_max_epi32 (wB, wlo), whi);                                \
        }                                                                                           \
                                                                                                    \
        if (EDGE && s < 7) {                                                                        \
            outA = SEL (_mm256_loadu_si256 ((__m256i *) preA [s + 8]), act, outA);                  \
            outB = SEL (_mm256_loadu_si256 ((__m256i *) preB [s + 8]), act, outB);                  \
        }                                                                                           \
                                                                                                    \
        _mm256_store_si256 ((__m256i *) ringA [s & (WF_RING - 1)], outA);                           \
        _mm256_store_si256 ((__m256i *) ringB [s & (WF_RING - 1)], outB);                           \
        prev2A = prevA; prevA = outA; prev2B = prevB; prevB = outB;                                 \
                                                                                                    \
        if (!EDGE || s >= 7) {          /* (the last lane, read back from the ring) */              \
            buffer [(s - 7) * 2] = ringA [s & (WF_RING - 1)] [7];                                   \
            buffer [(s - 7) * 2 + 1] = ringB [s & (WF_RING - 1)] [7];                               \
        }                                                                                           \
    } while (0)

    {
        const __m256i rot = _mm256_setr_epi32 (7, 0, 1, 2, 3, 4, 5, 6), allact = _mm256_set1_epi32 (-1);
        const __m256i wlo = SEL (_mm256_set1_epi32 (INT32_MIN), mneg, _mm256_set1_epi32 (-1024));
        const __m256i whi = SEL (_mm256_set1_epi32 (INT32_MAX), mneg, _mm256_set1_epi32 (1024));
        __m256i act = allact;

        for (s = 0; s < N + 7; ++s) {
            if (s >= 7 && s < N) {      // all lanes active: the main loop
                for (; s < N; ++s)
                    WF_STEP (0);

                --s;
                continue;
            }

            {
                unsigned actbits = 0xff;

                if (s < 7) actbits &= (2u << s) - 1;
                if (s >= N) actbits &= ~((1u << (s - N + 1)) - 1);
                act = lane_mask (actbits);
            }

            WF_STEP (1);
        }
    }

#undef WF_STEP

    _mm256_storeu_si256 ((__m256i *) tw, wA); _mm256_storeu_si256 ((__m256i *) tb, wB);

#define RA(sn,k) (ringA [((sn) + (k)) & (WF_RING - 1)] [k])
#define RB(sn,k) (ringB [((sn) + (k)) & (WF_RING - 1)] [k])

    for (k = 0; k < n; ++k) {
        int t = dpp [k].term;

        dpp [k].weight_A = tw [k]; dpp [k].weight_B = tb [k];

        if (t >= 1 && t <= MAX_TERM)
            for (i = 0; i < t; ++i) { dpp [k].samples_A [i] = RA (N - t + i, k); dpp [k].samples_B [i] = RB (N - t + i, k); }
        else if (t == 17 || t == 18) {
            dpp [k].samples_A [0] = RA (N - 1, k); dpp [k].samples_A [1] = RA (N - 2, k);
            dpp [k].samples_B [0] = RB (N - 1, k); dpp [k].samples_B [1] = RB (N - 2, k);
        }
        else if (t == -1) dpp [k].samples_A [0] = RB (N - 1, k);
        else if (t == -2) dpp [k].samples_B [0] = RA (N - 1, k);
        else if (t == -3) { dpp [k].samples_A [0] = RB (N - 1, k); dpp [k].samples_B [0] = RA (N - 1, k); }
    }
}

#endif

#ifdef DECORR_NEON
#include <arm_neon.h>

// The NEON versions of decorr_stereo_pair(), decorr_stereo_single() and decorr_mono_group(), with
// the same lane layouts, rings and skewed scalar ends as the SSE2 versions above (see there). The
// arithmetic is simpler because NEON has a widening 32x32-bit multiply and a rounding narrowing
// shift, so apply_weight() is exactly vrshrn_n_s64 (vmull_s32 (weight, sam), 10) for any sample
// value, and the weights are kept as 32 bits (like the C code, not 16 like SSE2 and MMX). Only
// intrinsics that exist on both AArch64 and 32-bit ARM are used.
//
// Each lane computes its "sam" from its term with lane masks:
//
//   terms 1, 17, 18:  prev & m_p, plus (prev - prev2) & m_17, plus ((prev - prev2) >> 1) & m_18
//   terms 2-8:        the ring value & m_r
//   term -3:          prev with the channels swapped & m_x (and the weights are clipped to +/-1024)
//
// which gives prev for term 1, 2 * prev - prev2 for term 17 and prev + ((prev - prev2) >> 1) for 18.

// (AArch64 has "high" forms of the widening multiply and narrowing shift, which save the moves
// between the halves of the registers)

static __inline int32x4_t neon_apply_weight (int32x4_t w, int32x4_t sam)
{
#ifdef __aarch64__
    return vrshrn_high_n_s64 (vrshrn_n_s64 (vmull_s32 (vget_low_s32 (w), vget_low_s32 (sam)), 10),
                              vmull_high_s32 (w, sam), 10);
#else
    return vcombine_s32 (vrshrn_n_s64 (vmull_s32 (vget_low_s32 (w), vget_low_s32 (sam)), 10),
                         vrshrn_n_s64 (vmull_s32 (vget_high_s32 (w), vget_high_s32 (sam)), 10));
#endif
}

// weight update: if sam and in are both nonzero, add delta when their signs match and subtract
// it when they don't (the sign of sam ^ in selects -delta or delta, from ndelta and delta)

static __inline int32x4_t neon_update_weight (int32x4_t w, int32x4_t delta, int32x4_t ndelta, int32x4_t sam, int32x4_t in)
{
    int32x4_t d = vbslq_s32 (vcltq_s32 (veorq_s32 (sam, in), vdupq_n_s32 (0)), ndelta, delta);

    return vaddq_s32 (w, vandq_s32 (d, vreinterpretq_s32_u32 (vandq_u32 (vtstq_s32 (sam, sam), vtstq_s32 (in, in)))));
}

// two-lane (single pass, both channels) versions

static __inline int32x2_t neon_apply_weight2 (int32x2_t w, int32x2_t sam)
{
    return vrshrn_n_s64 (vmull_s32 (w, sam), 10);
}

static __inline int32x2_t neon_update_weight2 (int32x2_t w, int32x2_t delta, int32x2_t ndelta, int32x2_t sam, int32x2_t in)
{
    int32x2_t d = vbsl_s32 (vclt_s32 (veor_s32 (sam, in), vdup_n_s32 (0)), ndelta, delta);

    return vadd_s32 (w, vand_s32 (d, vreinterpret_s32_u32 (vand_u32 (vtst_s32 (sam, sam), vtst_s32 (in, in)))));
}

#define NPAIR_IO(k)                                                                                 \
    int32x4_t in = vcombine_s32 (vld1_s32 (bp), vget_low_s32 (prev));                               \
    int32x4_t rs = vcombine_s32 (vld1_s32 (pa + (k) * 2), vld1_s32 (pb + (((k) - 1) & 7) * 2));

#define NPAIR_OUT(k) do {                                                                           \
    int32x2_t outb = vget_high_s32 (prev);                                                          \
    vst1_s32 (ring_a + (k) * 2, vget_low_s32 (prev));                                               \
    vst1_s32 (ring_a + (k) * 2 + 16, vget_low_s32 (prev));                                          \
    vst1_s32 (ring_b + (((k) - 1) & 7) * 2, outb);                                                  \
    vst1_s32 (ring_b + (((k) - 1) & 7) * 2 + 16, outb);                                             \
    vst1_s32 (bp - 2, outb);                                                                        \
    bp += 2;                                                                                        \
} while (0)

// both passes are ring terms (2-8)

#define NPAIR_RR_STEP(k) do {                                                                       \
    NPAIR_IO (k)                                                                                    \
    prev = vaddq_s32 (in, neon_apply_weight (w, rs));                                               \
    w = neon_update_weight (w, delta, ndelta, rs, in);                                              \
    NPAIR_OUT (k);                                                                                  \
} while (0)

// any mix of terms 1-8, 17, 18 (and -3 with CLAMP)

#define NPAIR_GEN_BODY(k,M3,CLAMP) do {                                                             \
    NPAIR_IO (k)                                                                                    \
    int32x4_t dp = vsubq_s32 (prev, prev2);                                                         \
    int32x4_t sam = vaddq_s32 (vaddq_s32 (vandq_s32 (prev, m_p), vandq_s32 (rs, m_r)),              \
        vaddq_s32 (vandq_s32 (dp, m_17), vandq_s32 (vshrq_n_s32 (dp, 1), m_18)));                   \
    M3;                                                                                             \
    prev2 = prev;                                                                                   \
    prev = vaddq_s32 (in, neon_apply_weight (w, sam));                                              \
    w = neon_update_weight (w, delta, ndelta, sam, in);                                             \
    CLAMP;                                                                                          \
    NPAIR_OUT (k);                                                                                  \
} while (0)

#define NPAIR_M3 (sam = vaddq_s32 (sam, vandq_s32 (vrev64q_s32 (prev), m_x)))
#define NPAIR_CLAMP (w = vmaxq_s32 (vminq_s32 (w, w_hi), w_lo))
#define NPAIR_GEN_STEP(k) NPAIR_GEN_BODY (k, (void) 0, (void) 0)
#define NPAIR_GEN3_STEP(k) NPAIR_GEN_BODY (k, NPAIR_M3, NPAIR_CLAMP)

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static void decorr_stereo_pair (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count)
{
    struct decorr_pass *dpa = dpp, *dpb = dpp + 1;
    int32_t ring_a [32], ring_b [32], wts [4], ms [5] [4], lim [2] [4], *pa, *pb, *bp;
    int32x4_t w, delta, ndelta, prev, prev2, m_p, m_17, m_18, m_r, m_x, w_lo, w_hi;
    int i, j, p;

    // the rings, as in the SSE2 version

    memset (ring_a, 0, sizeof (ring_a));
    memset (ring_b, 0, sizeof (ring_b));

    for (p = 0; p < 2; ++p) {
        struct decorr_pass *dp = dpp + p;
        int32_t *ring = p ? ring_b : ring_a;

        if (dp->term > MAX_TERM)
            for (j = 0; j < 2; ++j) {
                ring [((-2 - j) & 7) * 2] = ring [((-2 - j) & 7) * 2 + 16] = dp->samples_A [j];
                ring [((-2 - j) & 7) * 2 + 1] = ring [((-2 - j) & 7) * 2 + 17] = dp->samples_B [j];
            }
        else if (dp->term == -3) {
            ring [6 * 2] = ring [6 * 2 + 16] = dp->samples_B [0];
            ring [6 * 2 + 1] = ring [6 * 2 + 17] = dp->samples_A [0];
        }
        else
            for (j = 0; j < dp->term; ++j) {
                ring [((j - dp->term - 1) & 7) * 2] = ring [((j - dp->term - 1) & 7) * 2 + 16] = dp->samples_A [j];
                ring [((j - dp->term - 1) & 7) * 2 + 1] = ring [((j - dp->term - 1) & 7) * 2 + 17] = dp->samples_B [j];
            }
    }

    pa = ring_a + (dpa->term >= 2 && dpa->term <= MAX_TERM ? 8 - dpa->term : 0) * 2;
    pb = ring_b + (dpb->term >= 2 && dpb->term <= MAX_TERM ? 8 - dpb->term : 0) * 2;

    for (p = 0; p < 4; ++p) {
        int t = dpp [p >> 1].term;

        ms [0] [p] = (t == 1 || t > MAX_TERM) ? -1 : 0;     // m_p
        ms [1] [p] = (t == 17) ? -1 : 0;                    // m_17
        ms [2] [p] = (t == 18) ? -1 : 0;                    // m_18
        ms [3] [p] = (t >= 2 && t <= MAX_TERM) ? -1 : 0;    // m_r
        ms [4] [p] = (t == -3) ? -1 : 0;                    // m_x
        lim [0] [p] = (t == -3) ? -1024 : INT32_MIN;        // w_lo
        lim [1] [p] = (t == -3) ? 1024 : INT32_MAX;         // w_hi
    }

    m_p = vld1q_s32 (ms [0]);
    m_17 = vld1q_s32 (ms [1]);
    m_18 = vld1q_s32 (ms [2]);
    m_r = vld1q_s32 (ms [3]);
    m_x = vld1q_s32 (ms [4]);
    w_lo = vld1q_s32 (lim [0]);
    w_hi = vld1q_s32 (lim [1]);

    // pass A for sample 0 (scalar)

    buffer [0] = pair_scalar (dpa, ring_a, -1, 1, buffer [0], &dpa->weight_A);
    buffer [1] = pair_scalar (dpa, ring_a + 1, -1, -1, buffer [1], &dpa->weight_B);

    // the main loop: pass A for sample i and pass B for sample i - 1

    wts [0] = dpa->weight_A; wts [1] = dpa->weight_B; wts [2] = dpb->weight_A; wts [3] = dpb->weight_B;
    w = vld1q_s32 (wts);
    wts [0] = wts [1] = dpa->delta; wts [2] = wts [3] = dpb->delta;
    delta = vld1q_s32 (wts);
    ndelta = vnegq_s32 (delta);
    prev = vcombine_s32 (vld1_s32 (ring_a + 14), vld1_s32 (ring_b + 12));
    prev2 = vcombine_s32 (vld1_s32 (ring_a + 12), vld1_s32 (ring_b + 10));
    bp = buffer + 2;

    if (ms [3] [0] && ms [3] [2])
        PAIR_LOOPS (NPAIR_RR_STEP);
    else if (ms [4] [0] || ms [4] [2])
        PAIR_LOOPS (NPAIR_GEN3_STEP);
    else
        PAIR_LOOPS (NPAIR_GEN_STEP);

    vst1q_s32 (wts, w);
    dpa->weight_A = wts [0];
    dpa->weight_B = wts [1];
    dpb->weight_A = wts [2];
    dpb->weight_B = wts [3];

    // the final sample of pass B, and the histories

    i = sample_count - 1;
    buffer [i * 2] = pair_scalar (dpb, ring_b, i - 1, 1, ring_a [((i - 1) & 7) * 2], &dpb->weight_A);
    buffer [i * 2 + 1] = pair_scalar (dpb, ring_b + 1, i - 1, -1, ring_a [((i - 1) & 7) * 2 + 1], &dpb->weight_B);

    for (p = 0; p < 2; ++p) {
        struct decorr_pass *dp = dpp + p;
        int32_t *ring = p ? ring_b : ring_a;

        if (dp->term > MAX_TERM)
            for (j = 0; j < 2; ++j) {
                dp->samples_A [j] = ring [((sample_count - 2 - j) & 7) * 2];
                dp->samples_B [j] = ring [((sample_count - 2 - j) & 7) * 2 + 1];
            }
        else if (dp->term == -3) {
            dp->samples_A [0] = ring [((sample_count - 2) & 7) * 2 + 1];
            dp->samples_B [0] = ring [((sample_count - 2) & 7) * 2];
        }
        else
            for (j = 0; j < dp->term; ++j) {
                dp->samples_A [j] = ring [((sample_count - dp->term + j - 1) & 7) * 2];
                dp->samples_B [j] = ring [((sample_count - dp->term + j - 1) & 7) * 2 + 1];
            }
    }
}

// A single stereo pass (both channels in a 64-bit vector)

#define NSINGLE_STEP(SAMS,CLAMP,RSTORE) do {                                                        \
    int32x2_t in = vld1_s32 (bp), sam = SAMS;                                                       \
    prev2 = prev;                                                                                   \
    prev = vadd_s32 (in, neon_apply_weight2 (w, sam));                                              \
    w = neon_update_weight2 (w, delta, ndelta, sam, in);                                            \
    CLAMP;                                                                                          \
    RSTORE;                                                                                         \
    vst1_s32 (bp, prev);                                                                            \
    bp += 2;                                                                                        \
} while (0)

#define NS_17 vsub_s32 (vadd_s32 (prev, prev), prev2)
#define NS_18 vadd_s32 (prev, vshr_n_s32 (vsub_s32 (prev, prev2), 1))
#define NS_1 prev
#define NS_M3 vrev64_s32 (prev)
#define NS_RING(k) vld1_s32 (pr + (k) * 2)
#define NS_CLAMP (w = vmax_s32 (vmin_s32 (w, vdup_n_s32 (1024)), vdup_n_s32 (-1024)))
#define NS_RSTORE(k) (vst1_s32 (ring + (k) * 2, prev), vst1_s32 (ring + (k) * 2 + 16, prev))
#define NS_RING_STEP(k) NSINGLE_STEP (NS_RING (k), (void) 0, NS_RSTORE (k))

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static void decorr_stereo_single_neon (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count)
{
    int32_t ring [32], vals [2], *pr = ring, *bp = buffer;
    int32x2_t w, delta, ndelta, prev, prev2;
    int i, j, term = dpp->term;

    vals [0] = dpp->weight_A; vals [1] = dpp->weight_B;
    w = vld1_s32 (vals);
    delta = vdup_n_s32 (dpp->delta);
    ndelta = vneg_s32 (delta);

    if (term >= 2 && term <= MAX_TERM) {
        for (j = 0; j < term; ++j) {
            ring [((j - term) & 7) * 2] = ring [((j - term) & 7) * 2 + 16] = dpp->samples_A [j];
            ring [((j - term) & 7) * 2 + 1] = ring [((j - term) & 7) * 2 + 17] = dpp->samples_B [j];
        }

        pr = ring + (8 - term) * 2;
        prev = prev2 = vdup_n_s32 (0);

        for (i = 0; i + 8 <= sample_count; i += 8) {
            NS_RING_STEP (0); NS_RING_STEP (1); NS_RING_STEP (2); NS_RING_STEP (3);
            NS_RING_STEP (4); NS_RING_STEP (5); NS_RING_STEP (6); NS_RING_STEP (7);
        }

        for (; i < sample_count; ++i)
            NS_RING_STEP (i & 7);

        for (j = 0; j < term; ++j) {
            dpp->samples_A [j] = ring [((sample_count - term + j) & 7) * 2];
            dpp->samples_B [j] = ring [((sample_count - term + j) & 7) * 2 + 1];
        }
    }
    else {
        if (term == -3) {   // previous outputs [left, right], each channel predicts from the other
            vals [0] = dpp->samples_B [0]; vals [1] = dpp->samples_A [0];
        }
        else {
            vals [0] = dpp->samples_A [0]; vals [1] = dpp->samples_B [0];
        }

        prev = vld1_s32 (vals);
        vals [0] = dpp->samples_A [1]; vals [1] = dpp->samples_B [1];
        prev2 = vld1_s32 (vals);

        if (term == 17)
            for (i = 0; i < sample_count; ++i)
                NSINGLE_STEP (NS_17, (void) 0, (void) 0);
        else if (term == 18)
            for (i = 0; i < sample_count; ++i)
                NSINGLE_STEP (NS_18, (void) 0, (void) 0);
        else if (term == 1)
            for (i = 0; i < sample_count; ++i)
                NSINGLE_STEP (NS_1, (void) 0, (void) 0);
        else
            for (i = 0; i < sample_count; ++i)
                NSINGLE_STEP (NS_M3, NS_CLAMP, (void) 0);

        vst1_s32 (vals, prev);

        if (term == -3) {
            dpp->samples_A [0] = vals [1];
            dpp->samples_B [0] = vals [0];
        }
        else {
            dpp->samples_A [0] = vals [0];
            dpp->samples_B [0] = vals [1];

            if (term > MAX_TERM) {
                vst1_s32 (vals, prev2);
                dpp->samples_A [1] = vals [0];
                dpp->samples_B [1] = vals [1];
            }
        }
    }

    vst1_s32 (vals, w);
    dpp->weight_A = vals [0];
    dpp->weight_B = vals [1];
}

#ifdef DECORR_SCALAR_SINGLES

// Single stereo passes of terms 1, 17, 18 and -3 in scalar code. On cores where NEON operations
// have long latencies (like the Cortex-A76), a single pass in 64-bit vectors is one long chain of
// them, and the scalar version (two independent chains, one per channel) is faster. The input is
// folded into the 64-bit product before the shift (in * 1024 is a multiple of 1024, so this gives
// exactly apply_weight () + in), which keeps that addition off the chain.

#define apply_weight_add(weight, sample, in) \
    ((int32_t) (((int64_t) (weight) * (sample) + (int64_t) (in) * 1024 + 512) >> 10))

#define SCALAR_SINGLE_LOOP(SAMA,SAMB,UPD) do {                                                      \
    for (; bp < ep; bp += 2) {                                                                      \
        int32_t in_a = bp [0], in_b = bp [1], sam_a = SAMA, sam_b = SAMB;                           \
        a2 = a1; b2 = b1;                                                                           \
        bp [0] = a1 = apply_weight_add (wa, sam_a, in_a);                                           \
        bp [1] = b1 = apply_weight_add (wb, sam_b, in_b);                                           \
        UPD (wa, sam_a, in_a);                                                                      \
        UPD (wb, sam_b, in_b);                                                                      \
    }                                                                                               \
} while (0)

#define UPD_POS(w,sam,in) do { int32_t s_ = ((sam) ^ (in)) >> 31, d_ = ((sam) && (in)) ? delta : 0; \
    (w) = (((w) ^ s_) + d_) ^ s_; } while (0)
#define UPD_CLIP(w,sam,in) ((w) = update_weight_clip_bf ((w), delta, (sam), (in)))

static void decorr_stereo_single_scalar (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count)
{
    int32_t *bp = buffer, *ep = buffer + sample_count * 2;
    int32_t wa = dpp->weight_A, wb = dpp->weight_B, delta = dpp->delta;
    int32_t a1, a2, b1, b2;

    if (dpp->term == -3) {      // A from the previous B and B from the previous A
        a1 = dpp->samples_B [0]; b1 = dpp->samples_A [0]; a2 = b2 = 0;
        SCALAR_SINGLE_LOOP (b1, a1, UPD_CLIP);
        dpp->samples_A [0] = b1;
        dpp->samples_B [0] = a1;
    }
    else {
        a1 = dpp->samples_A [0]; a2 = dpp->samples_A [1];
        b1 = dpp->samples_B [0]; b2 = dpp->samples_B [1];

        if (dpp->term == 17)
            SCALAR_SINGLE_LOOP (2 * a1 - a2, 2 * b1 - b2, UPD_POS);
        else if (dpp->term == 18)
            SCALAR_SINGLE_LOOP (a1 + ((a1 - a2) >> 1), b1 + ((b1 - b2) >> 1), UPD_POS);
        else
            SCALAR_SINGLE_LOOP (a1, b1, UPD_POS);

        dpp->samples_A [0] = a1;
        dpp->samples_B [0] = b1;

        if (dpp->term > MAX_TERM) {
            dpp->samples_A [1] = a2;
            dpp->samples_B [1] = b2;
        }
    }

    dpp->weight_A = wa;
    dpp->weight_B = wb;
}

#endif

// single stereo passes: -1 and -2 in scalar code (decorr_stereo_cross ()), ring terms in NEON,
// and terms 1, 17, 18 and -3 in scalar code on AArch64 (about 25-40% faster than NEON on a
// Cortex-A76, 10-25% slower on a Cortex-A53) but in NEON on 32-bit ARM (where the scalar code,
// with its 64-bit multiplies and fewer registers, is 50-90% slower on the A53). For testing,
// -DDECORR_SCALAR_SINGLES forces the scalar version and -DDECORR_NEON_SINGLES the NEON one.

static void decorr_stereo_single (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count)
{
    if (dpp->term == -1 || dpp->term == -2)
        decorr_stereo_cross (dpp, buffer, sample_count);
#ifdef DECORR_SCALAR_SINGLES
    else if (dpp->term < 2 || dpp->term > MAX_TERM)
        decorr_stereo_single_scalar (dpp, buffer, sample_count);
#endif
    else
        decorr_stereo_single_neon (dpp, buffer, sample_count);
}

// Mono in groups of up to 4 passes, one per lane (see the SSE2 decorr_mono_group())

#define NMONO_IO(k)                                                                                 \
    int32x4_t in = vextq_s32 (vld1q_dup_s32 (bp), prev, 3);                                         \
    int32x4_t rs = vld1q_lane_s32 (rp3 + (k) * 4, vld1q_lane_s32 (rp2 + (k) * 4,                    \
        vld1q_lane_s32 (rp1 + (k) * 4, vld1q_dup_s32 (rp0 + (k) * 4), 1), 2), 3);

#define NMONO_OUT(k)                                                                                \
    vst1q_s32 (ring + (k) * 4, prev);                                                               \
    vst1q_s32 (ring + (k) * 4 + 32, prev);                                                          \
    vst1q_lane_s32 (bp - 3, prev, 3);                                                               \
    bp++;

#define NMONO_RR_STEP(k) do {                                                                       \
    NMONO_IO (k)                                                                                    \
    prev = vaddq_s32 (in, neon_apply_weight (w, rs));                                               \
    w = neon_update_weight (w, delta, ndelta, rs, in);                                              \
    NMONO_OUT (k)                                                                                   \
} while (0)

#define NMONO_GEN_STEP(k) do {                                                                      \
    NMONO_IO (k)                                                                                    \
    int32x4_t dp = vsubq_s32 (prev, prev2);                                                         \
    int32x4_t sam = vaddq_s32 (vaddq_s32 (vandq_s32 (prev, m_p), vandq_s32 (rs, m_r)),              \
        vaddq_s32 (vandq_s32 (dp, m_17), vandq_s32 (vshrq_n_s32 (dp, 1), m_18)));                   \
    prev2 = prev;                                                                                   \
    prev = vaddq_s32 (in, neon_apply_weight (w, sam));                                              \
    w = neon_update_weight (w, delta, ndelta, sam, in);                                             \
    NMONO_OUT (k)                                                                                   \
} while (0)

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static void decorr_mono_group (struct decorr_pass *dpp, int npasses, int32_t *buffer, int32_t sample_count)
{
    int32_t ring [64], terms [4], wts [4], deltas [4], ms [4] [4], *bp, *rp0, *rp1, *rp2, *rp3;
    int32x4_t w, delta, ndelta, prev, prev2, m_p, m_17, m_18, m_r;
    int i, j, p, all_ring = 1;

    memset (ring, 0, sizeof (ring));

    for (p = 0; p < 4; ++p) {
        if (p < npasses) {
            struct decorr_pass *dp = dpp + p;

            terms [p] = dp->term;
            wts [p] = dp->weight_A;
            deltas [p] = dp->delta;

            if (dp->term > MAX_TERM) {
                ring [MONO_SLOT (p - 1) * 4 + p] = ring [MONO_SLOT (p - 1) * 4 + p + 32] = dp->samples_A [0];
                ring [MONO_SLOT (p - 2) * 4 + p] = ring [MONO_SLOT (p - 2) * 4 + p + 32] = dp->samples_A [1];
            }
            else
                for (j = 0; j < dp->term; ++j)
                    ring [MONO_SLOT (j - dp->term + p) * 4 + p] = ring [MONO_SLOT (j - dp->term + p) * 4 + p + 32] = dp->samples_A [j];
        }
        else {
            terms [p] = MAX_TERM;       // dummy lane: reads the oldest ring entry, with zero weight
            wts [p] = deltas [p] = 0;
        }

        ms [0] [p] = (terms [p] == 1 || terms [p] > MAX_TERM) ? -1 : 0;     // m_p
        ms [1] [p] = (terms [p] == 17) ? -1 : 0;                            // m_17
        ms [2] [p] = (terms [p] == 18) ? -1 : 0;                            // m_18
        ms [3] [p] = (terms [p] >= 2 && terms [p] <= MAX_TERM) ? -1 : 0;    // m_r

        if (!ms [3] [p])
            all_ring = 0;
    }

    // first samples of the skewed lanes in scalar code

    for (i = 0; i < 3; ++i)
        for (p = 0; p < 3 - i; ++p)
            mono_lane_scalar (ring, p, i + p, terms [p], p ? ring [MONO_SLOT (i + p - 1) * 4 + p - 1] : buffer [i],
                wts + p, deltas [p]);

    rp0 = ring + (ms [3] [0] ? 8 - terms [0] : 0) * 4;
    rp1 = ring + (ms [3] [1] ? 8 - terms [1] : 0) * 4 + 1;
    rp2 = ring + (ms [3] [2] ? 8 - terms [2] : 0) * 4 + 2;
    rp3 = ring + (ms [3] [3] ? 8 - terms [3] : 0) * 4 + 3;

    w = vld1q_s32 (wts);
    delta = vld1q_s32 (deltas);
    ndelta = vnegq_s32 (delta);
    m_p = vld1q_s32 (ms [0]);
    m_17 = vld1q_s32 (ms [1]);
    m_18 = vld1q_s32 (ms [2]);
    m_r = vld1q_s32 (ms [3]);
    prev = vld1q_s32 (ring + MONO_SLOT (2) * 4);
    prev2 = vld1q_s32 (ring + MONO_SLOT (1) * 4);
    bp = buffer + 3;

    if (all_ring)
        MONO_LOOPS (NMONO_RR_STEP);
    else
        MONO_LOOPS (NMONO_GEN_STEP);

    vst1q_s32 (wts, w);

    // last samples of the skewed lanes

    for (i = sample_count - 3; i < sample_count; ++i)
        for (p = sample_count - i; p < 4; ++p) {
            int32_t out = mono_lane_scalar (ring, p, i + p, terms [p], ring [MONO_SLOT (i + p - 1) * 4 + p - 1],
                wts + p, deltas [p]);

            if (p == 3)
                buffer [i] = out;
        }

    for (p = 0; p < npasses; ++p) {
        struct decorr_pass *dp = dpp + p;
        int last = sample_count - 1 + p;

        dp->weight_A = wts [p];

        if (dp->term > MAX_TERM) {
            dp->samples_A [0] = ring [MONO_SLOT (last) * 4 + p];
            dp->samples_A [1] = ring [MONO_SLOT (last - 1) * 4 + p];
        }
        else
            for (j = 0; j < dp->term; ++j)
                dp->samples_A [j] = ring [MONO_SLOT (last + 1 - dp->term + j) * 4 + p];
    }
}

#endif

#ifdef DECORR_ASM_SINGLES

// Where the assembly code is available, some single passes are done by it, because it can be
// faster than our own single passes: like the plain C passes, it checks each value and uses a
// 32-bit multiply unless it's too big, so with typical residuals it rarely needs the 64-bit one
// (the SIMD code always does the exact 64-bit multiply), and it does mono in scalar code. Which
// passes (from decorr-loop-bench.c, by the same per-core weighting as the cost tables):
//
// 32-bit ARM (unpack_armv7.S): all mono single passes, and stereo single passes of terms 17,
//   18, -1 and -2. Compared with NEON and C, on a Cortex-A76 in 32-bit mode these are
//   25-30% (stereo) and 30-45% (mono) faster; on a Cortex-A53 mono is faster too, but stereo 17
//   and 18 are about 45% slower (whole stereo decodes: about 3% faster on the A76, 2.5% slower
//   on the A53).
// x86-64 (unpack_x64.S): all mono single passes and stereo -1 and -2 (Haswell / Zen 3: stereo
//   -1 / -2 10-23% faster, mono ring terms and term 1 15-20%, 17 and 18 about even).
// i686 (unpack_x86.S): all mono single passes and stereo single passes of terms -1, -2 and the
//   ring terms (2-8), where 64-bit arithmetic is slow (-1 / -2 about 35% faster, mono and stereo
//   ring terms 10-30%).
//
// As in the plain assembly path, the first few samples are done in C.

#if defined(DECORR_NEON)
#define ASM_STEREO_SINGLE(t) ((t) == 17 || (t) == 18 || (t) == -1 || (t) == -2)
#define ASM_MONO_SINGLE(t) 1
#elif defined(OPT_ASM_X64)
#define ASM_STEREO_SINGLE(t) ((t) == -1 || (t) == -2)
#define ASM_MONO_SINGLE(t) 1
#else
#define ASM_STEREO_SINGLE(t) ((t) < 0 ? (t) >= -2 : (t) >= 2 && (t) <= MAX_TERM)
#define ASM_MONO_SINGLE(t) 1
#endif

static void decorr_stereo_single_asm (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count)
{
    int pre_samples = (dpp->term < 0 || dpp->term > MAX_TERM) ? 2 : dpp->term;

    decorr_stereo_pass (dpp, buffer, pre_samples);
    DECORR_STEREO_PASS_CONT (dpp, buffer + pre_samples * 2, sample_count - pre_samples, 0);   // (long_math is ignored)
}

static void decorr_mono_single_asm (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count)
{
    int pre_samples = (dpp->term > MAX_TERM) ? 2 : dpp->term;

    decorr_mono_pass (dpp, buffer, pre_samples);
    DECORR_MONO_PASS_CONT (dpp, buffer + pre_samples, sample_count - pre_samples, 0);
}

#endif

#ifdef DECORR_STEREO_PAIR

// Choosing how to split the passes into groups. The passes must be done in order, so this is
// just a matter of where to cut the list, and a small dynamic program finds the cheapest way
// (working back from the end, the best way to finish from each pass is the best of trying a group
// of each allowed size there). The costs are rough relative times per sample of each loop type,
// from decorr-loop-bench.c: for x86 the average of an Intel Haswell and an AMD Zen 3, each first
// scaled so that its lean pair costs the same (units of about 0.1 ns), with the i686 numbers for
// i686 builds when the assembly singles are used; for AArch64 the average of a Cortex-A53
// (Raspberry Pi 3B+) and a Cortex-A76 (Raspberry Pi 5), each first scaled so that its lean pair
// costs 200 (the two cores rank the loops quite differently: on the A76 pairs gain much more over
// single passes); for 32-bit ARM the same two cores in 32-bit mode, with NEON singles, or with the
// assembly singles where those are used. The assembly costs are for the versions with the
// register-based term 1 and term 2 loops.
// They only need to be close enough to pick the better split, and they don't affect the decoded
// results at all. Terms -1 and -2 can only be done singly.

#define IS_RING_TERM(t) ((t) >= 2 && (t) <= MAX_TERM)
#define NO_GROUP 10000

enum { S_RING, S_T1, S_T17, S_T18, S_M3, S_CROSS,       // stereo single by term (S_CROSS = -1, -2)
       S_PAIR, S_PAIR_GEN, S_PAIR_M3,                   // stereo pair: all ring, generic, generic with -3
       S_QUAD, S_QUAD_GEN, S_QUAD_M3,                   // stereo quad (AVX2)
       M_RING, M_T1, M_T17, M_T18,                      // mono single by term
       M_GROUP, M_GROUP_GEN, M_OCT, M_OCT_GEN,          // mono group of 2-4 and oct of 5-8 (AVX2)
       P_BASE, P_LAG, P_M1, P_M2, P_M12 };              // stereo planar (AVX2): base cost, each ring
                                                        // lag beyond two, and extra for -1, -2, both

#ifdef DECORR_NEON
#if defined(__aarch64__) || defined(_M_ARM64)
static const short decorr_cost [] = { 119, 139, 156, 161, 176, 169, 200, 295, 332, 0, 0, 0,
                                      101, 74, 119, 119, 201, 298, 0, 0, 0, 0, 0, 0, 0 };
#elif defined(DECORR_ASM_SINGLES)
static const short decorr_cost [] = { 115, 112, 146, 164, 153, 155, 200, 275, 315, 0, 0, 0,
                                      84, 74, 71, 84, 207, 281, 0, 0, 0, 0, 0, 0, 0 };
#else
static const short decorr_cost [] = { 115, 113, 152, 163, 153, 182, 200, 276, 316, 0, 0, 0,
                                      114, 82, 107, 107, 207, 282, 0, 0, 0, 0, 0, 0, 0 };
#endif
#else
#if defined(DECORR_ASM_SINGLES) && (defined(__x86_64__) || defined(_M_X64))
static const short decorr_cost [] = { 19, 25, 29, 32, 29, 30, 24, 41, 46, 35, 46, 51,
                                      15, 16, 22, 25, 29, 43, 40, 50, 72, 7, 5, 16, 29 };
#elif defined(DECORR_ASM_SINGLES)
static const short decorr_cost [] = { 21, 27, 31, 34, 31, 31, 25, 41, 44, 36, 47, 51,
                                      15, 16, 25, 26, 29, 42, 41, 50, 91, 9, 4, 17, 39 };
#else
static const short decorr_cost [] = { 19, 25, 29, 32, 29, 35, 24, 41, 46, 35, 46, 51,
                                      17, 18, 22, 25, 29, 43, 40, 50, 72, 7, 5, 16, 29 };
#endif
#endif

static int stereo_cost (struct decorr_pass *dpp, int n)
{
    int i, all_ring = 1, any_m3 = 0, t = dpp->term;

    if (n == 1)
        return decorr_cost [IS_RING_TERM (t) ? S_RING : t == 1 ? S_T1 : t == 17 ? S_T17 :
            t > MAX_TERM ? S_T18 : t == -3 ? S_M3 : S_CROSS];

    for (i = 0; i < n; ++i) {
        t = dpp [i].term;

        if (t < 0 && t != -3)
            return NO_GROUP;

        if (!IS_RING_TERM (t))
            all_ring = 0;

        if (t == -3)
            any_m3 = 1;
    }

    if (n == 2)
        return decorr_cost [all_ring ? S_PAIR : any_m3 ? S_PAIR_M3 : S_PAIR_GEN];
#ifdef DECORR_STEREO_QUAD
    return decorr_cost [all_ring ? S_QUAD : any_m3 ? S_QUAD_M3 : S_QUAD_GEN];
#else
    return NO_GROUP;
#endif
}

static int mono_cost (struct decorr_pass *dpp, int n)
{
    int i, all_ring = 1, t = dpp->term;

    if (n == 1)
        return decorr_cost [IS_RING_TERM (t) ? M_RING : t == 1 ? M_T1 : t == 17 ? M_T17 : M_T18];

    for (i = 0; i < n; ++i)
        if (!IS_RING_TERM (dpp [i].term))
            all_ring = 0;

    if (n <= 4)
        return decorr_cost [all_ring ? M_GROUP : M_GROUP_GEN];
#ifdef DECORR_MONO_OCT
    return decorr_cost [all_ring ? M_OCT : M_OCT_GEN];
#else
    return NO_GROUP;
#endif
}

// fill sizes [] with the group sizes for the passes, in order, and return the number of groups

#ifdef DECORR_STEREO_PLANAR
#define PLANAR_FLAG 0x40      // in sizes []: the group is done by decorr_stereo_planar ()

// planar groups (2 to 8 passes, any terms): a base cost plus the cost of each distinct ring lag
// beyond two (each one is a vector load and a select for both channels on every step) and of the
// cross-channel terms (an extra multiply for term -2)

static int planar_cost (struct decorr_pass *dpp, int n)
{
    int i, m1 = 0, m2 = 0, nlags = 0;
    unsigned lags = 0;

    if (n < 2)
        return NO_GROUP;

    for (i = 0; i < n; ++i) {
        int t = dpp [i].term;

        if (IS_RING_TERM (t) && !(lags & (1u << t))) {
            lags |= 1u << t;
            nlags++;
        }

        if (t == -1) m1 = 1;
        if (t == -2) m2 = 1;
    }

    return decorr_cost [P_BASE] + (nlags > 2 ? (nlags - 2) * decorr_cost [P_LAG] : 0) +
        (m1 && m2 ? decorr_cost [P_M12] : m2 ? decorr_cost [P_M2] : m1 ? decorr_cost [P_M1] : 0);
}
#endif

static int plan_groups (struct decorr_pass *dpp, int nterms, int mono, unsigned char *sizes)
{
    int best [MAX_NTERMS + 1], choice [MAX_NTERMS + 1], max_size = mono ? 8 : 4, i, g, ngroups = 0;

    best [nterms] = 0;

    for (i = nterms - 1; i >= 0; --i) {
        best [i] = NO_GROUP * 2;

        for (g = 1; g <= max_size && i + g <= nterms; ++g) {
            int cost = (mono ? mono_cost (dpp + i, g) : stereo_cost (dpp + i, g)) + best [i + g];

            if (cost < best [i]) {
                best [i] = cost;
                choice [i] = g;
            }
        }

#ifdef DECORR_STEREO_PLANAR
        if (!mono)
            for (g = 2; g <= 8 && i + g <= nterms; ++g) {
                int cost = planar_cost (dpp + i, g) + best [i + g];

                if (cost < best [i]) {
                    best [i] = cost;
                    choice [i] = g | PLANAR_FLAG;
                }
            }
#endif
    }

    for (i = 0; i < nterms; i += choice [i] & 0x3f)
        sizes [ngroups++] = choice [i];

    return ngroups;
}

#endif
static void fixup_samples (WavpackStream *wps, int32_t *buffer, uint32_t sample_count);

int32_t unpack_samples (WavpackStream *wps, int32_t *buffer, uint32_t sample_count)
{
    uint32_t flags = wps->wphdr.flags, crc = wps->crc, i;
    int32_t mute_limit = (1L << ((flags & MAG_MASK) >> MAG_LSB)) + 2;
    int32_t correction [2], read_word, *bptr;
    struct decorr_pass *dpp;
    int tcount, m = 0;

    // don't attempt to decode past the end of the block, but watch out for overflow!

    if (wps->sample_index + sample_count > GET_BLOCK_INDEX (wps->wphdr) + wps->wphdr.block_samples &&
        (uint32_t) (GET_BLOCK_INDEX (wps->wphdr) + wps->wphdr.block_samples - wps->sample_index) < sample_count)
            sample_count = (uint32_t) (GET_BLOCK_INDEX (wps->wphdr) + wps->wphdr.block_samples - wps->sample_index);

    if (GET_BLOCK_INDEX (wps->wphdr) > wps->sample_index || wps->wphdr.block_samples < sample_count)
        wps->mute_error = TRUE;

    if (wps->mute_error) {
        if (wps->wpc->reduced_channels == 1 || wps->wpc->config.num_channels == 1 || (flags & MONO_FLAG))
            memset (buffer, 0, sample_count * 4);
        else
            memset (buffer, 0, sample_count * 8);

        wps->sample_index += sample_count;
        return sample_count;
    }

    if ((flags & HYBRID_FLAG) && !wps->block2buff)
        mute_limit = (mute_limit * 3) + 128;

    // (get_words_lossless () and get_words_lossy () are not called for zero samples: with no
    // bitstream that would be undefined pointer arithmetic, and otherwise it does nothing)

    //////////////// handle lossless or hybrid lossy mono data /////////////////

    if (!wps->block2buff && (flags & MONO_DATA)) {
        int32_t *eptr = buffer + sample_count;

        if (flags & HYBRID_FLAG)
            i = sample_count ? get_words_lossy (wps, buffer, sample_count) : 0;
        else
            i = sample_count ? get_words_lossless (wps, buffer, sample_count) : 0;

        if (i != sample_count)
            goto get_word_eof;

#if defined(DECORR_STEREO_PAIR)
        // very short calls are faster with the plain C passes (the SIMD groups have fixed costs
        // per call, which are relatively higher for mono); see decorr-short-bench.c

        if (sample_count < 24)
            for (tcount = wps->num_terms, dpp = wps->decorr_passes; tcount--; dpp++)
                decorr_mono_pass (dpp, buffer, sample_count);
        else {
            unsigned char sizes [MAX_NTERMS];
            int ngroups = plan_groups (wps->decorr_passes, wps->num_terms, 1, sizes), g;

            for (g = 0, dpp = wps->decorr_passes; g < ngroups; dpp += sizes [g++])
#ifdef DECORR_ASM_SINGLES
                if (sizes [g] == 1 && ASM_MONO_SINGLE (dpp->term))
                    decorr_mono_single_asm (dpp, buffer, sample_count);
                else
#endif
                if (sizes [g] == 1)
                    decorr_mono_single (dpp, buffer, sample_count);
                else if (sizes [g] <= 4)
                    decorr_mono_group (dpp, sizes [g], buffer, sample_count);
#ifdef DECORR_MONO_OCT
                else
                    decorr_mono_oct (dpp, sizes [g], buffer, sample_count);
#endif
        }
#elif defined(DECORR_MONO_PASS_CONT)
        if (sample_count < 16)
            for (tcount = wps->num_terms, dpp = wps->decorr_passes; tcount--; dpp++)
                decorr_mono_pass (dpp, buffer, sample_count);
        else
            for (tcount = wps->num_terms, dpp = wps->decorr_passes; tcount--; dpp++) {
                int pre_samples = (dpp->term > MAX_TERM) ? 2 : dpp->term;

                decorr_mono_pass (dpp, buffer, pre_samples);

                DECORR_MONO_PASS_CONT (dpp, buffer + pre_samples, sample_count - pre_samples,
                    ((flags & MAG_MASK) >> MAG_LSB) > 15);
            }
#else
        for (tcount = wps->num_terms, dpp = wps->decorr_passes; tcount--; dpp++)
            decorr_mono_pass (dpp, buffer, sample_count);
#endif

#ifndef LOSSY_MUTE
        if (!(flags & HYBRID_FLAG))
#endif
        for (bptr = buffer; bptr < eptr; ++bptr) {
            if (labs (bptr [0]) > mute_limit) {
                i = (uint32_t)(bptr - buffer);
                break;
            }

            crc = crc * 3 + bptr [0];
        }
#ifndef LOSSY_MUTE
        else
            for (bptr = buffer; bptr < eptr; ++bptr)
                crc = crc * 3 + bptr [0];
#endif
    }

    /////////////// handle lossless or hybrid lossy stereo data ///////////////

    else if (!wps->block2buff && !(flags & MONO_DATA)) {
        int32_t *eptr = buffer + (sample_count * 2);

        if (flags & HYBRID_FLAG)
            i = sample_count ? get_words_lossy (wps, buffer, sample_count) : 0;
        else
            i = sample_count ? get_words_lossless (wps, buffer, sample_count) : 0;

        if (i != sample_count)
            goto get_word_eof;

#if defined(DECORR_STEREO_PAIR)
        if (sample_count < 16) {        // very short calls use the plain C passes (as for mono)
            for (tcount = wps->num_terms, dpp = wps->decorr_passes; tcount--; dpp++)
                decorr_stereo_pass (dpp, buffer, sample_count);

            m = sample_count & (MAX_TERM - 1);
        }
        else {
            unsigned char sizes [MAX_NTERMS];
            int ngroups = plan_groups (wps->decorr_passes, wps->num_terms, 0, sizes), g;

            for (g = 0, dpp = wps->decorr_passes; g < ngroups; dpp += sizes [g++] & 0x3f)
#ifdef DECORR_STEREO_PLANAR
                if (sizes [g] & PLANAR_FLAG)
                    decorr_stereo_planar (dpp, sizes [g] & 0x3f, buffer, sample_count);
                else
#endif
#ifdef DECORR_ASM_SINGLES
                if (sizes [g] == 1 && ASM_STEREO_SINGLE (dpp->term))
                    decorr_stereo_single_asm (dpp, buffer, sample_count);
                else
#endif
                if (sizes [g] == 1)
                    decorr_stereo_single (dpp, buffer, sample_count);
                else if (sizes [g] == 2)
                    decorr_stereo_pair (dpp, buffer, sample_count);
#ifdef DECORR_STEREO_QUAD
                else
                    decorr_stereo_quad (dpp, sizes [g], buffer, sample_count);
#endif
        }
#elif defined(DECORR_STEREO_PASS_CONT)
        if (sample_count < 16 || !DECORR_STEREO_PASS_CONT_AVAILABLE) {
            for (tcount = wps->num_terms, dpp = wps->decorr_passes; tcount--; dpp++)
                decorr_stereo_pass (dpp, buffer, sample_count);

            m = sample_count & (MAX_TERM - 1);
        }
        else
            for (tcount = wps->num_terms, dpp = wps->decorr_passes; tcount--; dpp++) {
                int pre_samples = (dpp->term < 0 || dpp->term > MAX_TERM) ? 2 : dpp->term;

                decorr_stereo_pass (dpp, buffer, pre_samples);

                DECORR_STEREO_PASS_CONT (dpp, buffer + pre_samples * 2, sample_count - pre_samples,
                    ((flags & MAG_MASK) >> MAG_LSB) >= 16);
            }
#else
        for (tcount = wps->num_terms, dpp = wps->decorr_passes; tcount--; dpp++)
            decorr_stereo_pass (dpp, buffer, sample_count);

        m = sample_count & (MAX_TERM - 1);
#endif

        if (flags & JOINT_STEREO)
            for (bptr = buffer; bptr < eptr; bptr += 2) {
                bptr [0] += (bptr [1] -= (bptr [0] >> 1));
                crc += (crc << 3) + ((uint32_t) bptr [0] << 1) + bptr [0] + bptr [1];
            }
        else
            for (bptr = buffer; bptr < eptr; bptr += 2)
                crc += (crc << 3) + ((uint32_t) bptr [0] << 1) + bptr [0] + bptr [1];

#ifndef LOSSY_MUTE
        if (!(flags & HYBRID_FLAG))
#endif
        for (bptr = buffer; bptr < eptr; bptr += 16)
            if (labs (bptr [0]) > mute_limit || labs (bptr [1]) > mute_limit) {
                i = (uint32_t)(bptr - buffer) / 2;
                break;
            }
    }

    /////////////////// handle hybrid lossless mono data ////////////////////

    else if ((flags & HYBRID_FLAG) && (flags & MONO_DATA))
        for (bptr = buffer, i = 0; i < sample_count; ++i) {

            if ((read_word = get_word (wps, 0, correction)) == WORD_EOF)
                break;

            for (tcount = wps->num_terms, dpp = wps->decorr_passes; tcount--; dpp++) {
                int32_t sam, temp;
                int k;

                if (dpp->term > MAX_TERM) {
                    if (dpp->term & 1)
                        sam = 2 * dpp->samples_A [0] - dpp->samples_A [1];
                    else
                        sam = (3 * dpp->samples_A [0] - dpp->samples_A [1]) >> 1;

                    dpp->samples_A [1] = dpp->samples_A [0];
                    k = 0;
                }
                else {
                    sam = dpp->samples_A [m];
                    k = (m + dpp->term) & (MAX_TERM - 1);
                }

                temp = apply_weight (dpp->weight_A, sam) + read_word;
                update_weight (dpp->weight_A, dpp->delta, sam, read_word);
                dpp->samples_A [k] = read_word = temp;
            }

            m = (m + 1) & (MAX_TERM - 1);

            if (flags & HYBRID_SHAPE) {
                int shaping_weight = (wps->dc.shaping_acc [0] += wps->dc.shaping_delta [0]) >> 16;
                int32_t temp = -apply_weight (shaping_weight, wps->dc.error [0]);

                if ((flags & NEW_SHAPING) && shaping_weight < 0 && temp) {
                    if (temp == wps->dc.error [0])
                        temp = (temp < 0) ? temp + 1 : temp - 1;

                    wps->dc.error [0] = temp - correction [0];
                }
                else
                    wps->dc.error [0] = -correction [0];

                read_word += correction [0] - temp;
            }
            else
                read_word += correction [0];

            crc += (crc << 1) + read_word;

            if (labs (read_word) > mute_limit)
                break;

            *bptr++ = read_word;
        }

    //////////////////// handle hybrid lossless stereo data ///////////////////

    else if (wps->block2buff && !(flags & MONO_DATA))
        for (bptr = buffer, i = 0; i < sample_count; ++i) {
            int32_t left, right, left2, right2;
            int32_t left_c = 0, right_c = 0;

            if ((left = get_word (wps, 0, correction)) == WORD_EOF ||
                (right = get_word (wps, 1, correction + 1)) == WORD_EOF)
                    break;

            if (flags & CROSS_DECORR) {
                left_c = left + correction [0];
                right_c = right + correction [1];

                for (tcount = wps->num_terms, dpp = wps->decorr_passes; tcount--; dpp++) {
                    int32_t sam_A, sam_B;

                    if (dpp->term > 0) {
                        if (dpp->term > MAX_TERM) {
                            if (dpp->term & 1) {
                                sam_A = 2 * dpp->samples_A [0] - dpp->samples_A [1];
                                sam_B = 2 * dpp->samples_B [0] - dpp->samples_B [1];
                            }
                            else {
                                sam_A = (3 * dpp->samples_A [0] - dpp->samples_A [1]) >> 1;
                                sam_B = (3 * dpp->samples_B [0] - dpp->samples_B [1]) >> 1;
                            }
                        }
                        else {
                            sam_A = dpp->samples_A [m];
                            sam_B = dpp->samples_B [m];
                        }

                        left_c += apply_weight (dpp->weight_A, sam_A);
                        right_c += apply_weight (dpp->weight_B, sam_B);
                    }
                    else if (dpp->term == -1) {
                        left_c += apply_weight (dpp->weight_A, dpp->samples_A [0]);
                        right_c += apply_weight (dpp->weight_B, left_c);
                    }
                    else {
                        right_c += apply_weight (dpp->weight_B, dpp->samples_B [0]);

                        if (dpp->term == -3)
                            left_c += apply_weight (dpp->weight_A, dpp->samples_A [0]);
                        else
                            left_c += apply_weight (dpp->weight_A, right_c);
                    }
                }

                if (flags & JOINT_STEREO)
                    left_c += (right_c -= (left_c >> 1));
            }

            for (tcount = wps->num_terms, dpp = wps->decorr_passes; tcount--; dpp++) {
                int32_t sam_A, sam_B;

                if (dpp->term > 0) {
                    int k;

                    if (dpp->term > MAX_TERM) {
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
                        k = 0;
                    }
                    else {
                        sam_A = dpp->samples_A [m];
                        sam_B = dpp->samples_B [m];
                        k = (m + dpp->term) & (MAX_TERM - 1);
                    }

                    left2 = apply_weight (dpp->weight_A, sam_A) + left;
                    right2 = apply_weight (dpp->weight_B, sam_B) + right;

                    update_weight (dpp->weight_A, dpp->delta, sam_A, left);
                    update_weight (dpp->weight_B, dpp->delta, sam_B, right);

                    dpp->samples_A [k] = left = left2;
                    dpp->samples_B [k] = right = right2;
                }
                else if (dpp->term == -1) {
                    left2 = left + apply_weight (dpp->weight_A, dpp->samples_A [0]);
                    update_weight_clip (dpp->weight_A, dpp->delta, dpp->samples_A [0], left);
                    left = left2;
                    right2 = right + apply_weight (dpp->weight_B, left2);
                    update_weight_clip (dpp->weight_B, dpp->delta, left2, right);
                    dpp->samples_A [0] = right = right2;
                }
                else {
                    right2 = right + apply_weight (dpp->weight_B, dpp->samples_B [0]);
                    update_weight_clip (dpp->weight_B, dpp->delta, dpp->samples_B [0], right);
                    right = right2;

                    if (dpp->term == -3) {
                        right2 = dpp->samples_A [0];
                        dpp->samples_A [0] = right;
                    }

                    left2 = left + apply_weight (dpp->weight_A, right2);
                    update_weight_clip (dpp->weight_A, dpp->delta, right2, left);
                    dpp->samples_B [0] = left = left2;
                }
            }

            m = (m + 1) & (MAX_TERM - 1);

            if (!(flags & CROSS_DECORR)) {
                left_c = left + correction [0];
                right_c = right + correction [1];

                if (flags & JOINT_STEREO)
                    left_c += (right_c -= (left_c >> 1));
            }

            if (flags & JOINT_STEREO)
                left += (right -= (left >> 1));

            if (flags & HYBRID_SHAPE) {
                int shaping_weight;
                int32_t temp;

                correction [0] = left_c - left;
                shaping_weight = (wps->dc.shaping_acc [0] += wps->dc.shaping_delta [0]) >> 16;
                temp = -apply_weight (shaping_weight, wps->dc.error [0]);

                if ((flags & NEW_SHAPING) && shaping_weight < 0 && temp) {
                    if (temp == wps->dc.error [0])
                        temp = (temp < 0) ? temp + 1 : temp - 1;

                    wps->dc.error [0] = temp - correction [0];
                }
                else
                    wps->dc.error [0] = -correction [0];

                left = left_c - temp;
                correction [1] = right_c - right;
                shaping_weight = (wps->dc.shaping_acc [1] += wps->dc.shaping_delta [1]) >> 16;
                temp = -apply_weight (shaping_weight, wps->dc.error [1]);

                if ((flags & NEW_SHAPING) && shaping_weight < 0 && temp) {
                    if (temp == wps->dc.error [1])
                        temp = (temp < 0) ? temp + 1 : temp - 1;

                    wps->dc.error [1] = temp - correction [1];
                }
                else
                    wps->dc.error [1] = -correction [1];

                right = right_c - temp;
            }
            else {
                left = left_c;
                right = right_c;
            }

            if (labs (left) > mute_limit || labs (right) > mute_limit)
                break;

            crc += (crc << 3) + ((uint32_t) left << 1) + left + right;
            *bptr++ = left;
            *bptr++ = right;
        }
    else
        i = 0;  /* this line can't execute, but suppresses compiler warning */

get_word_eof:
    if (i != sample_count) {
        memset (buffer, 0, sample_count * (flags & MONO_FLAG ? 4 : 8));
        wps->mute_error = TRUE;
        i = sample_count;

        if (bs_is_open (&wps->wvxbits))
            bs_close_read (&wps->wvxbits);
    }

    if (m)
        for (tcount = wps->num_terms, dpp = wps->decorr_passes; tcount--; dpp++)
            if (dpp->term > 0 && dpp->term <= MAX_TERM) {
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

    fixup_samples (wps, buffer, i);

    if ((flags & FLOAT_DATA) && (wps->wpc->open_flags & OPEN_NORMALIZE))
        WavpackFloatNormalize (buffer, (flags & MONO_DATA) ? i : i * 2,
            127 - wps->float_norm_exp + wps->wpc->norm_offset);

    if (flags & FALSE_STEREO) {
        int32_t *dptr = buffer + i * 2;
        int32_t *sptr = buffer + i;
        int32_t c = i;

        while (c--) {
            *--dptr = *--sptr;
            *--dptr = *sptr;
        }
    }

    wps->sample_index += i;
    wps->crc = crc;

    // If we just finished this block, then it's time to check if the applicable checksums match. Like
    // other decoding errors, these are indicated by setting the mute_error flag. We also clear the
    // buffer to reduce the chances of noise bursts getting through.

    if (!wps->mute_error && wps->sample_index == GET_BLOCK_INDEX (wps->wphdr) + wps->wphdr.block_samples) {
        if (wps->crc != wps->wphdr.crc || (bs_is_open (&wps->wvxbits) && wps->crc_x != wps->crc_wvx)) {
            memset (buffer, 0, sample_count * (flags & MONO_FLAG ? 4 : 8));
            wps->mute_error = TRUE;
        }
    }

    return i;
}

// General function to perform mono decorrelation pass on specified buffer
// (although since this is the reverse function it might technically be called
// "correlation" instead). This version handles all sample resolutions and
// weight deltas. The dpp->samples_X[] data is returned normalized for term
// values 1-8.

static void decorr_mono_pass (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count)
{
    int32_t delta = dpp->delta, weight_A = dpp->weight_A;
    int32_t *bptr, *eptr = buffer + sample_count, sam_A;
    int m, k;

    switch (dpp->term) {

        case 17:
            for (bptr = buffer; bptr < eptr; bptr++) {
                sam_A = 2 * dpp->samples_A [0] - dpp->samples_A [1];
                dpp->samples_A [1] = dpp->samples_A [0];
                dpp->samples_A [0] = apply_weight (weight_A, sam_A) + bptr [0];
                update_weight (weight_A, delta, sam_A, bptr [0]);
                bptr [0] = dpp->samples_A [0];
            }

            break;

        case 18:
            for (bptr = buffer; bptr < eptr; bptr++) {
                sam_A = (3 * dpp->samples_A [0] - dpp->samples_A [1]) >> 1;
                dpp->samples_A [1] = dpp->samples_A [0];
                dpp->samples_A [0] = apply_weight (weight_A, sam_A) + bptr [0];
                update_weight (weight_A, delta, sam_A, bptr [0]);
                bptr [0] = dpp->samples_A [0];
            }

            break;

        default:
            for (m = 0, k = dpp->term & (MAX_TERM - 1), bptr = buffer; bptr < eptr; bptr++) {
                sam_A = dpp->samples_A [m];
                dpp->samples_A [k] = apply_weight (weight_A, sam_A) + bptr [0];
                update_weight (weight_A, delta, sam_A, bptr [0]);
                bptr [0] = dpp->samples_A [k];
                m = (m + 1) & (MAX_TERM - 1);
                k = (k + 1) & (MAX_TERM - 1);
            }

            if (m) {
                int32_t temp_samples [MAX_TERM];

                memcpy (temp_samples, dpp->samples_A, sizeof (dpp->samples_A));

                for (k = 0; k < MAX_TERM; k++, m++)
                    dpp->samples_A [k] = temp_samples [m & (MAX_TERM - 1)];
            }

            break;
    }

    dpp->weight_A = weight_A;
}

// General function to perform stereo decorrelation pass on specified buffer
// (although since this is the reverse function it might technically be called
// "correlation" instead). This version handles all sample resolutions and
// weight deltas. The dpp->samples_X[] data is *not* returned normalized for
// term values 1-8, so it should be normalized if it is going to be used to
// call this function again.

static void decorr_stereo_pass (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count)
{
    int32_t *bptr, *eptr = buffer + (sample_count * 2);
    int m, k;

    switch (dpp->term) {
        case 17:
            for (bptr = buffer; bptr < eptr; bptr += 2) {
                int32_t sam, tmp;

                sam = 2 * dpp->samples_A [0] - dpp->samples_A [1];
                dpp->samples_A [1] = dpp->samples_A [0];
                bptr [0] = dpp->samples_A [0] = apply_weight (dpp->weight_A, sam) + (tmp = bptr [0]);
                update_weight (dpp->weight_A, dpp->delta, sam, tmp);

                sam = 2 * dpp->samples_B [0] - dpp->samples_B [1];
                dpp->samples_B [1] = dpp->samples_B [0];
                bptr [1] = dpp->samples_B [0] = apply_weight (dpp->weight_B, sam) + (tmp = bptr [1]);
                update_weight (dpp->weight_B, dpp->delta, sam, tmp);
            }

            break;

        case 18:
            for (bptr = buffer; bptr < eptr; bptr += 2) {
                int32_t sam, tmp;

                sam = dpp->samples_A [0] + ((dpp->samples_A [0] - dpp->samples_A [1]) >> 1);
                dpp->samples_A [1] = dpp->samples_A [0];
                bptr [0] = dpp->samples_A [0] = apply_weight (dpp->weight_A, sam) + (tmp = bptr [0]);
                update_weight (dpp->weight_A, dpp->delta, sam, tmp);

                sam = dpp->samples_B [0] + ((dpp->samples_B [0] - dpp->samples_B [1]) >> 1);
                dpp->samples_B [1] = dpp->samples_B [0];
                bptr [1] = dpp->samples_B [0] = apply_weight (dpp->weight_B, sam) + (tmp = bptr [1]);
                update_weight (dpp->weight_B, dpp->delta, sam, tmp);
            }

            break;

        default:
            for (m = 0, k = dpp->term & (MAX_TERM - 1), bptr = buffer; bptr < eptr; bptr += 2) {
                int32_t sam;

                sam = dpp->samples_A [m];
                dpp->samples_A [k] = apply_weight (dpp->weight_A, sam) + bptr [0];
                update_weight (dpp->weight_A, dpp->delta, sam, bptr [0]);
                bptr [0] = dpp->samples_A [k];

                sam = dpp->samples_B [m];
                dpp->samples_B [k] = apply_weight (dpp->weight_B, sam) + bptr [1];
                update_weight (dpp->weight_B, dpp->delta, sam, bptr [1]);
                bptr [1] = dpp->samples_B [k];

                m = (m + 1) & (MAX_TERM - 1);
                k = (k + 1) & (MAX_TERM - 1);
            }

            break;

        case -1:
            for (bptr = buffer; bptr < eptr; bptr += 2) {
                int32_t sam;

                sam = bptr [0] + apply_weight (dpp->weight_A, dpp->samples_A [0]);
                update_weight_clip (dpp->weight_A, dpp->delta, dpp->samples_A [0], bptr [0]);
                bptr [0] = sam;
                dpp->samples_A [0] = bptr [1] + apply_weight (dpp->weight_B, sam);
                update_weight_clip (dpp->weight_B, dpp->delta, sam, bptr [1]);
                bptr [1] = dpp->samples_A [0];
            }

            break;

        case -2:
            for (bptr = buffer; bptr < eptr; bptr += 2) {
                int32_t sam;

                sam = bptr [1] + apply_weight (dpp->weight_B, dpp->samples_B [0]);
                update_weight_clip (dpp->weight_B, dpp->delta, dpp->samples_B [0], bptr [1]);
                bptr [1] = sam;
                dpp->samples_B [0] = bptr [0] + apply_weight (dpp->weight_A, sam);
                update_weight_clip (dpp->weight_A, dpp->delta, sam, bptr [0]);
                bptr [0] = dpp->samples_B [0];
            }

            break;

        case -3:
            for (bptr = buffer; bptr < eptr; bptr += 2) {
                int32_t sam_A, sam_B;

                sam_A = bptr [0] + apply_weight (dpp->weight_A, dpp->samples_A [0]);
                update_weight_clip (dpp->weight_A, dpp->delta, dpp->samples_A [0], bptr [0]);
                sam_B = bptr [1] + apply_weight (dpp->weight_B, dpp->samples_B [0]);
                update_weight_clip (dpp->weight_B, dpp->delta, dpp->samples_B [0], bptr [1]);
                bptr [0] = dpp->samples_B [0] = sam_A;
                bptr [1] = dpp->samples_A [0] = sam_B;
            }

            break;
    }
}

// This is a helper function for unpack_samples() that applies several final
// operations. First, if the data is 32-bit float data, then that conversion
// is done in the float.c module (whether lossy or lossless) and we return.
// Otherwise, if the extended integer data applies, then that operation is
// executed first. If the unpacked data is lossy (and not corrected) then
// it is clipped and shifted in a single operation. Otherwise, if it's
// lossless then the last step is to apply the final shift (if any).

static void fixup_samples (WavpackStream *wps, int32_t *buffer, uint32_t sample_count)
{
    uint32_t flags = wps->wphdr.flags;
    int lossy_flag = (flags & HYBRID_FLAG) && !wps->block2buff;
    int shift = (flags & SHIFT_MASK) >> SHIFT_LSB;

    if (flags & FLOAT_DATA) {
        float_values (wps, buffer, (flags & MONO_DATA) ? sample_count : sample_count * 2);
        return;
    }

    if (flags & INT32_DATA) {
        uint32_t count = (flags & MONO_DATA) ? sample_count : sample_count * 2;
        int sent_bits = wps->int32_sent_bits & 0x1f, zeros = wps->int32_zeros & 0x1f;
        int ones = wps->int32_ones & 0x1f, dups = wps->int32_dups & 0x1f;
        uint32_t data, mask = (1U << sent_bits) - 1;
        int32_t *dptr = buffer;

        if (bs_is_open (&wps->wvxbits)) {
            int max_width = wps->int32_max_width;
            uint32_t crc = wps->crc_x;

            while (count--) {
                if (sent_bits) {
                    if (max_width) {
                        int32_t pvalue = *dptr < 0 ? ~*dptr : *dptr;
                        int width = count_bits (pvalue) + sent_bits;
                        int bits_to_read = sent_bits;

                        if (width <= max_width || (bits_to_read -= width - max_width) > 0) {
                            getbits (&data, bits_to_read, &wps->wvxbits);
                            data &= (1U << bits_to_read) - 1;
                            *dptr = (((uint32_t) *dptr << bits_to_read) | data) << (sent_bits - bits_to_read);
                        }
                        else
                            *dptr = (uint32_t) *dptr << sent_bits;
                    }
                    else {
                        getbits (&data, sent_bits, &wps->wvxbits);
                        *dptr = ((uint32_t) *dptr << sent_bits) | (data & mask);
                    }
                }

                if (zeros)
                    *(uint32_t*)dptr <<= zeros;
                else if (ones)
                    *dptr = ((uint32_t)(*dptr + 1) << ones) - 1;
                else if (dups)
                    *dptr = ((uint32_t)(*dptr + (*dptr & 1)) << dups) - (*dptr & 1);

                crc = crc * 9 + (*dptr & 0xffff) * 3 + ((*dptr >> 16) & 0xffff);
                dptr++;
            }

            wps->crc_x = crc;
        }
        else if (!sent_bits && (zeros + ones + dups)) {
            while (lossy_flag && (flags & BYTES_STORED) == 3 && shift < 8) {
                if (zeros)
                    zeros--;
                else if (ones)
                    ones--;
                else if (dups)
                    dups--;
                else
                    break;

                shift++;
            }

            while (count--) {
                if (zeros)
                    *(uint32_t*)dptr <<= zeros;
                else if (ones)
                    *dptr = ((uint32_t)(*dptr + 1) << ones) - 1;
                else if (dups)
                    *dptr = ((uint32_t)(*dptr + (*dptr & 1)) << dups) - (*dptr & 1);

                dptr++;
            }
        }
        else
            shift += zeros + sent_bits + ones + dups;
    }

    shift &= 0x1f;

    if (lossy_flag) {
        int32_t min_value, max_value, min_shifted, max_shifted;

        switch (flags & BYTES_STORED) {
            case 0:
                min_shifted = (uint32_t)(min_value = -128 >> shift) << shift;
                max_shifted = (max_value = 127 >> shift) << shift;
                break;

            case 1:
                min_shifted = (uint32_t)(min_value = -32768 >> shift) << shift;
                max_shifted = (max_value = 32767 >> shift) << shift;
                break;

            case 2:
                min_shifted = (uint32_t)(min_value = -8388608 >> shift) << shift;
                max_shifted = (max_value = 8388607 >> shift) << shift;
                break;

            case 3: default:    /* "default" suppresses compiler warning */
                min_shifted = (uint32_t)(min_value = (int32_t) 0x80000000 >> shift) << shift;
                max_shifted = (max_value = (int32_t) 0x7fffffff >> shift) << shift;
                break;
        }

        if (!(flags & MONO_DATA))
            sample_count *= 2;

        while (sample_count--) {
            if (*buffer < min_value)
                *buffer++ = min_shifted;
            else if (*buffer > max_value)
                *buffer++ = max_shifted;
            else
                *(uint32_t*)buffer++ <<= shift;
        }
    }
    else if (shift) {
        if (!(flags & MONO_DATA))
            sample_count *= 2;

        while (sample_count--)
            *(uint32_t*)buffer++ <<= shift;
    }
}
