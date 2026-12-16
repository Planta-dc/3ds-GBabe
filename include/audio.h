/** Audio output (core APU -> CSND). MIT. */
#pragma once

#include "gb3ds.h"

#include <stdbool.h>
#include <stdint.h>

/* Included from C++ as well (the Gambatte backend is C++). */
#ifdef __cplusplus
extern "C" {
#endif

/* Returns false when the sound service could not be started; the emulator
 * keeps running silently in that case. */
bool audio_init(void);
void audio_exit(void);

/* Output rate of everything below this line: 32768 Hz, stereo, s16. */
#define GBABE_AUDIO_RATE 32768u

/* Hand the core's audio to the hardware: `frames` stereo frames at
 * GBABE_AUDIO_RATE, interleaved. This is the full audio pipeline: drift
 * correction (±0.5% via integer Hermite cubic resampler) followed by
 * pitch-preserving time stretch (TSM) when the emulator falls behind, then
 * a write into the CSND ring buffers. Safe once audio_init() has run.
 *
 * The resampler only corrects the slow drift between the emulator's
 * production rate and the CSND playback rate. Larger shortfalls are handled
 * by the TSM, which repeats matched audio segments to keep the pitch while
 * making up time — no interpolation, so no quality loss. See
 * include/audio_resample.h and include/audio_tsm.h.
 *
 * The CSND channels are opened once as looping rings (SOUND_REPEAT) and
 * audio is written straight into them; there are no block boundaries, so
 * there is no overlap comb filter and no per-block restart click. */
void audio_write_frames(const int16_t *stereo, unsigned frames);

/* Reset the resampler, the TSM and the ring position. Called on ROM load and
 * core reset, so a new game does not carry a fractional position, stretch
 * history or stale ring contents from the previous one. */
void audio_resampler_reset(void);

/* What the audio path has been doing. Read by the once-a-second log line and
 * by tools/host/audiotest.c, which is the only place these numbers can be
 * checked without a console. */
typedef struct
{
	unsigned submits;      /* csnd_submit calls since audio_init()        */
	unsigned underruns;    /* times the stream ran dry and was resynced  */
	unsigned resyncs;      /* resyncs that followed an underrun          */
	unsigned dropped;      /* samples discarded because the ring was full */
	unsigned queue_ms;     /* audio buffered ahead of the hardware       */
	float rate_meas;       /* measured production rate as a fraction of  *
	                       * GBABE_AUDIO_RATE (1.0 = keeping up)       */
	int fill_frames;       /* smoothed queue level, in frames            */
	int fill_target;       /* the level it is being held at, in frames   */
	float stretch_pct;     /* share of output currently being stretched  */
	unsigned tsm_jumps;    /* TSM jumps made since audio_init()          */
} audio_stats;

void audio_get_stats(audio_stats *out);

/* Log the same numbers. Called once a second; it decides itself how often to
 * write a line. */
void audio_log_stats(void);

void audio_set_enabled(bool on);
bool audio_enabled(void);

/* Number of frames the sound ring is behind, for the HUD. */
unsigned audio_queue_ms(void);

/* The drift-correction step currently in force, as a float multiplier
 * (1.0 = no correction). Does not advance any state. For the log. */
float audio_rate_current(void);

#ifdef __cplusplus
}
#endif
