////////////////////////////////////////////////////////////////////////////
//                           **** WAVPACK ****                            //
//                  Hybrid Lossless Wavefile Compressor                   //
//              Copyright (c) 1998 - 2013 Conifer Software.               //
//                          All Rights Reserved.                          //
//      Distributed under the BSD Software License (see license.txt)      //
////////////////////////////////////////////////////////////////////////////

// write_words.c

// This module provides entropy word encoding functions using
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

#include "wavpack_local.h"

///////////////////////////// executable code ////////////////////////////////

// Initialize entropy encoder for the specified stream. In lossless mode there
// are no parameters to select; in hybrid mode the bitrate mode and value need
// be initialized.

static void word_set_bitrate (WavpackStream *wps);

void init_words (WavpackStream *wps)
{
    CLEAR (wps->w);

    if (wps->wphdr.flags & HYBRID_FLAG)
        word_set_bitrate (wps);
}

// Set up parameters for hybrid mode based on header flags and "bits" field.
// This is currently only set up for the HYBRID_BITRATE mode in which the
// allowed error varies with the residual level (from "slow_level"). The
// simpler mode (which is not used yet) has the error level directly
// controlled from the metadata.

static void word_set_bitrate (WavpackStream *wps)
{
    int bitrate_0, bitrate_1;

    if (wps->wphdr.flags & HYBRID_BITRATE) {
        if (wps->wphdr.flags & FALSE_STEREO)
            bitrate_0 = (wps->bits * 2 - 512) < 568 ? 0 : (wps->bits * 2 - 512) - 568;
        else
            bitrate_0 = wps->bits < 568 ? 0 : wps->bits - 568;

        if (!(wps->wphdr.flags & MONO_DATA)) {

            if (wps->wphdr.flags & HYBRID_BALANCE)
                bitrate_1 = (wps->wphdr.flags & JOINT_STEREO) ? 256 : 0;
            else {
                bitrate_1 = bitrate_0;

                if (wps->wphdr.flags & JOINT_STEREO) {
                    if (bitrate_0 < 128) {
                        bitrate_1 += bitrate_0;
                        bitrate_0 = 0;
                    }
                    else {
                        bitrate_0 -= 128;
                        bitrate_1 += 128;
                    }
                }
            }
        }
        else
            bitrate_1 = 0;
    }
    else
        bitrate_0 = bitrate_1 = 0;

    wps->w.bitrate_acc [0] = (int32_t) bitrate_0 << 16;
    wps->w.bitrate_acc [1] = (int32_t) bitrate_1 << 16;
}

// Allocates the correct space in the metadata structure and writes the
// current median values to it. Values are converted from 32-bit unsigned
// to our internal 16-bit wp_log2 values, and read_entropy_vars () is called
// to read the values back because we must compensate for the loss through
// the log function.

void write_entropy_vars (WavpackStream *wps, WavpackMetadata *wpmd)
{
    unsigned char *byteptr;
    int temp;

    byteptr = wpmd->data = malloc (12);
    wpmd->id = ID_ENTROPY_VARS;

    *byteptr++ = temp = wp_log2 (wps->w.c [0].median [0]);
    *byteptr++ = temp >> 8;
    *byteptr++ = temp = wp_log2 (wps->w.c [0].median [1]);
    *byteptr++ = temp >> 8;
    *byteptr++ = temp = wp_log2 (wps->w.c [0].median [2]);
    *byteptr++ = temp >> 8;

    if (!(wps->wphdr.flags & MONO_DATA)) {
        *byteptr++ = temp = wp_log2 (wps->w.c [1].median [0]);
        *byteptr++ = temp >> 8;
        *byteptr++ = temp = wp_log2 (wps->w.c [1].median [1]);
        *byteptr++ = temp >> 8;
        *byteptr++ = temp = wp_log2 (wps->w.c [1].median [2]);
        *byteptr++ = temp >> 8;
    }

    wpmd->byte_length = (int32_t)(byteptr - (unsigned char *) wpmd->data);
    read_entropy_vars (wps, wpmd);
}

// Allocates enough space in the metadata structure and writes the current
// high word of the bitrate accumulator and the slow_level values to it. The
// slow_level values are converted from 32-bit unsigned to our internal 16-bit
// wp_log2 values. Afterward, read_entropy_vars () is called to read the values
// back because we must compensate for the loss through the log function and
// the truncation of the bitrate.

void write_hybrid_profile (WavpackStream *wps, WavpackMetadata *wpmd)
{
    unsigned char *byteptr;
    int temp;

    word_set_bitrate (wps);
    byteptr = wpmd->data = malloc (512);
    wpmd->id = ID_HYBRID_PROFILE;

    if (wps->wphdr.flags & HYBRID_BITRATE) {
        *byteptr++ = temp = wp_log2s (wps->w.c [0].slow_level);
        *byteptr++ = temp >> 8;

        if (!(wps->wphdr.flags & MONO_DATA)) {
            *byteptr++ = temp = wp_log2s (wps->w.c [1].slow_level);
            *byteptr++ = temp >> 8;
        }
    }

    *byteptr++ = temp = wps->w.bitrate_acc [0] >> 16;
    *byteptr++ = temp >> 8;

    if (!(wps->wphdr.flags & MONO_DATA)) {
        *byteptr++ = temp = wps->w.bitrate_acc [1] >> 16;
        *byteptr++ = temp >> 8;
    }

    if (wps->w.bitrate_delta [0] | wps->w.bitrate_delta [1]) {
        *byteptr++ = temp = wp_log2s (wps->w.bitrate_delta [0]);
        *byteptr++ = temp >> 8;

        if (!(wps->wphdr.flags & MONO_DATA)) {
            *byteptr++ = temp = wp_log2s (wps->w.bitrate_delta [1]);
            *byteptr++ = temp >> 8;
        }
    }

    wpmd->byte_length = (int32_t)(byteptr - (unsigned char *) wpmd->data);
    read_hybrid_profile (wps, wpmd);
}

// This function writes the specified word to the open bitstream "wvbits" and,
// if the bitstream "wvcbits" is open, writes any correction data there. This
// function will work for either lossless or hybrid but because a version
// optimized for lossless exits below, it would normally be used for the hybrid
// mode only. The return value is the actual value stored to the stream (even
// if a correction file is being created) and is used as feedback to the
// predictor.

int32_t FASTCALL send_word (WavpackStream *wps, int32_t value, int chan)
{
    struct entropy_data *c = wps->w.c + chan;
    uint32_t ones_count, low, mid, high;
    int sign = (value < 0) ? 1 : 0;

    if (wps->w.c [0].median [0] < 2 && !wps->w.holding_zero && wps->w.c [1].median [0] < 2) {
        if (wps->w.zeros_acc) {
            if (value)
                flush_word (wps);
            else {
                c->slow_level -= (c->slow_level + SLO) >> SLS;
                wps->w.zeros_acc++;
                return 0;
            }
        }
        else if (value)
            putbit_0 (&wps->wvbits);
        else {
            c->slow_level -= (c->slow_level + SLO) >> SLS;
            CLEARA (wps->w.c [0].median);
            CLEARA (wps->w.c [1].median);
            wps->w.zeros_acc = 1;
            return 0;
        }
    }

    if (sign)
        value = ~value;

    if ((wps->wphdr.flags & HYBRID_FLAG) && !chan)
        update_error_limit (wps);

    if (value < (int32_t) GET_MED (0)) {
        ones_count = low = 0;
        high = GET_MED (0) - 1;
        DEC_MED0 ();
    }
    else {
        low = GET_MED (0);
        INC_MED0 ();

        if (value - low < GET_MED (1)) {
            ones_count = 1;
            high = low + GET_MED (1) - 1;
            DEC_MED1 ();
        }
        else {
            low += GET_MED (1);
            INC_MED1 ();

            if (value - low < GET_MED (2)) {
                ones_count = 2;
                high = low + GET_MED (2) - 1;
                DEC_MED2 ();
            }
            else {
                ones_count = 2 + (value - low) / GET_MED (2);
                low += (ones_count - 2) * GET_MED (2);
                high = low + GET_MED (2) - 1;
                INC_MED2 ();
            }
        }
    }

    mid = (high + low + 1) >> 1;

    if (wps->w.holding_zero) {
        if (ones_count)
            wps->w.holding_one++;

        flush_word (wps);

        if (ones_count) {
            wps->w.holding_zero = 1;
            ones_count--;
        }
        else
            wps->w.holding_zero = 0;
    }
    else
        wps->w.holding_zero = 1;

    wps->w.holding_one = ones_count * 2;

    if (!c->error_limit) {
        if (high != low) {
            uint32_t maxcode = high - low, code = value - low;
            int bitcount = count_bits (maxcode);
            uint32_t extras = bitset [bitcount] - maxcode - 1;

            if (code < extras) {
                wps->w.pend_data |= code << wps->w.pend_count;
                wps->w.pend_count += bitcount - 1;
            }
            else {
                wps->w.pend_data |= ((code + extras) >> 1) << wps->w.pend_count;
                wps->w.pend_count += bitcount - 1;
                wps->w.pend_data |= ((code + extras) & 1) << wps->w.pend_count++;
            }
        }

        mid = value;
    }
    else
        while (high - low > c->error_limit)
            if (value < (int32_t) mid) {
                mid = ((high = mid - 1) + low + 1) >> 1;
                wps->w.pend_count++;
            }
            else {
                mid = (high + (low = mid) + 1) >> 1;
                wps->w.pend_data |= bitset [wps->w.pend_count++];
            }

    wps->w.pend_data |= ((int32_t) sign << wps->w.pend_count++);

    if (!wps->w.holding_zero)
        flush_word (wps);

    if (bs_is_open (&wps->wvcbits) && c->error_limit) {
        uint32_t code = value - low, maxcode = high - low;
        int bitcount = count_bits (maxcode);
        uint32_t extras = bitset [bitcount] - maxcode - 1;

        if (bitcount) {
            if (code < extras)
                putbits (code, bitcount - 1, &wps->wvcbits);
            else {
                putbits ((code + extras) >> 1, bitcount - 1, &wps->wvcbits);
                putbit ((code + extras) & 1, &wps->wvcbits);
            }
        }
    }

    if (wps->wphdr.flags & HYBRID_BITRATE) {
        c->slow_level -= (c->slow_level + SLO) >> SLS;
        c->slow_level += wp_log2 (mid);
    }

    return sign ? ~mid : mid;
}

// This function is an optimized version of send_word() that only handles
// lossless (error_limit == 0) and sends an entire buffer of either mono or
// stereo data rather than a single sample. Unlike the generalized
// send_word(), it does not return values because it always encodes
// the exact value passed.
//
// This is the reference version, which is also used to finish a buffer when
// the bitstream gets close to the end of its buffer (see below). It starts at
// channel sample "csamples" (which must be even for stereo).

static void send_words_lossless_ref (WavpackStream *wps, int32_t *buffer, int32_t nsamples, int32_t csamples)
{
    struct entropy_data *c = wps->w.c;
    int32_t value;

    if (!(wps->wphdr.flags & MONO_DATA))
        nsamples *= 2;

    for (; csamples < nsamples; ++csamples) {
        int sign = ((value = *buffer++) < 0) ? 1 : 0;
        uint32_t ones_count, low, high;

        if (!(wps->wphdr.flags & MONO_DATA))
            c = wps->w.c + (csamples & 1);

        if (wps->w.c [0].median [0] < 2 && !wps->w.holding_zero && wps->w.c [1].median [0] < 2) {
            if (wps->w.zeros_acc) {
                if (value)
                    flush_word (wps);
                else {
                    wps->w.zeros_acc++;
                    continue;
                }
            }
            else if (value)
                putbit_0 (&wps->wvbits);
            else {
                CLEARA (wps->w.c [0].median);
                CLEARA (wps->w.c [1].median);
                wps->w.zeros_acc = 1;
                continue;
            }
        }

        if (sign)
            value = ~value;

        if (value < (int32_t) GET_MED (0)) {
            ones_count = low = 0;
            high = GET_MED (0) - 1;
            DEC_MED0 ();
        }
        else {
            low = GET_MED (0);
            INC_MED0 ();

            if (value - low < GET_MED (1)) {
                ones_count = 1;
                high = low + GET_MED (1) - 1;
                DEC_MED1 ();
            }
            else {
                low += GET_MED (1);
                INC_MED1 ();

                if (value - low < GET_MED (2)) {
                    ones_count = 2;
                    high = low + GET_MED (2) - 1;
                    DEC_MED2 ();
                }
                else {
                    ones_count = 2 + (value - low) / GET_MED (2);
                    low += (ones_count - 2) * GET_MED (2);
                    high = low + GET_MED (2) - 1;
                    INC_MED2 ();
                }
            }
        }

        if (wps->w.holding_zero) {
            if (ones_count)
                wps->w.holding_one++;

            flush_word (wps);

            if (ones_count) {
                wps->w.holding_zero = 1;
                ones_count--;
            }
            else
                wps->w.holding_zero = 0;
        }
        else
            wps->w.holding_zero = 1;

        wps->w.holding_one = ones_count * 2;

        if (high != low) {
            uint32_t maxcode = high - low, code = value - low;
            int bitcount = count_bits (maxcode);
            uint32_t extras = bitset [bitcount] - maxcode - 1;

            if (code < extras) {
                wps->w.pend_data |= code << wps->w.pend_count;
                wps->w.pend_count += bitcount - 1;
            }
            else {
                wps->w.pend_data |= ((code + extras) >> 1) << wps->w.pend_count;
                wps->w.pend_count += bitcount - 1;
                wps->w.pend_data |= ((code + extras) & 1) << wps->w.pend_count++;
            }
        }

        wps->w.pend_data |= ((int32_t) sign << wps->w.pend_count++);

        if (!wps->w.holding_zero)
            flush_word (wps);
    }
}

// The fast version of send_words_lossless(), for platforms with BITSTREAM_SHORTS (little-
// endian); defining NO_BITBUF64 (as for the decoder) forces the reference version. It's
// also used on 32-bit targets, where the 64-bit bit buffer and pending bits take register
// pairs: it's still faster there on modern CPUs, though not on a Core 2 Duo (mono). All
// the encoder state (the six medians, zeros_acc, the holding state and the
// pending code bits) and the bitstream state are kept in local variables for the duration
// of the call and written back at the end, so the compiler can keep most of it in registers
// (the original version had to store and reload the WavpackStream fields around every call
// to flush_word() and every bitstream write).
//
// The bitstream is written with a 64-bit bit buffer that holds fewer than 16 bits between
// writes. Each write ORs in up to 48 new bits, stores the whole buffer (8 bytes, little-
// endian) at the current pointer, and then advances the pointer by the number of complete
// 16-bit words. This has no branches; the bytes stored beyond the complete words are simply
// rewritten by the next store. Because of this, and because one sample can write a lot of
// bits in the rare cases, the loops stop short of the end of the buffer and the reference
// version above finishes the buffer with the normal bitstream macros (including setting the
// overflow error). Note that this is not just an error case: the block buffer can be sized
// so that the bitstream comes close to its end.
//
// The per-sample logic is described at ENCODE_SAMPLE.

#if defined(BITSTREAM_SHORTS) && !defined(NO_BITBUF64)

// One sample can write at most about 210 bits in the worst case (a zero run, the pending bits
// with an escape and two Elias codes, and this sample's code bits), which is 14 16-bit words.
// The loops run in chunks that can't get closer than ENC_MARGIN words to the end of the
// buffer (allowing for the 8-byte stores), and the reference version finishes the buffer.

#define ENC_WORDS_PER_SAMPLE 16

#ifndef ENC_MARGIN          // (can be made larger for testing, to exercise the reference version)
#define ENC_MARGIN 64
#endif

// Number of int32_t values (a multiple of chans) for the next chunk, given the values left
// (a multiple of chans) and the number of 16-bit words left before the limit. Note that the
// second case is never more than values_left, because values_left > words_left / 16.

#define CHUNK_SAMPLES(values_left, words_left, chans)                           \
    ((values_left) <= (words_left) / ENC_WORDS_PER_SAMPLE ?                     \
        (values_left) : ((words_left) / (ENC_WORDS_PER_SAMPLE * (chans)) + 1) * (chans))

// The pending bits for the previous sample (see ENCODE_SAMPLE) have this flag in pend_count
// when the held ones count is LIMIT_ONES or more (in big_ones), which requires the escape.

#define PEND_ESCAPE 0x100

// branchless select (mask is all ones or all zeros)

#define SELECT(mask, a, b) ((b) ^ (((a) ^ (b)) & (mask)))

// Without this, gcc notices that the masks can only be all ones or all zeros and often turns
// the selects back into branches (which is what we're trying to avoid). The empty asm makes
// the value opaque to the compiler.

#if defined(__GNUC__) || defined(__clang__)
#define OPAQUE_MASK(x) __asm__ ("" : "+r" (x))
#define UNLIKELY(x) __builtin_expect (!!(x), 0)
#else
#define OPAQUE_MASK(x) (void) 0
#define UNLIKELY(x) (x)
#endif

// Write the low nbits of value (bits above that must be zero), with bitcount + nbits <= 63.
// After this there are fewer than 16 bits in the buffer again.

#define PUT_BITS(value, nbits) do {                                             \
    bitbuf |= (uint64_t) (value) << bitcount;                                   \
    bitcount += (nbits);                                                        \
    memcpy (ptr, &bitbuf, 8);                                                   \
    ptr += bitcount >> 4;                                                       \
    bitbuf >>= bitcount & 48;                                                   \
    bitcount &= 15;                                                             \
} while (0)

// Write the "Elias-style" code used for zero runs and the ones-count escape: a unary count
// of ones (the number of significant bits in value, cbits) terminated by a zero, followed by
// the (cbits - 1) bits below the MSB (LSB first). This (like everything in the loops) is
// inline code, not a function call: a call anywhere in a loop makes the compiler keep most
// of the state in callee-saved registers or on the stack.

#define PUT_ELIAS(value) do {                                                   \
    uint32_t ev = (value), ecbits = count_bits (ev);                            \
                                                                                \
    PUT_BITS (((uint64_t) 1 << ecbits) - 1, ecbits + 1);                        \
                                                                                \
    if (ecbits > 1)                                                             \
        PUT_BITS (ev & ((1U << (ecbits - 1)) - 1), ecbits - 1);                 \
} while (0)

// The local variables used by ENCODE_SAMPLE, and their loading from and storing back to the
// WavpackStream. All the state is kept in local variables (rather than in a structure) so
// that the compiler has the best chance of keeping it in registers.

#define ENCODER_LOCALS                                                          \
    uint16_t *ptr = wps->wvbits.ptr;                                            \
    uint64_t bitbuf = wps->wvbits.sr, pend_data = 0;                            \
    uint32_t bitcount = wps->wvbits.bc, pend_count = 0;                         \
    uint32_t holding_zero = wps->w.holding_zero;                                \
    uint32_t zeros_acc = wps->w.zeros_acc, big_ones = 0;                        \
    uint32_t med00 = wps->w.c [0].median [0], med01 = wps->w.c [0].median [1];  \
    uint32_t med02 = wps->w.c [0].median [2], med10 = wps->w.c [1].median [0];  \
    uint32_t med11 = wps->w.c [1].median [1], med12 = wps->w.c [1].median [2]

// convert the reference version's pending state (see ENCODE_SAMPLE)

#define LOAD_PENDING() do {                                                     \
    if (holding_zero) {                                                         \
        if (wps->w.holding_one >= LIMIT_ONES) {                                 \
            big_ones = wps->w.holding_one;                                      \
            pend_data = wps->w.pend_data;                                       \
            pend_count = wps->w.pend_count | PEND_ESCAPE;                       \
        }                                                                       \
        else {                                                                  \
            pend_data = ((uint64_t) wps->w.pend_data << (wps->w.holding_one + 1)) | \
                ((1U << wps->w.holding_one) - 1);                               \
            pend_count = wps->w.holding_one + 1 + wps->w.pend_count;            \
        }                                                                       \
    }                                                                           \
} while (0)

// Store the state back, converting back to the reference version's pending state (and
// writing any pending code bits without holding zero, which the reference version would
// have written already).

#define STORE_STATE() do {                                                      \
    if (!holding_zero) {                                                        \
        if (pend_count)                                                         \
            PUT_BITS (pend_data, pend_count);                                   \
                                                                                \
        wps->w.holding_one = wps->w.pend_data = wps->w.pend_count = 0;          \
    }                                                                           \
    else if (pend_count & PEND_ESCAPE) {                                        \
        wps->w.holding_one = big_ones;                                          \
        wps->w.pend_data = (uint32_t) pend_data;                                \
        wps->w.pend_count = pend_count & ~PEND_ESCAPE;                          \
    }                                                                           \
    else {                                                                      \
        int ones = 0;                                                           \
                                                                                \
        while ((pend_data >> ones) & 1)                                         \
            ones++;                                                             \
                                                                                \
        wps->w.holding_one = ones;                                              \
        wps->w.pend_data = (uint32_t) (pend_data >> (ones + 1));                \
        wps->w.pend_count = pend_count - ones - 1;                              \
    }                                                                           \
                                                                                \
    wps->w.holding_zero = holding_zero;                                         \
    wps->w.zeros_acc = zeros_acc;                                               \
    wps->wvbits.ptr = ptr;                                                      \
    wps->wvbits.sr = (uint32_t) bitbuf;                                         \
    wps->wvbits.bc = bitcount;                                                  \
    wps->w.c [0].median [0] = med00; wps->w.c [0].median [1] = med01;           \
    wps->w.c [0].median [2] = med02; wps->w.c [1].median [0] = med10;           \
    wps->w.c [1].median [1] = med11; wps->w.c [1].median [2] = med12;           \
} while (0)

// Encode one sample (value, an int32_t lvalue that is modified) using the medians med0,
// med1 and med2 of its channel. The bitstream is the same as the reference version's, but
// the pending state is kept differently. In the reference version, a sample that leaves
// "holding zero" set holds its ones count (times two, holding_one) and its code bits
// (pend_data), and these are written by the next sample's call to flush_word(): the ones
// (plus one more if the next sample's ones count is not zero), a zero, and the code bits.
// Here, those bits are built right away, as the ones and the zero followed by the code bits,
// in pend_data / pend_count. Adding the extra one is then simply (pend_data << 1) | 1, since
// the bits start with the ones. When a sample clears holding zero, its code bits are written
// immediately by the reference version; here they are also put in pend_data (without any
// ones or a zero) and written at the start of the next sample (or at the end), so that every
// sample writes exactly once.
//
// The medians are updated, and the ones count, the base (low) and the maximum code value
// (maxcode) are found, as in the reference version, but mostly with masks instead of
// branches: the value is compared with the first two thresholds (median 0 and medians 0 + 1)
// by the signs of the differences, and only ones counts of 2 or more (about 8% of samples),
// which use the third median (and a division for 3 or more), take a branch. Unlike the
// decoder, the encoder knows every value up front, so it's not limited by a serial chain
// through the bitstream, and branch mispredictions (about 1.3 per sample) were the main cost
// of the branchy version. The branchless version executes more instructions, though, so it
// pays to keep it short.
//
// Zero runs (both median [0] < 2 and not holding zero) and ones counts of LIMIT_ONES or more
// (that require the escape) are rare and take separate paths.

#define ENCODE_SAMPLE(value, med0, med1, med2) do {                             \
    uint32_t sign, low, maxcode, code, nbits, ones_count, extra_one, held_ones; \
    uint64_t code_bits;                                                         \
                                                                                \
    if (UNLIKELY (!(((med00 | med10) >> 1) | holding_zero))) {                  \
        if (pend_count) {                                                       \
            PUT_BITS (pend_data, pend_count);                                   \
            pend_data = pend_count = 0;                                         \
        }                                                                       \
                                                                                \
        if (zeros_acc) {                                                        \
            if (value) {                                                        \
                PUT_ELIAS (zeros_acc);                                          \
                zeros_acc = 0;                                                  \
            }                                                                   \
            else {                                                              \
                zeros_acc++;                                                    \
                break;                                                          \
            }                                                                   \
        }                                                                       \
        else if (value)                                                         \
            PUT_BITS (0, 1);                                                    \
        else {                                                                  \
            med00 = med01 = med02 = med10 = med11 = med12 = 0;                  \
            zeros_acc = 1;                                                      \
            break;                                                              \
        }                                                                       \
    }                                                                           \
                                                                                \
    sign = (uint32_t) value >> 31;                                              \
    value ^= 0 - (int32_t) sign;                                                \
                                                                                \
    {                                                                           \
        uint32_t m0 = med0 >> 4, m1 = med1 >> 4, m2 = med2 >> 4;                \
        uint32_t g0 = m0 + 1, g1 = m1 + 1, g2 = m2 + 1;                         \
        uint32_t rem0 = (uint32_t) (value) - g0, rem1 = rem0 - g1;              \
        uint32_t below0 = (uint32_t) ((int32_t) rem0 >> 31);                    \
        uint32_t below1 = (uint32_t) ((int32_t) rem1 >> 31);                    \
        uint32_t lz;                                                            \
                                                                                \
        OPAQUE_MASK (below0); OPAQUE_MASK (below1);                             \
        low = (g0 & ~below0) + (g1 & ~below1);                                  \
        maxcode = SELECT (below1, SELECT (below0, m0, m1), m2);  /* (less 1) */ \
        ones_count = 2 + below0 + below1;   /* (the masks are 0 or -1) */       \
                                                                                \
        med0 += (((med0 + DIV0) / DIV0) * 5 & ~below0) -                        \
            (((med0 + (DIV0-2)) / DIV0) * 2 & below0);                          \
        med1 += (((med1 + DIV1) / DIV1) * 5 & ~below1) -                        \
            (((med1 + (DIV1-2)) / DIV1) * 2 & below1 & ~below0);                \
                                                                                \
        /* the third median is only used for ones counts of 2 or more (about    \
           8% of samples), so a branch is cheaper here */                       \
                                                                                \
        if (UNLIKELY (!below1)) {                                               \
            if (rem1 < g2)                                                      \
                med2 -= ((med2 + (DIV2-2)) / DIV2) * 2;                         \
            else {                                                              \
                uint32_t quotient = rem1 / g2;                                  \
                                                                                \
                ones_count += quotient;                                         \
                low += quotient * g2;                                           \
                med2 += ((med2 + DIV2) / DIV2) * 5;                             \
            }                                                                   \
        }                                                                       \
                                                                                \
        /* The code (with maxcode | 1 to handle maxcode values of 0 and 1       \
           without a branch, as in the decoder), followed by the sign bit. If   \
           the code is at least extras, it's sent as code + extras, with the    \
           low bit after the others; t is that, or else the code shifted left. */ \
                                                                                \
        code = (uint32_t) (value) - low;                                        \
        lz = 32 - count_bits (maxcode | 1);     /* (leading zeros) */           \
        {                                                                       \
            uint32_t extras = (0xffffffffU >> lz) ^ maxcode;                    \
            uint32_t take = code >= extras;                                     \
            uint32_t t = code + (take ? extras : code);                         \
                                                                                \
            code_bits = (t >> 1) | ((uint64_t) ((t & 1) | (sign << take)) << (31 - lz)); \
            nbits = 32 - lz + take;                                             \
        }                                                                       \
    }                                                                           \
                                                                                \
    /* Write the previous sample's pending bits, with the extra one if it was   \
       holding zero and this ones count isn't zero. The escape case writes 16   \
       ones and a zero, the rest of the ones count, and then the code bits. */  \
                                                                                \
    extra_one = (ones_count != 0) & holding_zero;                               \
                                                                                \
    if (UNLIKELY (pend_count & PEND_ESCAPE)) {                                  \
        PUT_BITS ((1U << LIMIT_ONES) - 1, LIMIT_ONES + 1);                      \
        PUT_ELIAS (big_ones + extra_one - LIMIT_ONES);                          \
        PUT_BITS (pend_data, pend_count & ~PEND_ESCAPE);                        \
    }                                                                           \
    else                                                                        \
        PUT_BITS ((pend_data << extra_one) | extra_one, pend_count + extra_one); \
                                                                                \
    /* This sample's pending bits. If it was holding zero and this ones count   \
       is zero, holding zero is cleared and only the code bits are pending.     \
       Otherwise holding zero is set and the held ones count is twice the ones  \
       count (less the extra one), so the pending bits are that many ones, a    \
       zero, and the code bits. */                                              \
                                                                                \
    held_ones = (ones_count - extra_one) * 2;                                   \
    holding_zero = (ones_count != 0) | (holding_zero ^ 1);                      \
                                                                                \
    if (UNLIKELY (held_ones >= LIMIT_ONES)) {                                   \
        big_ones = held_ones;                                                   \
        pend_data = code_bits;                                                  \
        pend_count = nbits | PEND_ESCAPE;                                       \
    }                                                                           \
    else {                                                                      \
        pend_data = (code_bits << (held_ones + holding_zero)) | ((1U << held_ones) - 1); \
        pend_count = held_ones + holding_zero + nbits;                          \
    }                                                                           \
} while (0)

// Encode mono or stereo samples (separate functions so that each loop gets the registers
// to itself) until done or until the bitstream buffer is nearly full. Returns the number of
// channel samples (i.e., int32_t values) processed.

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static int32_t send_words_mono (WavpackStream *wps, int32_t *buffer, int32_t nsamples)
{
    uint16_t *limit = wps->wvbits.end - ENC_MARGIN;
    int32_t *bptr = buffer, *eptr = buffer + nsamples;
    ENCODER_LOCALS;

    LOAD_PENDING ();

    while (bptr < eptr && ptr < limit) {
        int32_t *cptr = bptr + CHUNK_SAMPLES (eptr - bptr, limit - ptr, 1);

        while (bptr < cptr) {
            int32_t value = *bptr++;

            ENCODE_SAMPLE (value, med00, med01, med02);
        }
    }

    STORE_STATE ();
    return (int32_t) (bptr - buffer);
}

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static int32_t send_words_stereo (WavpackStream *wps, int32_t *buffer, int32_t nsamples)
{
    uint16_t *limit = wps->wvbits.end - ENC_MARGIN;
    int32_t *bptr = buffer, *eptr = buffer + nsamples * 2;
    ENCODER_LOCALS;

    LOAD_PENDING ();

    while (bptr < eptr && ptr < limit) {
        int32_t *cptr = bptr + CHUNK_SAMPLES (eptr - bptr, limit - ptr, 2);

        while (bptr < cptr) {
            int32_t left = bptr [0], right = bptr [1];

            ENCODE_SAMPLE (left, med00, med01, med02);
            ENCODE_SAMPLE (right, med10, med11, med12);
            bptr += 2;
        }
    }

    STORE_STATE ();
    return (int32_t) (bptr - buffer);
}

void send_words_lossless (WavpackStream *wps, int32_t *buffer, int32_t nsamples)
{
    int32_t csamples = 0, mono = wps->wphdr.flags & MONO_DATA;

    if (nsamples <= 0)
        return;

    if (wps->wvbits.end - wps->wvbits.ptr > ENC_MARGIN)
        csamples = mono ? send_words_mono (wps, buffer, nsamples) : send_words_stereo (wps, buffer, nsamples);

    if (csamples < (mono ? nsamples : nsamples * 2))
        send_words_lossless_ref (wps, buffer + csamples, nsamples, csamples);
}

#else

void send_words_lossless (WavpackStream *wps, int32_t *buffer, int32_t nsamples)
{
    send_words_lossless_ref (wps, buffer, nsamples, 0);
}

#endif

// Used by send_word() and send_word_lossless() to actually send most the
// accumulated data onto the bitstream. This is also called directly from
// clients when all words have been sent.

void flush_word (WavpackStream *wps)
{
    if (wps->w.zeros_acc) {
        int cbits = count_bits (wps->w.zeros_acc);

        while (cbits--)
            putbit_1 (&wps->wvbits);

        putbit_0 (&wps->wvbits);

        while (wps->w.zeros_acc > 1) {
            putbit (wps->w.zeros_acc & 1, &wps->wvbits);
            wps->w.zeros_acc >>= 1;
        }

        wps->w.zeros_acc = 0;
    }

    if (wps->w.holding_one) {
#ifdef LIMIT_ONES
        if (wps->w.holding_one >= LIMIT_ONES) {
            int cbits;

            putbits ((1L << LIMIT_ONES) - 1, LIMIT_ONES + 1, &wps->wvbits);
            wps->w.holding_one -= LIMIT_ONES;
            cbits = count_bits (wps->w.holding_one);

            while (cbits--)
                putbit_1 (&wps->wvbits);

            putbit_0 (&wps->wvbits);

            while (wps->w.holding_one > 1) {
                putbit (wps->w.holding_one & 1, &wps->wvbits);
                wps->w.holding_one >>= 1;
            }

            wps->w.holding_zero = 0;
        }
        else
            putbits (bitmask [wps->w.holding_one], wps->w.holding_one, &wps->wvbits);

        wps->w.holding_one = 0;
#else
        do {
            putbit_1 (&wps->wvbits);
        } while (--wps->w.holding_one);
#endif
    }

    if (wps->w.holding_zero) {
        putbit_0 (&wps->wvbits);
        wps->w.holding_zero = 0;
    }

    if (wps->w.pend_count) {
        putbits (wps->w.pend_data, wps->w.pend_count, &wps->wvbits);
        wps->w.pend_data = wps->w.pend_count = 0;
    }
}

// This function is similar to send_word() except that no data is actually
// written to any stream, but it does return the value that would have been
// sent to a hybrid stream. It is used to determine beforehand how much noise
// will be added to samples.

int32_t nosend_word (WavpackStream *wps, int32_t value, int chan)
{
    struct entropy_data *c = wps->w.c + chan;
    uint32_t ones_count, low, mid, high;
    int sign = (value < 0) ? 1 : 0;

    if (sign)
        value = ~value;

    if ((wps->wphdr.flags & HYBRID_FLAG) && !chan)
        update_error_limit (wps);

    if (value < (int32_t) GET_MED (0)) {
        low = 0;
        high = GET_MED (0) - 1;
        DEC_MED0 ();
    }
    else {
        low = GET_MED (0);
        INC_MED0 ();

        if (value - low < GET_MED (1)) {
            high = low + GET_MED (1) - 1;
            DEC_MED1 ();
        }
        else {
            low += GET_MED (1);
            INC_MED1 ();

            if (value - low < GET_MED (2)) {
                high = low + GET_MED (2) - 1;
                DEC_MED2 ();
            }
            else {
                ones_count = 2 + (value - low) / GET_MED (2);
                low += (ones_count - 2) * GET_MED (2);
                high = low + GET_MED (2) - 1;
                INC_MED2 ();
            }
        }
    }

    mid = (high + low + 1) >> 1;

    if (!c->error_limit)
        mid = value;
    else
        while (high - low > c->error_limit)
            if (value < (int32_t) mid)
                mid = ((high = mid - 1) + low + 1) >> 1;
            else
                mid = (high + (low = mid) + 1) >> 1;

    c->slow_level -= (c->slow_level + SLO) >> SLS;
    c->slow_level += wp_log2 (mid);

    return sign ? ~mid : mid;
}

// This function is used to scan some number of samples to set the variables
// "slow_level" and the "median" array. In pure symmetrical encoding mode this
// would not be needed because these values would simply be continued from the
// previous block. However, in the -X modes and the 32-bit modes we cannot do
// this because parameters may change between blocks and the variables might
// not apply. This function can work in mono or stereo and can scan a block
// in either direction.

static void scan_word_pass (WavpackStream *wps, int32_t *samples, uint32_t num_samples, int dir)
{
    uint32_t flags = wps->wphdr.flags, value, low;
    struct entropy_data *c = wps->w.c;
    int chan;

    if (flags & MONO_DATA) {
        if (dir < 0) {
            samples += (num_samples - 1);
            dir = -1;
        }
        else
            dir = 1;
    }
    else {
        if (dir < 0) {
            samples += (num_samples - 1) * 2;
            dir = -2;
        }
        else
            dir = 2;
    }

    while (num_samples--) {

        value = labs (samples [chan = 0]);

        if (flags & HYBRID_BITRATE) {
            wps->w.c [0].slow_level -= (wps->w.c [0].slow_level + SLO) >> SLS;
            wps->w.c [0].slow_level += wp_log2 (value);
        }

        if (value < GET_MED (0)) {
            DEC_MED0 ();
        }
        else {
            low = GET_MED (0);
            INC_MED0 ();

            if (value - low < GET_MED (1)) {
                DEC_MED1 ();
            }
            else {
                low += GET_MED (1);
                INC_MED1 ();

                if (value - low < GET_MED (2)) {
                    DEC_MED2 ();
                }
                else {
                    INC_MED2 ();
                }
            }
        }

        if (!(flags & MONO_DATA)) {
            value = labs (samples [chan = 1]);
            c++;

            if (wps->wphdr.flags & HYBRID_BITRATE) {
                wps->w.c [1].slow_level -= (wps->w.c [1].slow_level + SLO) >> SLS;
                wps->w.c [1].slow_level += wp_log2 (value);
            }

            if (value < GET_MED (0)) {
                DEC_MED0 ();
            }
            else {
                low = GET_MED (0);
                INC_MED0 ();

                if (value - low < GET_MED (1)) {
                    DEC_MED1 ();
                }
                else {
                    low += GET_MED (1);
                    INC_MED1 ();

                    if (value - low < GET_MED (2)) {
                        DEC_MED2 ();
                    }
                    else {
                        INC_MED2 ();
                    }
                }
            }

            c--;
        }

        samples += dir;
    }
}

// Wrapper for scan_word_pass() than ensures that at least 2048 samples are processed by
// potentially making multiple passes through the data. See description of scan_word_pass()
// for more details.

void scan_word (WavpackStream *wps, int32_t *samples, uint32_t num_samples, int dir)
{
    init_words (wps);

    if (num_samples) {
        int passes = (2048 + num_samples - 1) / num_samples;    // i.e., ceil (2048.0 / num_samples)

        while (passes--)
            scan_word_pass (wps, samples, num_samples, dir);
    }
}

