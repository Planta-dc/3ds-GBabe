/**
 * Sound: the emulated APU feeds the 3DS audio hardware.
 *
 * Two backends, in priority order:
 *
 *   1. NDSP (the DSP). The primary path. The DSP plays a queue of small wave
 *      buffers and reports exactly how far it has played
 *      (ndspChnGetSamplePos), so "queued" is a measured number, not a guess.
 *      There is no clock to drift, which is what lets the buffer queue be held
 *      at its target without the DMG stream silently running dry - the defect
 *      the CSND-only build had. The DSP also does the final resampling
 *      (NDSP_INTERP_POLYPHASE), so the CPU cubic resampler below only has to
 *      correct the slow drift between the emulator's production rate and the
 *      hardware's, which is almost always its fast-copy path. NDSP needs the
 *      DSP firmware at sdmc:/3ds/dspfirm.cdc.
 *
 *   2. CSND. The no-firmware fallback, used only when NDSP cannot start. CSND
 *      plays mono channels from memory and does not report a playback
 *      position, so the position is reckoned from the clock (the same
 *      estimate BreadBox uses for its no-firmware path). That estimate drifts,
 *      which is exactly why the stream can run dry on DMG here; the NDSP path
 *      above is the fix. Kept so a console without the firmware file still
 *      produces sound.
 *
 * Both backends share the same upstream pipeline, ported from BreadBox:
 *
 *   emulator: 548 stereo samples per emulated frame at 32768 Hz
 *        -> drift-correction resampler (±0.5%, integer Hermite cubic)
 *        -> pitch-preserving time stretch (TSM, when emulation is slow)
 *        -> the backend (NDSP wave buffers, or CSND rings)
 *
 * The resampler only corrects the slow drift between the emulator's
 * production rate and the playback rate (±0.5%), so it is almost always in
 * its fast-copy path - no interpolation, no quality loss. When the emulator
 * falls behind by more than that, the TSM repeats matched audio segments to
 * make up the time without changing pitch, which is fundamentally different
 * from resampling to stretch (that lowers the pitch and degrades the signal).
 *
 * The NDSP path uses a ring of fixed wave buffers. The DSP plays each one
 * start to finish and marks it done; audio is only written into buffers the
 * DSP has finished, so the CPU and DSP never touch the same memory at the
 * same time. There are no block boundaries in the CSND sense, so there is no
 * overlap comb filter and no per-block restart click.
 *
 * MIT licensed (the NDSP/CSND backend structure follows BreadBox's
 * platform/3ds/audio.c, GPL-2.0-or-later, adapted to this front-end).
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

/* ---- NDSP backend (primary) -------------------------------------------- */
/* A ring of wave buffers. Each is BUF_FRAMES stereo frames; NBUF of them
 * give ~186 ms in total. The DSP plays them FIFO and marks each done. */
#define NBUF           16
#define BUF_FRAMES     512            /* 11.6 ms each, 186 ms in total    */
/* The level the control law holds the queue at, in frames (~70 ms). */
#define TARGET_QUEUE   3072u

/* ---- CSND backend (fallback) ------------------------------------------- */
/* Ring buffer per channel, in frames. ~186 ms of slack at 32768 Hz. A power
 * of two so it wraps with a mask and can be copied in at most two runs. */
#define RING           8192u
/* Cushion: when the stream starts (or resyncs after an underrun), begin
 * writing this far ahead of the play position so the first frames do not run
 * dry before the emulator has caught up. */
#define START_CUSHION  512u
/* A ring write is rejected as "far ahead" if it would leave less than this
 * many frames between the write position and the play position. */
#define RING_SAFETY    256u
/* A write that finds the play position already at or past the write position
 * (within this margin) is an underrun: the stream has run dry. */
#define DRY_MARGIN     64u

/* ------------------------------------------------------------------------- */
/* Shared state (both backends)                                             */
/* ------------------------------------------------------------------------- */

/* Resampler and TSM state (ported from BreadBox). */
static audio_resampler rs;
static audio_tsm tsm;
static u64 last_write_tick;

/* Smoothed queue level, in frames. File scope so the log can print it. */
static double avg_queue;
static float peak_stretch;   /* highest stretch share seen this session */

/* Which backend is live, and whether the sound path is running at all. */
static bool use_csnd;        /* true = CSND fallback, false = NDSP       */
static bool active;
static bool enabled = true;
static bool stream_dropped;  /* the CSND underrun path flagged a resync  */

/* Counters. Cumulative, so a report says what happened over the session. */
static unsigned stat_submits;
static unsigned stat_underruns;
static unsigned stat_resyncs;
static unsigned stat_dropped;

/* The CSND fallback backend is defined further down. The shared queue and
 * submit dispatch call into it when that backend is live, so it is
 * forward-declared here to keep the section order independent. */
static unsigned write_pos;
static u64 csnd_played(void);
static void csnd_submit(const int16_t *stereo, unsigned n);

/* ------------------------------------------------------------------------- */
/* NDSP backend (the DSP)                                                  */
/* ------------------------------------------------------------------------- */

static int16_t *bufmem;              /* NBUF * BUF_FRAMES stereo frames      */
static ndspWaveBuf wb[NBUF];
static int cur;                      /* buffer being filled                  */
static unsigned cur_fill;            /* frames written into it so far        */

/* A buffer the DSP may reuse: never started, or finished playing. */
static bool buf_free(int i)
{
	return wb[i].status == NDSP_WBUF_FREE || wb[i].status == NDSP_WBUF_DONE;
}

/* Frames queued for the DSP and not yet played: the buffers marked QUEUED or
 * PLAYING, minus the exact position the DSP reports. This is the measured
 * queue level - the NDSP path has no clock to drift. */
static unsigned queued_frames(void)
{
	if (use_csnd)
	{
		const u64 played = csnd_played();
		return (write_pos > played) ? (unsigned)(write_pos - played) : 0;
	}

	unsigned q = 0;
	for (int i = 0; i < NBUF; i++)
		if (wb[i].status == NDSP_WBUF_QUEUED ||
		    wb[i].status == NDSP_WBUF_PLAYING)
			q += BUF_FRAMES;

	const unsigned played = ndspChnIsPlaying(0) ?
		(unsigned)ndspChnGetSamplePos(0) : 0;
	return q > played ? q - played : 0;
}

/* Append `n` stereo frames to the current buffer, submitting buffers as they
 * fill up. A buffer with no free slot is a backlog: drop the newest samples
 * rather than overwrite what the DSP has not played yet. */
static void submit(const int16_t *stereo, unsigned n)
{
	if (use_csnd)
	{
		csnd_submit(stereo, n);
		return;
	}

	for (unsigned at = 0; at < n; )
	{
		if (!cur_fill && !buf_free(cur))
		{
			stat_dropped += n - at;
			return;
		}

		unsigned count = BUF_FRAMES - cur_fill;
		if (count > n - at)
			count = n - at;

		memcpy((int16_t *)wb[cur].data_pcm16 + cur_fill * 2,
		       stereo + at * 2, count * 2 * sizeof(int16_t));
		cur_fill += count;
		at += count;

		if (cur_fill == BUF_FRAMES)
		{
			/* The DSP reads the buffer from memory; flush it so the
			 * service sees the writes. */
			DSP_FlushDataCache(wb[cur].data_pcm16, BUF_FRAMES * 4);
			ndspChnWaveBufAdd(0, &wb[cur]);
			stat_submits++;
			cur = (cur + 1) % NBUF;
			cur_fill = 0;
		}
	}
}

/* Open the DSP channel and queue a cushion of silence so the first frames do
 * not underrun before the emulator has caught up. */
static bool ndsp_start(double sample_rate)
{
	bufmem = linearAlloc(NBUF * BUF_FRAMES * 4);
	if (!bufmem)
		return false;
	memset(bufmem, 0, NBUF * BUF_FRAMES * 4);

	ndspSetOutputMode(NDSP_OUTPUT_STEREO);
	ndspChnReset(0);
	/* Polyphase is the DSP's best resampler (the core's 32768 Hz -> its
	 * output rate). */
	ndspChnSetInterp(0, NDSP_INTERP_POLYPHASE);
	ndspChnSetRate(0, (float)sample_rate);
	ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);

	float mix[12] = { 1.0f, 1.0f };
	ndspChnSetMix(0, mix);

	memset(wb, 0, sizeof(wb));
	for (int i = 0; i < NBUF; i++)
	{
		wb[i].data_pcm16 = (int16_t *)bufmem + i * BUF_FRAMES * 2;
		wb[i].nsamples = BUF_FRAMES;
	}

	cur = 0;
	cur_fill = 0;

	/* Start with a cushion of silence, like the frame path's target. */
	for (int i = 0; i < (int)(TARGET_QUEUE / BUF_FRAMES); i++)
	{
		DSP_FlushDataCache(wb[i].data_pcm16, BUF_FRAMES * 4);
		ndspChnWaveBufAdd(0, &wb[i]);
		stat_submits++;
	}
	cur = (int)(TARGET_QUEUE / BUF_FRAMES);
	return true;
}

static void ndsp_stop(void)
{
	ndspChnWaveBufClear(0);
	if (bufmem)
	{
		linearFree(bufmem);
		bufmem = NULL;
	}
}

/* ------------------------------------------------------------------------- */
/* CSND backend (no-firmware fallback)                                      */
/* ------------------------------------------------------------------------- */

/* One linear (DSP-visible) ring per ear. In mono mode only ring_l is
 * allocated and used. */
static int16_t *ring_l, *ring_r;

/* The stream: how many frames have been written, when frame 0 played, and
 * where the clock stood when the stream was paused (0 = running). */
static unsigned write_pos;
static u64 csnd_t0;
static u64 pause_t;
static int chn_l, chn_r;
static bool stereo = true;
static bool csnd_ok;

/* Frames that should have played by now, reckoned from the clock. The clock
 * stands still while the stream is paused. CSND reports no position, so this
 * estimate is the only option - and it drifts, which is the fallback's known
 * weakness. */
static u64 csnd_played(void)
{
	u64 t = pause_t ? pause_t : svcGetSystemTick();
	return (u64)((double)(t - csnd_t0) * (double)OUT_RATE /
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
static void csnd_submit(const int16_t *stereo, unsigned n)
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
		 * newest samples rather than overwrite the backlog. */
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
			/* One channel: average the ears. */
			ring_l[at] = (int16_t)(((int)stereo[i * 2] +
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
	 * steers it to the correct ear. */
	u32 timer = CSND_TIMER(OUT_RATE);
	if (timer < 0x0042) timer = 0x0042;
	else if (timer > 0xFFFF) timer = 0xFFFF;

	/* SOUND_REPEAT: the channel plays the ring start to finish and wraps
	 * back to the start, so there is no block boundary and no restart.
	 * Set up the channel registers and the loop block directly (the same
	 * CSND_SetChnRegs + CSND_SetBlock pair BreadBox uses). */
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
	use_csnd = false;
	active = false;
	stereo = true;
	stream_dropped = false;
	write_pos = 0;
	csnd_t0 = pause_t = 0;
	ring_l = ring_r = NULL;
	bufmem = NULL;
	cur = 0;
	cur_fill = 0;

	memset(&rs, 0, sizeof(rs));
	audio_tsm_reset(&tsm);
	last_write_tick = 0;
	avg_queue = TARGET_QUEUE;
	peak_stretch = 0.0f;

	stat_submits = stat_underruns = stat_resyncs = stat_dropped = 0;

	/* Sound is a nice-to-have: if neither backend will start, keep
	 * emulating. */

	/* 1. NDSP (the DSP): the primary path. It reports the exact playback
	 *    position, so the queue holds without drift - the DMG fix. Needs
	 *    the DSP firmware at sdmc:/3ds/dspfirm.cdc. */
	if (R_SUCCEEDED(ndspInit()))
	{
		if (ndsp_start((double)OUT_RATE))
		{
			use_csnd = false;
			active = true;
			log_line("audio: %u Hz, NDSP (DSP), %d buffers x %d frames",
				 OUT_RATE, NBUF, BUF_FRAMES);
			return true;
		}
		ndspExit();
	}

	/* 2. CSND: the no-firmware fallback. The clock-estimate position
	 *    drifts, so the DMG stream can run dry here; the NDSP path above
	 *    is the fix. Kept so a console without the firmware still sounds. */
	log_line("audio: ndspInit failed, falling back to CSND");

	Result rc = csndInit();
	if (R_FAILED(rc))
	{
		log_line("audio: csndInit failed (0x%08lX), running silent",
			 (unsigned long)rc);
		return false;
	}

	/* Stereo needs two channels. If the service will not give us two, or if
	 * mono mode is requested for performance, fall back to one channel and
	 * mix down to mono. */
	bool want_stereo = !g_cfg.audio_mono;
	const unsigned avail = __builtin_popcount(csndChannels);
	stereo = want_stereo && avail >= 2;

	csnd_ok = csnd_start();
	if (!csnd_ok)
	{
		log_line("audio: CSND ring setup failed, running silent");
		csndExit();
		return false;
	}

	use_csnd = true;
	active = true;
	log_line("audio: %u Hz, %s, channels %d/%d, ring %u frames",
		 OUT_RATE, stereo ? "stereo" : "mono (not enough channels)",
		 chn_l, stereo ? chn_r : -1, RING);
	return true;
}

void audio_exit(void)
{
	if (!active)
		return;

	if (use_csnd)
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
	else
	{
		ndsp_stop();
		ndspExit();
	}

	active = false;
}

void audio_resampler_reset(void)
{
	memset(&rs, 0, sizeof(rs));
	audio_tsm_reset(&tsm);
	last_write_tick = 0;
	avg_queue = TARGET_QUEUE;
	peak_stretch = 0.0f;

	if (!active)
		return;

	if (use_csnd)
	{
		/* Reset the ring: refill with silence and restart the channels. */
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
	else
	{
		/* Clear the DSP queue and mark every wave buffer free, so a new
		 * game does not carry stale buffers or a stale fill position. The
		 * stub's queue may have been wiped independently of the wb statuses,
		 * so free them all here rather than relying on the queue contents. */
		ndspChnWaveBufClear(0);
		for (int i = 0; i < NBUF; i++)
			wb[i].status = NDSP_WBUF_FREE;
		memset(bufmem, 0, NBUF * BUF_FRAMES * 4);
		cur = 0;
		cur_fill = 0;
		for (int i = 0; i < (int)(TARGET_QUEUE / BUF_FRAMES); i++)
		{
			DSP_FlushDataCache(wb[i].data_pcm16, BUF_FRAMES * 4);
			ndspChnWaveBufAdd(0, &wb[i]);
		}
		cur = (int)(TARGET_QUEUE / BUF_FRAMES);
	}
}

void audio_set_enabled(bool on)
{
	enabled = on;

	if (!active)
		return;

	if (use_csnd)
	{
		if (!on)
		{
			/* Pause: stop the channels and make the clock stand still. */
			if (!pause_t)
				pause_t = svcGetSystemTick();
			CSND_SetPlayState(chn_l, 0);
			if (stereo)
				CSND_SetPlayState(chn_r, 0);
			csndExecCmds(true);
		}
		else if (pause_t)
		{
			csnd_t0 += svcGetSystemTick() - pause_t;
			pause_t = 0;
			CSND_SetPlayState(chn_l, 1);
			if (stereo)
				CSND_SetPlayState(chn_r, 1);
			csndExecCmds(true);
		}
	}
	else
	{
		/* The DSP pauses in place; its reported position stands still. */
		ndspChnSetPaused(0, !on);
	}
}

bool audio_enabled(void)
{
	return enabled;
}

unsigned audio_queue_ms(void)
{
	if (!active)
		return 0;

	const unsigned q = queued_frames();
	return (q * 1000u) / OUT_RATE;
}

/* The full audio pipeline: drift-correction resampler, pitch-preserving TSM,
 * then the backend submit. Ported from BreadBox's audio_write().
 *
 * The resampler only corrects ±0.5% drift. When the emulator falls behind by
 * more than that, the TSM repeats matched audio segments to make up the time
 * without changing pitch. At full speed, the resampler is in its fast-copy
 * path (no interpolation) and the TSM passes audio through unchanged. */
void audio_write_frames(const int16_t *stereo, unsigned frames)
{
	if (!enabled || !active || stereo == NULL || frames == 0)
		return;

	static int16_t out[AUDIO_OUT * 2];
	static int16_t stretched[AUDIO_OUT * 2];

	const u64 now = svcGetSystemTick();
	float seconds = (last_write_tick != 0) ?
		(float)(now - last_write_tick) / (float)SYSCLOCK_ARM11 : 0;
	last_write_tick = now;

	/* The DSP running dry is an underrun: with no buffer playing, the
	 * hardware has nothing to play. (CSND counts its own underruns in
	 * csnd_submit when the ring runs dry.) */
	if (!use_csnd && !ndspChnIsPlaying(0))
		stat_underruns++;

	/* Smoothed queue level, for the control law. */
	const unsigned q = queued_frames();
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
	if (rs.slow > 0)
	{
		audio_tsm_speed(&tsm, (int)((1.0f - rs.slow) * step * 65536.0f + 0.5f));
		rs.pos = (float)(int)(rs.pos + 0.5f);
		step = 1.0f;
	}
	else
	{
		audio_tsm_speed(&tsm, 65536);   /* plays out what it holds, then idles */
	}

	/* The core may deliver a large batch after a worker sync; resample it in
	 * chunks. Always feed the TSM buffer (even at full speed) so it has
	 * history to jump back to when stretching starts. At unity speed the
	 * TSM passes audio through unchanged but keeps its buffer filled. */
	for (unsigned at = 0; at < frames; )
	{
		unsigned count = frames - at;
		if (count > AUDIO_CHUNK)
			count = AUDIO_CHUNK;

		size_t nout = audio_resample(&rs, stereo + at * 2, count, step, out);

		for (size_t k = 0; k < nout; k += AUDIO_CHUNK)
		{
			size_t m = nout - k < AUDIO_CHUNK ? nout - k : AUDIO_CHUNK;
			audio_tsm_put(&tsm, out + k * 2, m);
			size_t got;
			while ((got = audio_tsm_get(&tsm, stretched, AUDIO_OUT)) > 0)
				submit(stretched, (unsigned)got);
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
/* Host-only diagnostic: copy `frames` stereo frames of what the hardware is
 * actually playing right now. NDSP reads the DSP's current buffer; CSND reads
 * the ring at the play position. NOT part of the 3DS build. */
void audio_debug_ring(int16_t *out, unsigned frames)
{
	if (!active)
		return;

	if (!use_csnd)
	{
		g_host_ndsp_read(out, frames);
		return;
	}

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

	if (!active)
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

	log_line("audio: %s, %u submits, underruns %u, resyncs %u, dropped %u, "
		 "queue %u ms, level %d/%d, produced %.3f, stretch %.1f%%, "
		 "tsm %u, rate %.3f",
		 use_csnd ? "CSND" : "NDSP",
		 st.submits, st.underruns, st.resyncs, st.dropped,
		 st.queue_ms, st.fill_frames, st.fill_target,
		 st.rate_meas, st.stretch_pct, st.tsm_jumps,
		 step);
}
