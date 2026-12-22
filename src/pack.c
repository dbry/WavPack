////////////////////////////////////////////////////////////////////////////
//                           **** WAVPACK ****                            //
//                  Hybrid Lossless Wavefile Compressor                   //
//                Copyright (c) 1998 - 2025 David Bryant                  //
//               MMX optimizations (c) 2006 Joachim Henke                 //
//                          All Rights Reserved.                          //
//      Distributed under the BSD Software License (see license.txt)      //
////////////////////////////////////////////////////////////////////////////

// pack.c

// This module actually handles the compression of the audio data, except for
// the entropy encoding which is handled by the write_words.c module. For better
// efficiency, the conversion is isolated to tight loops that handle an entire
// buffer.

#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "wavpack_local.h"
#include "decorr_tables.h"      // contains data, only include from this module!

///////////////////////////// executable code ////////////////////////////////

// This function initializes everything required to pack WavPack bitstreams and
// must be called BEFORE any other function in this module. Normally the passed
// WavpackStream structure would already be cleared, however this function can
// also be used to clear the stream context of history which is required after
// discontinuities caused by multi-threaded temporal encoding. This is why,
// for example, we do not clear the sample_index here.

void pack_init (WavpackStream *wps)
{
    wps->num_terms = 0;
    wps->dc.error [0] = wps->dc.error [1] = 0;
    CLEARA (wps->decorr_passes);
    CLEAR (wps->dc);

    if (wps->delta_decay == 0.0)
        wps->delta_decay = 2.0;

    if (wps->wpc->config.flags & CONFIG_DYNAMIC_SHAPING) {
        wps->dc.shaping_data = malloc (wps->wpc->max_samples * sizeof (*wps->dc.shaping_data));
        CLEAR (wps->analysis_pass);
        wps->analysis_pass.term = 18;
        wps->analysis_pass.delta = 2;
    }
    else if (wps->wpc->config.shaping_weight) {
        int32_t weight = (int32_t) floor (wps->wpc->config.shaping_weight * 1024.0 + 0.5);

        if (weight <= -1000)
            weight = -1000;

        wps->dc.shaping_acc [0] = wps->dc.shaping_acc [1] = weight << 16;
    }

    if (!wps->wpc->config.xmode)
        wps->num_passes = 0;
    else if (wps->wpc->config.xmode == 1)
        wps->num_passes = 2;
    else if (wps->wpc->config.xmode == 2)
        wps->num_passes = 4;
    else
        wps->num_passes = 9;

#ifdef ENABLE_THREADS
    // For temporal multithreading, add a couple of passes to the -x1 and -x2 modes to
    // compensate for the compression degradation caused by the discontinuities.

    if (wps->wpc->config.xmode && wps->wpc->config.xmode <= 2 &&
        wps->wpc->num_workers && wps->wpc->num_streams == 1)
            wps->num_passes += 2;
#endif

    if (wps->wpc->config.flags & CONFIG_VERY_HIGH_FLAG) {
        wps->num_decorrs = NUM_VERY_HIGH_SPECS;
        wps->decorr_specs = very_high_specs;
    }
    else if (wps->wpc->config.flags & CONFIG_HIGH_FLAG) {
        wps->num_decorrs = NUM_HIGH_SPECS;
        wps->decorr_specs = high_specs;
    }
    else if (wps->wpc->config.flags & CONFIG_FAST_FLAG) {
        wps->num_decorrs = NUM_FAST_SPECS;
        wps->decorr_specs = fast_specs;
    }
    else {
        wps->num_decorrs = NUM_DEFAULT_SPECS;
        wps->decorr_specs = default_specs;
    }

    init_words (wps);
}

// Allocate room for and copy the decorrelation terms from the decorr_passes
// array into the specified metadata structure. Both the actual term id and
// the delta are packed into single characters.

static void write_decorr_terms (WavpackStream *wps, WavpackMetadata *wpmd)
{
    int tcount = wps->num_terms;
    struct decorr_pass *dpp;
    char *byteptr;

    byteptr = wpmd->data = malloc (tcount + 1);
    wpmd->id = ID_DECORR_TERMS;

    for (dpp = wps->decorr_passes; tcount--; ++dpp)
        *byteptr++ = ((dpp->term + 5) & 0x1f) | ((dpp->delta << 5) & 0xe0);

    wpmd->byte_length = (int32_t)(byteptr - (char *) wpmd->data);
}

// Allocate room for and copy the decorrelation term weights from the
// decorr_passes array into the specified metadata structure. The weights
// range +/-1024, but are rounded and truncated to fit in signed chars for
// metadata storage. Weights are separate for the two channels

static void write_decorr_weights (WavpackStream *wps, WavpackMetadata *wpmd)
{
    struct decorr_pass *dpp = wps->decorr_passes;
    int tcount = wps->num_terms, i;
    char *byteptr;

    byteptr = wpmd->data = malloc ((tcount * 2) + 1);
    wpmd->id = ID_DECORR_WEIGHTS;

    for (i = wps->num_terms - 1; i >= 0; --i)
        if (store_weight (dpp [i].weight_A) ||
            (!(wps->wphdr.flags & MONO_DATA) && store_weight (dpp [i].weight_B)))
                break;

    tcount = i + 1;

    for (i = 0; i < wps->num_terms; ++i) {
        if (i < tcount) {
            dpp [i].weight_A = restore_weight (*byteptr++ = store_weight (dpp [i].weight_A));

            if (!(wps->wphdr.flags & MONO_DATA))
                dpp [i].weight_B = restore_weight (*byteptr++ = store_weight (dpp [i].weight_B));
        }
        else
            dpp [i].weight_A = dpp [i].weight_B = 0;
    }

    wpmd->byte_length = (int32_t)(byteptr - (char *) wpmd->data);
}

// Allocate room for and copy the decorrelation samples from the decorr_passes
// array into the specified metadata structure. The samples are signed 32-bit
// values, but are converted to signed log2 values for storage in metadata.
// Values are stored for both channels and are specified from the first term
// with unspecified samples set to zero. The number of samples stored varies
// with the actual term value, so those must obviously be specified before
// these in the metadata list. Any number of terms can have their samples
// specified from no terms to all the terms, however I have found that
// sending more than the first term's samples is a waste. The "wcount"
// variable can be set to the number of terms to have their samples stored.

static void write_decorr_samples (WavpackStream *wps, WavpackMetadata *wpmd)
{
    int tcount = wps->num_terms, wcount = 1, temp;
    struct decorr_pass *dpp;
    unsigned char *byteptr;

    byteptr = wpmd->data = malloc (256);
    wpmd->id = ID_DECORR_SAMPLES;

    for (dpp = wps->decorr_passes; tcount--; ++dpp)
        if (wcount) {
            if (dpp->term > MAX_TERM) {
                dpp->samples_A [0] = wp_exp2s (temp = wp_log2s (dpp->samples_A [0]));
                *byteptr++ = temp;
                *byteptr++ = temp >> 8;
                dpp->samples_A [1] = wp_exp2s (temp = wp_log2s (dpp->samples_A [1]));
                *byteptr++ = temp;
                *byteptr++ = temp >> 8;

                if (!(wps->wphdr.flags & MONO_DATA)) {
                    dpp->samples_B [0] = wp_exp2s (temp = wp_log2s (dpp->samples_B [0]));
                    *byteptr++ = temp;
                    *byteptr++ = temp >> 8;
                    dpp->samples_B [1] = wp_exp2s (temp = wp_log2s (dpp->samples_B [1]));
                    *byteptr++ = temp;
                    *byteptr++ = temp >> 8;
                }
            }
            else if (dpp->term < 0) {
                dpp->samples_A [0] = wp_exp2s (temp = wp_log2s (dpp->samples_A [0]));
                *byteptr++ = temp;
                *byteptr++ = temp >> 8;
                dpp->samples_B [0] = wp_exp2s (temp = wp_log2s (dpp->samples_B [0]));
                *byteptr++ = temp;
                *byteptr++ = temp >> 8;
            }
            else {
                int m = 0, cnt = dpp->term;

                while (cnt--) {
                    dpp->samples_A [m] = wp_exp2s (temp = wp_log2s (dpp->samples_A [m]));
                    *byteptr++ = temp;
                    *byteptr++ = temp >> 8;

                    if (!(wps->wphdr.flags & MONO_DATA)) {
                        dpp->samples_B [m] = wp_exp2s (temp = wp_log2s (dpp->samples_B [m]));
                        *byteptr++ = temp;
                        *byteptr++ = temp >> 8;
                    }

                    m++;
                }
            }

            wcount--;
        }
        else {
            CLEARA (dpp->samples_A);
            CLEARA (dpp->samples_B);
        }

    wpmd->byte_length = (int32_t)(byteptr - (unsigned char *) wpmd->data);
}

// Allocate room for and copy the noise shaping info into the specified
// metadata structure. These would normally be written to the
// "correction" file and are used for lossless reconstruction of
// hybrid data. The "delta" parameter is not yet used in encoding as it
// will be part of the "quality" mode.

static void write_shaping_info (WavpackStream *wps, WavpackMetadata *wpmd)
{
    char *byteptr;
    int temp;

    byteptr = wpmd->data = malloc (12);
    wpmd->id = ID_SHAPING_WEIGHTS;

    wps->dc.error [0] = wp_exp2s (temp = wp_log2s (wps->dc.error [0]));
    *byteptr++ = temp;
    *byteptr++ = temp >> 8;
    wps->dc.shaping_acc [0] = wp_exp2s (temp = wp_log2s (wps->dc.shaping_acc [0]));
    *byteptr++ = temp;
    *byteptr++ = temp >> 8;

    if (!(wps->wphdr.flags & MONO_DATA)) {
        wps->dc.error [1] = wp_exp2s (temp = wp_log2s (wps->dc.error [1]));
        *byteptr++ = temp;
        *byteptr++ = temp >> 8;
        wps->dc.shaping_acc [1] = wp_exp2s (temp = wp_log2s (wps->dc.shaping_acc [1]));
        *byteptr++ = temp;
        *byteptr++ = temp >> 8;
    }

    if (wps->dc.shaping_delta [0] | wps->dc.shaping_delta [1]) {
        wps->dc.shaping_delta [0] = wp_exp2s (temp = wp_log2s (wps->dc.shaping_delta [0]));
        *byteptr++ = temp;
        *byteptr++ = temp >> 8;

        if (!(wps->wphdr.flags & MONO_DATA)) {
            wps->dc.shaping_delta [1] = wp_exp2s (temp = wp_log2s (wps->dc.shaping_delta [1]));
            *byteptr++ = temp;
            *byteptr++ = temp >> 8;
        }
    }

    wpmd->byte_length = (int32_t)(byteptr - (char *) wpmd->data);
}

// Allocate room for and copy the int32 data values into the specified
// metadata structure. This data is used for integer data that has more
// than 24 bits of magnitude or, in some cases, it's used to eliminate
// redundant bits from any audio stream.

static void write_int32_info (WavpackStream *wps, WavpackMetadata *wpmd)
{
    char *byteptr;

    byteptr = wpmd->data = malloc (4);
    wpmd->id = ID_INT32_INFO;
    *byteptr++ = wps->int32_sent_bits;
    *byteptr++ = wps->int32_zeros;
    *byteptr++ = wps->int32_ones;
    *byteptr++ = wps->int32_dups;
    wpmd->byte_length = (int32_t)(byteptr - (char *) wpmd->data);
}

static void write_float_info (WavpackStream *wps, WavpackMetadata *wpmd)
{
    char *byteptr;

    byteptr = wpmd->data = malloc (4);
    wpmd->id = ID_FLOAT_INFO;
    *byteptr++ = wps->float_flags;
    *byteptr++ = wps->float_shift;
    *byteptr++ = wps->float_max_exp;
    *byteptr++ = wps->float_norm_exp;
    wpmd->byte_length = (int32_t)(byteptr - (char *) wpmd->data);
}

// Allocate room for and copy the multichannel information into the specified
// metadata structure. The first byte is the total number of channels and the
// following bytes represent the channel_mask as described for Microsoft
// WAVEFORMATEX.

static void write_channel_info (WavpackStream *wps, WavpackMetadata *wpmd)
{
    uint32_t mask = wps->wpc->config.channel_mask;
    char *byteptr = wpmd->data = malloc (8);

    wpmd->id = ID_CHANNEL_INFO;

    if (wps->wpc->num_streams > OLD_MAX_STREAMS) {       // if > 8 streams, use 6 or 7 bytes (breaks old decoders
        *byteptr++ = wps->wpc->config.num_channels - 1;  // that could only handle 8 streams) and allow (in theory)
        *byteptr++ = wps->wpc->num_streams - 1;          // up to 4096 channels
        *byteptr++ = (((wps->wpc->num_streams - 1) >> 4) & 0xf0) | (((wps->wpc->config.num_channels - 1) >> 8) & 0xf);
        *byteptr++ = mask;
        *byteptr++ = (mask >> 8);
        *byteptr++ = (mask >> 16);

        if (mask & 0xff000000)                      // this will break versions < 5.0, but is RF64-specific
            *byteptr++ = (mask >> 24);
    }
    else {                                          // otherwise use only 1 to 5 bytes
        *byteptr++ = wps->wpc->config.num_channels;

        while (mask) {
            *byteptr++ = mask;
            mask >>= 8;
        }
    }

    wpmd->byte_length = (int32_t)(byteptr - (char *) wpmd->data);
}

// Allocate room for and copy the multichannel identities into the specified
// metadata structure. Data is an array of unsigned characters representing
// any channels in the file that DO NOT match one the 18 Microsoft standard
// channels (and are represented in the channel mask). A value of 0 is not
// allowed and 0xff means an unknown or undefined channel identity.

static void write_channel_identities_info (WavpackStream *wps, WavpackMetadata *wpmd)
{
    wpmd->byte_length = (int) strlen ((char *) wps->wpc->channel_identities);
    wpmd->data = strdup ((char *) wps->wpc->channel_identities);
    wpmd->id = ID_CHANNEL_IDENTITIES;
}

// Allocate room for and copy the configuration information into the specified
// metadata structure. Currently, we just store the upper 3 bytes of
// config.flags and only in the first block of audio data. Note that this is
// for informational purposes not required for playback or decoding (like
// whether high or fast mode was specified).

static void write_config_info (WavpackStream *wps, WavpackMetadata *wpmd)
{
    char *byteptr;

    byteptr = wpmd->data = malloc (8);
    wpmd->id = ID_CONFIG_BLOCK;
    *byteptr++ = (char) (wps->wpc->config.flags >> 8);
    *byteptr++ = (char) (wps->wpc->config.flags >> 16);
    *byteptr++ = (char) (wps->wpc->config.flags >> 24);

    if (wps->wpc->config.flags & CONFIG_EXTRA_MODE)
        *byteptr++ = (char) wps->wpc->config.xmode;

    // for the 5.0.0 alpha, we wrote the qmode flags here, but this
    // has been replaced with the new_config block
    // *byteptr++ = (char) wps->wpc->config.qmode;

    wpmd->byte_length = (int32_t)(byteptr - (char *) wpmd->data);
}

// Allocate room for and copy the "new" configuration information into the
// specified metadata structure. This is all the stuff introduced with version
// 5.0 and includes the qmode flags (big-endian, etc.) and CAF extended
// channel layouts (including optional reordering). Even if there is no new
// configuration, we still send the empty metadata block to signal a 5.0 file.

static void write_new_config_info (WavpackStream *wps, WavpackMetadata *wpmd)
{
    char *byteptr = wpmd->data = malloc (260);

    wpmd->id = ID_NEW_CONFIG_BLOCK;

    if (wps->wpc->file_format || (wps->wpc->config.qmode & 0xff) || wps->wpc->channel_layout) {
        *byteptr++ = (char) wps->wpc->file_format;
        *byteptr++ = (char) wps->wpc->config.qmode;

        if (wps->wpc->channel_layout) {
            int nchans = wps->wpc->channel_layout & 0xff;

            *byteptr++ = (char) ((wps->wpc->channel_layout & 0xff0000) >> 16);

            if (wps->wpc->channel_reordering || nchans != wps->wpc->config.num_channels)
                *byteptr++ = (char) nchans;

            if (wps->wpc->channel_reordering) {
                int i, num_to_send = 0;

                // to save space, don't send redundant reorder string bytes

                for (i = 0; i < nchans; ++i)
                    if (wps->wpc->channel_reordering [i] != i)
                        num_to_send = i + 1;

                if (num_to_send) {
                    memcpy (byteptr, wps->wpc->channel_reordering, num_to_send);
                    byteptr += num_to_send;
                }
            }
        }
    }

    wpmd->byte_length = (int32_t)(byteptr - (char *) wpmd->data);
}

// Allocate room for and copy the non-standard sampling rate into the specified
// metadata structure. We normally store the lower 3 bytes of the sampling rate,
// unless 4 bytes are required (introduced in version 5). Note that this would
// only be used when the sampling rate was not included in the table of 15
// "standard" values.

static void write_sample_rate (WavpackStream *wps, WavpackMetadata *wpmd)
{
    char *byteptr;

    byteptr = wpmd->data = malloc (4);
    wpmd->id = ID_SAMPLE_RATE;
    *byteptr++ = (char) (wps->wpc->config.sample_rate);
    *byteptr++ = (char) (wps->wpc->config.sample_rate >> 8);
    *byteptr++ = (char) (wps->wpc->config.sample_rate >> 16);

    // handle 4-byte sampling rates for scientific applications, etc.

    if (wps->wpc->config.sample_rate & 0x7f000000)
        *byteptr++ = (char) (wps->wpc->config.sample_rate >> 24) & 0x7f;

    wpmd->byte_length = (int32_t)(byteptr - (char *) wpmd->data);
}

// Pack an entire block of samples (either mono or stereo) into a completed
// WavPack block. This function is actually a shell for pack_samples() and
// performs tasks like handling any shift required by the format, preprocessing
// of floating point data or integer data over 24 bits wide, and implementing
// the "extra" mode (via the extra?.c modules). It is assumed that there is
// sufficient space for the completed block at "wps->blockbuff" and that
// "wps->blockend" points to the end of the available space. A return value of
// FALSE indicates an error.

static int scan_int32_data (WavpackStream *wps, int32_t *values, int32_t num_values);
static void scan_int32_quick (WavpackStream *wps, int32_t *values, int32_t num_values);
static void send_int32_data (WavpackStream *wps, int32_t *values, int32_t num_values);
static int scan_redundancy (int32_t *values, int32_t num_values);
static int pack_samples (WavpackStream *wps, int32_t *buffer);
static void bs_open_write (Bitstream *bs, void *buffer_start, void *buffer_end);
static uint32_t bs_close_write (Bitstream *bs);

int pack_block (WavpackStream *wps, int32_t *buffer)
{
    uint32_t flags = wps->wphdr.flags, sflags = wps->wphdr.flags;
    int32_t sample_count = wps->wphdr.block_samples, *orig_data = NULL;
    int dynamic_shaping_done = FALSE;

    // This is done first because this code can potentially change the size of the block about to
    // be encoded. This can happen because the dynamic noise shaping algorithm wants to send a
    // shorter block because the desired noise-shaping profile is changing quickly. It can also
    // be that the --merge-blocks feature wants to create a longer block because it combines areas
    // with equal redundancy. These are not applicable for anything besides the first stream of
    // the file and they are not applicable with float data or >24-bit data.

    if (!wps->stream_index && !(flags & FLOAT_DATA) && (flags & MAG_MASK) >> MAG_LSB < 24) {
        if ((wps->wpc->config.flags & CONFIG_DYNAMIC_SHAPING) && !wps->wpc->config.block_samples) {
            dynamic_noise_shaping (wps, buffer, TRUE);
            sample_count = wps->wphdr.block_samples;
            dynamic_shaping_done = TRUE;
        }
        else if (wps->wpc->block_boundary && sample_count >= (int32_t) wps->wpc->block_boundary * 2) {
            int bc = sample_count / wps->wpc->block_boundary, chans = (flags & MONO_DATA) ? 1 : 2;
            int res = scan_redundancy (buffer, wps->wpc->block_boundary * chans), i;

            for (i = 1; i < bc; ++i)
                if (res != scan_redundancy (buffer + (i * wps->wpc->block_boundary * chans),
                    wps->wpc->block_boundary * chans)) {
                        sample_count = wps->wphdr.block_samples = wps->wpc->block_boundary * i;
                        break;
                    }
        }
    }

    // This code scans stereo data to check whether it can be stored as mono data
    // (i.e., all L/R samples identical). Only available with MAX_STREAM_VERS.

    if (!(flags & MONO_FLAG) && wps->wpc->stream_version == MAX_STREAM_VERS) {
        int32_t lor = 0, diff = 0;
        int32_t *sptr, *dptr, i;

        for (sptr = buffer, i = 0; i < (int32_t) sample_count; sptr += 2, i++) {
            lor |= sptr [0] | sptr [1];
            diff |= sptr [0] ^ sptr [1];

            if (lor && diff)
                break;
        }

        if (i == sample_count && lor && !diff) {
            flags &= ~(JOINT_STEREO | CROSS_DECORR | HYBRID_BALANCE);
            wps->wphdr.flags = flags |= FALSE_STEREO;
            dptr = buffer;
            sptr = buffer;

            for (i = sample_count; i--; sptr++)
                *dptr++ = *sptr++;

            if (!wps->false_stereo) {
                wps->false_stereo = 1;
                wps->num_terms = 0;
                init_words (wps);
            }
        }
        else if (wps->false_stereo) {
            wps->false_stereo = 0;
            wps->num_terms = 0;
            init_words (wps);
        }
    }

    // This is where we handle any fixed shift which occurs when the integer size does not evenly fit
    // in bytes (like 12-bit or 20-bit) and is the same for the entire file (not based on scanning)

    if (flags & SHIFT_MASK) {
        int shift = (flags & SHIFT_MASK) >> SHIFT_LSB;
        int mag = (flags & MAG_MASK) >> MAG_LSB;
        uint32_t cnt = sample_count;
        int32_t *ptr = buffer;

        if (flags & MONO_DATA)
            while (cnt--)
                *ptr++ >>= shift;
        else
            while (cnt--) {
                *ptr++ >>= shift;
                *ptr++ >>= shift;
            }

        if ((mag -= shift) < 0)
            flags &= ~MAG_MASK;
        else
            flags -= (1 << MAG_LSB) * shift;

        wps->wphdr.flags = flags;
    }

    // The regular WavPack decorrelation and entropy encoding can handle up to 24-bit integer data. If
    // we have float data or integers larger than 24-bit, then we have to potentially do extra processing.
    // For lossy encoding, we can simply convert this data in-place to 24-bit data and encode and sent
    // that, along with some metadata about how to restore the original format (even if the restoration
    // is not exact). However, for lossless operation we must make a copy of the original data that will
    // be used to create a "extension stream" that will allow verbatim restoration of the original data.
    // In the hybrid mode that extension goes in the correction file, otherwise it goes in the mail file.

    if ((flags & FLOAT_DATA) || (flags & MAG_MASK) >> MAG_LSB >= 24) {      // if float data or >24-bit integers...

        // if lossless we have to copy the data to use later...

        if ((!(flags & HYBRID_FLAG) || wps->wpc->wvc_flag) && !(wps->wpc->config.flags & CONFIG_SKIP_WVX)) {
            orig_data = malloc (sizeof (f32) * ((flags & MONO_DATA) ? sample_count : sample_count * 2));
            memcpy (orig_data, buffer, sizeof (f32) * ((flags & MONO_DATA) ? sample_count : sample_count * 2));

            if (flags & FLOAT_DATA) {                                       // if lossless float data come here
                wps->float_norm_exp = wps->wpc->config.float_norm_exp;

                if (!scan_float_data (wps, (f32 *) buffer, (flags & MONO_DATA) ? sample_count : sample_count * 2)) {
                    free (orig_data);
                    orig_data = NULL;
                }
            }
            else {                                                          // otherwise lossless > 24-bit integers
                if (!scan_int32_data (wps, buffer, (flags & MONO_DATA) ? sample_count : sample_count * 2)) {
                    free (orig_data);
                    orig_data = NULL;
                }
            }
        }
        else {                                                              // otherwise, we're lossy, so no copy
            if (flags & FLOAT_DATA) {
                wps->float_norm_exp = wps->wpc->config.float_norm_exp;

                if (scan_float_data (wps, (f32 *) buffer, (flags & MONO_DATA) ? sample_count : sample_count * 2))
                    wps->lossy_blocks = TRUE;
            }
            else if (scan_int32_data (wps, buffer, (flags & MONO_DATA) ? sample_count : sample_count * 2))
                wps->lossy_blocks = TRUE;
        }

        // if there's any chance of magnitude change, clear the noise-shaping error term
        // and also reset the entropy encoder (which this does)

        wps->dc.error [0] = wps->dc.error [1] = 0;
        wps->num_terms = 0;
    }
    // if 24-bit integers or less we do a "quick" scan which just scans for redundancy and does NOT set the flag's "magnitude" value
    else {
        scan_int32_quick (wps, buffer, (flags & MONO_DATA) ? sample_count : sample_count * 2);

        if (wps->shift != wps->int32_zeros + wps->int32_ones + wps->int32_dups) {   // detect a change in any redundancy shifting here
            wps->shift = wps->int32_zeros + wps->int32_ones + wps->int32_dups;
            wps->dc.error [0] = wps->dc.error [1] = 0;                              // on a change, clear the noise-shaping error term and
            wps->num_terms = 0;                                                     // also reset the entropy encoder (which this does)
        }
    }

    if ((wps->wpc->config.flags & CONFIG_DYNAMIC_SHAPING) && !dynamic_shaping_done)      // calculate dynamic noise profile
        dynamic_noise_shaping (wps, buffer, FALSE);

    // In some cases we need to start the decorrelation and entropy encoding from scratch. This
    // could be because we switched from stereo to mono encoding or because the magnitude of
    // the data changed, or just because this is the first block.

    if (!wps->num_passes && !wps->num_terms) {
        wps->num_passes = 1;

        if (flags & MONO_DATA)
            execute_mono (wps, buffer, 1, 0);
        else
            execute_stereo (wps, buffer, 1, 0);

        wps->num_passes = 0;
    }

    // actually pack the block here and return on an error (which pretty much can only be a block buffer overrun)

    if (!pack_samples (wps, buffer)) {
        wps->wphdr.flags = sflags;

        if (orig_data)
            free (orig_data);

        return FALSE;
    }
    else
        wps->wphdr.flags = sflags;

    // potentially move any unused dynamic noise shaping profile data to use next time

    if (wps->dc.shaping_data) {
        if (wps->dc.shaping_samples != sample_count)
            memmove (wps->dc.shaping_data, wps->dc.shaping_data + sample_count,
                (wps->dc.shaping_samples - sample_count) * sizeof (*wps->dc.shaping_data));

        wps->dc.shaping_samples -= sample_count;
    }

    // finally, if we're doing lossless float data or lossless >24-bit integers, this is where we take the
    // original data that we saved earlier and create the "extension" stream containing the information
    // required to refine the "lossy" 24-bit data into the lossless original

    if (orig_data) {
        uint32_t data_count;
        unsigned char *cptr;

        if (wps->wpc->wvc_flag)
            cptr = wps->block2buff + ((WavpackHeader *) wps->block2buff)->ckSize + 8;
        else
            cptr = wps->blockbuff + ((WavpackHeader *) wps->blockbuff)->ckSize + 8;

        bs_open_write (&wps->wvxbits, cptr + 8, wps->wpc->wvc_flag ? wps->block2end : wps->blockend);

        if (flags & FLOAT_DATA)
            send_float_data (wps, (f32*) orig_data, (flags & MONO_DATA) ? sample_count : sample_count * 2);
        else
            send_int32_data (wps, orig_data, (flags & MONO_DATA) ? sample_count : sample_count * 2);

        data_count = bs_close_write (&wps->wvxbits);
        free (orig_data);

        if (data_count) {
            if (data_count != (uint32_t) -1) {
                if ((wps->wpc->config.flags & CONFIG_OPTIMIZE_32BIT) && !(flags & FLOAT_DATA))
                    *cptr++ = ID_WVX_NEW_BITSTREAM | ID_LARGE;
                else
                    *cptr++ = ID_WVX_BITSTREAM | ID_LARGE;

                *cptr++ = (data_count += 4) >> 1;
                *cptr++ = data_count >> 9;
                *cptr++ = data_count >> 17;
                *cptr++ = wps->crc_x;
                *cptr++ = wps->crc_x >> 8;
                *cptr++ = wps->crc_x >> 16;
                *cptr = wps->crc_x >> 24;

                if (wps->wpc->wvc_flag)
                    ((WavpackHeader *) wps->block2buff)->ckSize += data_count + 4;
                else
                    ((WavpackHeader *) wps->blockbuff)->ckSize += data_count + 4;
            }
            else
                return FALSE;
        }
    }

    return TRUE;
}

// Quickly scan a buffer of long integer data and determine whether any
// redundancy in the LSBs can be used to reduce the data's magnitude. If yes,
// then the INT32_DATA flag is set and the int32 parameters are set. This
// version is designed to terminate as soon as it figures out that no
// redundancy is available so that it can be used for all files.

static void scan_int32_quick (WavpackStream *wps, int32_t *values, int32_t num_values)
{
    uint32_t magdata = 0, ordata = 0, xordata = 0, anddata = ~0;
    int total_shift = 0;
    int32_t *dp, count;

    wps->int32_sent_bits = wps->int32_zeros = wps->int32_ones = wps->int32_dups = 0;

    for (dp = values, count = num_values; count--; dp++) {
        magdata |= (*dp < 0) ? ~*dp : *dp;
        xordata |= *dp ^ -(*dp & 1);
        anddata &= *dp;
        ordata |= *dp;

        if ((ordata & 1) && !(anddata & 1) && (xordata & 2))
            return;
    }

    wps->wphdr.flags &= ~MAG_MASK;

    while (magdata) {
        wps->wphdr.flags += 1 << MAG_LSB;
        magdata >>= 1;
    }

    if (!(wps->wphdr.flags & MAG_MASK))
        return;

    if (!(ordata & 1))
        while (!(ordata & 1)) {
            wps->wphdr.flags -= 1 << MAG_LSB;
            wps->int32_zeros++;
            total_shift++;
            ordata >>= 1;
        }
    else if (anddata & 1)
        while (anddata & 1) {
            wps->wphdr.flags -= 1 << MAG_LSB;
            wps->int32_ones++;
            total_shift++;
            anddata >>= 1;
        }
    else if (!(xordata & 2))
        while (!(xordata & 2)) {
            wps->wphdr.flags -= 1 << MAG_LSB;
            wps->int32_dups++;
            total_shift++;
            xordata >>= 1;
        }

    if (total_shift) {
        wps->wphdr.flags |= INT32_DATA;

        for (dp = values, count = num_values; count--; dp++)
            *dp >>= total_shift;
    }
}

static int scan_redundancy (int32_t *values, int32_t num_values)
{
    uint32_t ordata = 0, xordata = 0, anddata = ~0;
    int redundant_bits = 0;
    int32_t *dp, count;

    for (dp = values, count = num_values; count--; dp++) {
        xordata |= *dp ^ -(*dp & 1);
        anddata &= *dp;
        ordata |= *dp;

        if ((ordata & 1) && !(anddata & 1) && (xordata & 2))
            return 0;
    }

    if (!ordata || anddata == ~0 || !xordata)
        return 0;

    if (!(ordata & 1))
        while (!(ordata & 1)) {
            redundant_bits++;
            ordata >>= 1;
        }
    else if (anddata & 1)
        while (anddata & 1) {
            redundant_bits = (redundant_bits + 1) | 0x40;
            anddata >>= 1;
        }
    else if (!(xordata & 2))
        while (!(xordata & 2)) {
            redundant_bits = (redundant_bits + 1) | 0x80;
            redundant_bits++;
            xordata >>= 1;
        }

    return redundant_bits;
}

// Scan a buffer of long integer data and determine whether any redundancy in
// the LSBs can be used to reduce the data's magnitude. If yes, then the
// INT32_DATA flag is set and the int32 parameters are set. If bits must still
// be transmitted literally to get down to 24 bits (which is all the integer
// compression code can handle) then we return TRUE to indicate that a wvx
// stream must be created in either lossless mode.

static int scan_int32_data (WavpackStream *wps, int32_t *values, int32_t num_values)
{
    uint32_t magdata = 0, ordata = 0, xordata = 0, anddata = ~0;
    uint32_t crc = 0xffffffff;
    int total_shift = 0;
    int32_t *dp, count;

    wps->int32_sent_bits = wps->int32_zeros = wps->int32_ones = wps->int32_dups = 0;

    for (dp = values, count = num_values; count--; dp++) {
        crc = crc * 9 + (*dp & 0xffff) * 3 + ((*dp >> 16) & 0xffff);
        magdata |= (*dp < 0) ? ~*dp : *dp;
        xordata |= *dp ^ -(*dp & 1);
        anddata &= *dp;
        ordata |= *dp;
    }

    wps->crc_x = crc;
    wps->wphdr.flags &= ~MAG_MASK;

    while (magdata) {
        wps->wphdr.flags += 1 << MAG_LSB;
        magdata >>= 1;
    }

    if (!((wps->wphdr.flags & MAG_MASK) >> MAG_LSB)) {
        wps->wphdr.flags &= ~INT32_DATA;
        return FALSE;
    }

    if (!(ordata & 1))
        while (!(ordata & 1)) {
            wps->wphdr.flags -= 1 << MAG_LSB;
            wps->int32_zeros++;
            total_shift++;
            ordata >>= 1;
        }
    else if (anddata & 1)
        while (anddata & 1) {
            wps->wphdr.flags -= 1 << MAG_LSB;
            wps->int32_ones++;
            total_shift++;
            anddata >>= 1;
        }
    else if (!(xordata & 2))
        while (!(xordata & 2)) {
            wps->wphdr.flags -= 1 << MAG_LSB;
            wps->int32_dups++;
            total_shift++;
            xordata >>= 1;
        }

    if (((wps->wphdr.flags & MAG_MASK) >> MAG_LSB) > 23) {
        wps->int32_sent_bits = (unsigned char)(((wps->wphdr.flags & MAG_MASK) >> MAG_LSB) - 23);
        total_shift += wps->int32_sent_bits;
        wps->wphdr.flags &= ~MAG_MASK;
        wps->wphdr.flags += 23 << MAG_LSB;
    }

    if (total_shift) {
        wps->wphdr.flags |= INT32_DATA;

        for (dp = values, count = num_values; count--; dp++)
            *dp >>= total_shift;
    }

    return wps->int32_sent_bits;
}

// For the specified buffer values and the int32 parameters stored in "wps",
// send the literal bits required to the "wvxbits" bitstream.

static void send_int32_data (WavpackStream *wps, int32_t *values, int32_t num_values)
{
    int sent_bits = wps->int32_sent_bits, pre_shift;
    int32_t mask = (1 << sent_bits) - 1;

    pre_shift = wps->int32_zeros + wps->int32_ones + wps->int32_dups;

    if (sent_bits) {
        int32_t count, *dp;
        int max_width = 0;

        for (dp = values, count = num_values; count--; dp++)
            *dp >>= pre_shift;

        if (wps->wpc->config.flags & CONFIG_OPTIMIZE_32BIT) {
            for (dp = values, count = num_values; count--; dp++)
                if (*dp) {
                    int32_t value = *dp, pvalue = value < 0 ? ~value : value;
                    int width = count_bits (pvalue);

                    while (!(value & 1)) {
                        value >>= 1;
                        width--;
                    }

                    if (width > max_width && (max_width = width) >= sent_bits + 23) {
                        max_width = 0;
                        break;
                    }
                }

            // The decoder only sees the upper (value >> sent_bits) part of each value when it calculates
            // its width, so for values whose upper part is 0 or -1 it uses sent_bits as the width. If
            // max_width were less than sent_bits it would then read fewer bits than we send for those
            // values, so don't let that happen (max_width = sent_bits is always valid when the actual
            // maximum is smaller, because those values have no more significant bits than that).

            if (max_width && max_width < sent_bits)
                max_width = sent_bits;

            putbits (max_width, 5, &wps->wvxbits);
        }

        if (max_width)
            for (dp = values, count = num_values; count--; dp++) {
                int32_t pvalue = *dp < 0 ? ~*dp : *dp;
                int width = count_bits (pvalue);
                int bits_to_send = sent_bits;

                if (width <= max_width || (bits_to_send -= width - max_width) > 0) {
                    *dp = (*dp >> (sent_bits - bits_to_send)) & ((1U << bits_to_send) - 1);
                    putbits (*dp, bits_to_send, &wps->wvxbits);
                }
            }
        else
            for (dp = values, count = num_values; count--; dp++) {
                int32_t value = *dp & mask;
                putbits (value, sent_bits, &wps->wvxbits);
            }
    }
}

// Send any pending metadata (generally RIFF headers, MD5 sums, etc.)
//
// Note that this can ONLY be called with stream index 0 which is why
// it's safe to cast away the const from the WavpackContext pointer.

void send_pending_metadata (WavpackStream *wps)
{
    WavpackContext *wpc = (WavpackContext *) wps->wpc;  // removes const!
    WavpackMetadata *wpmdp = wpc->metadata;

    while (wpc->metacount) {
        copy_metadata (wpmdp, wps->blockbuff, wps->blockend);
        wpc->metabytes -= wpmdp->byte_length;
        free_metadata (wpmdp++);
        wpc->metacount--;
    }

    free (wpc->metadata);
    wpc->metadata = NULL;
}

void send_general_metadata (WavpackStream *wps)
{
    uint32_t flags = wps->wphdr.flags;
    WavpackMetadata wpmd;

    if ((flags & SRATE_MASK) == SRATE_MASK && wps->wpc->config.sample_rate != 44100) {
        write_sample_rate (wps, &wpmd);
        copy_metadata (&wpmd, wps->blockbuff, wps->blockend);
        free_metadata (&wpmd);
    }

    if ((flags & INITIAL_BLOCK) &&
        (wps->wpc->config.num_channels > 2 ||
        wps->wpc->config.channel_mask != 0x5 - wps->wpc->config.num_channels)) {
            write_channel_info (wps, &wpmd);
            copy_metadata (&wpmd, wps->blockbuff, wps->blockend);
            free_metadata (&wpmd);

            if (wps->wpc->channel_identities) {
                write_channel_identities_info (wps, &wpmd);
                copy_metadata (&wpmd, wps->blockbuff, wps->blockend);
                free_metadata (&wpmd);
            }
    }

    if ((flags & INITIAL_BLOCK) && !wps->sample_index) {
        write_config_info (wps, &wpmd);
        copy_metadata (&wpmd, wps->blockbuff, wps->blockend);
        free_metadata (&wpmd);
    }

    if (flags & INITIAL_BLOCK) {
        write_new_config_info (wps, &wpmd);
        copy_metadata (&wpmd, wps->blockbuff, wps->blockend);
        free_metadata (&wpmd);
    }
}

// Pack an entire block of samples (either mono or stereo) into a completed
// WavPack block. It is assumed that there is sufficient space for the
// completed block at "wps->blockbuff" and that "wps->blockend" points to the
// end of the available space. A return value of FALSE indicates an error.
// Any unsent metadata is transmitted first, then required metadata for this
// block is sent, and finally the compressed integer data is sent. If a "wpx"
// stream is required for floating point data or large integer data, then this
// must be handled outside this function. To find out how much data was written
// the caller must look at the ckSize field of the written WavpackHeader, NOT
// the one in the WavpackStream.

#ifdef OPT_ASM_X86
    #define DECORR_STEREO_PASS(a,b,c) do {              \
        if (pack_cpu_has_feature_x86 (CPU_FEATURE_MMX)) \
            pack_decorr_stereo_pass_x86 (a, b, c);      \
        else decorr_stereo_pass (a, b, c); } while (0)
    #define DECORR_MONO_BUFFER pack_decorr_mono_buffer_x86
    #define SCAN_MAX_MAGNITUDE(a,b)                     \
        (pack_cpu_has_feature_x86 (CPU_FEATURE_MMX) ?   \
            scan_max_magnitude_x86 (a, b) :             \
            scan_max_magnitude (a, b))
#elif defined(OPT_ASM_X64) && (defined (_WIN64) || defined(__CYGWIN__) || defined(__MINGW64__) || defined(__midipix__))
    #define DECORR_STEREO_PASS pack_decorr_stereo_pass_x64win
    #define DECORR_MONO_BUFFER pack_decorr_mono_buffer_x64win
    #define SCAN_MAX_MAGNITUDE scan_max_magnitude_x64win
#elif defined(OPT_ASM_X64)
    #define DECORR_STEREO_PASS pack_decorr_stereo_pass_x64
    #define DECORR_MONO_BUFFER pack_decorr_mono_buffer_x64
    #define SCAN_MAX_MAGNITUDE scan_max_magnitude_x64
#else
    #define DECORR_STEREO_PASS decorr_stereo_pass
    #define DECORR_MONO_BUFFER decorr_mono_buffer
    #define SCAN_MAX_MAGNITUDE scan_max_magnitude
#endif

uint32_t ASMCALL DECORR_MONO_BUFFER (int32_t *buffer, struct decorr_pass *decorr_passes, int32_t num_terms, int32_t sample_count);

#ifdef OPT_ASM_X86
void decorr_stereo_pass (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count);
void ASMCALL pack_decorr_stereo_pass_x86 (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count);
uint32_t scan_max_magnitude (int32_t *values, int32_t num_values);
uint32_t ASMCALL scan_max_magnitude_x86 (int32_t *values, int32_t num_values);
#else
void DECORR_STEREO_PASS (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count);
uint32_t SCAN_MAX_MAGNITUDE (int32_t *values, int32_t num_values);
#endif

// This macro controls the "repack" function where a block of samples will be repacked with
// fewer terms if a single residual exceeds the specified magnitude threshold.

#define REPACK_SAFE_NUM_TERMS 5                 // 5 terms is always okay (and we truncate to this)

// SIMD decorrelation for the encoder (lossless modes without the "extra" processing)
//
// As in the decoder (see unpack.c), several consecutive decorrelation passes are done at once in
// SIMD lanes, each pass one sample behind the one before it (because each pass's input is the
// previous pass's output). The encoder is simpler than the decoder in one way: each pass predicts
// from its own *input* samples rather than its output, so the history of every lane is known as
// soon as the lane's input is, and only the weights depend on the previous sample's result. This
// also means that the cross-channel terms (-1, -2, -3) can be done in SIMD lanes like any other.
//
// The arithmetic is that of the MMX assembly: 16-bit weights (that wrap the same way) and the
// prediction computed with two PMADDWDs from the low 15 bits and the high bits of "sam", which is
// exact for any |sam| < 2^30, and also equal to apply_weight() in the C version. Each lane holds
// its weight in the high word and the rounding constant (512) in the low word, so the weight
// update is a 32-bit add (that wraps the weight at 16 bits by itself) and the multiplies don't
// need the rounding added: the low part of the prediction is PMADDWD ([1, low 15 bits of sam],
// [512, weight]) >> 10, and the high part is PMADDWD ([0, sam >> 15], [512, weight]) << 5.
//
// A group of passes is held in one or two vectors (SSE2: 4 lanes, AVX2: 8 lanes) of lanes, one
// lane per pass and channel, with the passes in order (for stereo, the left and right channels
// of a pass in adjacent lanes). In step s, pass p handles sample s - p. Two vectors give two
// independent weight chains in each step, which helps because a step is limited by the latency of
// that chain (the multiplies, the sign of the result, and the weight update).
//
// A lane with term t (1-8) predicts from the input vector of t steps earlier (the last four are
// kept in registers, older ones in a ring, which also holds the histories at the end); terms 17
// and 18 use the inputs of the previous two steps, and the cross-channel terms use the other
// channel's input from this step or the previous one:
//
//   term -1:  left from the previous right, right from this left
//   term -2:  left from this right, right from the previous left
//   term -3:  both from the other channel's previous value
//
// The first steps of a group (when the later passes have no samples yet) and the last steps (when
// the earlier passes are done) are done by the same code with masks: lanes without a sample take
// their input from the pass history (so the ring is filled correctly) and don't update their
// weights. Blocks of fewer than ENC_DECORR_MIN samples use the old pass-at-a-time code.
//
// The NEON version (4 lanes, like SSE2) keeps the weights as 32 bits (like the C code) and does
// apply_weight() exactly with a widening multiply and a rounding narrowing shift, as the decoder's
// NEON code does (see unpack.c).

#if defined(__SSE2__) || defined(_M_X64)
#define ENC_DECORR_SSE2
#define ENC_DECORR_SIMD
#include <emmintrin.h>
#ifdef __SSSE3__
#include <tmmintrin.h>
#endif
#ifdef __AVX2__
#define ENC_DECORR_AVX2
#include <immintrin.h>
#endif
#elif (defined(__ARM_NEON) || defined(__ARM_NEON__) || defined(_M_ARM64)) && !defined(NO_ENC_DECORR_NEON)
#define ENC_DECORR_NEON
#define ENC_DECORR_SIMD
#include <arm_neon.h>
#endif

// how the weights and deltas are held in the lanes (see above), and the clip limits

#ifdef ENC_DECORR_NEON
#define ENC_W(w) ((int32_t) (w))
#define ENC_D(d) ((int32_t) (d))
#define ENC_W_WEIGHT(x) (x)
#define ENC_W_MIN INT32_MIN
#define ENC_W_MAX INT32_MAX
#else
#define ENC_W(w) ((int32_t) (((uint32_t) (w) << 16) | 512))
#define ENC_D(d) ((int32_t) ((uint32_t) (d) << 16))
#define ENC_W_WEIGHT(x) ((x) >> 16)
#define ENC_W_MIN (-32768)
#define ENC_W_MAX 32767
#endif

#ifdef ENC_DECORR_SIMD

#define ENC_DECORR_MIN 32
#define ENC_RING 32         // (enough for the final histories of a 16-pass group)
#define ENC_LANES 8         // ring row size (the maximum lanes per vector)

#if defined(__GNUC__)
#define ENC_NOINLINE __attribute__ ((noinline))
#define ENC_ALIGN32 __attribute__ ((aligned (32)))
#elif defined(_MSC_VER)
#define ENC_NOINLINE __declspec(noinline)
#define ENC_ALIGN32 __declspec(align(32))
#else
#define ENC_NOINLINE
#define ENC_ALIGN32
#endif

typedef struct {
    int lanes, chans, ppv, nvecs, npasses, kind;
    int32_t m17 [2] [ENC_LANES], m18 [2] [ENC_LANES];
    int32_t m_xp [2] [ENC_LANES], m_xc [2] [ENC_LANES], w_lo [2] [ENC_LANES], w_hi [2] [ENC_LANES];
    int32_t w [2] [ENC_LANES], delta [2] [ENC_LANES];
    int32_t m_lag [MAX_TERM] [2] [ENC_LANES];   // [t - 1]: lanes that read the input t steps back
    int32_t hist [2 * ENC_LANES] [8];       // [p * chans + c] [8 + j] = input of sample j < 0
    ENC_ALIGN32 int32_t ring [2] [ENC_RING] [ENC_LANES];
} EncGroup;

// The input history of one channel of a pass: hist [8 + j] = input of sample j (-8 <= j < 0;
// only the ones the pass uses are needed). For terms 1-8, samples_X [k] holds the input of sample
// (k - term) at the start of a pass (see decorr_stereo_pass()); for 17 and 18 samples_X [0] and
// [1] hold the inputs of samples -1 and -2; for the negative terms, samples_B [0] is the previous
// left input and samples_A [0] the previous right input.

static void pass_history (struct decorr_pass *dpp, int chan, int32_t *hist)
{
    int32_t *samples = chan ? dpp->samples_B : dpp->samples_A;
    int k;

    memset (hist, 0, 8 * sizeof (int32_t));

    if (dpp->term > MAX_TERM) {
        hist [7] = samples [0];
        hist [6] = samples [1];
    }
    else if (dpp->term > 0)
        for (k = 1; k <= dpp->term; ++k)
            hist [8 - k] = samples [dpp->term - k];
    else
        hist [7] = chan ? dpp->samples_A [0] : dpp->samples_B [0];
}

// Set up a group of passes for vectors of "lanes" lanes and "chans" channels. Lanes beyond the
// passes given (npasses < nvecs * lanes / chans) get dummy passes (term 2, weight and delta 0)
// that copy their input to their output. Returns the kind of group: +1 if there are negative
// terms, +2 if some term reads more than 4 samples back.

static int enc_group_setup (EncGroup *g, struct decorr_pass *dpp, int npasses, int lanes, int chans, int nvecs)
{
    int maxlag = 0, negative = 0, v, l, s;

    memset (g, 0, sizeof (*g));
    g->lanes = lanes;
    g->chans = chans;
    g->ppv = lanes / chans;
    g->nvecs = nvecs;
    g->npasses = npasses;

    for (v = 0; v < nvecs; ++v)
        for (l = 0; l < lanes; ++l) {
            int p = v * g->ppv + l / chans, c = chans == 2 ? (l & 1) : 0;
            struct decorr_pass *dp = p < npasses ? dpp + p : NULL;
            int term = dp ? dp->term : 2;

            g->w [v] [l] = ENC_W (0);               // (dummy passes: weight 0)
            g->w_lo [v] [l] = ENC_W (ENC_W_MIN);
            g->w_hi [v] [l] = ENC_W (ENC_W_MAX);

            if (term > 0) {
                g->m_lag [(term > MAX_TERM ? 1 : term) - 1] [v] [l] = -1;
                g->m17 [v] [l] = term == 17 ? -1 : 0;
                g->m18 [v] [l] = term == 18 ? -1 : 0;
                maxlag = term > MAX_TERM ? (maxlag > 1 ? maxlag : 1) : (maxlag > term ? maxlag : term);
            }
            else {
                g->m_xp [v] [l] = (term == -3 || term == (c ? -2 : -1)) ? -1 : 0;
                g->m_xc [v] [l] = (term == (c ? -1 : -2)) ? -1 : 0;
                g->w_lo [v] [l] = ENC_W (-1024);
                g->w_hi [v] [l] = ENC_W (1024);
                negative = 1;
            }

            if (dp) {
                g->w [v] [l] = ENC_W (c ? dp->weight_B : dp->weight_A);
                g->delta [v] [l] = ENC_D (dp->delta);
                pass_history (dp, c, g->hist [p * chans + c]);
            }
        }

    // the history goes in the slots of steps -8 to -1 (slot s, lane of pass p: sample s - p);
    // the steps of the prologue store the rest

    for (v = 0; v < nvecs; ++v)
        for (s = -8; s < 0; ++s)
            for (l = 0; l < lanes; ++l) {
                int p = v * g->ppv + l / chans, j = s - p;
                int32_t value = j >= -8 ? g->hist [p * chans + (chans == 2 ? (l & 1) : 0)] [8 + j] : 0;

                g->ring [v] [s & (ENC_RING - 1)] [l] = value;
            }

    return g->kind = (negative ? 1 : 0) + (maxlag > 4 ? 2 : 0);
}

// Masks of the lanes of vector v whose pass p satisfies first <= p <= last, and the history
// input of the lanes that have no sample yet in step s (into int arrays, for loading).

static void enc_pass_mask (EncGroup *g, int v, int first, int last, int32_t *mask)
{
    int l;

    for (l = 0; l < g->lanes; ++l) {
        int p = v * g->ppv + l / g->chans;
        mask [l] = (p >= first && p <= last) ? -1 : 0;
    }
}

static void enc_history_input (EncGroup *g, int v, int s, int32_t *in)
{
    int l;

    for (l = 0; l < g->lanes; ++l) {
        int p = v * g->ppv + l / g->chans, j = s - p;
        in [l] = (j < 0 && j >= -8) ? g->hist [p * g->chans + (g->chans == 2 ? (l & 1) : 0)] [8 + j] : 0;
    }
}

// Store the history back after a block of n samples, in the same (unnormalized) positions as the
// C and assembly versions; in (j) is the input of sample j of the lane (j >= n - 8).

#define STORE_HISTORY(dpp, chan, in) do {                                       \
    int32_t *samples_ = (chan) ? (dpp)->samples_B : (dpp)->samples_A;          \
    int j_;                                                                     \
                                                                                \
    if ((dpp)->term > MAX_TERM) {                                               \
        samples_ [0] = in (n - 1);                                              \
        samples_ [1] = in (n - 2);                                              \
    }                                                                           \
    else if ((dpp)->term > 0)                                                   \
        for (j_ = n - MAX_TERM; j_ < n; ++j_)                                   \
            samples_ [(j_ + (dpp)->term) & (MAX_TERM - 1)] = in (j_);           \
    else if (chan) {                                                            \
        if ((dpp)->term != -2)                                                  \
            (dpp)->samples_A [0] = in (n - 1);  /* last right (-1, -3) */       \
    }                                                                           \
    else if ((dpp)->term != -1)                                                 \
        (dpp)->samples_B [0] = in (n - 1);      /* last left (-2, -3) */        \
} while (0)

static void enc_group_finish (EncGroup *g, struct decorr_pass *dpp, int32_t n)
{
    int p, c;

    for (p = 0; p < g->npasses; ++p)
        for (c = 0; c < g->chans; ++c) {
            int v = p / g->ppv, l = (p % g->ppv) * g->chans + c;

#define IN_LANE(jj) (g->ring [v] [((jj) + p) & (ENC_RING - 1)] [l])
            if (c)
                dpp [p].weight_B = ENC_W_WEIGHT (g->w [v] [l]);
            else
                dpp [p].weight_A = ENC_W_WEIGHT (g->w [v] [l]);

            STORE_HISTORY (dpp + p, c, IN_LANE);
#undef IN_LANE
        }
}

// Vector operations, by width (SSE = SSE2 with 4 lanes, AVX = AVX2 with 8 lanes, NEON with 4
// lanes), and the operations that depend on the layout (S = stereo, M = mono):
//
//   NEW (ptr):        the next sample (or pair) from the buffer, in the low lanes (others zero)
//   SHIFTIN (x, r):   r shifted up by one pass (the lanes of the following pass), with the low
//                     lanes from x
//   CARRY (r):        the lanes of the last pass of r, in the low lanes (for the next vector)
//   OUT (ptr, r):     store the lanes of the last pass of r
//   MAG (x):          the OR of the lanes of the last pass of x
//
// and RESIDUAL (in, sam, w), the input less apply_weight (w, sam), and CLIPW (w, lo, hi).

#ifdef ENC_DECORR_SSE2

#define SSE_T __m128i
#define SSE_LOAD(p) _mm_loadu_si128 ((__m128i *) (p))
#define SSE_STORE(p,x) _mm_storeu_si128 ((__m128i *) (p), x)
#define SSE_LOAD_A(p) _mm_load_si128 ((__m128i *) (p))
#define SSE_STORE_A(p,x) _mm_store_si128 ((__m128i *) (p), x)
#define SSE_AND _mm_and_si128
#define SSE_ANDNOT _mm_andnot_si128
#define SSE_OR _mm_or_si128
#define SSE_XOR _mm_xor_si128
#define SSE_ADD32 _mm_add_epi32
#define SSE_SUB32 _mm_sub_epi32
#define SSE_SRAI32 _mm_srai_epi32
#define SSE_SLLI32 _mm_slli_epi32
#define SSE_MADD16 _mm_madd_epi16
#define SSE_CMPEQ32 _mm_cmpeq_epi32
#define SSE_MIN16 _mm_min_epi16
#define SSE_MAX16 _mm_max_epi16
#define SSE_SET1 _mm_set1_epi32
#define SSE_ZERO _mm_setzero_si128 ()
#define SSE_SWAP(x) _mm_shuffle_epi32 (x, _MM_SHUFFLE (2, 3, 0, 1))
#define SSE_CLIPW(w,lo,hi) _mm_min_epi16 (_mm_max_epi16 (w, lo), hi)
#define SSE_TOP(x) _mm_cvtsi128_si32 (_mm_srli_si128 (x, 12))
#ifdef __SSSE3__
#define SSE_SIGN32 _mm_sign_epi32
#endif

#define SSE_S_NEW(p) _mm_loadl_epi64 ((__m128i *) (p))
#define SSE_S_SHIFTIN(x,r) _mm_unpacklo_epi64 (x, r)
#define SSE_S_CARRY(r) _mm_unpackhi_epi64 (r, r)
#define SSE_S_OUT(p,r) _mm_storel_epi64 ((__m128i *) (p), _mm_unpackhi_epi64 (r, r))

#define SSE_M_NEW(p) _mm_cvtsi32_si128 (*(p))
#define SSE_M_SHIFTIN(x,r) _mm_or_si128 (_mm_slli_si128 (r, 4), x)
#define SSE_M_CARRY(r) _mm_srli_si128 (r, 12)
#define SSE_M_OUT(p,r) (*(p) = SSE_TOP (r))
#define SSE_M_MAG(x) SSE_TOP (x)
#define SSE_S_MAG(x) (SSE_TOP (x) | (uint32_t) _mm_cvtsi128_si32 (_mm_srli_si128 (x, 8)))

#ifdef ENC_DECORR_AVX2
#define AVX_T __m256i
#define AVX_LOAD(p) _mm256_loadu_si256 ((__m256i *) (p))
#define AVX_STORE(p,x) _mm256_storeu_si256 ((__m256i *) (p), x)
#define AVX_LOAD_A(p) _mm256_load_si256 ((__m256i *) (p))
#define AVX_STORE_A(p,x) _mm256_store_si256 ((__m256i *) (p), x)
#define AVX_AND _mm256_and_si256
#define AVX_ANDNOT _mm256_andnot_si256
#define AVX_OR _mm256_or_si256
#define AVX_XOR _mm256_xor_si256
#define AVX_ADD32 _mm256_add_epi32
#define AVX_SUB32 _mm256_sub_epi32
#define AVX_SRAI32 _mm256_srai_epi32
#define AVX_SLLI32 _mm256_slli_epi32
#define AVX_MADD16 _mm256_madd_epi16
#define AVX_CMPEQ32 _mm256_cmpeq_epi32
#define AVX_MIN16 _mm256_min_epi16
#define AVX_MAX16 _mm256_max_epi16
#define AVX_SET1 _mm256_set1_epi32
#define AVX_ZERO _mm256_setzero_si256 ()
#define AVX_SWAP(x) _mm256_shuffle_epi32 (x, _MM_SHUFFLE (2, 3, 0, 1))
#define AVX_CLIPW(w,lo,hi) _mm256_min_epi16 (_mm256_max_epi16 (w, lo), hi)
#define AVX_TOP(x) _mm_cvtsi128_si32 (_mm_srli_si128 (_mm256_extracti128_si256 (x, 1), 12))
#define AVX_SIGN32 _mm256_sign_epi32

#define AVX_S_NEW(p) _mm256_castsi128_si256 (_mm_loadl_epi64 ((__m128i *) (p)))
#define AVX_S_SHIFTIN(x,r) _mm256_blend_epi32 (_mm256_permutevar8x32_epi32 (r, up_idx), x, 0x03)
#define AVX_S_CARRY(r) _mm256_permutevar8x32_epi32 (r, top_idx)
#define AVX_S_OUT(p,r) _mm_storel_epi64 ((__m128i *) (p), _mm_unpackhi_epi64 (_mm256_extracti128_si256 (r, 1), \
                                                                           _mm256_extracti128_si256 (r, 1)))

#define AVX_M_NEW(p) _mm256_castsi128_si256 (_mm_cvtsi32_si128 (*(p)))
#define AVX_M_SHIFTIN(x,r) _mm256_blend_epi32 (_mm256_permutevar8x32_epi32 (r, up_idx), x, 0x01)
#define AVX_M_CARRY(r) _mm256_permutevar8x32_epi32 (r, top_idx)
#define AVX_M_OUT(p,r) (*(p) = AVX_TOP (r))
#define AVX_M_MAG(x) AVX_TOP (x)
#define AVX_S_MAG(x) (AVX_TOP (x) | (uint32_t) _mm_cvtsi128_si32 (_mm_srli_si128 (_mm256_extracti128_si256 (x, 1), 8)))
#endif

// the prediction (apply_weight) with PMADDWD: see above (the low and high parts)

#define SSE_RESIDUAL(in,sam,w) SSE_SUB32 (SSE_SUB32 (in, SSE_SRAI32 (SSE_MADD16 (SSE_OR (SSE_SLLI32 (SSE_AND (sam, low15), 16), one_lo), w), 10)), \
                                         SSE_SLLI32 (SSE_MADD16 (SSE_AND (SSE_SLLI32 (sam, 1), himask), w), 5))
#ifdef ENC_DECORR_AVX2
#define AVX_RESIDUAL(in,sam,w) AVX_SUB32 (AVX_SUB32 (in, AVX_SRAI32 (AVX_MADD16 (AVX_OR (AVX_SLLI32 (AVX_AND (sam, low15), 16), one_lo), w), 10)), \
                                         AVX_SLLI32 (AVX_MADD16 (AVX_AND (AVX_SLLI32 (sam, 1), himask), w), 5))
#endif
#define SSE_CONSTS_V
#define AVX_CONSTS_V
#define SSE_VOID_V
#define AVX_VOID_V
#define SSE_CONSTS __m128i low15 = SSE_SET1 (0x7fff), one_lo = SSE_SET1 (1), himask = SSE_SET1 (-65536);
#ifdef ENC_DECORR_AVX2
#define AVX_CONSTS __m256i low15 = AVX_SET1 (0x7fff), one_lo = AVX_SET1 (1), himask = AVX_SET1 (-65536);
#endif

#endif  // ENC_DECORR_SSE2

#ifdef ENC_DECORR_NEON
#define NEON_T int32x4_t
#define NEON_LOAD(p) vld1q_s32 ((const int32_t *) (p))
#define NEON_STORE(p,x) vst1q_s32 ((int32_t *) (p), x)
#define NEON_LOAD_A NEON_LOAD
#define NEON_STORE_A NEON_STORE
#define NEON_AND vandq_s32
#define NEON_ANDNOT(a,b) vbicq_s32 (b, a)
#define NEON_OR vorrq_s32
#define NEON_XOR veorq_s32
#define NEON_ADD32 vaddq_s32
#define NEON_SUB32 vsubq_s32
#define NEON_SRAI32 vshrq_n_s32
#define NEON_SLLI32 vshlq_n_s32
#define NEON_SET1 vdupq_n_s32
#define NEON_ZERO vdupq_n_s32 (0)
#define NEON_SWAP vrev64q_s32
#define NEON_TOP(x) vgetq_lane_s32 (x, 3)
#define NEON_CLIPW(w,lo,hi) vminq_s32 (vmaxq_s32 (w, lo), hi)
#define NEON_CONSTS

// NEW puts the new sample (or pair) in the top lanes, where VEXT takes it from, and then the
// vector to shift up can also be the previous vector itself (so CARRY does nothing)

#define NEON_S_NEW(p) vcombine_s32 (vld1_s32 (p), vld1_s32 (p))
#define NEON_S_SHIFTIN(x,r) vextq_s32 (x, r, 2)
#define NEON_S_CARRY(r) (r)
#define NEON_S_OUT(p,r) vst1_s32 (p, vget_high_s32 (r))
#define NEON_S_MAG(x) ((uint32_t) vgetq_lane_s32 (x, 2) | (uint32_t) vgetq_lane_s32 (x, 3))

#define NEON_M_NEW(p) vld1q_dup_s32 (p)
#define NEON_M_SHIFTIN(x,r) vextq_s32 (x, r, 3)
#define NEON_M_CARRY(r) (r)
#define NEON_M_OUT(p,r) vst1q_lane_s32 (p, r, 3)
#define NEON_M_MAG(x) NEON_TOP (x)

static __inline int32x4_t neon_enc_residual (int32x4_t in, int32x4_t sam, int32x4_t w)
{
#ifdef __aarch64__
    return vsubq_s32 (in, vrshrn_high_n_s64 (vrshrn_n_s64 (vmull_s32 (vget_low_s32 (w), vget_low_s32 (sam)), 10),
                                             vmull_high_s32 (w, sam), 10));
#else
    return vsubq_s32 (in, vcombine_s32 (vrshrn_n_s64 (vmull_s32 (vget_low_s32 (w), vget_low_s32 (sam)), 10),
                                        vrshrn_n_s64 (vmull_s32 (vget_high_s32 (w), vget_high_s32 (sam)), 10)));
#endif
}

#define NEON_RESIDUAL neon_enc_residual
#endif  // ENC_DECORR_NEON

// The value each lane predicts from ("sam"). The inputs of the last four steps are kept in
// registers (prev1 to prev4); with LAGS8, the inputs of steps 5 to 8 back are loaded from the
// ring (whole rows, which are forwarded from the stores without delay, unlike narrower loads or
// gathers, which would put the ring on the critical path). Terms 17 and 18 are computed from the
// previous two inputs, and (SAM_NEG) the negative terms from the other channel's input of the
// previous step or this one.

#define LAGS4(W,v,SI) W##_OR (W##_OR (W##_AND (prev1_##v, m_lag_##v [0]), W##_AND (prev2_##v, m_lag_##v [1])), \
                              W##_OR (W##_AND (prev3_##v, m_lag_##v [2]), W##_AND (prev4_##v, m_lag_##v [3])))
#define ROW(W,v,SI,t) W##_AND (W##_LOAD_A (ring_##v + (((SI) - (t)) & (ENC_RING - 1)) * ENC_LANES), m_lag_##v [(t) - 1])
#define LAGS4_RING 0        // (whether the main loop must store each input in the ring)
#define LAGS8_RING 1
#define LAGS8(W,v,SI) W##_OR (LAGS4 (W, v, SI), W##_OR (W##_OR (ROW (W, v, SI, 5), ROW (W, v, SI, 6)), \
                                                        W##_OR (ROW (W, v, SI, 7), ROW (W, v, SI, 8))))

// (NEON has a bitwise select, so each lag takes one operation; the masks don't overlap, so this
// gives the same as above)

#ifdef ENC_DECORR_NEON
#undef LAGS4
#undef LAGS8
#define NLAG(v,t,x,rest) vbslq_s32 (vreinterpretq_u32_s32 (m_lag_##v [(t) - 1]), x, rest)
#define NROW(v,SI,t) vld1q_s32 (ring_##v + (((SI) - (t)) & (ENC_RING - 1)) * ENC_LANES)
#define LAGS4(W,v,SI) NLAG (v, 1, prev1_##v, NLAG (v, 2, prev2_##v, NLAG (v, 3, prev3_##v, vandq_s32 (prev4_##v, m_lag_##v [3]))))
#define LAGS8(W,v,SI) NLAG (v, 1, prev1_##v, NLAG (v, 2, prev2_##v, NLAG (v, 3, prev3_##v, NLAG (v, 4, prev4_##v,   \
                      NLAG (v, 5, NROW (v, SI, 5), NLAG (v, 6, NROW (v, SI, 6), NLAG (v, 7, NROW (v, SI, 7),           \
                      vandq_s32 (NROW (v, SI, 8), m_lag_##v [7]))))))))
#endif

#define SAM_GEN(W,v,in,rv) (sam = (rv), dd = W##_SUB32 (sam, prev2_##v),                                \
    W##_ADD32 (sam, W##_ADD32 (W##_AND (dd, m17_##v), W##_AND (W##_SRAI32 (dd, 1), m18_##v))))
#ifdef ENC_DECORR_NEON     // (one shift by lane: 0 for term 17, -1 (right) for 18, 32 (giving 0) for the rest)
#undef SAM_GEN
#define SAM_GEN(W,v,in,rv) (sam = (rv), dd = vsubq_s32 (sam, prev2_##v), vaddq_s32 (sam, vshlq_s32 (dd, sh1718_##v)))
#define SH1718(v) int32x4_t sh1718_##v = vbslq_s32 (vreinterpretq_u32_s32 (m17_##v), vdupq_n_s32 (0),            \
                  vbslq_s32 (vreinterpretq_u32_s32 (m18_##v), vdupq_n_s32 (-1), vdupq_n_s32 (32)));
#define NEON_CONSTS_V SH1718 (0) SH1718 (1)
#define NEON_VOID_V (void) sh1718_1;
#endif
#define SAM_NEG(W,v,in,rv) SAM_GEN (W, v, in, W##_OR (rv, W##_OR (W##_AND (W##_SWAP (prev1_##v), m_xp_##v), \
                                                                      W##_AND (W##_SWAP (in), m_xc_##v))))

#define CLIP_NONE(W,v) ((void) 0)
#define CLIP_W(W,v) (w_##v = W##_CLIPW (w_##v, w_lo_##v, w_hi_##v))

// The weight update (update_weight() in the C code): the weight changes by +delta if sam and the
// result have the same sign, by -delta if they don't, and not at all if either is zero (DLT holds
// delta << 16, for the high word). With SSSE3 (PSIGND), that's delta "signed" by sam (which
// doesn't depend on the weight) and then by the result, which takes only two operations after the
// result; with only SSE2 it takes a few more. With NEON, the two possible new weights (w + d and
// w - d, where d is delta signed by sam) are computed before the result, which then only selects.

#if defined(ENC_DECORR_NEON)
#define WEIGHT_UPDATE(W,v,DLT) do {                                                                 \
    int32x4_t d = vandq_s32 (vbslq_s32 (vcltq_s32 (sam, zero), vnegq_s32 (DLT), DLT),               \
                             vreinterpretq_s32_u32 (vtstq_s32 (sam, sam)));                         \
    w_##v = vbslq_s32 (vcltq_s32 (res_##v, zero), vsubq_s32 (w_##v, d),                             \
                       vbslq_s32 (vcgtq_s32 (res_##v, zero), vaddq_s32 (w_##v, d), w_##v));         \
} while (0)
#elif defined(__SSSE3__)
#define WEIGHT_UPDATE(W,v,DLT) do {                                                                 \
    W##_T dsam = W##_SIGN32 (DLT, sam);                                                             \
    w_##v = W##_ADD32 (w_##v, W##_SIGN32 (dsam, res_##v));                                          \
} while (0)
#else
#define WEIGHT_UPDATE(W,v,DLT) do {                                                                 \
    W##_T sign = W##_SRAI32 (W##_XOR (sam, res_##v), 31);                                           \
    W##_T dlt = W##_ANDNOT (W##_CMPEQ32 (res_##v, zero), W##_ANDNOT (W##_CMPEQ32 (sam, zero), DLT)); \
    w_##v = W##_ADD32 (w_##v, W##_SUB32 (W##_XOR (dlt, sign), sign));                               \
} while (0)
#endif

// one vector of one step (SI is the ring slot, DLT the deltas of the lanes that are updated)

#define VEC_STEP(W,v,SI,LAGS,SAMS,CLIP,DLT,ST) do {                                                 \
    W##_T in = in_##v, sam, dd;                                                                     \
                                                                                                    \
    if (ST)                                                                                         \
        W##_STORE_A (ring_##v + (SI) * ENC_LANES, in);                                              \
    sam = SAMS (W, v, in, LAGS (W, v, SI));                                                         \
    res_##v = W##_RESIDUAL (in, sam, w_##v);                                                        \
    WEIGHT_UPDATE (W, v, DLT);                                                                      \
    CLIP (W, v);                                                                                    \
    prev4_##v = prev3_##v;                                                                          \
    prev3_##v = prev2_##v;                                                                          \
    prev2_##v = prev1_##v;                                                                          \
    prev1_##v = in;                                                                                 \
    (void) dd;                                                                                      \
} while (0)

// the inputs of a step: vector 0 gets the next sample (X) for its first pass and the previous
// results of its passes shifted up by one pass, vector 1 the previous results of its passes and
// of the last pass of vector 0

#define INPUTS_1(W,C,X) (in_0 = W##_##C##_SHIFTIN (X, res_0))
#define INPUTS_2(W,C,X) (in_1 = W##_##C##_SHIFTIN (W##_##C##_CARRY (res_0), res_1), in_0 = W##_##C##_SHIFTIN (X, res_0))

#define STEP_1(W,SI,LAGS,SAMS,CLIP,D0,D1,ST) VEC_STEP (W, 0, SI, LAGS, SAMS, CLIP, D0, ST)
#define STEP_2(W,SI,LAGS,SAMS,CLIP,D0,D1,ST) do {                                                   \
    VEC_STEP (W, 0, SI, LAGS, SAMS, CLIP, D0, ST);                                                  \
    VEC_STEP (W, 1, SI, LAGS, SAMS, CLIP, D1, ST);                                                  \
} while (0)

#define OUT_1 res_0
#define OUT_2 res_1
#define CH_S 2
#define CH_M 1

// The kernel for a group: W = width (SSE/AVX), C = layout (S/M), V = vectors (1 or 2), LAGS,
// SAMS and CLIP as above. Returns the magnitude of the outputs (as scan_max_magnitude() would,
// from the last pass's lane or, for stereo, two lanes).

#define DEFINE_GROUP(NAME,W,C,V,LAGS,SAMS,CLIP)                                                     \
static ENC_NOINLINE uint32_t NAME (EncGroup *g, int32_t *buffer, int32_t n)                         \
{                                                                                                   \
    W##_CONSTS                                                                                      \
    W##_T zero = W##_ZERO, res_0 = zero, res_1 = zero, in_0 = zero, in_1 = zero, mag = zero;       \
    W##_T w_0 = W##_LOAD (g->w [0]), w_1 = W##_LOAD (g->w [V - 1]);                                 \
    W##_T delta_0 = W##_LOAD (g->delta [0]), delta_1 = W##_LOAD (g->delta [V - 1]);                 \
    W##_T m17_0 = W##_LOAD (g->m17 [0]), m17_1 = W##_LOAD (g->m17 [V - 1]);                         \
    W##_T m18_0 = W##_LOAD (g->m18 [0]), m18_1 = W##_LOAD (g->m18 [V - 1]);                         \
    W##_T m_xp_0 = W##_LOAD (g->m_xp [0]), m_xp_1 = W##_LOAD (g->m_xp [V - 1]);                     \
    W##_T m_xc_0 = W##_LOAD (g->m_xc [0]), m_xc_1 = W##_LOAD (g->m_xc [V - 1]);                     \
    W##_T w_lo_0 = W##_LOAD (g->w_lo [0]), w_lo_1 = W##_LOAD (g->w_lo [V - 1]);                     \
    W##_T w_hi_0 = W##_LOAD (g->w_hi [0]), w_hi_1 = W##_LOAD (g->w_hi [V - 1]);                     \
    W##_T m_lag_0 [MAX_TERM], m_lag_1 [MAX_TERM];                                                   \
    int32_t *ring_0 = g->ring [0] [0], *ring_1 = g->ring [V - 1] [0];                               \
    W##_T prev1_0 = W##_LOAD_A (g->ring [0] [ENC_RING - 1]), prev2_0 = W##_LOAD_A (g->ring [0] [ENC_RING - 2]); \
    W##_T prev3_0 = W##_LOAD_A (g->ring [0] [ENC_RING - 3]), prev4_0 = W##_LOAD_A (g->ring [0] [ENC_RING - 4]); \
    W##_T prev1_1 = W##_LOAD_A (g->ring [V - 1] [ENC_RING - 1]), prev2_1 = W##_LOAD_A (g->ring [V - 1] [ENC_RING - 2]); \
    W##_T prev3_1 = W##_LOAD_A (g->ring [V - 1] [ENC_RING - 3]), prev4_1 = W##_LOAD_A (g->ring [V - 1] [ENC_RING - 4]); \
    int32_t s, t, last = g->ppv * V - 1, mtemp [ENC_LANES];                                         \
    ENC_PERM_INDEXES_##W##_##C                                                                      \
    W##_CONSTS_V                                                                                    \
                                                                                                    \
    for (t = 0; t < MAX_TERM; ++t) {                                                                \
        m_lag_0 [t] = W##_LOAD (g->m_lag [t] [0]);                                                  \
        m_lag_1 [t] = W##_LOAD (g->m_lag [t] [V - 1]);                                              \
    }                                                                                               \
                                                                                                    \
    /* prologue: steps 0 to last - 1, where pass p > s has no sample yet */                         \
                                                                                                    \
    for (s = 0; s < last; ++s) {                                                                    \
        int32_t hin [ENC_LANES];                                                                    \
        W##_T o;                                                                                    \
                                                                                                    \
        INPUTS_##V (W, C, W##_##C##_NEW (buffer + s * CH_##C));                                     \
        enc_pass_mask (g, 0, s + 1, last, mtemp); enc_history_input (g, 0, s, hin);                 \
        o = W##_LOAD (mtemp);                                                                       \
        in_0 = W##_OR (W##_ANDNOT (o, in_0), W##_AND (o, W##_LOAD (hin)));                          \
        enc_pass_mask (g, V - 1, s + 1, last, mtemp); enc_history_input (g, V - 1, s, hin);         \
        o = W##_LOAD (mtemp);                                                                       \
        in_1 = W##_OR (W##_ANDNOT (o, in_1), W##_AND (o, W##_LOAD (hin)));                          \
        enc_pass_mask (g, 0, 0, s, mtemp);                                                          \
        o = W##_LOAD (mtemp);                                                                       \
        enc_pass_mask (g, V - 1, 0, s, mtemp);                                                      \
        STEP_##V (W, s & (ENC_RING - 1), LAGS, SAMS, CLIP, W##_AND (o, delta_0), W##_AND (W##_LOAD (mtemp), delta_1), 1); \
    }                                                                                               \
                                                                                                    \
    /* main loop: steps last to n - 1 (all lanes active; the output of the last pass is for     \
       sample s - last) */                                                                          \
                                                                                                    \
    for (; s < n - MAX_TERM; ++s) {                                                                 \
        INPUTS_##V (W, C, W##_##C##_NEW (buffer + s * CH_##C));                                     \
        STEP_##V (W, s & (ENC_RING - 1), LAGS, SAMS, CLIP, delta_0, delta_1, LAGS##_RING);          \
        W##_##C##_OUT (buffer + (s - last) * CH_##C, OUT_##V);                                      \
        mag = W##_OR (mag, W##_XOR (OUT_##V, W##_SRAI32 (OUT_##V, 31)));                            \
    }                                                                                               \
                                                                                                    \
    for (; s < n; ++s) {    /* (the last steps store the histories) */                              \
        INPUTS_##V (W, C, W##_##C##_NEW (buffer + s * CH_##C));                                     \
        STEP_##V (W, s & (ENC_RING - 1), LAGS, SAMS, CLIP, delta_0, delta_1, 1);                    \
        W##_##C##_OUT (buffer + (s - last) * CH_##C, OUT_##V);                                      \
        mag = W##_OR (mag, W##_XOR (OUT_##V, W##_SRAI32 (OUT_##V, 31)));                            \
    }                                                                                               \
                                                                                                    \
    /* epilogue: steps n to n + last - 1, where pass p < s - n + 1 is done */                       \
                                                                                                    \
    for (; s < n + last; ++s) {                                                                     \
        W##_T a;                                                                                    \
                                                                                                    \
        INPUTS_##V (W, C, zero);                                                                    \
        enc_pass_mask (g, 0, s - n + 1, last, mtemp);                                               \
        a = W##_LOAD (mtemp);                                                                       \
        enc_pass_mask (g, V - 1, s - n + 1, last, mtemp);                                           \
        STEP_##V (W, s & (ENC_RING - 1), LAGS, SAMS, CLIP, W##_AND (a, delta_0), W##_AND (W##_LOAD (mtemp), delta_1), 1); \
        W##_##C##_OUT (buffer + (s - last) * CH_##C, OUT_##V);                                      \
        mag = W##_OR (mag, W##_XOR (OUT_##V, W##_SRAI32 (OUT_##V, 31)));                            \
    }                                                                                               \
                                                                                                    \
    W##_STORE (g->w [0], w_0);                                                                      \
                                                                                                    \
    if (V > 1)                                                                                      \
        W##_STORE (g->w [1], w_1);                                                                  \
                                                                                                    \
    (void) in_1; (void) res_1; (void) prev1_1; (void) prev2_1; (void) prev3_1; (void) prev4_1;      \
    (void) ring_1; (void) m17_1; (void) m18_1; (void) m_xp_0; (void) m_xp_1; (void) m_xc_0;         \
    (void) m_xc_1; (void) w_lo_0; (void) w_lo_1; (void) w_hi_0; (void) w_hi_1; (void) delta_1;      \
    (void) w_1; (void) m_lag_1; W##_VOID_V                                                          \
    return (uint32_t) W##_##C##_MAG (mag);                                                          \
}

#define ENC_PERM_INDEXES_SSE_S
#define ENC_PERM_INDEXES_NEON_S
#define ENC_PERM_INDEXES_NEON_M
#define ENC_PERM_INDEXES_SSE_M
#define ENC_PERM_INDEXES_AVX_S __m256i up_idx = _mm256_set_epi32 (5, 4, 3, 2, 1, 0, 0, 0), top_idx = _mm256_set_epi32 (7, 6, 7, 6, 7, 6, 7, 6); (void) top_idx;
#define ENC_PERM_INDEXES_AVX_M __m256i up_idx = _mm256_set_epi32 (6, 5, 4, 3, 2, 1, 0, 0), top_idx = _mm256_set1_epi32 (7); (void) top_idx;

// The kernels: with AVX2 only AVX2 kernels are used (smaller groups are padded with dummy
// passes); names are width_layout_kind_vectors, where the kind is gen (no negative terms), neg
// (some negative terms), and "8" when some term reads more than 4 inputs back.

typedef uint32_t (*EncGroupFunc) (EncGroup *g, int32_t *buffer, int32_t n);

#ifdef ENC_DECORR_AVX2
DEFINE_GROUP (avx_stereo_gen_1, AVX, S, 1, LAGS4, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (avx_stereo_neg_1, AVX, S, 1, LAGS4, SAM_NEG, CLIP_W)
DEFINE_GROUP (avx_stereo_gen8_1, AVX, S, 1, LAGS8, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (avx_stereo_neg8_1, AVX, S, 1, LAGS8, SAM_NEG, CLIP_W)
DEFINE_GROUP (avx_stereo_gen_2, AVX, S, 2, LAGS4, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (avx_stereo_neg_2, AVX, S, 2, LAGS4, SAM_NEG, CLIP_W)
DEFINE_GROUP (avx_stereo_gen8_2, AVX, S, 2, LAGS8, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (avx_stereo_neg8_2, AVX, S, 2, LAGS8, SAM_NEG, CLIP_W)
DEFINE_GROUP (avx_mono_gen_1, AVX, M, 1, LAGS4, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (avx_mono_gen8_1, AVX, M, 1, LAGS8, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (avx_mono_gen_2, AVX, M, 2, LAGS4, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (avx_mono_gen8_2, AVX, M, 2, LAGS8, SAM_GEN, CLIP_NONE)

static const EncGroupFunc enc_funcs [2] [2] [4] = {     // [stereo] [vectors - 1] [kind]
    { { avx_mono_gen_1, avx_mono_gen_1, avx_mono_gen8_1, avx_mono_gen8_1 },
      { avx_mono_gen_2, avx_mono_gen_2, avx_mono_gen8_2, avx_mono_gen8_2 } },
    { { avx_stereo_gen_1, avx_stereo_neg_1, avx_stereo_gen8_1, avx_stereo_neg8_1 },
      { avx_stereo_gen_2, avx_stereo_neg_2, avx_stereo_gen8_2, avx_stereo_neg8_2 } }
};

#define ENC_GROUP_LANES 8
#elif defined(ENC_DECORR_NEON)
DEFINE_GROUP (neon_stereo_gen_1, NEON, S, 1, LAGS4, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (neon_stereo_neg_1, NEON, S, 1, LAGS4, SAM_NEG, CLIP_W)
DEFINE_GROUP (neon_stereo_gen8_1, NEON, S, 1, LAGS8, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (neon_stereo_neg8_1, NEON, S, 1, LAGS8, SAM_NEG, CLIP_W)
DEFINE_GROUP (neon_stereo_gen_2, NEON, S, 2, LAGS4, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (neon_stereo_neg_2, NEON, S, 2, LAGS4, SAM_NEG, CLIP_W)
DEFINE_GROUP (neon_stereo_gen8_2, NEON, S, 2, LAGS8, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (neon_stereo_neg8_2, NEON, S, 2, LAGS8, SAM_NEG, CLIP_W)
DEFINE_GROUP (neon_mono_gen_1, NEON, M, 1, LAGS4, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (neon_mono_gen8_1, NEON, M, 1, LAGS8, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (neon_mono_gen_2, NEON, M, 2, LAGS4, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (neon_mono_gen8_2, NEON, M, 2, LAGS8, SAM_GEN, CLIP_NONE)

static const EncGroupFunc enc_funcs [2] [2] [4] = {     // [stereo] [vectors - 1] [kind]
    { { neon_mono_gen_1, neon_mono_gen_1, neon_mono_gen8_1, neon_mono_gen8_1 },
      { neon_mono_gen_2, neon_mono_gen_2, neon_mono_gen8_2, neon_mono_gen8_2 } },
    { { neon_stereo_gen_1, neon_stereo_neg_1, neon_stereo_gen8_1, neon_stereo_neg8_1 },
      { neon_stereo_gen_2, neon_stereo_neg_2, neon_stereo_gen8_2, neon_stereo_neg8_2 } }
};

#define ENC_GROUP_LANES 4
#else
DEFINE_GROUP (sse_stereo_gen_1, SSE, S, 1, LAGS4, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (sse_stereo_neg_1, SSE, S, 1, LAGS4, SAM_NEG, CLIP_W)
DEFINE_GROUP (sse_stereo_gen8_1, SSE, S, 1, LAGS8, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (sse_stereo_neg8_1, SSE, S, 1, LAGS8, SAM_NEG, CLIP_W)
DEFINE_GROUP (sse_stereo_gen_2, SSE, S, 2, LAGS4, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (sse_stereo_neg_2, SSE, S, 2, LAGS4, SAM_NEG, CLIP_W)
DEFINE_GROUP (sse_stereo_gen8_2, SSE, S, 2, LAGS8, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (sse_stereo_neg8_2, SSE, S, 2, LAGS8, SAM_NEG, CLIP_W)
DEFINE_GROUP (sse_mono_gen_1, SSE, M, 1, LAGS4, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (sse_mono_gen8_1, SSE, M, 1, LAGS8, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (sse_mono_gen_2, SSE, M, 2, LAGS4, SAM_GEN, CLIP_NONE)
DEFINE_GROUP (sse_mono_gen8_2, SSE, M, 2, LAGS8, SAM_GEN, CLIP_NONE)

static const EncGroupFunc enc_funcs [2] [2] [4] = {     // [stereo] [vectors - 1] [kind]
    { { sse_mono_gen_1, sse_mono_gen_1, sse_mono_gen8_1, sse_mono_gen8_1 },
      { sse_mono_gen_2, sse_mono_gen_2, sse_mono_gen8_2, sse_mono_gen8_2 } },
    { { sse_stereo_gen_1, sse_stereo_neg_1, sse_stereo_gen8_1, sse_stereo_neg8_1 },
      { sse_stereo_gen_2, sse_stereo_neg_2, sse_stereo_gen8_2, sse_stereo_neg8_2 } }
};

#define ENC_GROUP_LANES 4
#endif

// do npasses passes as a group of nvecs vectors; returns the magnitude of the outputs

static uint32_t decorr_group_enc (struct decorr_pass *dpp, int npasses, int32_t *buffer, int32_t n, int chans, int nvecs)
{
    EncGroup g;
    uint32_t mag;
    int kind = enc_group_setup (&g, dpp, npasses, ENC_GROUP_LANES, chans, nvecs);

    mag = enc_funcs [chans == 2] [nvecs - 1] [kind] (&g, buffer, n);
    enc_group_finish (&g, dpp, n);
    return mag;
}

// For the "extra" modes: do the nterms passes of a block (in place) as SIMD groups of up to two
// vectors each (with no minimum group size). The block must have at least ENC_DECORR_MIN samples.

void decorr_passes_simd (struct decorr_pass *dpp, int nterms, int32_t *buffer, int32_t sample_count, int chans)
{
    int max_group = ENC_GROUP_LANES * 2 / chans;

    while (nterms) {
        int n = nterms < max_group ? nterms : max_group;

        decorr_group_enc (dpp, n, buffer, sample_count, chans, n > max_group / 2 ? 2 : 1);
        nterms -= n;
        dpp += n;
    }
}

#endif

// Do all the stereo decorrelation passes of a block (in place). With AVX2, groups of up to 8
// passes in two vectors, or of up to 4 in one (the last group is padded with dummy passes if
// needed, which costs less than doing the passes separately); with only SSE2, groups of 4 passes
// in two vectors or 2 in one. ENC_STEREO_SINGLE passes or fewer left over use the single-pass
// function (assembly or C). Returns TRUE if the last pass was done in a group, and then the
// magnitude of the results (as scan_max_magnitude() would give) is in *magnitude.

#ifndef ENC_STEREO_SINGLE
#ifdef ENC_DECORR_NEON
#define ENC_STEREO_SINGLE 0     // (no assembly on ARM, and the C is slower)
#else
#define ENC_STEREO_SINGLE 1     // (one pass alone is about as fast in the assembly or C)
#endif
#endif
#ifndef ENC_MONO_SINGLE
#ifdef ENC_DECORR_NEON
#define ENC_MONO_SINGLE 0
#elif defined(ENC_DECORR_AVX2)
#define ENC_MONO_SINGLE 3
#else
#define ENC_MONO_SINGLE 5       // (the mono assembly is fastest for the default 5 terms)
#endif
#endif
#ifndef ENC_ONE_VEC_MAX     // the most passes left that use a single AVX2 vector rather than two
#define ENC_ONE_VEC_MAX 4
#endif

static int decorr_stereo_buffer (struct decorr_pass *dpp, int nterms, int32_t *buffer, int32_t sample_count, uint32_t *magnitude)
{
    int have_magnitude = FALSE;

#ifdef ENC_DECORR_SIMD
    if (sample_count >= ENC_DECORR_MIN)
        while (nterms > ENC_STEREO_SINGLE) {
#ifdef ENC_DECORR_AVX2
            int n = nterms > ENC_ONE_VEC_MAX ? (nterms < 8 ? nterms : 8) : nterms;
            *magnitude = decorr_group_enc (dpp, n, buffer, sample_count, 2, n > 4 ? 2 : 1);
#else
            int n = nterms > 2 ? (nterms < 4 ? nterms : 4) : nterms;
            *magnitude = decorr_group_enc (dpp, n, buffer, sample_count, 2, n > 2 ? 2 : 1);
#endif
            have_magnitude = TRUE;
            nterms -= n;
            dpp += n;
        }
#endif

    for (; nterms; nterms--, dpp++) {
        DECORR_STEREO_PASS (dpp, buffer, sample_count);
        have_magnitude = FALSE;
    }

    return have_magnitude;
}

// Do all the mono decorrelation passes of a block (in place) and return the magnitude of the
// results: with AVX2, groups of up to 16 passes in two vectors or 8 in one; with only SSE2,
// groups of up to 8 in two vectors or 4 in one (padded with dummy passes as needed).
// ENC_MONO_SINGLE passes or fewer left over use the multi-pass assembly or C function, which
// also does the magnitude scan when there are no passes at all. (The group size is limited by
// ENC_RING, because the final histories must still be in the ring at the end.)

static uint32_t decorr_mono_buffer_enc (struct decorr_pass *dpp, int nterms, int32_t *buffer, int32_t sample_count)
{
    struct decorr_pass *first = dpp;
    uint32_t mag = 0;

#ifdef ENC_DECORR_SIMD
    if (sample_count >= ENC_DECORR_MIN)
        while (nterms > ENC_MONO_SINGLE) {
#ifdef ENC_DECORR_AVX2
            int n = nterms < 16 ? nterms : 16;
            mag = decorr_group_enc (dpp, n, buffer, sample_count, 1, n > 8 ? 2 : 1);
#else
            int n = nterms < 8 ? nterms : 8;
            mag = decorr_group_enc (dpp, n, buffer, sample_count, 1, n > 4 ? 2 : 1);
#endif
            nterms -= n;
            dpp += n;
        }
#endif

    if (nterms || dpp == first)
        mag = DECORR_MONO_BUFFER (buffer, dpp, nterms, sample_count);

    return mag;
}

static int pack_samples (WavpackStream *wps, int32_t *buffer)
{
    WavpackStream saved_stream;
    uint32_t flags = wps->wphdr.flags, repack_possible, data_count, crc, crc2, i;
    uint32_t sample_count = wps->wphdr.block_samples, repack_mask;
    int32_t *bptr, *saved_buffer = NULL;
    struct decorr_pass *dpp;
    WavpackMetadata wpmd;

    crc = crc2 = 0xffffffff;

    if (!(flags & HYBRID_FLAG) && (flags & MONO_DATA)) {
        int32_t *eptr = buffer + sample_count;

        for (bptr = buffer; bptr < eptr;)
            crc += (crc << 1) + *bptr++;

        if (wps->num_passes)
            execute_mono (wps, buffer, !wps->num_terms, 1);
    }
    else if (!(flags & HYBRID_FLAG) && !(flags & MONO_DATA)) {
        int32_t *eptr = buffer + (sample_count * 2);

        for (bptr = buffer; bptr < eptr; bptr += 2)
            crc += (crc << 3) + ((uint32_t)bptr [0] << 1) + bptr [0] + bptr [1];

        if (wps->num_passes) {
            execute_stereo (wps, buffer, !wps->num_terms, 1);
            flags = wps->wphdr.flags;
        }
    }
    else if ((flags & HYBRID_FLAG) && (flags & MONO_DATA)) {
        if (wps->num_passes)
            execute_mono (wps, buffer, !wps->num_terms, 0);
    }
    else if ((flags & HYBRID_FLAG) && !(flags & MONO_DATA)) {
        if (wps->num_passes) {
            execute_stereo (wps, buffer, !wps->num_terms, 0);
            flags = wps->wphdr.flags;
        }
    }

    wps->wphdr.ckSize = sizeof (WavpackHeader) - 8;
    memcpy (wps->blockbuff, &wps->wphdr, sizeof (WavpackHeader));

    if (!wps->stream_index && wps->wpc->metacount)
        send_pending_metadata (wps);

    if (!sample_count)
        return TRUE;

    memcpy (&wps->wphdr, wps->blockbuff, sizeof (WavpackHeader));
    repack_possible = !wps->num_passes && wps->num_terms > REPACK_SAFE_NUM_TERMS;
    repack_mask = (flags & MAG_MASK) >> MAG_LSB >= 16 ? 0xF0000000 : 0xFFF00000;
    saved_stream = *wps;

    if (repack_possible && !(flags & HYBRID_FLAG)) {
        saved_buffer = malloc (sample_count * sizeof (int32_t) * (flags & MONO_DATA ? 1 : 2));
        memcpy (saved_buffer, buffer, sample_count * sizeof (int32_t) * (flags & MONO_DATA ? 1 : 2));
    }

    // This code is written as a loop, but in the overwhelming majority of cases it executes only once.
    // If one of the higher modes is being used and a residual exceeds a certain threshold, then the
    // block will be repacked using fewer decorrelation terms. Note that this has only been triggered
    // by pathological audio samples designed to trigger it...in practice this might never happen. Note
    // that this only applies to the "high" and "very high" modes and only when packing directly
    // (i.e. without the "extra" modes that will have already checked magnitude).

    do {
        short *shaping_array = wps->dc.shaping_array;
        int tcount, lossy = FALSE, m = 0;
        double noise_acc = 0.0, noise;
        uint32_t max_magnitude = 0;

        write_decorr_terms (wps, &wpmd);
        copy_metadata (&wpmd, wps->blockbuff, wps->blockend);
        free_metadata (&wpmd);

        write_decorr_weights (wps, &wpmd);
        copy_metadata (&wpmd, wps->blockbuff, wps->blockend);
        free_metadata (&wpmd);

        write_decorr_samples (wps, &wpmd);
        copy_metadata (&wpmd, wps->blockbuff, wps->blockend);
        free_metadata (&wpmd);

        write_entropy_vars (wps, &wpmd);
        copy_metadata (&wpmd, wps->blockbuff, wps->blockend);
        free_metadata (&wpmd);

        if (flags & HYBRID_FLAG) {
            write_hybrid_profile (wps, &wpmd);
            copy_metadata (&wpmd, wps->blockbuff, wps->blockend);
            free_metadata (&wpmd);
        }

        if (flags & FLOAT_DATA) {
            write_float_info (wps, &wpmd);
            copy_metadata (&wpmd, wps->blockbuff, wps->blockend);
            free_metadata (&wpmd);
        }

        if (flags & INT32_DATA) {
            write_int32_info (wps, &wpmd);
            copy_metadata (&wpmd, wps->blockbuff, wps->blockend);
            free_metadata (&wpmd);
        }

        send_general_metadata (wps);
        bs_open_write (&wps->wvbits, wps->blockbuff + ((WavpackHeader *) wps->blockbuff)->ckSize + 12, wps->blockend);

        if (wps->wpc->wvc_flag) {
            wps->wphdr.ckSize = sizeof (WavpackHeader) - 8;
            memcpy (wps->block2buff, &wps->wphdr, sizeof (WavpackHeader));

            if (flags & HYBRID_SHAPE) {
                write_shaping_info (wps, &wpmd);
                copy_metadata (&wpmd, wps->block2buff, wps->block2end);
                free_metadata (&wpmd);
            }

            bs_open_write (&wps->wvcbits, wps->block2buff + ((WavpackHeader *) wps->block2buff)->ckSize + 12, wps->block2end);
        }

        /////////////////////// handle lossless mono mode /////////////////////////

        if (!(flags & HYBRID_FLAG) && (flags & MONO_DATA)) {
            if (!wps->num_passes) {
                max_magnitude = decorr_mono_buffer_enc (wps->decorr_passes, wps->num_terms, buffer, sample_count);
                m = sample_count & (MAX_TERM - 1);
            }

            send_words_lossless (wps, buffer, sample_count);
        }

        //////////////////// handle the lossless stereo mode //////////////////////

        else if (!(flags & HYBRID_FLAG) && !(flags & MONO_DATA)) {
            if (!wps->num_passes) {
                if (flags & JOINT_STEREO) {
                    int32_t *eptr = buffer + (sample_count * 2);

                    for (bptr = buffer; bptr < eptr; bptr += 2)
                        bptr [1] += ((bptr [0] -= bptr [1]) >> 1);
                }

                m = sample_count & (MAX_TERM - 1);

                if (!decorr_stereo_buffer (wps->decorr_passes, wps->num_terms, buffer, sample_count, &max_magnitude) && repack_possible)
                    max_magnitude = SCAN_MAX_MAGNITUDE (buffer, sample_count * 2);
            }

            send_words_lossless (wps, buffer, sample_count);
        }

        /////////////////// handle the lossy/hybrid mono mode /////////////////////

        else if ((flags & HYBRID_FLAG) && (flags & MONO_DATA))
            for (bptr = buffer, i = 0; i < sample_count; ++i) {
                int32_t code, temp;
                int shaping_weight;

                crc2 += (crc2 << 1) + (code = *bptr++);

                if (flags & HYBRID_SHAPE) {
                    if (shaping_array)
                        shaping_weight = *shaping_array++;
                    else
                        shaping_weight = (wps->dc.shaping_acc [0] += wps->dc.shaping_delta [0]) >> 16;

                    temp = -apply_weight (shaping_weight, wps->dc.error [0]);

                    if ((flags & NEW_SHAPING) && shaping_weight < 0 && temp) {
                        if (temp == wps->dc.error [0])
                            temp = (temp < 0) ? temp + 1 : temp - 1;

                        wps->dc.error [0] = -code;
                        code += temp;
                    }
                    else
                        wps->dc.error [0] = -(code += temp);
                }

                for (tcount = wps->num_terms, dpp = wps->decorr_passes; tcount-- ; dpp++)
                    if (dpp->term > MAX_TERM) {
                        if (dpp->term & 1)
                            dpp->samples_A [2] = 2 * dpp->samples_A [0] - dpp->samples_A [1];
                        else
                            dpp->samples_A [2] = (3 * dpp->samples_A [0] - dpp->samples_A [1]) >> 1;

                        code -= (dpp->aweight_A = apply_weight (dpp->weight_A, dpp->samples_A [2]));
                    }
                    else
                        code -= (dpp->aweight_A = apply_weight (dpp->weight_A, dpp->samples_A [m]));

                max_magnitude |= (code < 0 ? ~code : code);
                code = send_word (wps, code, 0);

                while (--dpp >= wps->decorr_passes) {
                    if (dpp->term > MAX_TERM) {
                        update_weight (dpp->weight_A, dpp->delta, dpp->samples_A [2], code);
                        dpp->samples_A [1] = dpp->samples_A [0];
                        dpp->samples_A [0] = (code += dpp->aweight_A);
                    }
                    else {
                        int32_t sam = dpp->samples_A [m];

                        update_weight (dpp->weight_A, dpp->delta, sam, code);
                        dpp->samples_A [(m + dpp->term) & (MAX_TERM - 1)] = (code += dpp->aweight_A);
                    }
                }

                wps->dc.error [0] += code;
                m = (m + 1) & (MAX_TERM - 1);

                if ((crc += (crc << 1) + code) != crc2)
                    lossy = TRUE;

                if (wps->wpc->config.flags & CONFIG_CALC_NOISE) {
                    noise = code - bptr [-1];

                    noise_acc += noise *= noise;
                    wps->dc.noise_ave = (wps->dc.noise_ave * 0.99) + (noise * 0.01);

                    if (wps->dc.noise_ave > wps->dc.noise_max)
                        wps->dc.noise_max = wps->dc.noise_ave;
                }
            }

        /////////////////// handle the lossy/hybrid stereo mode ///////////////////

        else if ((flags & HYBRID_FLAG) && !(flags & MONO_DATA))
            for (bptr = buffer, i = 0; i < sample_count; ++i) {
                int32_t left, right, temp;
                int shaping_weight;

                left = *bptr++;
                crc2 += (crc2 << 3) + ((uint32_t)left << 1) + left + (right = *bptr++);

                if (flags & HYBRID_SHAPE) {
                    if (shaping_array)
                        shaping_weight = *shaping_array++;
                    else
                        shaping_weight = (wps->dc.shaping_acc [0] += wps->dc.shaping_delta [0]) >> 16;

                    temp = -apply_weight (shaping_weight, wps->dc.error [0]);

                    if ((flags & NEW_SHAPING) && shaping_weight < 0 && temp) {
                        if (temp == wps->dc.error [0])
                            temp = (temp < 0) ? temp + 1 : temp - 1;

                        wps->dc.error [0] = -left;
                        left += temp;
                    }
                    else
                        wps->dc.error [0] = -(left += temp);

                    if (!shaping_array)
                        shaping_weight = (wps->dc.shaping_acc [1] += wps->dc.shaping_delta [1]) >> 16;

                    temp = -apply_weight (shaping_weight, wps->dc.error [1]);

                    if ((flags & NEW_SHAPING) && shaping_weight < 0 && temp) {
                        if (temp == wps->dc.error [1])
                            temp = (temp < 0) ? temp + 1 : temp - 1;

                        wps->dc.error [1] = -right;
                        right += temp;
                    }
                    else
                        wps->dc.error [1] = -(right += temp);
                }

                if (flags & JOINT_STEREO)
                    right += ((left -= right) >> 1);

                for (tcount = wps->num_terms, dpp = wps->decorr_passes; tcount-- ; dpp++)
                    if (dpp->term > MAX_TERM) {
                        if (dpp->term & 1) {
                            dpp->samples_A [2] = 2 * dpp->samples_A [0] - dpp->samples_A [1];
                            dpp->samples_B [2] = 2 * dpp->samples_B [0] - dpp->samples_B [1];
                        }
                        else {
                            dpp->samples_A [2] = (3 * dpp->samples_A [0] - dpp->samples_A [1]) >> 1;
                            dpp->samples_B [2] = (3 * dpp->samples_B [0] - dpp->samples_B [1]) >> 1;
                        }

                        left -= (dpp->aweight_A = apply_weight (dpp->weight_A, dpp->samples_A [2]));
                        right -= (dpp->aweight_B = apply_weight (dpp->weight_B, dpp->samples_B [2]));
                    }
                    else if (dpp->term > 0) {
                        left -= (dpp->aweight_A = apply_weight (dpp->weight_A, dpp->samples_A [m]));
                        right -= (dpp->aweight_B = apply_weight (dpp->weight_B, dpp->samples_B [m]));
                    }
                    else {
                        if (dpp->term == -1)
                            dpp->samples_B [0] = left;
                        else if (dpp->term == -2)
                            dpp->samples_A [0] = right;

                        left -= (dpp->aweight_A = apply_weight (dpp->weight_A, dpp->samples_A [0]));
                        right -= (dpp->aweight_B = apply_weight (dpp->weight_B, dpp->samples_B [0]));
                    }

                max_magnitude |= (left < 0 ? ~left : left) | (right < 0 ? ~right : right);
                left = send_word (wps, left, 0);
                right = send_word (wps, right, 1);

                while (--dpp >= wps->decorr_passes)
                    if (dpp->term > MAX_TERM) {
                        update_weight (dpp->weight_A, dpp->delta, dpp->samples_A [2], left);
                        update_weight (dpp->weight_B, dpp->delta, dpp->samples_B [2], right);

                        dpp->samples_A [1] = dpp->samples_A [0];
                        dpp->samples_B [1] = dpp->samples_B [0];

                        dpp->samples_A [0] = (left += dpp->aweight_A);
                        dpp->samples_B [0] = (right += dpp->aweight_B);
                    }
                    else if (dpp->term > 0) {
                        int k = (m + dpp->term) & (MAX_TERM - 1);

                        update_weight (dpp->weight_A, dpp->delta, dpp->samples_A [m], left);
                        dpp->samples_A [k] = (left += dpp->aweight_A);

                        update_weight (dpp->weight_B, dpp->delta, dpp->samples_B [m], right);
                        dpp->samples_B [k] = (right += dpp->aweight_B);
                    }
                    else {
                        if (dpp->term == -1) {
                            dpp->samples_B [0] = left + dpp->aweight_A;
                            dpp->aweight_B = apply_weight (dpp->weight_B, dpp->samples_B [0]);
                        }
                        else if (dpp->term == -2) {
                            dpp->samples_A [0] = right + dpp->aweight_B;
                            dpp->aweight_A = apply_weight (dpp->weight_A, dpp->samples_A [0]);
                        }

                        update_weight_clip (dpp->weight_A, dpp->delta, dpp->samples_A [0], left);
                        update_weight_clip (dpp->weight_B, dpp->delta, dpp->samples_B [0], right);
                        dpp->samples_B [0] = (left += dpp->aweight_A);
                        dpp->samples_A [0] = (right += dpp->aweight_B);
                    }

                if (flags & JOINT_STEREO)
                    left += (right -= (left >> 1));

                wps->dc.error [0] += left;
                wps->dc.error [1] += right;
                m = (m + 1) & (MAX_TERM - 1);

                if ((crc += (crc << 3) + ((uint32_t)left << 1) + left + right) != crc2)
                    lossy = TRUE;

                if (wps->wpc->config.flags & CONFIG_CALC_NOISE) {
                    noise = (double)(left - bptr [-2]) * (left - bptr [-2]);
                    noise += (double)(right - bptr [-1]) * (right - bptr [-1]);

                    noise_acc += noise /= 2.0;
                    wps->dc.noise_ave = (wps->dc.noise_ave * 0.99) + (noise * 0.01);

                    if (wps->dc.noise_ave > wps->dc.noise_max)
                        wps->dc.noise_max = wps->dc.noise_ave;
                }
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

        if (wps->wpc->config.flags & CONFIG_CALC_NOISE)
            wps->dc.noise_sum += noise_acc;

        flush_word (wps);
        data_count = bs_close_write (&wps->wvbits);

        if (data_count) {
            if (data_count != (uint32_t) -1) {
                unsigned char *cptr = wps->blockbuff + ((WavpackHeader *) wps->blockbuff)->ckSize + 8;

                *cptr++ = ID_WV_BITSTREAM | ID_LARGE;
                *cptr++ = data_count >> 1;
                *cptr++ = data_count >> 9;
                *cptr++ = data_count >> 17;
                ((WavpackHeader *) wps->blockbuff)->ckSize += data_count + 4;
            }
            else
                return FALSE;
        }

        ((WavpackHeader *) wps->blockbuff)->crc = crc;

        if (wps->wpc->wvc_flag) {
            data_count = bs_close_write (&wps->wvcbits);

            if (data_count) {
                if (data_count != (uint32_t) -1) {
                    unsigned char *cptr = wps->block2buff + ((WavpackHeader *) wps->block2buff)->ckSize + 8;

                    *cptr++ = ID_WVC_BITSTREAM | ID_LARGE;
                    *cptr++ = data_count >> 1;
                    *cptr++ = data_count >> 9;
                    *cptr++ = data_count >> 17;
                    ((WavpackHeader *) wps->block2buff)->ckSize += data_count + 4;
                }
                else
                    return FALSE;
            }

            ((WavpackHeader *) wps->block2buff)->crc = crc2;
        }
        else if (lossy)
            wps->lossy_blocks = TRUE;

        // we're done with the entire block, so now we check if our threshold for a "repack" was hit

        if (repack_possible && wps->num_terms > REPACK_SAFE_NUM_TERMS && (max_magnitude & repack_mask)) {
            *wps = saved_stream;
            wps->num_terms = REPACK_SAFE_NUM_TERMS;
            memcpy (wps->blockbuff, &wps->wphdr, sizeof (WavpackHeader));

            if (saved_buffer)
                memcpy (buffer, saved_buffer, sample_count * sizeof (int32_t) * (flags & MONO_DATA ? 1 : 2));

            if (flags & HYBRID_FLAG)
                crc = crc2 = 0xffffffff;
        }
        else {
            // if we actually did repack the block with fewer terms, we detect that here
            // and clean up so that we return to the original term count...otherwise we just
            // free the saved_buffer (if allocated) and break out of the loop
            if (wps->num_terms != saved_stream.num_terms) {
                int ti;

                for (ti = wps->num_terms; ti < saved_stream.num_terms; ++ti) {
                    wps->decorr_passes [ti].weight_A = wps->decorr_passes [ti].weight_B = 0;
                    CLEARA (wps->decorr_passes [ti].samples_A);
                    CLEARA (wps->decorr_passes [ti].samples_B);
                }

                wps->num_terms = saved_stream.num_terms;
            }

            if (saved_buffer)
                free (saved_buffer);

            break;
        }

    } while (1);

    return TRUE;
}

#if !defined(OPT_ASM_X64)

// This is the "C" version of the stereo decorrelation pass function. There
// are assembly optimized versions of this that can be used if available.
// It performs a single pass of stereo decorrelation, in place, as specified
// by the decorr_pass structure. Note that this function does NOT return the
// dpp->samples_X[] values in the "normalized" positions for terms 1-8, so if
// the number of samples is not a multiple of MAX_TERM, these must be moved if
// they are to be used somewhere else.

void decorr_stereo_pass (struct decorr_pass *dpp, int32_t *buffer, int32_t sample_count)
{
    int32_t *bptr, *eptr = buffer + (sample_count * 2);
    int m, k;

    switch (dpp->term) {
        case 17:
            for (bptr = buffer; bptr < eptr; bptr += 2) {
                int32_t sam, tmp;

                sam = 2 * dpp->samples_A [0] - dpp->samples_A [1];
                dpp->samples_A [1] = dpp->samples_A [0];
                bptr [0] = tmp = (dpp->samples_A [0] = bptr [0]) - apply_weight (dpp->weight_A, sam);
                update_weight (dpp->weight_A, dpp->delta, sam, tmp);

                sam = 2 * dpp->samples_B [0] - dpp->samples_B [1];
                dpp->samples_B [1] = dpp->samples_B [0];
                bptr [1] = tmp = (dpp->samples_B [0] = bptr [1]) - apply_weight (dpp->weight_B, sam);
                update_weight (dpp->weight_B, dpp->delta, sam, tmp);
            }

            break;

        case 18:
            for (bptr = buffer; bptr < eptr; bptr += 2) {
                int32_t sam, tmp;

                sam = dpp->samples_A [0] + ((dpp->samples_A [0] - dpp->samples_A [1]) >> 1);
                dpp->samples_A [1] = dpp->samples_A [0];
                bptr [0] = tmp = (dpp->samples_A [0] = bptr [0]) - apply_weight (dpp->weight_A, sam);
                update_weight (dpp->weight_A, dpp->delta, sam, tmp);

                sam = dpp->samples_B [0] + ((dpp->samples_B [0] - dpp->samples_B [1]) >> 1);
                dpp->samples_B [1] = dpp->samples_B [0];
                bptr [1] = tmp = (dpp->samples_B [0] = bptr [1]) - apply_weight (dpp->weight_B, sam);
                update_weight (dpp->weight_B, dpp->delta, sam, tmp);
            }

            break;

        default:
            for (m = 0, k = dpp->term & (MAX_TERM - 1), bptr = buffer; bptr < eptr; bptr += 2) {
                int32_t sam, tmp;

                sam = dpp->samples_A [m];
                bptr [0] = tmp = (dpp->samples_A [k] = bptr [0]) - apply_weight (dpp->weight_A, sam);
                update_weight (dpp->weight_A, dpp->delta, sam, tmp);

                sam = dpp->samples_B [m];
                bptr [1] = tmp = (dpp->samples_B [k] = bptr [1]) - apply_weight (dpp->weight_B, sam);
                update_weight (dpp->weight_B, dpp->delta, sam, tmp);

                m = (m + 1) & (MAX_TERM - 1);
                k = (k + 1) & (MAX_TERM - 1);
            }

            break;

        case -1:
            for (bptr = buffer; bptr < eptr; bptr += 2) {
                int32_t sam_A, sam_B, tmp;

                sam_A = dpp->samples_A [0];
                bptr [0] = tmp = (sam_B = bptr [0]) - apply_weight (dpp->weight_A, sam_A);
                update_weight_clip (dpp->weight_A, dpp->delta, sam_A, tmp);

                bptr [1] = tmp = (dpp->samples_A [0] = bptr [1]) - apply_weight (dpp->weight_B, sam_B);
                update_weight_clip (dpp->weight_B, dpp->delta, sam_B, tmp);
            }

            break;

        case -2:
            for (bptr = buffer; bptr < eptr; bptr += 2) {
                int32_t sam_A, sam_B, tmp;

                sam_B = dpp->samples_B [0];
                bptr [1] = tmp = (sam_A = bptr [1]) - apply_weight (dpp->weight_B, sam_B);
                update_weight_clip (dpp->weight_B, dpp->delta, sam_B, tmp);

                bptr [0] = tmp = (dpp->samples_B [0] = bptr [0]) - apply_weight (dpp->weight_A, sam_A);
                update_weight_clip (dpp->weight_A, dpp->delta, sam_A, tmp);
            }

            break;

        case -3:
            for (bptr = buffer; bptr < eptr; bptr += 2) {
                int32_t sam_A, sam_B, tmp;

                sam_A = dpp->samples_A [0];
                sam_B = dpp->samples_B [0];

                dpp->samples_A [0] = tmp = bptr [1];
                bptr [1] = tmp -= apply_weight (dpp->weight_B, sam_B);
                update_weight_clip (dpp->weight_B, dpp->delta, sam_B, tmp);

                dpp->samples_B [0] = tmp = bptr [0];
                bptr [0] = tmp -= apply_weight (dpp->weight_A, sam_A);
                update_weight_clip (dpp->weight_A, dpp->delta, sam_A, tmp);
            }

            break;
    }
}

// This is the "C" version of the magnitude scanning function. There are
// assembly optimized versions of this that can be used if available. This
// function scans a buffer of signed 32-bit ints and returns the magnitude
// of the largest sample, with a power-of-two resolution. It might be more
// useful to return the actual maximum absolute value (and this function
// could do that without breaking anything), but that implementation would
// likely be slower. Instead, this simply returns the "or" of all the
// values "xor"d with their own sign.

uint32_t scan_max_magnitude (int32_t *values, int32_t num_values)
{
    uint32_t magnitude = 0;

    while (num_values--)
        magnitude |= (*values < 0) ? ~*values++ : *values++;

    return magnitude;
}

#endif

#if !defined(OPT_ASM_X86) && !defined(OPT_ASM_X64)

// This is the "C" version of the mono decorrelation pass function. There
// are assembly optimized versions of this that are be used if available.
// It decorrelates a buffer of mono samples, in place, as specified by the array
// of decorr_pass structures. Note that this function does NOT return the
// dpp->samples_X[] values in the "normalized" positions for terms 1-8, so if
// the number of samples is not a multiple of MAX_TERM, these must be moved if
// they are to be used somewhere else. The magnitude of the output samples is
// accumulated and returned (see scan_max_magnitude() for more details).

uint32_t decorr_mono_buffer (int32_t *buffer, struct decorr_pass *decorr_passes, int32_t num_terms, int32_t sample_count)
{
    uint32_t max_magnitude = 0;
    struct decorr_pass *dpp;
    int tcount, i;

    for (i = 0; i < sample_count; ++i) {
        int32_t code = *buffer;

        for (tcount = num_terms, dpp = decorr_passes; tcount--; dpp++) {
            int32_t sam;

            if (dpp->term > MAX_TERM) {
                if (dpp->term & 1)
                    sam = 2 * dpp->samples_A [0] - dpp->samples_A [1];
                else
                    sam = (3 * dpp->samples_A [0] - dpp->samples_A [1]) >> 1;

                dpp->samples_A [1] = dpp->samples_A [0];
                dpp->samples_A [0] = code;
            }
            else {
                sam = dpp->samples_A [i & (MAX_TERM - 1)];
                dpp->samples_A [(i + dpp->term) & (MAX_TERM - 1)] = code;
            }

            code -= apply_weight (dpp->weight_A, sam);
            update_weight (dpp->weight_A, dpp->delta, sam, code);
        }

        *buffer++ = code;
        max_magnitude |= (code < 0) ? ~code : code;
    }

    return max_magnitude;
}

#endif

//////////////////////////////////////////////////////////////////////////////
// This function returns the accumulated RMS noise as a double if the       //
// CALC_NOISE bit was set in the WavPack header. The peak noise can also be //
// returned if desired. See wavpack.c for the calculations required to      //
// convert this into decibels of noise below full scale.                    //
//////////////////////////////////////////////////////////////////////////////

double WavpackGetEncodedNoise (WavpackContext *wpc, double *peak)
{
    WavpackStream *wps = wpc->streams [0];

    if (peak)
        *peak = wps->dc.noise_max;

    return wps->dc.noise_sum;
}

// Open the specified BitStream using the specified buffer pointers. It is
// assumed that enough buffer space has been allocated for all data that will
// be written, otherwise an error will be generated.

static void bs_write (Bitstream *bs);

static void bs_open_write (Bitstream *bs, void *buffer_start, void *buffer_end)
{
    bs->error = bs->sr = bs->bc = 0;
    bs->ptr = bs->buf = buffer_start;
    bs->end = buffer_end;
    bs->wrap = bs_write;
}

// This function is only called from the putbit() and putbits() macros when
// the buffer is full, which is now flagged as an error.

static void bs_write (Bitstream *bs)
{
    bs->ptr = bs->buf;
    bs->error = 1;
}

// This function forces a flushing write of the specified BitStream, and
// returns the total number of bytes written into the buffer.

static uint32_t bs_close_write (Bitstream *bs)
{
    uint32_t bytes_written;

    if (bs->error)
        return (uint32_t) -1;

    while (1) {
        while (bs->bc)
            putbit_1 (bs);

        bytes_written = (uint32_t)(bs->ptr - bs->buf) * sizeof (*(bs->ptr));

        if (bytes_written & 1) {
            putbit_1 (bs);
        }
        else
            break;
    };

    CLEAR (*bs);
    return bytes_written;
}
