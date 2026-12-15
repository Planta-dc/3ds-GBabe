/**
 * Drift-correction resampler for the audio FIFO. MIT licensed.
 *
 * Ported from BreadBox (platform/3ds/audio_resample.c). This is the
 * frontend-only resampling stage: it corrects the slow drift between the
 * emulator's production rate and the CSND playback rate by at most ±0.5%.
 * Larger shortfalls are handled by the TSM (time-stretch) module, which
 * repeats matched audio segments to keep the pitch while making up time.
 *
 * Why only ±0.5%? Because the resampler is an interpolator, and every
 * interpolation degrades the signal. Keeping the correction small means the
 * resampler is almost always in its fast-copy path (no interpolation at all),
 * so the audio quality is preserved. The TSM handles the rest without any
 * interpolation — it repeats real samples.
 *
 * The interpolation is integer Hermite cubic: Q20 position gives <0.5 ppm
 * step quantization; the Q12 weights need only 32-bit multiplies (largest
 * product < 12*32768*4096). A linear kernel would attenuate high frequencies;
 * Hermite preserves them.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Drift correction changes the step by at most 0.5%, so a chunk's output
 * fits easily in AUDIO_OUT frames. */
#define AUDIO_CHUNK 1024
#define AUDIO_OUT   4096

/* When the game runs slow, sound is made up to this many percent longer
 * without changing its pitch (audio_tsm.c). Slower than that it runs dry. */
#define AUDIO_TSM_MAX 60

typedef struct {
	int16_t hist[6];          /* last three input frames (stereo)     */
	float   pos;              /* fractional read position               */
	float   slow;             /* share of output that is stretched      */
	float   deficit;          /* smoothed supply shortfall              */
	float   window_seconds;   /* accumulation window for supply estimate */
	size_t  window_frames;    /* frames supplied in the current window  */
} audio_resampler;

/* Estimate the game's production rate in quarter-second windows. Queue
 * pressure enables stretch (rs->slow, the share of output that is repeated
 * sound); the returned step is only the ±0.5% drift correction.
 *
 *   queue_error  smoothed queue error, as a fraction of the target (now - 1)
 *   queue_now    the queue right now, as a share of its target
 *   stretch_pct  how much stretch is allowed (0 = off, AUDIO_TSM_MAX = full)
 *   frames       frames supplied in this call
 *   sample_rate  the nominal sample rate
 *   seconds      elapsed wall-clock time since the last call
 *
 * Returns the step to feed audio_resample(): 1.0 on a console that keeps up,
 * slightly below or above to correct the slow drift. */
float audio_resample_step(audio_resampler *rs, float queue_error,
			  float queue_now, int stretch_pct,
			  size_t frames, float sample_rate, float seconds);

/* Resample `frames` interleaved stereo frames from `in` into `out` (at most
 * AUDIO_OUT frames). `step` is the drift-correction factor from
 * audio_resample_step(). Returns the number of frames written.
 *
 * At step = 1.0 and aligned position, this is a memcpy — no interpolation,
 * bit-exact passthrough. */
size_t audio_resample(audio_resampler *rs, const int16_t *in, size_t frames,
		      float step, int16_t *out);
