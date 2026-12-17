/**
 * Does the sound survive a console that is not quite full speed?
 *
 * audio.c now runs a two-stage pipeline: a drift-correction resampler (±0.5%)
 * for fine pitch matching, and a pitch-preserving TSM (time-stretch) for the
 * larger rate differences the emulator produces when the console is slow.
 * The old single cubic resampler could stretch by 20% but smeared the audio;
 * the TSM repeats matched segments instead, which is transparent.
 *
 * This measures the real audio.c + audio_resample.c + audio_tsm.c at a chosen
 * console speed, exactly as emu_gambatte.cpp drives them (17 runFor() chunks
 * per frame, audio_write_frames() after each chunk). What matters is that the
 * TSM engages when the console is slow and the stream stays continuous - no
 * underruns from the resampler clamp, no wobble.
 *
 *   make audiospeed                     # 100 %, 97 %, 95 %, 105 %
 *   ./gbabe-audiospeed 0.95 6           # 95 %, 6 seconds
 *
 * MIT licensed.
 */
#include <3ds.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "audio.h"

#define FULL_FPS     59.7275
#define NOMINAL_RATE 32768.0
/* 35112 stereo samples a frame from the core, 2064 per runFor() call. */
#define IN_PER_FRAME (NOMINAL_RATE / FULL_FPS)
#define CHUNK_FRAMES 33        /* 2064 / 64, rounded up: the decimator's output */
#define TICKS_TO_NS(t) ((s64)((u64)(t) * 1000000000ull / SYSCLOCK_ARM11))

static s16 in[CHUNK_FRAMES * 2];

/* Fractional input frames owed to the emulator, carried across frames so the
 * long-run rate is 548.625 and not 548 or 549. */
static double owed_in;

static int feed_frame(double speed, unsigned *pushed_in, unsigned *pushed_out,
		      unsigned *queue_min, unsigned *queue_max)
{
	owed_in += IN_PER_FRAME;
	unsigned want = (unsigned)owed_in;
	owed_in -= want;

	unsigned done = 0;
	while (done < want)
	{
		unsigned n = want - done;
		if (n > CHUNK_FRAMES)
			n = CHUNK_FRAMES;

		/* The full pipeline: drift correction + TSM + ring write, all
		 * inside audio_write_frames(). Same order as emu_gambatte.cpp. */
		audio_write_frames(in, n);

		*pushed_in += n;
		done += n;

		const unsigned q = audio_queue_ms();
		if (q < *queue_min)
			*queue_min = q;
		if (q > *queue_max)
			*queue_max = q;
	}

	(void)speed;
	return 0;
}

static int run(double speed, int seconds)
{
	g_host_ndsp_reset();
	audio_resampler_reset();
	owed_in = 0.0;

	static s16 wave;
	for (unsigned i = 0; i < sizeof in / sizeof in[0]; i += 2)
	{
		wave = (s16)(((i / 2) / 16 & 1) ? 4000 : -4000);
		in[i] = wave;
		in[i + 1] = wave;
	}

	if (!audio_init())
	{
		printf("audiospeed: audio_init() failed - is GBABE_HOST_AUDIO=1 "
		       "set?\n");
		return 2;
	}

	const u64 frame_ticks = (u64)(SYSCLOCK_ARM11 / (FULL_FPS * speed));
	const unsigned frames = (unsigned)(FULL_FPS * speed * (double)seconds);

	unsigned pushed_in = 0, pushed_out = 0;
	unsigned queue_min = 1000, queue_max = 0;
	unsigned ss_queue_min = 1000, ss_queue_max = 0;

	const u64 start = svcGetSystemTick();
	u64 next_frame = start + frame_ticks;

	for (unsigned f = 0; f < frames; f++)
	{
		/* Sleep until the next emulated frame is due. There is no audio
		 * deadline to wake for: audio is written into the ring from the
		 * frame, and the ring's slack absorbs the jitter. */
		for (;;)
		{
			const u64 now = svcGetSystemTick();
			if (now >= next_frame)
				break;
			svcSleepThread((s64)TICKS_TO_NS(next_frame - now));
		}

		/* The first seconds are the stream settling: the ring is filled
		 * from the cushion and the rate estimate starts from 1:1. What
		 * the player hears is the steady state, so report that separately. */
		const int steady = (f >= frames / 2);

		feed_frame(speed, &pushed_in, &pushed_out,
			   steady ? &ss_queue_min : &queue_min,
			   steady ? &ss_queue_max : &queue_max);
		next_frame += frame_ticks;
	}

	const u64 elapsed = svcGetSystemTick() - start;

	audio_stats st;
	audio_get_stats(&st);
	audio_exit();

	const double wall_s = (double)elapsed / (double)SYSCLOCK_ARM11;
	const int gaps = g_host_ndsp_report();

	printf("audiospeed %.2fx: %u frames in %.2f s (%.2f fps), in %u out %u\n",
	       speed, frames, wall_s, frames / wall_s, pushed_in, pushed_out);
	printf("audiospeed %.2fx: queue %u-%u ms (steady %u-%u ms)\n",
	       speed, queue_min, queue_max, ss_queue_min, ss_queue_max);
	printf("audiospeed %.2fx: measured %.4f, stretch %.1f %%, %u TSM jumps\n",
	       speed, st.rate_meas, st.stretch_pct / 100.0, st.tsm_jumps);
	printf("audiospeed %.2fx: %u underruns, %u resyncs, %u dropped\n\n",
	       speed, st.underruns, st.resyncs, st.dropped);

	return gaps;
}

/* The console's real trouble, isolated: after the frame's audio has been
 * pushed, the frame loop blocks waiting for the panel to hand back a buffer.
 * The ring holds ~94 ms at the target level, so a few milliseconds of panel
 * wait is absorbed without the stream running dry. */
static int run_stall(int stall_ms)
{
	g_host_ndsp_reset();
	audio_resampler_reset();
	owed_in = 0.0;

	static s16 wave;
	for (unsigned i = 0; i < sizeof in / sizeof in[0]; i += 2)
	{
		wave = (s16)(((i / 2) / 16 & 1) ? 4000 : -4000);
		in[i] = wave;
		in[i + 1] = wave;
	}

	if (!audio_init())
		return 2;

	/* The frame as the console actually spends it: ~9 ms of emulation, one
	 * runFor() chunk at a time (each chunk pushes audio), then the panel
	 * wait.
	 *
	 * 17 chunks a frame of 32 and 33 output frames is 548.6 - the same
	 * fractional count the backend produces. */
	const u64 frame_ticks = (u64)(SYSCLOCK_ARM11 / FULL_FPS);
	const unsigned frames = (unsigned)(FULL_FPS * 6.0);
	const u64 stall_ticks = (u64)stall_ms * SYSCLOCK_ARM11 / 1000u;
	const u64 chunk_ticks = SYSCLOCK_ARM11 / 2000u; /* 0.5 ms */

	const u64 start = svcGetSystemTick();
	u64 next = start;
	const int chunks = 17;
	double owed = 0.0;

	for (unsigned f = 0; f < frames; f++)
	{
		const u64 frame_end = next + frame_ticks;

		/* Emulation: spread the chunks over the frame's work, exactly
		 * as runFor() does. */
		for (int c = 0; c < chunks; c++)
		{
			owed += IN_PER_FRAME / chunks;
			unsigned want = (unsigned)owed;
			owed -= want;

			audio_write_frames(in, want);

			const u64 until = svcGetSystemTick() + chunk_ticks;
			while ((s64)(until - svcGetSystemTick()) > 0)
				svcSleepThread(100000);
		}

		/* The panel wait. The ring plays through it. */
		const u64 until = svcGetSystemTick() + stall_ticks;
		while ((s64)(until - svcGetSystemTick()) > 0)
			svcSleepThread(100000);

		next = frame_end;
		while ((s64)(next - svcGetSystemTick()) > 0)
			svcSleepThread(100000);
	}

	audio_stats st;
	audio_get_stats(&st);
	audio_exit();

	printf("audiospeed panel %d ms: %4u submits, %4u underruns, %4u resyncs, "
	       "%4u dropped, %.1f %% stretch\n",
	       stall_ms, st.submits, st.underruns, st.resyncs, st.dropped,
	       st.stretch_pct / 100.0);

	return 0;
}

int main(int argc, char **argv)
{
	if (argc >= 2)
	{
		const double speed = atof(argv[1]);
		const int seconds = (argc >= 3) ? atoi(argv[2]) : 6;
		return run(speed, seconds) ? 1 : 0;
	}

	static const double speeds[] = { 1.00, 0.97, 0.95, 1.05 };
	int bad = 0;

	for (unsigned i = 0; i < sizeof speeds / sizeof speeds[0]; i++)
		bad |= run(speeds[i], 4);

	/* The console's own stall. */
	run_stall(6);

	return bad ? 1 : 0;
}
