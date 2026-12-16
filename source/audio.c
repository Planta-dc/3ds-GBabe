/**
 * Sound: the emulated APU feeds the 3DS CSND service.
 *
 * Why CSND and not NDSP? NDSP on an Old 3DS needs the DSP firmware dumped to
 * sdmc:/3ds/dspfirm.cdc. CSND needs no such file, which matters a lot on the
 * console this port targets. The trade-off is that feeding the hardware is our
 * job, and this file exists mostly to do that properly:
 *
 *   emulator: 548 stereo samples per emulated frame at 32768 Hz
 *        -> drift-correction resampler (±0.5%, integer Hermite cubic)
 *        -> pitch-preserving time stretch (TSM, when emulation is slow)
 *        -> CSND ring buffers (two looping mono channels)
 *
 * The resampler and TSM are ported from BreadBox. The resampler only corrects
 * the slow drift between the emulator's production rate and the CSND playback
 * rate (±0.5%), so it is almost always in its fast-copy path — no
 * interpolation, no quality loss. When the emulator falls behind by more than
 * that, the TSM repeats matched audio segments to make up the time without
 * changing pitch. This is fundamentally different from resampling the audio
 * to stretch it, which lowers the pitch and degrades the signal.
 *
 * The CSND output is a pair of looping ring buffers, one mono channel per
 * ear, set up once with SOUND_REPEAT. The DSP plays each ring start to finish
 * and wraps back to the start; audio is written into the ring ahead of the
 * play position. There are no block boundaries, so there is no overlap comb
 * filter (the mixing that happens when a new block is submitted before the
 * old one ends, at the block rate) and no per-block restart click. This is
 * the same model BreadBox uses for its no-firmware CSND path.
 *
 * A CSND channel is mono. Its 32-bit volume word holds a left and a right
 * volume for the *same* sample, so a stereo stream needs two channels, one
 * per ear, panned left and right. Feeding interleaved L,R data to one channel
 * does not play stereo: the interleaved samples are played as a mono stream,
 * i.e. at twice the pitch, in half the time.
 *
 * The write position is reckoned from the clock, so "queued" is frames written
 * minus frames that should have played by now. If the emulator falls behind
 * and the play position catches up to the write position, the stream has run
 * dry: it is resynchronised (the write position jumps ahead of the player) and
 * counted. If the emulator gets far ahead and the ring fills up ahead of the
 * player, the newest samples are dropped rather than overwriting the backlog,
 * which is also counted — those two counters are the ones to read when the
 * sound stutters or tears.
 *
 * MIT licensed.
 */
#include "audio.h"

#include <3ds.h>

#include <stdlib.h>
#include <string.h>

#include <3ds/allocator/linear.h>

#include "gb3ds.h"
#include "log.h"
#include "audio_resample.h"
#include "audio_tsm.h"

/* CSND wants the sample rate as an integer and resamples on its own.
 * Gambatte delivers 32768 Hz, which is what the channels are opened at. */
#define OUT_RATE        GBABE_AUDIO_RATE
/* The CSND sample-timer clock. The 16-bit timer that sets the playback rate
 * is a divider on this clock, so a requested rate rarely divides exactly and
 * the channel plays at CSND_CLOCK / timer, not at the requested rate. The
 * play position is reckoned from the clock (see csnd_played), so it must use
 * the rate the hardware actually plays at, or the write position drifts out
 * of step with the real play position and the ring silently runs dry. */
#define CSND_CLOCK      67027964.0
/* Ring buffer per channel, in frames. ~186 ms of slack at 32768 Hz. A power
 * of two so it wraps with a mask and can be copied in at most two runs. */
#define RING            8192u
/* The level the control law holds the queue at, in frames (~70 ms). */
#define TARGET_QUEUE    3072u
/* Cushion: when the stream starts (or resyncs after an underrun), begin
 * writing this far ahead of the play position so the first frames do not run
 * dry before the emulator has caught up. */
#define START_CUSHION   512u
/* A ring write is rejected as "far ahead" if it would leave less than this
 * many frames between the write position and the play position. */
#define RING_SAFETY     256u
/* A write that finds the play position already at or past the write position
 * (within this margin) is an underrun: the stream has run dry. */
#define DRY_MARGIN      64u

/* One linear (DSP-visible) ring per ear. In mono mode only ring_l is
 * allocated and used. */
static s16 *ring_l, *ring_r;

/* The stream: how many frames have been written, when frame 0 played, and
 * where the clock stood when the stream was paused (0 = running). */
static unsigned write_pos;
static u64 csnd_t0;
static u64 pause_t;
static double csnd_rate;      /* the rate a channel really plays at, Hz */
static int chn_l, chn_r;
static bool stereo = true;
static bool csnd_ok;
static bool enabled = true;
static bool stream_dropped;   /* the underrun path flagged a resync */

/* Resampler and TSM state (ported from BreadBox). */
static audio_resampler rs;
static audio_tsm tsm;
static u64 last_write_tick;

/* Smoothed queue level, in frames. File scope so the log can print it. */
static double avg_queue;
static float peak_stretch;   /* highest stretch share seen this session */

/* Counters. Cumulative, so a report says what happened over the session. */
static unsigned stat_submits;
static unsigned stat_underruns;
static unsigned stat_resyncs;
static unsigned stat_dropped;

/* ------------------------------------------------------------------------- */
/* CSND ring                                                                 */
/* ------------------------------------------------------------------------- */

/* The rate a channel really plays at for a requested rate. The CSND sample
 * timer is a 16-bit divider on CSND_CLOCK, so the hardware plays at
 * CSND_CLOCK / timer, which is not the requested rate unless it divides
 * exactly. The play position is reckoned from the clock, so it must use this
 * real rate, not the requested one: using the requested rate lets the write
 * position drift out of step with the real play position, and the ring runs
 * dry silently (the estimate still thinks there is queue, so no underrun is
 * counted) - the audio mutes after a while. */
static double csnd_real_rate(u32 rate)
{
	u32 timer = CSND_TIMER(rate);
	if (timer < 0x0042) timer = 0x0042;
	else if (timer > 0xFFFF) timer = 0xFFFF;
	return CSND_CLOCK / (double)timer;
}

/* Frames that should have played by now, reckoned from the clock. The clock
 * stands still while the stream is paused. */
static u64 csnd_played(void)
{
	u64 t = pause_t ? pause_t : svcGetSystemTick();
	return (u64)((double)(t - csnd_t0) * csnd_rate /
		     (double)SYSCLOCK_ARM11);
}

/* Take the highest available channel the service has given us. High numbers are
 * the least likely to be in use by anything else. Consumes the bit. */
static int pick_channel(void)
{
	for (int ch = CSND_NUM_CHANNELS - 1; ch >= 0; ch--)
		if (csndChannels & BIT(ch))
		{
			csndChannels &= ~BIT(ch);
			return ch;
		}
	return -1;
}

/* Write `n` stereo frames into the rings ahead of the play position. */
static void csnd_submit(const s16 *stereo, unsigned n)
{
	if (!csnd_ok || n == 0)
		return;

	const u64 played = csnd_played();

	if (write_pos < played + DRY_MARGIN)
	{
		/* The play position has caught up to (or passed) the write
		 * position: the stream ran dry. Nothing can be done about the
		 * hole, so restart cleanly from a cushion ahead of the player
		 * rather than limping. */
		stat_underruns++;
		stream_dropped = true;
		write_pos = (unsigned)(played + START_CUSHION);
	}

	if ((u64)write_pos + n > played + RING - RING_SAFETY)
	{
		/* Far ahead: the ring is full ahead of the player. Drop the
		 * newest samples rather than overwrite the backlog: the stream
		 * stays contiguous, which is what the ear notices. */
		stat_dropped += n;
		return;
	}

	for (unsigned i = 0; i < n; i++)
	{
		const unsigned at = (write_pos + i) & (RING - 1);

		if (stereo)
		{
			ring_l[at] = stereo[i * 2];
			ring_r[at] = stereo[i * 2 + 1];
		}
		else
		{
			/* One channel: average the ears, which is what a mono
			 * speaker would do with them anyway. */
			ring_l[at] = (s16)(((int)stereo[i * 2] +
					  (int)stereo[i * 2 + 1]) / 2);
		}
	}

	/* Flush what was written (it may wrap around the end of the ring). */
	const unsigned a = write_pos & (RING - 1);
	const unsigned first = (n > RING - a) ? RING - a : n;
	CSND_FlushDataCache(ring_l + a, first * 2);
	if (stereo)
		CSND_FlushDataCache(ring_r + a, first * 2);
	if (n > first)
	{
		CSND_FlushDataCache(ring_l, (n - first) * 2);
		if (stereo)
			CSND_FlushDataCache(ring_r, (n - first) * 2);
	}

	write_pos += n;
	stat_submits++;
}

/* Open the two channels as looping rings and start them together. */
static bool csnd_start(void)
{
	chn_l = pick_channel();
	if (stereo)
		chn_r = pick_channel();
	else
		chn_r = -1;

	ring_l = linearAlloc(RING * 2);
	if (stereo)
		ring_r = linearAlloc(RING * 2);

	if (!ring_l || (stereo && !ring_r))
	{
		if (ring_l) linearFree(ring_l);
		if (ring_r) linearFree(ring_r);
		ring_l = ring_r = NULL;
		return false;
	}

	memset(ring_l, 0, RING * 2);
	if (stereo)
		memset(ring_r, 0, RING * 2);
	CSND_FlushDataCache(ring_l, RING * 2);
	if (stereo)
		CSND_FlushDataCache(ring_r, RING * 2);

	/* A CSND channel is mono but has separate left/right volumes, so pan
	 * steers it to the correct ear. Left channel to left speaker (-1.0),
	 * right to right (+1.0). 0.0 for both would mix both channels into
	 * both speakers. */
	u32 timer = CSND_TIMER(OUT_RATE);
	if (timer < 0x0042) timer = 0x0042;
	else if (timer > 0xFFFF) timer = 0xFFFF;

	/* SOUND_REPEAT: the channel plays the ring start to finish and wraps
	 * back to the start, so there is no block boundary and no restart.
	 * Set up the channel registers and the loop block directly (the same
	 * CSND_SetChnRegs + CSND_SetBlock pair BreadBox uses): SOUND_ENABLE in
	 * the flags starts playback, and CSND_SetBlock defines the loop block
	 * that makes SOUND_REPEAT wrap. csndPlaySound() does not set the block,
	 * so a loop set up through it alone does not wrap. */
	u32 flags_l = SOUND_ENABLE | SOUND_CHANNEL(chn_l) |
		      SOUND_REPEAT | SOUND_FORMAT_16BIT | (timer << 16);
	u32 phys_l = osConvertVirtToPhys(ring_l);
	u32 vol_l = CSND_VOL(1.0f, -1.0f);
	CSND_SetChnRegs(flags_l, phys_l, phys_l, RING * 2, vol_l, vol_l);
	CSND_SetBlock(chn_l, 1, phys_l, RING * 2);

	if (stereo)
	{
		u32 flags_r = SOUND_ENABLE | SOUND_CHANNEL(chn_r) |
			      SOUND_REPEAT | SOUND_FORMAT_16BIT | (timer << 16);
		u32 phys_r = osConvertVirtToPhys(ring_r);
		u32 vol_r = CSND_VOL(1.0f, 1.0f);
		CSND_SetChnRegs(flags_r, phys_r, phys_r, RING * 2, vol_r, vol_r);
		CSND_SetBlock(chn_r, 1, phys_r, RING * 2);
	}

	/* Both channels' registers are queued; submit them in one batch so the
	 * two ears start together. */
	if (R_FAILED(csndExecCmds(true)))
	{
		CSND_SetPlayState(chn_l, 0);
		if (stereo)
			CSND_SetPlayState(chn_r, 0);
		csndExecCmds(true);
		linearFree(ring_l);
		if (ring_r) linearFree(ring_r);
		ring_l = ring_r = NULL;
		return false;
	}

	csndExecCmds(true);
	csnd_rate = csnd_real_rate(OUT_RATE);
	csnd_t0 = svcGetSystemTick();
	pause_t = 0;
	write_pos = TARGET_QUEUE;   /* a cushion of silence ahead of the player */
	return true;
}

static void csnd_stop(void)
{
	if (!csnd_ok)
		return;

	CSND_SetPlayState(chn_l, 0);
	if (stereo)
		CSND_SetPlayState(chn_r, 0);
	csndExecCmds(true);
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

bool audio_init(void)
{
	csnd_ok = false;
	stereo = true;
	stream_dropped = false;
	write_pos = 0;
	csnd_t0 = pause_t = 0;
	ring_l = ring_r = NULL;

	memset(&rs, 0, sizeof(rs));
	audio_tsm_reset(&tsm);
	last_write_tick = 0;
	avg_queue = TARGET_QUEUE;
	peak_stretch = 0.0f;

	stat_submits = stat_underruns = stat_resyncs = stat_dropped = 0;

	/* Sound is a nice-to-have: if CSND will not start, keep emulating. */
	Result rc = csndInit();
	if (R_FAILED(rc))
	{
		log_line("audio: csndInit failed (0x%08lX), running silent",
			 (unsigned long)rc);
		return false;
	}

	/* Stereo needs two channels. If the service will not give us two, or if
	 * mono mode is requested for performance, fall back to one channel and
	 * mix down to mono: wrong stereo image, right pitch and right timing. */
	bool want_stereo = !g_cfg.audio_mono;

	/* Probe for two channels without consuming them permanently: count the
	 * available bits first. */
	const unsigned avail = __builtin_popcount(csndChannels);
	stereo = want_stereo && avail >= 2;

	csnd_ok = csnd_start();
	if (!csnd_ok)
	{
		log_line("audio: CSND ring setup failed, running silent");
		csndExit();
		return false;
	}

	log_line("audio: %u Hz, %s, channels %d/%d, ring %u frames",
		 OUT_RATE, stereo ? "stereo" : "mono (not enough channels)",
		 chn_l, stereo ? chn_r : -1, RING);
	return true;
}

void audio_exit(void)
{
	csnd_stop();

	if (csnd_ok)
	{
		csndExit();
		csnd_ok = false;
	}

	if (ring_l)
		linearFree(ring_l);
	if (ring_r)
		linearFree(ring_r);
	ring_l = ring_r = NULL;
}

void audio_resampler_reset(void)
{
	memset(&rs, 0, sizeof(rs));
	audio_tsm_reset(&tsm);
	last_write_tick = 0;

	/* Reset the ring: refill with silence and restart the channels, so a new
	 * game does not carry stale audio or a stale write position. */
	if (csnd_ok)
	{
		csnd_stop();
		memset(ring_l, 0, RING * 2);
		if (stereo)
			memset(ring_r, 0, RING * 2);
		CSND_FlushDataCache(ring_l, RING * 2);
		if (stereo)
			CSND_FlushDataCache(ring_r, RING * 2);

		u32 timer = CSND_TIMER(OUT_RATE);
		if (timer < 0x0042) timer = 0x0042;
		else if (timer > 0xFFFF) timer = 0xFFFF;

		u32 flags_l = SOUND_ENABLE | SOUND_CHANNEL(chn_l) |
			      SOUND_REPEAT | SOUND_FORMAT_16BIT | (timer << 16);
		u32 phys_l = osConvertVirtToPhys(ring_l);
		u32 vol_l = CSND_VOL(1.0f, -1.0f);
		CSND_SetChnRegs(flags_l, phys_l, phys_l, RING * 2, vol_l, vol_l);
		CSND_SetBlock(chn_l, 1, phys_l, RING * 2);
		if (stereo)
		{
			u32 flags_r = SOUND_ENABLE | SOUND_CHANNEL(chn_r) |
				      SOUND_REPEAT | SOUND_FORMAT_16BIT | (timer << 16);
			u32 phys_r = osConvertVirtToPhys(ring_r);
			u32 vol_r = CSND_VOL(1.0f, 1.0f);
			CSND_SetChnRegs(flags_r, phys_r, phys_r, RING * 2, vol_r, vol_r);
			CSND_SetBlock(chn_r, 1, phys_r, RING * 2);
		}
		csndExecCmds(true);
		csnd_t0 = svcGetSystemTick();
		pause_t = 0;
		write_pos = TARGET_QUEUE;
	}
	avg_queue = TARGET_QUEUE;
	peak_stretch = 0.0f;
}

void audio_set_enabled(bool on)
{
	enabled = on;

	if (!csnd_ok)
		return;

	if (!on)
	{
		/* Pause: stop the channels and make the clock stand still, so the
		 * play position does not advance while no audio is written. */
		if (!pause_t)
			pause_t = svcGetSystemTick();
		CSND_SetPlayState(chn_l, 0);
		if (stereo)
			CSND_SetPlayState(chn_r, 0);
		csndExecCmds(true);
	}
	else if (pause_t)
	{
		/* Resume: the clock stood still meanwhile, so advance the start
		 * time by the length of the pause and restart the channels. */
		csnd_t0 += svcGetSystemTick() - pause_t;
		pause_t = 0;
		CSND_SetPlayState(chn_l, 1);
		if (stereo)
			CSND_SetPlayState(chn_r, 1);
		csndExecCmds(true);
	}
}

bool audio_enabled(void)
{
	return enabled;
}

unsigned audio_queue_ms(void)
{
	if (!csnd_ok)
		return 0;

	const u64 played = csnd_played();
	const unsigned q = (write_pos > played) ? write_pos - (unsigned)played : 0;
	return (q * 1000u) / OUT_RATE;
}

/* The full audio pipeline: drift-correction resampler, pitch-preserving TSM,
 * then the ring write. Ported from BreadBox's audio_write().
 *
 * The resampler only corrects ±0.5% drift. When the emulator falls behind by
 * more than that, the TSM repeats matched audio segments to make up the time
 * without changing pitch. At full speed, the resampler is in its fast-copy
 * path (no interpolation) and the TSM passes audio through unchanged. */
void audio_write_frames(const int16_t *stereo, unsigned frames)
{
	if (!enabled || !csnd_ok || stereo == NULL || frames == 0)
		return;

	static int16_t out[AUDIO_OUT * 2];
	static int16_t stretched[AUDIO_OUT * 2];

	const u64 now = svcGetSystemTick();
	float seconds = (last_write_tick != 0) ?
		(float)(now - last_write_tick) / (float)SYSCLOCK_ARM11 : 0;
	last_write_tick = now;

	/* Smoothed queue level, for the control law. */
	const u64 played = csnd_played();
	const unsigned q = (write_pos > played) ? write_pos - (unsigned)played : 0;
	avg_queue += ((double)q - avg_queue) * 0.02;

	const float err = (float)((avg_queue - (double)TARGET_QUEUE) /
				      (double)TARGET_QUEUE);
	const float now_frac = (float)q / (float)TARGET_QUEUE;
	const int stretch_pct = enabled ? AUDIO_TSM_MAX : 0;

	float step = audio_resample_step(&rs, err, now_frac, stretch_pct,
					 frames, (float)OUT_RATE, seconds);

	if (rs.slow > peak_stretch)
		peak_stretch = rs.slow;

	/* While stretching, the TSM takes the stretch and the resampler only
	 * copies (its phase rounded once, < half a sample). */
	if (rs.slow > 0) {
		audio_tsm_speed(&tsm, (int)((1.0f - rs.slow) * step * 65536.0f + 0.5f));
		rs.pos = (float)(int)(rs.pos + 0.5f);
		step = 1.0f;
	} else {
		audio_tsm_speed(&tsm, 65536);   /* plays out what it holds, then idles */
	}

	/* The core may deliver a large batch after a worker sync; resample it in
	 * chunks. Always feed the TSM buffer (even at full speed) so it has
	 * history to jump back to when stretching starts. At unity speed the
	 * TSM passes audio through unchanged but keeps its buffer filled. */
	for (unsigned at = 0; at < frames; ) {
		unsigned count = frames - at;
		if (count > AUDIO_CHUNK) count = AUDIO_CHUNK;

		size_t nout = audio_resample(&rs, stereo + at * 2, count, step, out);

		for (size_t k = 0; k < nout; k += AUDIO_CHUNK) {
			size_t m = nout - k < AUDIO_CHUNK ? nout - k : AUDIO_CHUNK;
			audio_tsm_put(&tsm, out + k * 2, m);
			size_t got;
			while ((got = audio_tsm_get(&tsm, stretched, AUDIO_OUT)))
				csnd_submit(stretched, (unsigned)got);
		}
		at += count;
	}

	if (stream_dropped)
	{
		stat_resyncs++;
		stream_dropped = false;
	}
}

#ifdef GBABE_HOST_TESTS
/* Host-only diagnostic: copy `frames` stereo frames of the ring starting at
 * the play position - the audio the CSND is actually playing right now.
 * NOT part of the 3DS build. */
void audio_debug_ring(int16_t *out, unsigned frames)
{
	if (!csnd_ok)
		return;

	const unsigned played = (unsigned)csnd_played();
	const unsigned at = played & (RING - 1);

	for (unsigned i = 0; i < frames; i++)
	{
		const unsigned p = (at + i) & (RING - 1);
		out[i * 2]     = ring_l[p];
		out[i * 2 + 1] = ring_r[p];
	}
}
#endif

float audio_rate_current(void)
{
	/* The drift-correction step is 1.0 + err * 0.005. The resampler's slow
	 * fraction tells us whether stretching is active, and the step itself is
	 * always within 0.5% of 1.0. For the log, report 1.0 when not stretching
	 * and the effective rate when stretching. */
	if (rs.slow > 0)
		return (float)(1.0f - rs.slow);
	return 1.0f;
}

void audio_get_stats(audio_stats *out)
{
	if (out == NULL)
		return;

	out->submits = stat_submits;
	out->underruns = stat_underruns;
	out->resyncs = stat_resyncs;
	out->dropped = stat_dropped;
	out->queue_ms = audio_queue_ms();
	out->rate_meas = (rs.window_seconds > 0.001f) ?
		(float)rs.window_frames / ((float)OUT_RATE * rs.window_seconds) : 1.0f;
	out->fill_frames = (int)avg_queue;
	out->fill_target = (int)TARGET_QUEUE;
	out->stretch_pct = peak_stretch * 100.0f;
	out->tsm_jumps = (unsigned)tsm.jumps;
}

/* Logged every few seconds rather than every second: it is diagnostic, and it
 * is the only way to see on a console whether the sound path is keeping up. */
void audio_log_stats(void)
{
	static u64 last_log;
	static unsigned last_submits, last_underruns, last_resyncs, last_dropped;

	if (!csnd_ok)
		return;

	const u64 now = svcGetSystemTick();
	if (last_log != 0 && now - last_log < SYSCLOCK_ARM11 * 5)
		return;
	if (last_log != 0 && stat_submits == last_submits &&
	    stat_underruns == last_underruns && stat_resyncs == last_resyncs &&
	    stat_dropped == last_dropped)
		return; /* nothing happened */

	last_log = now;
	last_submits = stat_submits;
	last_underruns = stat_underruns;
	last_resyncs = stat_resyncs;
	last_dropped = stat_dropped;

	audio_stats st;
	audio_get_stats(&st);

	const float step = audio_rate_current();

	log_line("audio: %u submits, underruns %u, resyncs %u, dropped %u, "
		 "queue %u ms, level %d/%d, produced %.3f, stretch %.1f%%, "
		 "tsm %u, rate %.3f",
		 st.submits, st.underruns, st.resyncs, st.dropped,
		 st.queue_ms, st.fill_frames, st.fill_target,
		 st.rate_meas, st.stretch_pct, st.tsm_jumps,
		 step);
}
