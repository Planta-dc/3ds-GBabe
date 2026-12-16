/** BreadBox blipper FIR resampler for 3ds-GBabe's audio pipeline.
 * MIT licensed (blipper.c is Expat/MIT, filter bank generated from it).
 *
 * Replaces the box-average + windowed-sinc decimator with the same
 * Kaiser-windowed sinc FIR that BreadBox uses: 64 phases x 32 taps,
 * precomputed as a baked int16 table (third_party/blipper/blipper_filter_bank.h).
 *
 * The PSG is in delta output mode (setSoundDeltaOutput(true)), so the
 * sound buffer holds raw per-sample deltas directly. This module feeds
 * them to the blipper pair (left + right-minus-left difference), which
 * filters and decimates to 32768 Hz stereo s16.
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

/* Initialize / reset the blipper pair. Must be called before
 * blipper_audio_push / blipper_audio_drain. */
void blipper_audio_init(blipper_audio *ba);

/* Feed `frames` raw per-sample deltas (the PSG's buffer output when delta
 * output is on) into the blipper pair. No output is produced here; call
 * blipper_audio_drain() afterwards to read what the filter has produced.
 * State carries across calls. */
void blipper_audio_push(blipper_audio *ba, const uint32_t *deltas,
                        unsigned frames);

/* Read out up to `out_frames` stereo s16 samples from the blipper pair and
 * return the number of stereo frames written to `out`. The blipper's
 * designed passband gain (~-8.5 dB) is left as-is: it is the intended output
 * level of the 64:1 decimating FIR and is what every reference implementation
 * (gambate-libretro, RetroArch, BreadBox) plays directly. No gain stage is
 * applied here - compensating it would clip a full-scale Game Boy square.
 * Call after blipper_audio_push(). State carries across calls. */
unsigned blipper_audio_drain(blipper_audio *ba, int16_t *out,
                             unsigned out_frames);

/* Combined push + drain, for callers that process a single block at a
 * time (e.g. the host test). Equivalent to blipper_audio_push() followed
 * by blipper_audio_drain(). Returns the number of stereo frames written. */
unsigned blipper_audio_run(blipper_audio *ba, const uint32_t *deltas,
                           unsigned frames, int16_t *out, unsigned out_frames);

#ifdef __cplusplus
}
#endif
