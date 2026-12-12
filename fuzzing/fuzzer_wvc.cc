// Fuzz target for WavPack hybrid files with their correction (.wvc) files.
//
// The library reads the .wv and .wvc files through two separate streams, so one fuzz input holds
// both: a 4-byte little-endian length, then that many bytes of .wv data, then the .wvc data.
// Any value of the length is valid (it's taken modulo the bytes available), so a clobbered
// length just gives a different split, never a harness error. To keep the fuzzer from wasting
// most of its effort on that, a custom mutator mutates only one of the two files at a time
// (rebuilding the length), and a custom crossover pairs the .wv part of one input with the .wvc
// part of another, which exercises the matching of correction blocks to their main blocks.
// Engines without custom mutator support still work, just less efficiently.

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "wavpack.h"

#ifdef __cplusplus
using namespace std;
#endif

#define BUF_SAMPLES 1024

typedef struct {
    unsigned char ungetc_char, ungetc_flag;
    unsigned char *sptr, *dptr, *eptr;
    int64_t total_bytes_read;
} WavpackRawContext;

static int32_t raw_read_bytes (void *id, void *data, int32_t bcount)
{
    WavpackRawContext *rcxt = (WavpackRawContext *) id;
    unsigned char *outptr = (unsigned char *) data;

    while (bcount) {
        if (rcxt->ungetc_flag) {
            *outptr++ = rcxt->ungetc_char;
            rcxt->ungetc_flag = 0;
            bcount--;
        }
        else {
            size_t bytes_to_copy = rcxt->eptr - rcxt->dptr;

            if (!bytes_to_copy)
                break;

            if (bytes_to_copy > bcount)
                bytes_to_copy = bcount;

            memcpy (outptr, rcxt->dptr, bytes_to_copy);
            rcxt->total_bytes_read += bytes_to_copy;
            rcxt->dptr += bytes_to_copy;
            outptr += bytes_to_copy;
            bcount -= bytes_to_copy;
        }
    }

    return (int32_t)(outptr - (unsigned char *) data);
}

static int32_t raw_write_bytes (void *id, void *data, int32_t bcount)
{
    return data ? bcount : 0;
}

static int64_t raw_get_pos (void *id)
{
    WavpackRawContext *rcxt = (WavpackRawContext *) id;
    return rcxt->dptr - rcxt->sptr;
}

static int raw_set_pos_abs (void *id, int64_t pos)
{
    WavpackRawContext *rcxt = (WavpackRawContext *) id;

    if (rcxt->sptr + pos < rcxt->sptr || rcxt->sptr + pos > rcxt->eptr)
        return 1;

    rcxt->dptr = rcxt->sptr + pos;
    return 0;
}

static int raw_set_pos_rel (void *id, int64_t delta, int mode)
{
    WavpackRawContext *rcxt = (WavpackRawContext *) id;
    unsigned char *ref = NULL;

    if (mode == SEEK_SET)
        ref = rcxt->sptr;
    else if (mode == SEEK_CUR)
        ref = rcxt->dptr;
    else if (mode == SEEK_END)
        ref = rcxt->eptr;

    if (ref + delta < rcxt->sptr || ref + delta > rcxt->eptr)
        return 1;

    rcxt->dptr = ref + delta;
    return 0;
}

static int raw_push_back_byte (void *id, int c)
{
    WavpackRawContext *rcxt = (WavpackRawContext *) id;
    rcxt->ungetc_char = c;
    rcxt->ungetc_flag = 1;
    return c;
}

static int64_t raw_get_length (void *id)
{
    WavpackRawContext *rcxt = (WavpackRawContext *) id;
    return rcxt->eptr - rcxt->sptr;
}

static int raw_can_seek (void *id)
{
    return 1;
}

static int raw_close_stream (void *id)
{
    return 0;
}

static WavpackStreamReader64 raw_reader = {
    raw_read_bytes, raw_write_bytes, raw_get_pos, raw_set_pos_abs, raw_set_pos_rel,
    raw_push_back_byte, raw_get_length, raw_can_seek, NULL, raw_close_stream
};

static long long debug_log_mask = -1;

// split a fuzz input into its .wv and .wvc parts

static void split_input (const uint8_t *data, size_t size, const uint8_t **wv, size_t *wv_size, const uint8_t **wvc, size_t *wvc_size)
{
    if (size < 4) {
        *wv = data; *wv_size = size;
        *wvc = data + size; *wvc_size = 0;
        return;
    }

    uint32_t len = data [0] | (data [1] << 8) | (data [2] << 16) | ((uint32_t) data [3] << 24);
    size -= 4;
    *wv = data + 4;
    *wv_size = len % (size + 1);
    *wvc = *wv + *wv_size;
    *wvc_size = size - *wv_size;
}

static size_t join_input (uint8_t *out, size_t max_size, const uint8_t *wv, size_t wv_size, const uint8_t *wvc, size_t wvc_size)
{
    if (4 + wv_size + wvc_size > max_size)
        return 0;

    out [0] = (uint8_t) wv_size; out [1] = (uint8_t) (wv_size >> 8);
    out [2] = (uint8_t) (wv_size >> 16); out [3] = (uint8_t) (wv_size >> 24);
    memmove (out + 4, wv, wv_size);
    memmove (out + 4 + wv_size, wvc, wvc_size);
    return 4 + wv_size + wvc_size;
}

#ifndef STAND_ALONE_LENGTH    // (the stand-alone build below doesn't need the mutators)

#ifdef __cplusplus
extern "C" size_t LLVMFuzzerMutate (uint8_t *data, size_t size, size_t max_size);
extern "C" size_t LLVMFuzzerCustomMutator (uint8_t *data, size_t size, size_t max_size, unsigned int seed)
#else
size_t LLVMFuzzerMutate (uint8_t *data, size_t size, size_t max_size);
size_t LLVMFuzzerCustomMutator (uint8_t *data, size_t size, size_t max_size, unsigned int seed)
#endif
{
    const uint8_t *wv, *wvc;
    size_t wv_size, wvc_size, new_size;
    uint8_t *part, *other;

    // now and then mutate the whole input (including the split), otherwise just one of the files

    if (max_size < 8 || size < 4 || !(seed % 32))
        return LLVMFuzzerMutate (data, size, max_size);

    split_input (data, size, &wv, &wv_size, &wvc, &wvc_size);
    int do_wvc = (seed >> 5) & 1;
    size_t part_size = do_wvc ? wvc_size : wv_size, other_size = do_wvc ? wv_size : wvc_size;

    if (4 + other_size >= max_size)
        return LLVMFuzzerMutate (data, size, max_size);

    size_t part_max = max_size - 4 - other_size;
    part = (uint8_t *) malloc (part_max);
    other = (uint8_t *) malloc (other_size + 1);
    memcpy (part, do_wvc ? wvc : wv, part_size);
    memcpy (other, do_wvc ? wv : wvc, other_size);
    new_size = LLVMFuzzerMutate (part, part_size, part_max);

    if (do_wvc)
        size = join_input (data, max_size, other, other_size, part, new_size);
    else
        size = join_input (data, max_size, part, new_size, other, other_size);

    free (part);
    free (other);
    return size;
}

#ifdef __cplusplus
extern "C" size_t LLVMFuzzerCustomCrossOver (const uint8_t *data1, size_t size1, const uint8_t *data2, size_t size2,
    uint8_t *out, size_t max_out_size, unsigned int seed)
#else
size_t LLVMFuzzerCustomCrossOver (const uint8_t *data1, size_t size1, const uint8_t *data2, size_t size2,
    uint8_t *out, size_t max_out_size, unsigned int seed)
#endif
{
    const uint8_t *wv1, *wvc1, *wv2, *wvc2;
    size_t wv1_size, wvc1_size, wv2_size, wvc2_size;

    split_input (data1, size1, &wv1, &wv1_size, &wvc1, &wvc1_size);
    split_input (data2, size2, &wv2, &wv2_size, &wvc2, &wvc2_size);

    // the .wv file of one input with the .wvc file of the other (the inputs can't overlap "out")

    if (seed & 1)
        return join_input (out, max_out_size, wv1, wv1_size, wvc2, wvc2_size);
    else
        return join_input (out, max_out_size, wv2, wv2_size, wvc1, wvc1_size);
}

#endif

#ifdef __cplusplus
extern "C" int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size)
#else
int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size)
#endif
{
    static long long times_called, opens, wvc_opens, seeks, samples_decoded;
    int flags = OPEN_WVC | OPEN_TAGS | OPEN_DSD_AS_PCM | OPEN_NO_CHECKSUM | OPEN_NORMALIZE |
        (4 << OPEN_THREADS_SHFT);   // spin up 4 worker threads for better fuzz coverage
    WavpackRawContext raw_wv, raw_wvc;
    const uint8_t *wv, *wvc;
    size_t wv_size, wvc_size;
    WavpackContext *wpc;
    char error [80];
    int num_chans;
    int64_t total_samples;

    times_called++;
    split_input (data, size, &wv, &wv_size, &wvc, &wvc_size);

    memset (&raw_wv, 0, sizeof (WavpackRawContext));
    raw_wv.dptr = raw_wv.sptr = (unsigned char *) wv;
    raw_wv.eptr = raw_wv.dptr + wv_size;
    memset (&raw_wvc, 0, sizeof (WavpackRawContext));
    raw_wvc.dptr = raw_wvc.sptr = (unsigned char *) wvc;
    raw_wvc.eptr = raw_wvc.dptr + wvc_size;
    wpc = WavpackOpenFileInputEx64 (&raw_reader, &raw_wv, wvc_size ? &raw_wvc : NULL, error, flags, 15);

    if (!wpc)
        goto exit;

    opens++;

    if (WavpackGetMode (wpc) & MODE_WVC)
        wvc_opens++;

    num_chans = WavpackGetNumChannels (wpc);
    total_samples = WavpackGetNumSamples64 (wpc);
    WavpackGetNumErrors (wpc);
    WavpackLossyBlocks (wpc);
    WavpackGetAverageBitrate (wpc, 1);
    WavpackGetInstantBitrate (wpc);

    // decode all

    if (num_chans && num_chans <= 256) {
        int32_t *decoded_samples = (int32_t *) malloc (sizeof (int32_t) * BUF_SAMPLES * num_chans);
        unsigned char md5sum [16];
        int unpack_result;

        do {
            unpack_result = WavpackUnpackSamples (wpc, decoded_samples, BUF_SAMPLES);
            samples_decoded += unpack_result;
        } while (unpack_result);

        WavpackGetMD5Sum (wpc, md5sum);

        // seek to 1/3 of the way in plus 1000 samples (definitely not a block boundary) and decode a bit

        if (WavpackSeekSample64 (wpc, total_samples / 3 + 1000)) {
            ++seeks;
            samples_decoded += WavpackUnpackSamples (wpc, decoded_samples, BUF_SAMPLES);
        }

        free (decoded_samples);
    }

    WavpackCloseFile (wpc);

exit:
    if (!(times_called & debug_log_mask))
        printf ("LLVMFuzzerTestOneInput(): %lld calls, %lld opens, %lld with wvc, %lld seeks, %lld samples\n",
            times_called, opens, wvc_opens, seeks, samples_decoded);

    return 0;
}

#ifdef STAND_ALONE_LENGTH   // max input length for stand-alone testing (sans fuzz)

// takes either one combined input file or (with -2) pairs of .wv and .wvc files

int main (int argc, char **argv)
{
    unsigned char *buffer = (unsigned char *) malloc (STAND_ALONE_LENGTH * 2 + 4);
    int index, pairs = 0;

    for (index = 1; index < argc; ++index) {
        int bytes_read = 0, i;

        if (!strcmp (argv [index], "-2")) {
            pairs = 1;
            continue;
        }

        for (i = 0; i <= pairs && index < argc; ++i) {
            FILE *infile = fopen (argv [index + i], "rb");
            int count;

            if (!infile) {
                fprintf (stderr, "can't open file %s!\n", argv [index + i]);
                break;
            }

            if (pairs) {
                count = (int) fread (buffer + 4 + bytes_read, 1, STAND_ALONE_LENGTH, infile);

                if (!i)
                    buffer [0] = count, buffer [1] = count >> 8, buffer [2] = count >> 16, buffer [3] = count >> 24;

                bytes_read += count;
            }
            else
                bytes_read = (int) fread (buffer, 1, STAND_ALONE_LENGTH * 2 + 4, infile);

            fclose (infile);
        }

        printf ("read %d bytes from %s%s\n", pairs ? bytes_read + 4 : bytes_read, argv [index], pairs ? " (+ wvc)" : "");
        LLVMFuzzerTestOneInput (buffer, pairs ? bytes_read + 4 : bytes_read);
        index += pairs;
    }

    free (buffer);
    return 0;
}

#endif
