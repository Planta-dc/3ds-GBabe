/** BreadBox blipper FIR resampler for 3ds-GBabe's audio pipeline.
 * MIT licensed (blipper.c is Expat/MIT, filter bank generated from it).
 *
 * Replaces the box-average + windowed-sinc decimator with the same
 * Kaiser-windowed sinc FIR that BreadBox uses: 64 phases x 32 taps,
 * precomputed as a baked int16 table (third_party/blipper/blipper_filter_bank.h).
 *
 * The PSG produces prefix-summed samples (sample = (sum += delta) ^ 0x8000).
 * This module computes the raw deltas from those samples and feeds them to
 * the blipper pair (left + right-minus-left difference), which filters and
 * decimates to 32768 Hz stereo s16.
 *
 * Same 2097152 Hz -> 32768 Hz conversion, same output format, but with far
 * better stopband rejection than the box-average decimator. */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Decimation: 2^21 / 32768 = 64. The blipper's baked filter bank is for
 * exactly this ratio (64 phases). */
#define BLIPPER_DECIMATION 64u

typedef struct
{
    void *left;
    void *difference;
    uint32_t running_sum;
} blipper_audio;

/* Initialize / reset the blipper pair. Must be called before blipper_audio_run. */
void blipper_audio_init(blipper_audio *ba);

/* Feed `frames` per-sample deltas (the raw 32-bit words from the PSG's
 * buffer when delta output is on) and read out up to `out_frames` stereo
 * s16 samples. Returns the number of stereo frames written to `out`.
 * State carries across calls. */
unsigned blipper_audio_run(blipper_audio *ba, const uint32_t *deltas,
                           unsigned frames, int16_t *out, unsigned out_frames);

#ifdef __cplusplus
}
#endif
