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
 * the FIFO push. Safe once audio_init() has run.
 *
 * The resampler only corrects the slow drift between the emulator's
 * production rate and the CSND playback rate. Larger shortfalls are handled
 * by the TSM, which repeats matched audio segments to keep the pitch while
 * making up time — no interpolation, so no quality loss. See
 * include/audio_resample.h and include/audio_tsm.h. */
void audio_write_frames(const int16_t *stereo, unsigned frames);

/* Reset the resampler and TSM state. Called on ROM load and core reset, so
 * a new game does not carry a fractional position or stretch history from
 * the previous one. */
void audio_resampler_reset(void);

/* Submit the next block if it is due.
 *
 * A CSND channel plays one buffer and then stops, so the blocks have to be
 * handed over slightly before the previous one ends; doing that only once
 * per emulated frame is not precise enough and leaves a gap. The frame loop
 * calls audio_next_deadline() to find out whether it is worth waking up
 * before the next frame is due, and calls this when it does. */
void audio_pump(void);

/* When the next block should be submitted, in ARM11 ticks (svcGetSystemTick
 * units), or 0 when there is nothing to do before the next frame arrives.
 * A value in the past means "now". */
uint64_t audio_next_deadline(void);

/* What the block scheduler has been doing. Read by the once-a-second log line
 * and by tools/host/audiotest.c, which is the only place these numbers can be
 * checked without a console. Times are microseconds, or -1 when not measured. */
typedef struct
{
	unsigned blocks;      /* blocks submitted since audio_init()          */
	unsigned ear_pairs;   /* blocks submitted as a stereo pair            */
	unsigned underruns;   /* deadlines that arrived with nothing queued   */
	unsigned resyncs;     /* stream dropped and restarted                 */
	unsigned dropped;     /* samples discarded because the FIFO was full  */
	unsigned late_blocks; /* blocks whose deadline had already passed     */
	unsigned holes;       /* blocks that started after they were due, so  *
	                       * the one before had run out: silence          */
	int hole_ms;          /* total silence those holes left, in ms        */
	int worst_hole_ms;    /* the worst single one                         */
	int overlap_us;       /* mean amount a block starts early, in us - the *
	                       * two blocks play on top of each other for that *
	                       * long, which is a comb filter at the block    *
	                       * rate, so it is worth keeping small           */
	int margin_us;        /* submit margin currently in use               */
	int cmd_us;           /* part of it that is the csndPlaySound() call  */
	int track_us;         /* part of it that is tracked scheduling slack  */
	int worst_late_us;    /* worst lateness seen since audio_init()       */
	unsigned queue_ms;    /* audio buffered ahead of the hardware         */
	float rate_meas;      /* measured production rate as a fraction of   *
	                       * GBABE_AUDIO_RATE (1.0 = keeping up)         */
	int fill_frames;      /* smoothed queue level, in frames              */
	int fill_target;      /* the level it is being held at, in frames     */
	float stretch_pct;    /* share of output currently being stretched    */
	unsigned tsm_jumps;   /* TSM jumps made since audio_init()            */
} audio_stats;

void audio_get_stats(audio_stats *out);

/* Log the same numbers. Called once a second; it decides itself how often to
 * write a line. */
void audio_log_stats(void);

void audio_set_enabled(bool on);
bool audio_enabled(void);

/* Number of frames the sound FIFO is behind, for the HUD. */
unsigned audio_queue_ms(void);

/* The drift-correction step currently in force, as a float multiplier
 * (1.0 = no correction). Does not advance any state. For the log. */
float audio_rate_current(void);

#ifdef __cplusplus
}
#endif
