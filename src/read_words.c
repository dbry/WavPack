////////////////////////////////////////////////////////////////////////////
//                           **** WAVPACK ****                            //
//                  Hybrid Lossless Wavefile Compressor                   //
//                Copyright (c) 1998 - 2026 David Bryant.                 //
//                          All Rights Reserved.                          //
//      Distributed under the BSD Software License (see license.txt)      //
////////////////////////////////////////////////////////////////////////////

// read_words.c

// This module provides entropy word decoding functions using
// a variation on the Rice method.  This was introduced in version 3.93
// because it allows splitting the data into a "lossy" stream and a
// "correction" stream in a very efficient manner and is therefore ideal
// for the "hybrid" mode.  For 4.0, the efficiency of this method was
// significantly improved by moving away from the normal Rice restriction of
// using powers of two for the modulus divisions and now the method can be
// used for both hybrid and pure lossless encoding.

// Samples are divided by median probabilities at 5/7 (71.43%), 10/49 (20.41%),
// and 20/343 (5.83%). Each zone has 3.5 times fewer samples than the
// previous. Using standard Rice coding on this data would result in 1.4
// bits per sample average (not counting sign bit). However, there is a
// very simple encoding that is over 99% efficient with this data and
// results in about 1.22 bits per sample.

#include <stdlib.h>
#include <string.h>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

#include "wavpack_local.h"

#if defined (HAVE___BUILTIN_CTZ) || defined (_WIN64)
#define USE_CTZ_OPTIMIZATION    // use ctz intrinsic (or Windows equivalent) to count trailing ones
#elif defined(__WATCOMC__) && defined(__386__)
#define USE_CTZ_OPTIMIZATION
extern __inline uint32_t _bsf_watcom (uint32_t);
#pragma aux _bsf_watcom = \
  "bsf eax, eax" \
  parm [eax] nomemory \
  value [eax] \
  modify exact [eax] nomemory;
#else
#define USE_NEXT8_OPTIMIZATION  // optimization using a table to count trailing ones
#endif

#define USE_BITMASK_TABLES      // use tables instead of shifting for certain masking operations

///////////////////////////// local table storage ////////////////////////////

#ifdef USE_NEXT8_OPTIMIZATION
static const char ones_count_table [] = {
    0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,4,0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,5,
    0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,4,0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,6,
    0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,4,0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,5,
    0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,4,0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,7,
    0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,4,0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,5,
    0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,4,0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,6,
    0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,4,0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,5,
    0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,4,0,1,0,2,0,1,0,3,0,1,0,2,0,1,0,8
};
#endif

///////////////////////////// executable code ////////////////////////////////

static uint32_t __inline read_code (Bitstream *bs, uint32_t maxcode);

// Read the next word from the bitstream "wvbits" and return the value. This
// function can be used for hybrid or lossless streams, but since an
// optimized version is available for lossless this function would normally
// be used for hybrid only. If a hybrid lossless stream is being read then
// the "correction" offset is written at the specified pointer. A return value
// of WORD_EOF indicates that the end of the bitstream was reached (all 1s) or
// some other error occurred.

int32_t FASTCALL get_word (WavpackStream *wps, int chan, int32_t *correction)
{
    struct entropy_data *c = wps->w.c + chan;
    uint32_t ones_count, low, mid, high;
    int32_t value;
    int sign;

    if (!wps->wvbits.ptr)
        return WORD_EOF;

    if (correction)
        *correction = 0;

    if (!(wps->w.c [0].median [0] & ~1) && !wps->w.holding_zero && !wps->w.holding_one && !(wps->w.c [1].median [0] & ~1)) {
        uint32_t mask;
        int cbits;

        if (wps->w.zeros_acc) {
            if (--wps->w.zeros_acc) {
                c->slow_level -= (c->slow_level + SLO) >> SLS;
                return 0;
            }
        }
        else {
            for (cbits = 0; cbits < 33 && getbit (&wps->wvbits); ++cbits);

            if (cbits == 33)
                return WORD_EOF;

            if (cbits < 2)
                wps->w.zeros_acc = cbits;
            else {
                for (mask = 1, wps->w.zeros_acc = 0; --cbits; mask <<= 1)
                    if (getbit (&wps->wvbits))
                        wps->w.zeros_acc |= mask;

                wps->w.zeros_acc |= mask;
            }

            if (wps->w.zeros_acc) {
                c->slow_level -= (c->slow_level + SLO) >> SLS;
                CLEARA (wps->w.c [0].median);
                CLEARA (wps->w.c [1].median);
                return 0;
            }
        }
    }

    if (wps->w.holding_zero)
        ones_count = wps->w.holding_zero = 0;
    else {
#ifdef USE_CTZ_OPTIMIZATION
        while (wps->wvbits.bc < LIMIT_ONES) {
            if (++(wps->wvbits.ptr) == wps->wvbits.end)
                wps->wvbits.wrap (&wps->wvbits);

            wps->wvbits.sr |= *(wps->wvbits.ptr) << wps->wvbits.bc;
            wps->wvbits.bc += sizeof (*(wps->wvbits.ptr)) * 8;
        }

#ifdef _MSC_VER
        { unsigned long res; _BitScanForward (&res, (unsigned long)~wps->wvbits.sr); ones_count = (uint32_t) res; }
#elif defined(__WATCOMC__) && defined(__386__)
        ones_count = _bsf_watcom (~wps->wvbits.sr);
#else
        ones_count = __builtin_ctz (~wps->wvbits.sr);
#endif

        if (ones_count >= LIMIT_ONES) {
            wps->wvbits.bc -= ones_count;
            wps->wvbits.sr >>= ones_count;

            for (; ones_count < (LIMIT_ONES + 1) && getbit (&wps->wvbits); ++ones_count);

            if (ones_count == (LIMIT_ONES + 1))
                return WORD_EOF;

            if (ones_count == LIMIT_ONES) {
                uint32_t mask;
                int cbits;

                for (cbits = 0; cbits < 33 && getbit (&wps->wvbits); ++cbits);

                if (cbits == 33)
                    return WORD_EOF;

                if (cbits < 2)
                    ones_count = cbits;
                else {
                    for (mask = 1, ones_count = 0; --cbits; mask <<= 1)
                        if (getbit (&wps->wvbits))
                            ones_count |= mask;

                    ones_count |= mask;
                }

                ones_count += LIMIT_ONES;
            }
        }
        else {
            wps->wvbits.bc -= ones_count + 1;
            wps->wvbits.sr >>= ones_count + 1;
        }
#elif defined (USE_NEXT8_OPTIMIZATION)
        int next8;

        if (wps->wvbits.bc < 8) {
            if (++(wps->wvbits.ptr) == wps->wvbits.end)
                wps->wvbits.wrap (&wps->wvbits);

            next8 = (wps->wvbits.sr |= *(wps->wvbits.ptr) << wps->wvbits.bc) & 0xff;
            wps->wvbits.bc += sizeof (*(wps->wvbits.ptr)) * 8;
        }
        else
            next8 = wps->wvbits.sr & 0xff;

        if (next8 == 0xff) {
            wps->wvbits.bc -= 8;
            wps->wvbits.sr >>= 8;

            for (ones_count = 8; ones_count < (LIMIT_ONES + 1) && getbit (&wps->wvbits); ++ones_count);

            if (ones_count == (LIMIT_ONES + 1))
                return WORD_EOF;

            if (ones_count == LIMIT_ONES) {
                uint32_t mask;
                int cbits;

                for (cbits = 0; cbits < 33 && getbit (&wps->wvbits); ++cbits);

                if (cbits == 33)
                    return WORD_EOF;

                if (cbits < 2)
                    ones_count = cbits;
                else {
                    for (mask = 1, ones_count = 0; --cbits; mask <<= 1)
                        if (getbit (&wps->wvbits))
                            ones_count |= mask;

                    ones_count |= mask;
                }

                ones_count += LIMIT_ONES;
            }
        }
        else {
            wps->wvbits.bc -= (ones_count = ones_count_table [next8]) + 1;
            wps->wvbits.sr >>= ones_count + 1;
        }
#else
        for (ones_count = 0; ones_count < (LIMIT_ONES + 1) && getbit (&wps->wvbits); ++ones_count);

        if (ones_count >= LIMIT_ONES) {
            uint32_t mask;
            int cbits;

            if (ones_count == (LIMIT_ONES + 1))
                return WORD_EOF;

            for (cbits = 0; cbits < 33 && getbit (&wps->wvbits); ++cbits);

            if (cbits == 33)
                return WORD_EOF;

            if (cbits < 2)
                ones_count = cbits;
            else {
                for (mask = 1, ones_count = 0; --cbits; mask <<= 1)
                    if (getbit (&wps->wvbits))
                        ones_count |= mask;

                ones_count |= mask;
            }

            ones_count += LIMIT_ONES;
        }
#endif

        if (wps->w.holding_one) {
            wps->w.holding_one = ones_count & 1;
            ones_count = (ones_count >> 1) + 1;
        }
        else {
            wps->w.holding_one = ones_count & 1;
            ones_count >>= 1;
        }

        wps->w.holding_zero = ~wps->w.holding_one & 1;
    }

    if ((wps->wphdr.flags & HYBRID_FLAG) && !chan)
        update_error_limit_inline (wps, wps->w.c);

    if (ones_count == 0) {
        low = 0;
        high = GET_MED (0) - 1;
        DEC_MED0 ();
    }
    else {
        low = GET_MED (0);
        INC_MED0 ();

        if (ones_count == 1) {
            high = low + GET_MED (1) - 1;
            DEC_MED1 ();
        }
        else {
            low += GET_MED (1);
            INC_MED1 ();

            if (ones_count == 2) {
                high = low + GET_MED (2) - 1;
                DEC_MED2 ();
            }
            else {
                low += (ones_count - 2) * GET_MED (2);
                high = low + GET_MED (2) - 1;
                INC_MED2 ();
            }
        }
    }

    low &= 0x7fffffff;
    high &= 0x7fffffff;

    if (low > high)         // make sure high and low make sense
        high = low;

    mid = (high + low + 1) >> 1;

    if (!c->error_limit)
        mid = read_code (&wps->wvbits, high - low) + low;
    else while (high - low > c->error_limit) {
        if (getbit (&wps->wvbits))
            mid = (high + (low = mid) + 1) >> 1;
        else
            mid = ((high = mid - 1) + low + 1) >> 1;
    }

    sign = getbit (&wps->wvbits);

    if (bs_is_open (&wps->wvcbits) && c->error_limit) {
        value = read_code (&wps->wvcbits, high - low) + low;

        if (correction)
            *correction = sign ? (mid - value) : (value - mid);
    }

    if (wps->wphdr.flags & HYBRID_BITRATE) {
        c->slow_level -= (c->slow_level + SLO) >> SLS;
        c->slow_level += wp_log2_inline (mid);
    }

    return sign ? ~mid : mid;
}

// This is an optimized version of get_word() that is used for lossless only
// (error_limit == 0). Also, rather than obtaining a single sample, it can be
// used to obtain an entire buffer of either mono or stereo samples.
//
// For speed, the bitstream state (ptr, sr, bc), the entropy medians, and the
// holding/zeros state are copied into local variables for the duration of the
// call and written back at the end. Because the output buffer is int32_t, the
// compiler must otherwise assume that every store into it might modify the
// (uint32_t) bitstream and median fields inside the WavpackStream, forcing those
// to be stored and reloaded around every output sample. The decoding logic and
// the bitstream consumption are otherwise identical to the original version.

#ifdef BITSTREAM_SHORTS
typedef uint16_t bs_word_t;
#else
typedef unsigned char bs_word_t;
#endif

#define BS_WORD_BITS ((int) sizeof (bs_word_t) * 8)

// Advance to and return the next bitstream word using the local state. The wrap
// case (which for reading only occurs on a corrupt / exhausted stream) syncs the
// pointer back to the Bitstream structure and calls the normal wrap function.

#define L_NEXT_WORD() \
    ((++bs_ptr != bs_end) ? *bs_ptr : \
        (bs->ptr = bs_ptr, bs->wrap (bs), bs_ptr = bs->ptr, bs_end = bs->end, *bs_ptr))

// Local-state equivalent of the getbit() macro.

#define L_GETBIT() ( \
    (bs_bc ? (void) bs_bc-- : (void) (bs_sr = L_NEXT_WORD (), bs_bc = BS_WORD_BITS - 1)), \
    bs_bit = bs_sr & 1, bs_sr >>= 1, bs_bit)

// Local-state equivalent of read_code() (see below for description).

#define L_READ_CODE(code, maxcode) do {                                             \
    uint32_t rc_max = (maxcode);                                                    \
                                                                                    \
    if (rc_max < 2)                                                                 \
        (code) = rc_max ? L_GETBIT () : 0;                                          \
    else {                                                                          \
        int rc_bits = count_bits (rc_max);                                          \
        uint32_t rc_extras = bitset [rc_bits] - rc_max - 1;                         \
        unsigned long rc_sr = bs_sr;                                                \
                                                                                    \
        while (bs_bc < rc_bits) {                                                   \
            rc_sr |= (unsigned long) L_NEXT_WORD () << bs_bc;                       \
            bs_bc += BS_WORD_BITS;                                                  \
        }                                                                           \
                                                                                    \
        if (((code) = rc_sr & bitmask [rc_bits - 1]) >= rc_extras)                  \
            (code) = ((code) << 1) - rc_extras + ((rc_sr >> (rc_bits - 1)) & 1);    \
        else                                                                        \
            rc_bits--;                                                              \
                                                                                    \
        if (sizeof (rc_sr) < 8 && bs_bc > (int) sizeof (rc_sr) * 8) {               \
            bs_bc -= rc_bits;                                                       \
            bs_sr = *bs_ptr >> (BS_WORD_BITS - bs_bc);                              \
        }                                                                           \
        else {                                                                      \
            bs_bc -= rc_bits;                                                       \
            bs_sr = (uint32_t) (rc_sr >> rc_bits);                                  \
        }                                                                           \
    }                                                                               \
} while (0)

// On 64-bit little-endian platforms we use a different method of reading the
// bitstream. Instead of a 32-bit shift register that is refilled a word at a time
// with a branch for every refill, a 64-bit bit buffer is used which is refilled
// (without branching) at the top of every sample. This is the "variant 4" refill
// described by Fabian Giesen ("Reading bits in far too many ways"):
//
//    bitbuf |= load64 (bitptr) << bitcount;
//    bitptr += (63 - bitcount) >> 3;       (here bitptr is a byte index, bitidx)
//    bitcount |= 56;
//
// This leaves at least 56 valid bits, which is enough for the unary prefix (17 bits
// max, before an escape), the code (28 bits max) and the sign bit of any sample, so
// only escapes and zero-run codes need to refill again. The important property is
// that the address for the load comes from the previous refill, so the load is not
// on the serial dependency chain from one sample to the next; only a shift and OR
// are. Note that bits above bitcount in bitbuf are either zero or the correct bits
// from the stream, so the OR is harmless when bytes are loaded more than once.
//
// The unaligned 64-bit load is done with memcpy(), which compilers turn into a single
// instruction on these platforms. Near the end of the buffer the load is assembled
// from the remaining bytes and zero-filled, so there are never any reads past the end
// of the bitstream. With valid streams the result is identical; with corrupt streams
// the decoded data can differ from the version below (both are garbage), but
// bs->error is still set if the bitstream is overrun.
//
// Defining NO_BITBUF64 forces the version below to be used for testing.

#if defined(BITSTREAM_SHORTS) && !defined(NO_BITBUF64) && \
    (defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER)) && \
    (defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64) || \
    (defined(__SIZEOF_POINTER__) && __SIZEOF_POINTER__ == 8))

#ifdef _MSC_VER
static __inline uint32_t ctz64 (uint64_t x) { unsigned long res; _BitScanForward64 (&res, x); return (uint32_t) res; }
#else
#define ctz64(x) ((uint32_t) __builtin_ctzll (x))
#endif

// load 8 bytes (little-endian) for the refill, zero-filled past the end of the buffer

static uint64_t load64_tail (const unsigned char *buf, uint32_t nbytes, uint32_t index)
{
    uint64_t value = 0;

    if (index < nbytes)
        memcpy (&value, buf + index, nbytes - index);   // little-endian only!

    return value;
}

// All the decoder state lives in this local structure while get_words_lossless() runs.
// It is never accessed through any pointer that escapes, so after inlining the compiler
// can keep all of it (including all six medians) in registers. The holding_one and
// holding_zero flags (which can never both be set) are combined into a single value,
// and like zeros_acc this is common to both channels.

#define HOLDING_ONE     1
#define HOLDING_ZERO    2

typedef struct {
    const unsigned char *buf;
    uint64_t bitbuf;
    uint32_t bitidx, nbytes;
    int bitcount;
    uint32_t holding, zeros_acc;
    uint32_t median [2] [3];
} LosslessState;

#define REFILL() do {                                                           \
    uint64_t load_tmp;                                                          \
                                                                                \
    if (s->bitidx + 8 <= s->nbytes)                                             \
        memcpy (&load_tmp, s->buf + s->bitidx, 8);                              \
    else                                                                        \
        load_tmp = load64_tail (s->buf, s->nbytes, s->bitidx);                  \
                                                                                \
    s->bitbuf |= load_tmp << s->bitcount;                                       \
    s->bitidx += (63 - s->bitcount) >> 3;                                       \
    s->bitcount |= 56;                                                          \
} while (0)

#define CONSUME(n) do { s->bitbuf >>= (n); s->bitcount -= (n); } while (0)

// Decode the "Elias-style" value used for zero runs and the ones-count escape: a
// unary count of ones (cbits) terminated by a zero followed by (cbits - 1) bits of
// mantissa with an implied MSB. The EOF case (33 ones) returns -1 from the caller.
// On entry there must be at least 34 bits in the buffer.

#define READ_ELIAS(result) do {                                                 \
    uint32_t ecbits = ctz64 (~s->bitbuf | ((uint64_t) 1 << 33));                \
                                                                                \
    if (ecbits == 33) {                                                         \
        CONSUME (33);                                                           \
        return -1;                                                              \
    }                                                                           \
                                                                                \
    CONSUME (ecbits + 1);                                                       \
                                                                                \
    if (ecbits < 2)                                                             \
        (result) = ecbits;                                                      \
    else {                                                                      \
        REFILL ();                                                              \
        (result) = ((uint32_t) s->bitbuf & ((1U << (ecbits - 1)) - 1)) |        \
            (1U << (ecbits - 1));                                               \
        CONSUME (ecbits - 1);                                                   \
    }                                                                           \
} while (0)

// Decode a single sample of channel chan and store it at *out. Returns 0 for success or -1
// for EOF / corrupt data. This is always inlined, and is called with constant chan and lossy
// for each call site. With lossy set this is the equivalent of get_word() for hybrid lossy
// data without a correction file (error limits, the bisection when the error limit is not
// zero, and the slow_level updates); otherwise it's the lossless version (error_limit == 0).

ALWAYS_INLINE int decode_sample (LosslessState *s, WavpackStream *wps, const int chan, int32_t *out, const int lossy)
{
    uint32_t *med = s->median [chan], ones_count, low, code, hz_mask, used;
    struct entropy_data *c = wps->w.c + chan;

    REFILL ();

    // the check for "both median [0] < 2, and not holding" combined into a single branch

    if (!(((s->median [0] [0] | s->median [1] [0]) >> 1) | s->holding)) {
        if (s->zeros_acc) {
            if (--s->zeros_acc) {
                if (lossy)
                    c->slow_level -= (c->slow_level + SLO) >> SLS;

                *out = 0;
                return 0;
            }
        }
        else {
            READ_ELIAS (s->zeros_acc);

            if (s->zeros_acc) {
                if (lossy)
                    c->slow_level -= (c->slow_level + SLO) >> SLS;

                s->median [0] [0] = s->median [0] [1] = s->median [0] [2] = 0;
                s->median [1] [0] = s->median [1] [1] = s->median [1] [2] = 0;
                *out = 0;
                return 0;
            }

            REFILL ();
        }
    }

    // If the previous unary code was even (holding zero), this sample has an implied
    // ones count of zero and no unary code bits of its own. Rather than branching on that
    // (which is very unpredictable), we count the ones anyway and then use hz_mask to
    // discard the result with no bits consumed. The count is limited to LIMIT_ONES + 1
    // (the EOF case).

    hz_mask = 0 - (s->holding >> 1);
    ones_count = ctz64 (~s->bitbuf | ((uint64_t) 1 << (LIMIT_ONES + 1)));

    if (ones_count >= LIMIT_ONES && !hz_mask) {
        CONSUME (LIMIT_ONES + 1);       // 16 ones, plus either a 17th (EOF) or the terminating zero

        if (ones_count > LIMIT_ONES)
            return -1;

        READ_ELIAS (ones_count);
        ones_count += LIMIT_ONES;
        REFILL ();
        used = 0;
    }
    else {
        used = (ones_count + 1) & ~hz_mask;
        ones_count &= ~hz_mask;
    }

    // An odd unary code means "holding one", an even code means "holding zero". In the
    // holding zero case ones_count is zero here and holding is simply cleared.

    low = s->holding & HOLDING_ONE;
    s->holding = (HOLDING_ZERO - (ones_count & 1)) & ~hz_mask;
    ones_count = (ones_count >> 1) + low;

    if (lossy && !chan)     // (only ever called for hybrid data, and before channel 0 as in get_word())
        update_error_limit_inline (wps, wps->w.c);

    // determine the base value (low) and the maximum code value (code) for the code to read

#define MGET(n)  ((med [n] >> 4) + 1)
#define MINC(n,div) (med [n] += ((med [n] + (div)) / (div)) * 5)
#define MDEC(n,div) (med [n] -= ((med [n] + ((div)-2)) / (div)) * 2)

    if (ones_count == 0) {
        low = 0;
        code = MGET (0) - 1;
        MDEC (0, DIV0);
    }
    else {
        low = MGET (0);
        MINC (0, DIV0);

        if (ones_count == 1) {
            code = MGET (1) - 1;
            MDEC (1, DIV1);
        }
        else {
            low += MGET (1);
            MINC (1, DIV1);

            if (ones_count == 2) {
                code = MGET (2) - 1;
                MDEC (2, DIV2);
            }
            else {
                low += (ones_count - 2) * MGET (2);
                code = MGET (2) - 1;
                MINC (2, DIV2);
            }
        }
    }

#undef MGET
#undef MINC
#undef MDEC

    // For lossy data, low and high are masked as in get_word(). With an error limit, the value
    // is narrowed down by bisection (one bit per step) until the range is within the limit, and
    // mid is the result; without one, the code is read exactly as for lossless (below).

    if (lossy) {
        uint32_t high = (low + code) & 0x7fffffff;

        low &= 0x7fffffff;

        if (low > high)
            high = low;

        if (c->error_limit) {
            uint32_t mid = (high + low + 1) >> 1;

            CONSUME (used);     // at most 17 bits, leaving at least 39 (the bisection takes at most 30)

            while (high - low > c->error_limit) {
                if (s->bitbuf & 1)
                    mid = (high + (low = mid) + 1) >> 1;
                else
                    mid = ((high = mid - 1) + low + 1) >> 1;

                CONSUME (1);
            }

            *out = (s->bitbuf & 1) ? ~mid : mid;
            CONSUME (1);

            if (wps->wphdr.flags & HYBRID_BITRATE) {
                c->slow_level -= (c->slow_level + SLO) >> SLS;
                c->slow_level += wp_log2_inline (mid);
            }

            return 0;
        }

        code = high - low;
    }

    // Read the code (equivalent to read_code(), see below) and the sign bit, both from the
    // bits remaining in the buffer. With "bits" being the number of bits required to
    // represent maxcode, read_code() reads (bits - 1) bits and then, if that value is >=
    // extras, one more bit. Using (maxcode | 1) to calculate "bits" makes this work for
    // maxcode == 0 and maxcode == 1 also (which are special cases in read_code()): for 0,
    // extras is 1 and nothing is read; for 1, extras is 0 and a single bit is read. Note
    // that "bits" can never exceed 28 here because the maxcode values come from medians
    // shifted right by 4 bits, so there are always enough bits remaining in the buffer.
    // Also, because code < (1 << bits), extras = ((1 << bits) - 1) - code is simply
    // ((1 << bits) - 1) ^ code.

    {
        uint64_t w = s->bitbuf >> used;
        int nb = count_bits (code | 1) - 1;
        uint32_t mask = ((uint32_t) 1 << nb) - 1, extras = ((mask << 1) | 1) ^ code, take;
        uint64_t t = w >> nb;

        code = (uint32_t) w & mask;
        take = code >= extras;
        code += (code - extras + ((uint32_t) t & 1)) & (0 - take);
        low += code;
        *out = low ^ (0 - ((uint32_t) (t >> take) & 1));
        used += nb + take + 1;
        CONSUME (used);
    }

    if (lossy && (wps->wphdr.flags & HYBRID_BITRATE)) {
        c->slow_level -= (c->slow_level + SLO) >> SLS;
        c->slow_level += wp_log2_inline (low);
    }

    return 0;
}

// The common part of get_words_lossless() and get_words_lossy(), with lossy constant.

ALWAYS_INLINE int32_t get_words (WavpackStream *wps, int32_t *buffer, int32_t nsamples, const int lossy)
{
    Bitstream *bs = &wps->wvbits;
    LosslessState state, *s = &state;
    int32_t csamples;
    uint32_t pos, nbits;
    int i;

    if (nsamples && !bs->ptr) {
        memset (buffer, 0, (wps->wphdr.flags & MONO_DATA) ? nsamples * 4 : nsamples * 8);
        return nsamples;
    }

    // copy state into the local structure (written back below)

    for (i = 0; i < 3; ++i) {
        s->median [0] [i] = wps->w.c [0].median [i];
        s->median [1] [i] = wps->w.c [1].median [i];
    }

    s->holding = wps->w.holding_one ? HOLDING_ONE : wps->w.holding_zero ? HOLDING_ZERO : 0;
    s->zeros_acc = wps->w.zeros_acc;

    // Convert the bitstream state (last word read, bits remaining in sr) into a bit
    // position, and then initialize the bit buffer from that position. The invariant
    // maintained is that (bit position + bitcount) == bitidx * 8.

    s->buf = (const unsigned char *) bs->buf;
    s->nbytes = (uint32_t) ((const unsigned char *) bs->end - s->buf);
    nbits = s->nbytes * 8;
    pos = (uint32_t) (bs->ptr + 1 - bs->buf) * BS_WORD_BITS - bs->bc;
    s->bitidx = pos >> 3;
    s->bitbuf = 0;
    s->bitcount = 0;
    REFILL ();                              // load starting at byte containing pos
    s->bitbuf >>= pos & 7;                  // then discard bits before pos (invariant holds)
    s->bitcount -= pos & 7;

    // For stereo the samples are decoded in left/right pairs so that each channel's
    // medians are fixed at each call site. On an error, csamples is left as the index
    // of the sample that failed (as in the original version).

    if (wps->wphdr.flags & MONO_DATA) {
        for (csamples = 0; csamples < nsamples; ++csamples)
            if (decode_sample (s, wps, 0, buffer + csamples, lossy))
                break;
    }
    else {
        nsamples *= 2;

        for (csamples = 0; csamples < nsamples; csamples += 2) {
            if (decode_sample (s, wps, 0, buffer + csamples, lossy))
                break;

            if (decode_sample (s, wps, 1, buffer + csamples + 1, lossy)) {
                csamples++;
                break;
            }
        }

        csamples /= 2;
    }

    // convert the bit buffer state back into a bit position and then into the normal
    // bitstream state (last word read, bits remaining in sr)

    pos = s->bitidx * 8 - s->bitcount;

    if (pos > nbits) {
        pos = nbits;
        bs->error = 1;
    }

    if (pos & (BS_WORD_BITS - 1)) {
        bs->ptr = bs->buf + (pos / BS_WORD_BITS);
        bs->bc = BS_WORD_BITS - (pos & (BS_WORD_BITS - 1));
        bs->sr = *bs->ptr >> (pos & (BS_WORD_BITS - 1));
    }
    else {
        bs->ptr = bs->buf + (pos / BS_WORD_BITS) - 1;
        bs->bc = bs->sr = 0;
    }

    // write state back

    for (i = 0; i < 3; ++i) {
        wps->w.c [0].median [i] = s->median [0] [i];
        wps->w.c [1].median [i] = s->median [1] [i];
    }

    wps->w.holding_one = s->holding & HOLDING_ONE;
    wps->w.holding_zero = (s->holding & HOLDING_ZERO) >> 1;
    wps->w.zeros_acc = s->zeros_acc;

    return csamples;
}

int32_t get_words_lossless (WavpackStream *wps, int32_t *buffer, int32_t nsamples)
{
    return get_words (wps, buffer, nsamples, 0);
}

// The same for hybrid lossy data (only when there's no correction data; any correction bits
// are not read). The noinline keeps the lossless and lossy versions from being merged by the
// compiler (the lossless code is then the same as without lossy support).

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
int32_t get_words_lossy (WavpackStream *wps, int32_t *buffer, int32_t nsamples)
{
    return get_words (wps, buffer, nsamples, 1);
}

#else

// Without the 64-bit bit buffer, lossy data (hybrid without correction data) is decoded here.
// This does what get_word () does for each sample (in the same order, so it's easy to compare),
// but with the state in locals like get_words_lossless () below, and without the correction.

int32_t get_words_lossy (WavpackStream *wps, int32_t *buffer, int32_t nsamples)
{
    Bitstream *bs = &wps->wvbits;
    struct entropy_data lc [2], *c = lc;
    uint32_t ones_count, low, mid, high;
    uint32_t holding_one, zeros_acc, bs_sr, bs_bit;
    int holding_zero, bs_bc, chan_mask, chan;
    bs_word_t *bs_ptr, *bs_end;
    int32_t csamples;
#ifdef USE_NEXT8_OPTIMIZATION
    int32_t next8;
#endif

    if (!bs->ptr)
        return 0;

    // for stereo, the channel (entropy_data index) alternates with the sample index

    if (wps->wphdr.flags & MONO_DATA)
        chan_mask = 0;
    else {
        chan_mask = 1;
        nsamples *= 2;
    }

    // copy state into locals (written back below)

    lc [0] = wps->w.c [0];
    lc [1] = wps->w.c [1];
    holding_one = wps->w.holding_one;
    holding_zero = wps->w.holding_zero;
    zeros_acc = wps->w.zeros_acc;
    bs_ptr = bs->ptr;
    bs_end = bs->end;
    bs_sr = bs->sr;
    bs_bc = bs->bc;

    for (csamples = 0; csamples < nsamples; ++csamples) {
        c = lc + (chan = csamples & chan_mask);

        if (!(lc [0].median [0] & ~1) && !holding_zero && !holding_one && !(lc [1].median [0] & ~1)) {
            uint32_t mask;
            int cbits;

            if (zeros_acc) {
                if (--zeros_acc) {
                    c->slow_level -= (c->slow_level + SLO) >> SLS;
                    buffer [csamples] = 0;
                    continue;
                }
            }
            else {
                for (cbits = 0; cbits < 33 && L_GETBIT (); ++cbits);

                if (cbits == 33)
                    break;

                if (cbits < 2)
                    zeros_acc = cbits;
                else {
                    for (mask = 1, zeros_acc = 0; --cbits; mask <<= 1)
                        if (L_GETBIT ())
                            zeros_acc |= mask;

                    zeros_acc |= mask;
                }

                if (zeros_acc) {
                    c->slow_level -= (c->slow_level + SLO) >> SLS;
                    CLEARA (lc [0].median);
                    CLEARA (lc [1].median);
                    buffer [csamples] = 0;
                    continue;
                }
            }
        }

        if (holding_zero)
            ones_count = holding_zero = 0;
        else {
#ifdef USE_CTZ_OPTIMIZATION
            while (bs_bc < LIMIT_ONES) {
                bs_sr |= (uint32_t) L_NEXT_WORD () << bs_bc;
                bs_bc += BS_WORD_BITS;
            }

#ifdef _MSC_VER
            { unsigned long res; _BitScanForward (&res, (unsigned long)~bs_sr); ones_count = (uint32_t) res; }
#elif defined(__WATCOMC__) && defined(__386__)
            ones_count = _bsf_watcom (~bs_sr);
#else
            ones_count = __builtin_ctz (~bs_sr);
#endif

            if (ones_count >= LIMIT_ONES) {
                bs_bc -= ones_count;
                bs_sr >>= ones_count;

                for (; ones_count < (LIMIT_ONES + 1) && L_GETBIT (); ++ones_count);

                if (ones_count == (LIMIT_ONES + 1))
                    break;

                if (ones_count == LIMIT_ONES) {
                    uint32_t mask;
                    int cbits;

                    for (cbits = 0; cbits < 33 && L_GETBIT (); ++cbits);

                    if (cbits == 33)
                        break;

                    if (cbits < 2)
                        ones_count = cbits;
                    else {
                        for (mask = 1, ones_count = 0; --cbits; mask <<= 1)
                            if (L_GETBIT ())
                                ones_count |= mask;

                        ones_count |= mask;
                    }

                    ones_count += LIMIT_ONES;
                }
            }
            else {
                bs_bc -= ones_count + 1;
                bs_sr >>= ones_count + 1;
            }
#elif defined (USE_NEXT8_OPTIMIZATION)
            if (bs_bc < 8) {
                bs_sr |= (uint32_t) L_NEXT_WORD () << bs_bc;
                bs_bc += BS_WORD_BITS;
            }

            next8 = bs_sr & 0xff;

            if (next8 == 0xff) {
                bs_bc -= 8;
                bs_sr >>= 8;

                for (ones_count = 8; ones_count < (LIMIT_ONES + 1) && L_GETBIT (); ++ones_count);

                if (ones_count == (LIMIT_ONES + 1))
                    break;

                if (ones_count == LIMIT_ONES) {
                    uint32_t mask;
                    int cbits;

                    for (cbits = 0; cbits < 33 && L_GETBIT (); ++cbits);

                    if (cbits == 33)
                        break;

                    if (cbits < 2)
                        ones_count = cbits;
                    else {
                        for (mask = 1, ones_count = 0; --cbits; mask <<= 1)
                            if (L_GETBIT ())
                                ones_count |= mask;

                        ones_count |= mask;
                    }

                    ones_count += LIMIT_ONES;
                }
            }
            else {
                bs_bc -= (ones_count = ones_count_table [next8]) + 1;
                bs_sr >>= ones_count + 1;
            }
#else
            for (ones_count = 0; ones_count < (LIMIT_ONES + 1) && L_GETBIT (); ++ones_count);

            if (ones_count >= LIMIT_ONES) {
                uint32_t mask;
                int cbits;

                if (ones_count == (LIMIT_ONES + 1))
                    break;

                for (cbits = 0; cbits < 33 && L_GETBIT (); ++cbits);

                if (cbits == 33)
                    break;

                if (cbits < 2)
                    ones_count = cbits;
                else {
                    for (mask = 1, ones_count = 0; --cbits; mask <<= 1)
                        if (L_GETBIT ())
                            ones_count |= mask;

                    ones_count |= mask;
                }

                ones_count += LIMIT_ONES;
            }
#endif

            low = holding_one;
            holding_one = ones_count & 1;
            holding_zero = ~ones_count & 1;
            ones_count = (ones_count >> 1) + low;
        }

        if (!chan)
            update_error_limit_inline (wps, lc);

        if (ones_count == 0) {
            low = 0;
            high = GET_MED (0) - 1;
            DEC_MED0 ();
        }
        else {
            low = GET_MED (0);
            INC_MED0 ();

            if (ones_count == 1) {
                high = low + GET_MED (1) - 1;
                DEC_MED1 ();
            }
            else {
                low += GET_MED (1);
                INC_MED1 ();

                if (ones_count == 2) {
                    high = low + GET_MED (2) - 1;
                    DEC_MED2 ();
                }
                else {
                    low += (ones_count - 2) * GET_MED (2);
                    high = low + GET_MED (2) - 1;
                    INC_MED2 ();
                }
            }
        }

        low &= 0x7fffffff;
        high &= 0x7fffffff;

        if (low > high)         // make sure high and low make sense
            high = low;

        mid = (high + low + 1) >> 1;

        if (!c->error_limit) {
            L_READ_CODE (mid, high - low);
            mid += low;
        }
        else while (high - low > c->error_limit) {
            if (L_GETBIT ())
                mid = (high + (low = mid) + 1) >> 1;
            else
                mid = ((high = mid - 1) + low + 1) >> 1;
        }

        buffer [csamples] = L_GETBIT () ? ~mid : mid;

        if (wps->wphdr.flags & HYBRID_BITRATE) {
            c->slow_level -= (c->slow_level + SLO) >> SLS;
            c->slow_level += wp_log2_inline (mid);
        }
    }

    // write state back

    bs->ptr = bs_ptr;
    bs->sr = bs_sr;
    bs->bc = bs_bc;
    wps->w.c [0] = lc [0];
    wps->w.c [1] = lc [1];
    wps->w.holding_one = holding_one;
    wps->w.holding_zero = holding_zero;
    wps->w.zeros_acc = zeros_acc;

    return chan_mask ? (csamples / 2) : csamples;
}

int32_t get_words_lossless (WavpackStream *wps, int32_t *buffer, int32_t nsamples)
{
    Bitstream *bs = &wps->wvbits;
    struct entropy_data lc [2], *c = lc;
    uint32_t ones_count, low, high, code;
    uint32_t holding_one, zeros_acc, bs_sr, bs_bit;
    int holding_zero, bs_bc, chan_mask;
    bs_word_t *bs_ptr, *bs_end;
    int32_t csamples;
#ifdef USE_NEXT8_OPTIMIZATION
    int32_t next8;
#endif

    if (nsamples && !bs->ptr) {
        memset (buffer, 0, (wps->wphdr.flags & MONO_DATA) ? nsamples * 4 : nsamples * 8);
        return nsamples;
    }

    // for stereo, the channel (entropy_data index) alternates with the sample index

    if (wps->wphdr.flags & MONO_DATA)
        chan_mask = 0;
    else {
        chan_mask = 1;
        nsamples *= 2;
    }

    // copy state into locals (written back below)

    lc [0] = wps->w.c [0];
    lc [1] = wps->w.c [1];
    holding_one = wps->w.holding_one;
    holding_zero = wps->w.holding_zero;
    zeros_acc = wps->w.zeros_acc;
    bs_ptr = bs->ptr;
    bs_end = bs->end;
    bs_sr = bs->sr;
    bs_bc = bs->bc;

    for (csamples = 0; csamples < nsamples; ++csamples) {
        c = lc + (csamples & chan_mask);

        if (holding_zero) {
            holding_zero = 0;
            L_READ_CODE (low, GET_MED (0) - 1);
            DEC_MED0 ();
            buffer [csamples] = L_GETBIT () ? ~low : low;

            if (++csamples == nsamples)
                break;

            c = lc + (csamples & chan_mask);
        }

        if (lc [0].median [0] < 2 && !holding_one && lc [1].median [0] < 2) {
            uint32_t mask;
            int cbits;

            if (zeros_acc) {
                if (--zeros_acc) {
                    buffer [csamples] = 0;
                    continue;
                }
            }
            else {
                for (cbits = 0; cbits < 33 && L_GETBIT (); ++cbits);

                if (cbits == 33)
                    break;

                if (cbits < 2)
                    zeros_acc = cbits;
                else {
                    for (mask = 1, zeros_acc = 0; --cbits; mask <<= 1)
                        if (L_GETBIT ())
                            zeros_acc |= mask;

                    zeros_acc |= mask;
                }

                if (zeros_acc) {
                    CLEARA (lc [0].median);
                    CLEARA (lc [1].median);
                    buffer [csamples] = 0;
                    continue;
                }
            }
        }

#ifdef USE_CTZ_OPTIMIZATION
        while (bs_bc < LIMIT_ONES) {
            bs_sr |= (uint32_t) L_NEXT_WORD () << bs_bc;
            bs_bc += BS_WORD_BITS;
        }

#ifdef _MSC_VER
        { unsigned long res; _BitScanForward (&res, (unsigned long)~bs_sr); ones_count = (uint32_t) res; }
#elif defined(__WATCOMC__) && defined(__386__)
        ones_count = _bsf_watcom (~bs_sr);
#else
        ones_count = __builtin_ctz (~bs_sr);
#endif

        if (ones_count >= LIMIT_ONES) {
            bs_bc -= ones_count;
            bs_sr >>= ones_count;

            for (; ones_count < (LIMIT_ONES + 1) && L_GETBIT (); ++ones_count);

            if (ones_count == (LIMIT_ONES + 1))
                break;

            if (ones_count == LIMIT_ONES) {
                uint32_t mask;
                int cbits;

                for (cbits = 0; cbits < 33 && L_GETBIT (); ++cbits);

                if (cbits == 33)
                    break;

                if (cbits < 2)
                    ones_count = cbits;
                else {
                    for (mask = 1, ones_count = 0; --cbits; mask <<= 1)
                        if (L_GETBIT ())
                            ones_count |= mask;

                    ones_count |= mask;
                }

                ones_count += LIMIT_ONES;
            }
        }
        else {
            bs_bc -= ones_count + 1;
            bs_sr >>= ones_count + 1;
        }
#elif defined (USE_NEXT8_OPTIMIZATION)
        if (bs_bc < 8) {
            bs_sr |= (uint32_t) L_NEXT_WORD () << bs_bc;
            bs_bc += BS_WORD_BITS;
        }

        next8 = bs_sr & 0xff;

        if (next8 == 0xff) {
            bs_bc -= 8;
            bs_sr >>= 8;

            for (ones_count = 8; ones_count < (LIMIT_ONES + 1) && L_GETBIT (); ++ones_count);

            if (ones_count == (LIMIT_ONES + 1))
                break;

            if (ones_count == LIMIT_ONES) {
                uint32_t mask;
                int cbits;

                for (cbits = 0; cbits < 33 && L_GETBIT (); ++cbits);

                if (cbits == 33)
                    break;

                if (cbits < 2)
                    ones_count = cbits;
                else {
                    for (mask = 1, ones_count = 0; --cbits; mask <<= 1)
                        if (L_GETBIT ())
                            ones_count |= mask;

                    ones_count |= mask;
                }

                ones_count += LIMIT_ONES;
            }
        }
        else {
            bs_bc -= (ones_count = ones_count_table [next8]) + 1;
            bs_sr >>= ones_count + 1;
        }
#else
        for (ones_count = 0; ones_count < (LIMIT_ONES + 1) && L_GETBIT (); ++ones_count);

        if (ones_count >= LIMIT_ONES) {
            uint32_t mask;
            int cbits;

            if (ones_count == (LIMIT_ONES + 1))
                break;

            for (cbits = 0; cbits < 33 && L_GETBIT (); ++cbits);

            if (cbits == 33)
                break;

            if (cbits < 2)
                ones_count = cbits;
            else {
                for (mask = 1, ones_count = 0; --cbits; mask <<= 1)
                    if (L_GETBIT ())
                        ones_count |= mask;

                ones_count |= mask;
            }

            ones_count += LIMIT_ONES;
        }
#endif

        low = holding_one;
        holding_one = ones_count & 1;
        holding_zero = ~ones_count & 1;
        ones_count = (ones_count >> 1) + low;

        if (ones_count == 0) {
            low = 0;
            high = GET_MED (0) - 1;
            DEC_MED0 ();
        }
        else {
            low = GET_MED (0);
            INC_MED0 ();

            if (ones_count == 1) {
                high = low + GET_MED (1) - 1;
                DEC_MED1 ();
            }
            else {
                low += GET_MED (1);
                INC_MED1 ();

                if (ones_count == 2) {
                    high = low + GET_MED (2) - 1;
                    DEC_MED2 ();
                }
                else {
                    low += (ones_count - 2) * GET_MED (2);
                    high = low + GET_MED (2) - 1;
                    INC_MED2 ();
                }
            }
        }

        L_READ_CODE (code, high - low);
        low += code;
        buffer [csamples] = L_GETBIT () ? ~low : low;
    }

    // write state back

    bs->ptr = bs_ptr;
    bs->sr = bs_sr;
    bs->bc = bs_bc;
    wps->w.c [0] = lc [0];
    wps->w.c [1] = lc [1];
    wps->w.holding_one = holding_one;
    wps->w.holding_zero = holding_zero;
    wps->w.zeros_acc = zeros_acc;

    return chan_mask ? (csamples / 2) : csamples;
}

#endif

// Read a single unsigned value from the specified bitstream with a value
// from 0 to maxcode. If there are exactly a power of two number of possible
// codes then this will read a fixed number of bits; otherwise it reads the
// minimum number of bits and then determines whether another bit is needed
// to define the code.

static uint32_t __inline read_code (Bitstream *bs, uint32_t maxcode)
{
    unsigned long local_sr;
    uint32_t extras, code;
    int bitcount;

    if (maxcode < 2)
        return maxcode ? getbit (bs) : 0;

    bitcount = count_bits (maxcode);
#ifdef USE_BITMASK_TABLES
    extras = bitset [bitcount] - maxcode - 1;
#else
    extras = (1 << bitcount) - maxcode - 1;
#endif

    local_sr = bs->sr;

    while (bs->bc < bitcount) {
        if (++(bs->ptr) == bs->end)
            bs->wrap (bs);

        local_sr |= (long)*(bs->ptr) << bs->bc;
        bs->bc += sizeof (*(bs->ptr)) * 8;
    }

#ifdef USE_BITMASK_TABLES
    if ((code = local_sr & bitmask [bitcount - 1]) >= extras)
#else
    if ((code = local_sr & ((1 << (bitcount - 1)) - 1)) >= extras)
#endif
        code = (code << 1) - extras + ((local_sr >> (bitcount - 1)) & 1);
    else
        bitcount--;

    if (sizeof (local_sr) < 8 && bs->bc > sizeof (local_sr) * 8) {
        bs->bc -= bitcount;
        bs->sr = *(bs->ptr) >> (sizeof (*(bs->ptr)) * 8 - bs->bc);
    }
    else {
        bs->bc -= bitcount;
        bs->sr = local_sr >> bitcount;
    }

    return code;
}
