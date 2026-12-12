////////////////////////////////////////////////////////////////////////////
//                           **** WAVPACK ****                            //
//                  Hybrid Lossless Wavefile Compressor                   //
//                Copyright (c) 1998 - 2026 David Bryant.                 //
//                          All Rights Reserved.                          //
//      Distributed under the BSD Software License (see license.txt)      //
////////////////////////////////////////////////////////////////////////////

// unpack_dsd.c

// This module actually handles the uncompression of the DSD audio data.

#ifdef ENABLE_DSD

#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "wavpack_local.h"

///////////////////////////// executable code ////////////////////////////////

// This function initializes the main range-encoded data for DSD audio samples

static int init_dsd_block_fast (WavpackStream *wps, WavpackMetadata *wpmd);
static int init_dsd_block_high (WavpackStream *wps, WavpackMetadata *wpmd);
static int decode_fast (WavpackStream *wps, int32_t *output, int sample_count);
static int decode_high (WavpackStream *wps, int32_t *output, int sample_count);

int init_dsd_block (WavpackStream *wps, WavpackMetadata *wpmd)
{
    if (wpmd->byte_length < 2)
        return FALSE;

    wps->dsd.byteptr = (unsigned char *)wpmd->data;
    wps->dsd.endptr = wps->dsd.byteptr + wpmd->byte_length;

    if (*wps->dsd.byteptr > 31)
        return FALSE;

    // safe to cast away const on stream 0 only
    if (!wps->stream_index)
        ((WavpackContext *)wps->wpc)->dsd_multiplier = 1U << *wps->dsd.byteptr++;
    else
        wps->dsd.byteptr++;

    wps->dsd.mode = *wps->dsd.byteptr++;

    if (!wps->dsd.mode) {
        if (wps->dsd.endptr - wps->dsd.byteptr != wps->wphdr.block_samples * (wps->wphdr.flags & MONO_DATA ? 1 : 2)) {
            return FALSE;
        }

        wps->dsd.ready = 1;
        return TRUE;
    }

    if (wps->dsd.mode == 1)
        return init_dsd_block_fast (wps, wpmd);
    else if (wps->dsd.mode == 3)
        return init_dsd_block_high (wps, wpmd);
    else
        return FALSE;
}

int32_t unpack_dsd_samples (WavpackStream *wps, int32_t *buffer, uint32_t sample_count)
{
    uint32_t flags = wps->wphdr.flags;

    // don't attempt to decode past the end of the block, but watch out for overflow!

    if (wps->sample_index + sample_count > GET_BLOCK_INDEX (wps->wphdr) + wps->wphdr.block_samples &&
        (uint32_t) (GET_BLOCK_INDEX (wps->wphdr) + wps->wphdr.block_samples - wps->sample_index) < sample_count)
            sample_count = (uint32_t) (GET_BLOCK_INDEX (wps->wphdr) + wps->wphdr.block_samples - wps->sample_index);

    if (GET_BLOCK_INDEX (wps->wphdr) > wps->sample_index || wps->wphdr.block_samples < sample_count)
        wps->mute_error = TRUE;

    if (!wps->mute_error) {
        if (!wps->dsd.mode) {
            int total_samples = sample_count * ((flags & MONO_DATA) ? 1 : 2);
            int32_t *bptr = buffer;

            if (wps->dsd.endptr - wps->dsd.byteptr < total_samples)
                total_samples = (int)(wps->dsd.endptr - wps->dsd.byteptr);

            while (total_samples--)
                wps->crc += (wps->crc << 1) + (*bptr++ = *wps->dsd.byteptr++);
        }
        else if (wps->dsd.mode == 1) {
            if (!decode_fast (wps, buffer, sample_count))
                wps->mute_error = TRUE;
        }
        else if (!decode_high (wps, buffer, sample_count))
            wps->mute_error = TRUE;

        // If we just finished this block, then it's time to check if the applicable checksum matches. Like
        // other decoding errors, this is indicated by setting the mute_error flag.

        if (wps->sample_index + sample_count == GET_BLOCK_INDEX (wps->wphdr) + wps->wphdr.block_samples &&
            !wps->mute_error && wps->crc != wps->wphdr.crc)
                wps->mute_error = TRUE;
    }

    if (wps->mute_error) {
        int samples_to_null;
        if (wps->wpc->reduced_channels == 1 || wps->wpc->config.num_channels == 1 || (flags & MONO_FLAG))
            samples_to_null = sample_count;
        else
            samples_to_null = sample_count * 2;

        while (samples_to_null--)
            *buffer++ = 0x55;

        wps->sample_index += sample_count;
        return sample_count;
    }

    if (flags & FALSE_STEREO) {
        int32_t *dptr = buffer + sample_count * 2;
        int32_t *sptr = buffer + sample_count;
        int32_t c = sample_count;

        while (c--) {
            *--dptr = *--sptr;
            *--dptr = *sptr;
        }
    }

    wps->sample_index += sample_count;

    return sample_count;
}

/*------------------------------------------------------------------------------------------------------------------------*/

// #define DSD_BYTE_READY(low,high) (((low) >> 24) == ((high) >> 24))
// #define DSD_BYTE_READY(low,high) (!(((low) ^ (high)) >> 24))
#define DSD_BYTE_READY(low,high) (!(((low) ^ (high)) & 0xff000000))

static int init_dsd_block_fast (WavpackStream *wps, WavpackMetadata *wpmd)
{
    unsigned char history_bits, max_probability, *lb_ptr;
    int total_summed_probabilities = 0, bi, i;

    (void) wpmd;

    if (wps->dsd.byteptr == wps->dsd.endptr)
        return FALSE;

    history_bits = *wps->dsd.byteptr++;

    if (wps->dsd.byteptr == wps->dsd.endptr || history_bits > MAX_HISTORY_BITS)
        return FALSE;

    wps->dsd.history_bins = 1 << history_bits;

    free_dsd_tables (wps);
    lb_ptr = wps->dsd.lookup_buffer = (unsigned char *)malloc (wps->dsd.history_bins * MAX_BYTES_PER_BIN);
    wps->dsd.value_lookup = (unsigned char **)malloc (sizeof (*wps->dsd.value_lookup) * wps->dsd.history_bins);
    memset (wps->dsd.value_lookup, 0, sizeof (*wps->dsd.value_lookup) * wps->dsd.history_bins);
    wps->dsd.summed_probabilities = (uint16_t (*)[256])malloc (sizeof (*wps->dsd.summed_probabilities) * wps->dsd.history_bins);
    wps->dsd.probabilities = (unsigned char (*)[256])malloc (sizeof (*wps->dsd.probabilities) * wps->dsd.history_bins);

    max_probability = *wps->dsd.byteptr++;

    if (max_probability < 0xff) {
        unsigned char *outptr = (unsigned char *) wps->dsd.probabilities;
        unsigned char *outend = outptr + sizeof (*wps->dsd.probabilities) * wps->dsd.history_bins;

        while (outptr < outend && wps->dsd.byteptr < wps->dsd.endptr) {
            int code = *wps->dsd.byteptr++;

            if (code > max_probability) {
                int zcount = code - max_probability;

                while (outptr < outend && zcount--)
                    *outptr++ = 0;
            }
            else if (code)
                *outptr++ = (unsigned char)code;
            else
                break;
        }

        if (outptr < outend || (wps->dsd.byteptr < wps->dsd.endptr && *wps->dsd.byteptr++))
            return FALSE;
    }
    else if (wps->dsd.endptr - wps->dsd.byteptr > (int) sizeof (*wps->dsd.probabilities) * wps->dsd.history_bins) {
        memcpy (wps->dsd.probabilities, wps->dsd.byteptr, sizeof (*wps->dsd.probabilities) * wps->dsd.history_bins);
        wps->dsd.byteptr += sizeof (*wps->dsd.probabilities) * wps->dsd.history_bins;
    }
    else
        return FALSE;

    for (bi = 0; bi < wps->dsd.history_bins; ++bi) {
        int32_t sum_values;

        for (sum_values = i = 0; i < 256; ++i)
            wps->dsd.summed_probabilities [bi] [i] = (uint16_t)(sum_values += wps->dsd.probabilities [bi] [i]);

        if (sum_values) {
            if ((total_summed_probabilities += sum_values) > wps->dsd.history_bins * MAX_BYTES_PER_BIN)
                return FALSE;

            wps->dsd.value_lookup [bi] = lb_ptr;

            for (i = 0; i < 256; i++) {
                int c = wps->dsd.probabilities [bi] [i];

                while (c--)
                    *lb_ptr++ = (unsigned char)i;
            }
        }
    }

    if (wps->dsd.endptr - wps->dsd.byteptr < 4 || total_summed_probabilities > wps->dsd.history_bins * MAX_BYTES_PER_BIN)
        return FALSE;

    for (i = 4; i--;)
        wps->dsd.value = (wps->dsd.value << 8) | *wps->dsd.byteptr++;

    wps->dsd.p0 = wps->dsd.p1 = 0;
    wps->dsd.low = 0; wps->dsd.high = 0xffffffff;
    wps->dsd.ready = 1;

    return TRUE;
}

// The "fast" mode decoder. The first division per sample (the range divided by the total of the
// current bin's probabilities) is replaced with a multiply by a reciprocal of the total, computed
// for each bin at the start of the call. Because the totals fit in 16 bits, the product gives
// either the exact quotient or one less, so a single correction makes it exact for any range:
// with recip = floor ((2^32 - 1) / total), (range * recip) >> 32 is more than the true quotient
// minus one, and the correction adds the one where needed. The second division (by mult, which
// changes every sample) remains. The state is kept in local variables.

static int decode_fast (WavpackStream *wps, int32_t *output, int sample_count)
{
    uint32_t low = wps->dsd.low, high = wps->dsd.high, value = wps->dsd.value, crc = wps->crc;
    unsigned char *byteptr = wps->dsd.byteptr, *endptr = wps->dsd.endptr;
    int p0 = wps->dsd.p0, p1 = wps->dsd.p1, stereo = !(wps->wphdr.flags & MONO_DATA), bi;
    int32_t *eptr = output + (stereo ? sample_count * 2 : sample_count);
    uint32_t recip [1 << MAX_HISTORY_BITS];

    for (bi = 0; bi < wps->dsd.history_bins; ++bi)
        recip [bi] = wps->dsd.summed_probabilities [bi] [255] ? 0xffffffff / wps->dsd.summed_probabilities [bi] [255] : 0;

    while (output < eptr) {
        uint32_t total = wps->dsd.summed_probabilities [p0] [255], mult, index, code;

        if (!total)
            goto error;

        mult = (uint32_t) (((uint64_t) (high - low) * recip [p0]) >> 32);
        mult += (high - low) - mult * total >= total;

        if (!mult) {
            int i;

            if (endptr - byteptr < 4)
                goto error;

            for (i = 4; i--;)
                value = (value << 8) | *byteptr++;

            low = 0;
            high = 0xffffffff;
            mult = high / total;

            if (!mult)
                goto error;
        }

        index = (value - low) / mult;

        if (index >= total)
            goto error;

        if ((*output++ = code = wps->dsd.value_lookup [p0] [index]) != 0)
            low += wps->dsd.summed_probabilities [p0] [code-1] * mult;

        high = low + wps->dsd.probabilities [p0] [code] * mult - 1;
        crc += (crc << 1) + code;

        if (stereo) {
            p0 = p1;
            p1 = code & (wps->dsd.history_bins - 1);
        }
        else
            p0 = code & (wps->dsd.history_bins - 1);

        while (DSD_BYTE_READY (high, low)) {
            if (byteptr >= endptr)
                goto error;

            value = (value << 8) | *byteptr++;
            high = (high << 8) | 0xff;
            low <<= 8;
        }
    }

    if (0) {
error:
        sample_count = 0;
    }

    wps->dsd.low = low;
    wps->dsd.high = high;
    wps->dsd.value = value;
    wps->dsd.byteptr = byteptr;
    wps->dsd.p0 = p0;
    wps->dsd.p1 = p1;
    wps->crc = crc;
    return sample_count;
}

/*------------------------------------------------------------------------------------------------------------------------*/

#define PTABLE_BITS 8
#define PTABLE_BINS (1<<PTABLE_BITS)
#define PTABLE_MASK (PTABLE_BINS-1)

#define UP   0x010000fe
#define DOWN 0x00010000
#define DECAY 8

#define PRECISION 20
#define VALUE_ONE (1 << PRECISION)
#define PRECISION_USE 12

#define RATE_S 20

static void init_ptable (int32_t *table, int rate_i, int rate_s)
{
    int value = 0x808000, rate = rate_i << 8, c, i;

    for (c = (rate + 128) >> 8; c--;)
        value += (DOWN - value) >> DECAY;

    for (i = 0; i < PTABLE_BINS/2; ++i) {
        table [i] = value;
        table [PTABLE_BINS-1-i] = 0x100ffff - value;

        if (value > 0x010000) {
            rate += (rate * rate_s + 128) >> 8;

            for (c = (rate + 64) >> 7; c--;)
                value += (DOWN - value) >> DECAY;
        }
    }
}

static int init_dsd_block_high (WavpackStream *wps, WavpackMetadata *wpmd)
{
    uint32_t flags = wps->wphdr.flags;
    int channel, rate_i, rate_s, i;

    (void) wpmd;

    if (wps->dsd.endptr - wps->dsd.byteptr < ((flags & MONO_DATA) ? 13 : 20))
        return FALSE;

    rate_i = *wps->dsd.byteptr++;
    rate_s = *wps->dsd.byteptr++;

    if (rate_s != RATE_S)
        return FALSE;

    if (!wps->dsd.ptable)
        wps->dsd.ptable = (int32_t *)malloc (PTABLE_BINS * sizeof (*wps->dsd.ptable));

    init_ptable (wps->dsd.ptable, rate_i, rate_s);

    for (channel = 0; channel < ((flags & MONO_DATA) ? 1 : 2); ++channel) {
        DSDfilters *sp = wps->dsd.filters + channel;

        sp->filter1 = *wps->dsd.byteptr++ << (PRECISION - 8);
        sp->filter2 = *wps->dsd.byteptr++ << (PRECISION - 8);
        sp->filter3 = *wps->dsd.byteptr++ << (PRECISION - 8);
        sp->filter4 = *wps->dsd.byteptr++ << (PRECISION - 8);
        sp->filter5 = *wps->dsd.byteptr++ << (PRECISION - 8);
        sp->filter6 = 0;
        sp->factor = *wps->dsd.byteptr++ & 0xff;
        sp->factor |= (*wps->dsd.byteptr++ << 8) & 0xff00;
        sp->factor = (int32_t)((uint32_t)sp->factor << 16) >> 16;
    }

    wps->dsd.high = 0xffffffff;
    wps->dsd.low = 0x0;

    for (i = 4; i--;)
        wps->dsd.value = (wps->dsd.value << 8) | *wps->dsd.byteptr++;

    wps->dsd.ready = 1;

    return TRUE;
}

// The "high" mode decoder. All of the state is kept in local variables during decoding because the
// compiler can't assume that the probability table updates (through pp) don't alias the copies in
// the stream structure, which otherwise forces them through memory on every bit. Mono and stereo
// are in separate functions so that the mono version doesn't have the right channel's state live
// (which caused register spills, some of them on the critical path). Where SSE2 is available,
// the stereo version updates the filters of both channels together (the decisions themselves
// can't be done in parallel because both channels share the range decoder). A NEON version of
// that was dropped: it was 21% faster than C on a Cortex-A53 in 32-bit mode, but 25% slower on a
// Cortex-A76 in 32-bit mode and 0-9% slower on both in 64-bit mode.

#define DSD_HIGH_LOCALS                                                                     \
    unsigned char *byteptr = wps->dsd.byteptr, *endptr = wps->dsd.endptr;                   \
    uint32_t low = wps->dsd.low, high = wps->dsd.high, value = wps->dsd.value;              \
    uint32_t crc = wps->crc;                                                                \
    int32_t *ptable = wps->dsd.ptable

#define DSD_HIGH_SAVE do {                                                                  \
    wps->dsd.byteptr = byteptr;                                                             \
    wps->dsd.low = low;                                                                     \
    wps->dsd.high = high;                                                                   \
    wps->dsd.value = value;                                                                 \
    wps->crc = crc;                                                                         \
} while (0)

#define DSD_LOAD_FILTERS(C,sp)                                                              \
    int32_t C##value = (sp)->value, C##filter0 = (sp)->filter0, C##filter1 = (sp)->filter1, \
        C##filter2 = (sp)->filter2, C##filter3 = (sp)->filter3, C##filter4 = (sp)->filter4, \
        C##filter5 = (sp)->filter5, C##filter6 = (sp)->filter6, C##factor = (sp)->factor;   \
    unsigned int C##byte = (sp)->byte

#define DSD_STORE_FILTERS(C,sp) do {                                                        \
    (sp)->value = C##value; (sp)->filter0 = C##filter0; (sp)->filter1 = C##filter1;         \
    (sp)->filter2 = C##filter2; (sp)->filter3 = C##filter3; (sp)->filter4 = C##filter4;     \
    (sp)->filter5 = C##filter5; (sp)->filter6 = C##filter6; (sp)->factor = C##factor;       \
    (sp)->byte = C##byte;                                                                   \
} while (0)

// decode one bit for one channel (C is the prefix of the channel's local variables)

#define DSD_HIGH_DECIDE(C) do {                                                             \
    int32_t *pp = ptable + ((C##value >> (PRECISION - PRECISION_USE)) & PTABLE_MASK);       \
    uint32_t split = low + ((high - low) >> 8) * (*pp >> 16);                               \
                                                                                            \
    if (value <= split) {                                                                   \
        high = split;                                                                       \
        *pp += (UP - *pp) >> DECAY;                                                         \
        C##filter0 = -1;                                                                    \
    }                                                                                       \
    else {                                                                                  \
        low = split + 1;                                                                    \
        *pp += (DOWN - *pp) >> DECAY;                                                       \
        C##filter0 = 0;                                                                     \
    }                                                                                       \
                                                                                            \
    while (DSD_BYTE_READY (high, low)) {                                                    \
        if (byteptr >= endptr)                                                              \
            goto out_of_data;                                                               \
                                                                                            \
        value = (value << 8) | *byteptr++;                                                  \
        high = (high << 8) | 0xff;                                                          \
        low <<= 8;                                                                          \
    }                                                                                       \
                                                                                            \
    C##byte = (C##byte << 1) | (C##filter0 & 1);                                            \
} while (0)

// update one channel's filters with the decoded bit (in C##filter0)

#define DSD_HIGH_FILTERS(C) do {                                                            \
    C##value += C##filter6 * 8;                                                             \
    C##factor += (((C##value ^ C##filter0) >> 31) | 1) &                                    \
        ((C##value ^ (C##value - (C##filter6 * 16))) >> 31);                                \
    C##filter1 += ((C##filter0 & VALUE_ONE) - C##filter1) >> 6;                             \
    C##filter2 += ((C##filter0 & VALUE_ONE) - C##filter2) >> 4;                             \
    C##filter3 += (C##filter2 - C##filter3) >> 4;                                           \
    C##filter4 += (C##filter3 - C##filter4) >> 4;                                           \
    C##value = (C##filter4 - C##filter5) >> 4;                                              \
    C##filter5 += C##value;                                                                 \
    C##filter6 += (C##value - C##filter6) >> 3;                                             \
    C##value = C##filter1 - C##filter5 + ((C##filter6 * C##factor) >> 2);                   \
} while (0)

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static int decode_high_mono (WavpackStream *wps, int32_t *output, int sample_count)
{
    int32_t *eptr = output + sample_count;
    int result = sample_count;
    DSD_HIGH_LOCALS;
    DSD_LOAD_FILTERS (l_, wps->dsd.filters);

    while (output < eptr) {
        l_value = l_filter1 - l_filter5 + ((l_filter6 * l_factor) >> 2);
        l_byte = 1;     // the marker bit reaches bit 8 after 8 bits, so it also counts them

        while (l_byte < 0x100) {
            DSD_HIGH_DECIDE (l_);
            DSD_HIGH_FILTERS (l_);
        }

        crc += (crc << 1) + (*output++ = l_byte & 0xff);
        l_factor -= (l_factor + 512) >> 10;
    }

    if (0) {
out_of_data:
        result = 0;
    }

    DSD_HIGH_SAVE;
    DSD_STORE_FILTERS (l_, wps->dsd.filters);
    return result;
}

#if (defined(__SSE2__) || defined(_M_X64)) && !defined(DSD_NO_SIMD)     // DSD_NO_SIMD forces the plain C version
#include <emmintrin.h>

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static int decode_high_stereo (WavpackStream *wps, int32_t *output, int sample_count)
{
    int32_t *eptr = output + sample_count * 2, tmp [4];
    int result = sample_count;
    DSD_HIGH_LOCALS;
    DSD_LOAD_FILTERS (l_, wps->dsd.filters);
    DSD_LOAD_FILTERS (r_, wps->dsd.filters + 1);

    // the filters of both channels are in SSE2 registers with the left channel in lane 0 and the
    // right channel in lane 2 (so that one PMULUDQ gives both 32-bit products)

    __m128i f1 = _mm_set_epi32 (0, r_filter1, 0, l_filter1), f2 = _mm_set_epi32 (0, r_filter2, 0, l_filter2);
    __m128i f3 = _mm_set_epi32 (0, r_filter3, 0, l_filter3), f4 = _mm_set_epi32 (0, r_filter4, 0, l_filter4);
    __m128i f5 = _mm_set_epi32 (0, r_filter5, 0, l_filter5), f6 = _mm_set_epi32 (0, r_filter6, 0, l_filter6);
    __m128i fac = _mm_set_epi32 (0, r_factor, 0, l_factor), val;
    __m128i one = _mm_set1_epi32 (1), v_one = _mm_set1_epi32 (VALUE_ONE), v_512 = _mm_set1_epi32 (512);

    while (output < eptr) {
        int bitcount = 8;

        val = _mm_add_epi32 (_mm_sub_epi32 (f1, f5), _mm_srai_epi32 (_mm_mul_epu32 (f6, fac), 2));
        l_value = _mm_cvtsi128_si32 (val);
        r_value = _mm_cvtsi128_si32 (_mm_srli_si128 (val, 8));

        while (bitcount--) {
            __m128i f0, t1, t2;

            DSD_HIGH_DECIDE (l_);
            DSD_HIGH_DECIDE (r_);

            f0 = _mm_unpacklo_epi64 (_mm_cvtsi32_si128 (l_filter0), _mm_cvtsi32_si128 (r_filter0));
            val = _mm_add_epi32 (val, _mm_slli_epi32 (f6, 3));
            t1 = _mm_or_si128 (_mm_srai_epi32 (_mm_xor_si128 (val, f0), 31), one);
            t2 = _mm_srai_epi32 (_mm_xor_si128 (val, _mm_sub_epi32 (val, _mm_slli_epi32 (f6, 4))), 31);
            fac = _mm_add_epi32 (fac, _mm_and_si128 (t1, t2));
            f0 = _mm_and_si128 (f0, v_one);
            f1 = _mm_add_epi32 (f1, _mm_srai_epi32 (_mm_sub_epi32 (f0, f1), 6));
            f2 = _mm_add_epi32 (f2, _mm_srai_epi32 (_mm_sub_epi32 (f0, f2), 4));
            f3 = _mm_add_epi32 (f3, _mm_srai_epi32 (_mm_sub_epi32 (f2, f3), 4));
            f4 = _mm_add_epi32 (f4, _mm_srai_epi32 (_mm_sub_epi32 (f3, f4), 4));
            val = _mm_srai_epi32 (_mm_sub_epi32 (f4, f5), 4);
            f5 = _mm_add_epi32 (f5, val);
            f6 = _mm_add_epi32 (f6, _mm_srai_epi32 (_mm_sub_epi32 (val, f6), 3));
            val = _mm_add_epi32 (_mm_sub_epi32 (f1, f5), _mm_srai_epi32 (_mm_mul_epu32 (f6, fac), 2));
            l_value = _mm_cvtsi128_si32 (val);
            r_value = _mm_cvtsi128_si32 (_mm_srli_si128 (val, 8));
        }

        crc += (crc << 1) + (*output++ = l_byte & 0xff);
        crc += (crc << 1) + (*output++ = r_byte & 0xff);
        fac = _mm_sub_epi32 (fac, _mm_srai_epi32 (_mm_add_epi32 (fac, v_512), 10));
    }

    if (0) {
out_of_data:
        result = 0;
    }

#define DSD_EXTRACT(vec,lv,rv) (_mm_storeu_si128 ((__m128i *) tmp, vec), lv = tmp [0], rv = tmp [2])
    DSD_EXTRACT (f1, l_filter1, r_filter1); DSD_EXTRACT (f2, l_filter2, r_filter2);
    DSD_EXTRACT (f3, l_filter3, r_filter3); DSD_EXTRACT (f4, l_filter4, r_filter4);
    DSD_EXTRACT (f5, l_filter5, r_filter5); DSD_EXTRACT (f6, l_filter6, r_filter6);
    DSD_EXTRACT (fac, l_factor, r_factor);
#undef DSD_EXTRACT

    DSD_HIGH_SAVE;
    DSD_STORE_FILTERS (l_, wps->dsd.filters);
    DSD_STORE_FILTERS (r_, wps->dsd.filters + 1);
    return result;
}

#else

#if defined(__GNUC__)
__attribute__ ((noinline))
#endif
static int decode_high_stereo (WavpackStream *wps, int32_t *output, int sample_count)
{
    int32_t *eptr = output + sample_count * 2;
    int result = sample_count;
    DSD_HIGH_LOCALS;
    DSD_LOAD_FILTERS (l_, wps->dsd.filters);
    DSD_LOAD_FILTERS (r_, wps->dsd.filters + 1);

    while (output < eptr) {
        int bitcount = 8;

        l_value = l_filter1 - l_filter5 + ((l_filter6 * l_factor) >> 2);
        r_value = r_filter1 - r_filter5 + ((r_filter6 * r_factor) >> 2);

        while (bitcount--) {
            DSD_HIGH_DECIDE (l_);
            DSD_HIGH_FILTERS (l_);
            DSD_HIGH_DECIDE (r_);
            DSD_HIGH_FILTERS (r_);
        }

        crc += (crc << 1) + (*output++ = l_byte & 0xff);
        crc += (crc << 1) + (*output++ = r_byte & 0xff);
        l_factor -= (l_factor + 512) >> 10;
        r_factor -= (r_factor + 512) >> 10;
    }

    if (0) {
out_of_data:
        result = 0;
    }

    DSD_HIGH_SAVE;
    DSD_STORE_FILTERS (l_, wps->dsd.filters);
    DSD_STORE_FILTERS (r_, wps->dsd.filters + 1);
    return result;
}

#endif

static int decode_high (WavpackStream *wps, int32_t *output, int sample_count)
{
    if (wps->wphdr.flags & MONO_DATA)
        return decode_high_mono (wps, output, sample_count);
    else
        return decode_high_stereo (wps, output, sample_count);
}

/*------------------------------------------------------------------------------------------------------------------------*/

#if 0

// 80 term DSD decimation filter
// < 1 dB down at 20 kHz
// > 108 dB stopband attenuation (fs/16)

static const int32_t decm_filter [] = {
    4, 17, 56, 147, 336, 693, 1320, 2359,
    4003, 6502, 10170, 15392, 22623, 32389, 45275, 61920,
    82994, 109174, 141119, 179431, 224621, 277068, 336983, 404373,
    479004, 560384, 647741, 740025, 835917, 933849, 1032042, 1128551,
    1221329, 1308290, 1387386, 1456680, 1514425, 1559128, 1589610, 1605059,
    1605059, 1589610, 1559128, 1514425, 1456680, 1387386, 1308290, 1221329,
    1128551, 1032042, 933849, 835917, 740025, 647741, 560384, 479004,
    404373, 336983, 277068, 224621, 179431, 141119, 109174, 82994,
    61920, 45275, 32389, 22623, 15392, 10170, 6502, 4003,
    2359, 1320, 693, 336, 147, 56, 17, 4,
};

#define NUM_FILTER_TERMS 80

#else

// 56 term decimation filter
// < 0.5 dB down at 20 kHz
// > 100 dB stopband attenuation (fs/12)

static const int32_t decm_filter [] = {
    4, 17, 56, 147, 336, 692, 1315, 2337,
    3926, 6281, 9631, 14216, 20275, 28021, 37619, 49155,
    62616, 77870, 94649, 112551, 131049, 149507, 167220, 183448,
    197472, 208636, 216402, 220385, 220385, 216402, 208636, 197472,
    183448, 167220, 149507, 131049, 112551, 94649, 77870, 62616,
    49155, 37619, 28021, 20275, 14216, 9631, 6281, 3926,
    2337, 1315, 692, 336, 147, 56, 17, 4,
};

#define NUM_FILTER_TERMS 56

#endif

#define HISTORY_BYTES ((NUM_FILTER_TERMS+7)/8)

typedef struct {
    unsigned char delay [HISTORY_BYTES];
} DecimationChannel;

typedef struct {
    int32_t conv_tables [HISTORY_BYTES] [256];
    DecimationChannel *chans;
    int num_channels, reset;
} DecimationContext;

static void extrapolate_pcm (int32_t *samples, int samples_to_extrapolate, int samples_visible, int num_channels);

void *decimate_dsd_init (int num_channels)
{
    DecimationContext *context = (DecimationContext *)malloc (sizeof (DecimationContext));
    double filter_sum = 0, filter_scale;
    int i, j;

    if (!context)
        return context;

    memset (context, 0, sizeof (*context));
    context->num_channels = num_channels;
    context->chans = (DecimationChannel *)malloc (num_channels * sizeof (DecimationChannel));

    if (!context->chans) {
        free (context);
        return NULL;
    }

    for (i = 0; i < NUM_FILTER_TERMS; ++i)
        filter_sum += decm_filter [i];

    filter_scale = ((1 << 23) - 1) / filter_sum * 16.0;

    for (i = 0; i < NUM_FILTER_TERMS; ++i) {
        int scaled_term = (int) floor (decm_filter [i] * filter_scale + 0.5);

        if (scaled_term) {
            for (j = 0; j < 256; ++j)
                if (j & (0x80 >> (i & 0x7)))
                    context->conv_tables [i >> 3] [j] += scaled_term;
                else
                    context->conv_tables [i >> 3] [j] -= scaled_term;
        }
    }

    decimate_dsd_reset (context);

    return context;
}

void decimate_dsd_reset (void *decimate_context)
{
    DecimationContext *context = (DecimationContext *) decimate_context;
    int chan = 0, i;

    if (!context)
        return;

    for (chan = 0; chan < context->num_channels; ++chan)
        for (i = 0; i < HISTORY_BYTES; ++i)
            context->chans [chan].delay [i] = 0x55;

    context->reset = 1;
}

void decimate_dsd_run (void *decimate_context, int32_t *samples, int num_samples)
{
    DecimationContext *context = (DecimationContext *) decimate_context;
    int chan = 0, scount = num_samples;
    int32_t *samptr = samples;

    if (!context)
        return;

    while (scount) {
        DecimationChannel *sp = context->chans + chan;
        int32_t sum = 0;

#if (HISTORY_BYTES == 10)
        sum += context->conv_tables [0] [sp->delay [0] = sp->delay [1]];
        sum += context->conv_tables [1] [sp->delay [1] = sp->delay [2]];
        sum += context->conv_tables [2] [sp->delay [2] = sp->delay [3]];
        sum += context->conv_tables [3] [sp->delay [3] = sp->delay [4]];
        sum += context->conv_tables [4] [sp->delay [4] = sp->delay [5]];
        sum += context->conv_tables [5] [sp->delay [5] = sp->delay [6]];
        sum += context->conv_tables [6] [sp->delay [6] = sp->delay [7]];
        sum += context->conv_tables [7] [sp->delay [7] = sp->delay [8]];
        sum += context->conv_tables [8] [sp->delay [8] = sp->delay [9]];
        sum += context->conv_tables [9] [sp->delay [9] = (unsigned char)*samptr];
#elif (HISTORY_BYTES == 7)
        sum += context->conv_tables [0] [sp->delay [0] = sp->delay [1]];
        sum += context->conv_tables [1] [sp->delay [1] = sp->delay [2]];
        sum += context->conv_tables [2] [sp->delay [2] = sp->delay [3]];
        sum += context->conv_tables [3] [sp->delay [3] = sp->delay [4]];
        sum += context->conv_tables [4] [sp->delay [4] = sp->delay [5]];
        sum += context->conv_tables [5] [sp->delay [5] = sp->delay [6]];
        sum += context->conv_tables [6] [sp->delay [6] = (unsigned char)*samptr];
#else
        int i;

        for (i = 0; i < HISTORY_BYTES-1; ++i)
            sum += context->conv_tables [i] [sp->delay [i] = sp->delay [i+1]];

        sum += context->conv_tables [i] [sp->delay [i] = (unsigned char)*samptr];
#endif

        *samptr++ = (sum + 8) >> 4;

        if (++chan == context->num_channels) {
            scount--;
            chan = 0;
        }
    }

    if (context->reset) {
        extrapolate_pcm (samples, HISTORY_BYTES - 1, num_samples, context->num_channels);
        context->reset = 0;
    }
}

// This function is used to linearly extrapolate some samples at the beginning of the first
// decoded frame because we don't have the previous DSD data to prefill the decimation filter.
// Currently we only extrapolate at the beginning of the file because we have an implicit
// delay in the decimation. It might be better, but more complicated, to have zero delay in
// the decimation and split the extrapolated samples between the beginning and end of the
// file.

static void extrapolate_pcm (int32_t *samples, int samples_to_extrapolate, int samples_visible, int num_channels)
{
    int scount = num_channels, min_period = 5, max_period = 10;

    if (samples_visible < samples_to_extrapolate + min_period * 2)
        return;

    if (samples_visible < samples_to_extrapolate + max_period * 2)
        max_period = (samples_visible - samples_to_extrapolate) / 2;

    while (scount--) {
        float left_value_ave = 0.0, right_value_ave = 0.0, slope;
        int period, i;

        for (period = min_period; period <= max_period; ++period) {
            float left_ratio = (samples_to_extrapolate + period / 2.0F) / period, right_ratio = (period / 2.0F) / period;
            int32_t *sam1 = samples + samples_to_extrapolate * num_channels, *sam2 = sam1 + period * num_channels;
            float ave1 = 0.0, ave2 = 0.0;

            for (i = 0; i < period; ++i) {
                ave1 += (float) sam1 [i * num_channels] / period;
                ave2 += (float) sam2 [i * num_channels] / period;
            }

            left_value_ave += ave1 + (ave1 - ave2) * left_ratio;
            right_value_ave += ave1 + (ave1 - ave2) * right_ratio;
        }

        right_value_ave /= (max_period - min_period + 1);
        left_value_ave /= (max_period - min_period + 1);
        slope = (right_value_ave - left_value_ave) / (samples_to_extrapolate - 1);

        for (i = 0; i < samples_to_extrapolate; ++i)
            samples [i * num_channels] = (int32_t) (left_value_ave + i * slope + 0.5);

        samples++;
    }
}

void decimate_dsd_destroy (void *decimate_context)
{
    DecimationContext *context = (DecimationContext *) decimate_context;

    if (!context)
        return;

    if (context->chans)
        free (context->chans);

    free (context);
}

#endif      // ENABLE_DSD
