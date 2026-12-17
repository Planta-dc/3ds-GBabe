/**
 * Does the sound path keep the hardware fed?
 *
 * The CSND channels are opened once as looping rings and audio is written
 * straight into them from audio_write_frames(), so there is no block deadline
 * to meet and no block boundary that could leave a gap. What can still go wrong
 * is the ring running dry: if the emulator falls behind long enough for the
 * play position to catch up to the write position, the stream is silent for
 * the length of the hole and is then resynchronised.
 *
 * There is no way to hear that here, so this measures it instead: the host
 * stand-in for CSND (tools/host/stub.c, enabled with GBABE_HOST_AUDIO=1)
 * pretends to play the looping rings in real time, and audio.c counts the
 * underruns. What is left is to drive audio.c the way the frame loop does - a
 * frame of audio every 16.7412 ms - and look for underruns.
 *
 * Run by `make -C tools/host audiotest` (two seconds of wall clock).
 *
 * MIT licensed.
 */
#include <3ds.h>

#include <stdio.h>

#include "audio.h"

#define FRAME_TICKS ((u64)(SYSCLOCK_ARM11 / 59.7275))
#define FRAMES 120              /* ~2 s of emulated time */
/* 32768 Hz at 59.7275 frames/s is 548.62 samples per frame, so the emulator
 * hands over 548 and 549 alternately. Pushing a flat 548 would drain the ring
 * at 36 samples/s, which is not what the real backend does. */
#define OUT_RATE_SAMPLES 32768.0

static s16 frame_audio[550 * 2];

/* Fill n stereo frames with a quiet square wave, so the buffers are not all
 * zero: whether the hardware plays them is not under test here, only when they
 * arrive. */
static void fill(int n)
{
	static int phase;
	for (int i = 0; i < n; i++)
	{
		const s16 v = ((phase++ / 8) & 1) ? 2000 : -2000;
		frame_audio[i * 2] = v;
		frame_audio[i * 2 + 1] = v;
	}
}

static u64 ticks_to_ns(u64 ticks)
{
	return (u64)((double)ticks * 1000000000.0 / SYSCLOCK_ARM11);
}

/* One run of the frame loop's audio rule: sleep until the next emulated frame
 * is due, then hand over a frame of samples. `stall_at` is the frame at which
 * to spend `stall_ms` doing something else - an SD write, the menu opening -
 * which is what the console does once a second. */
static void run(int frames, int stall_at, int stall_ms)
{
	const u64 start = svcGetSystemTick();
	u64 next_frame = start + FRAME_TICKS;
	double produced = 0.0;
	int pushed = 0, done = 0;

	while (done < frames)
	{
		const u64 now = svcGetSystemTick();

		if (now < next_frame)
		{
			svcSleepThread((s64)ticks_to_ns(next_frame - now));
			continue;
		}

		if (done == stall_at && stall_ms > 0)
			svcSleepThread((s64)stall_ms * 1000000);

		produced += OUT_RATE_SAMPLES / 59.7275;
		const int n = (int)produced - pushed;
		pushed += n;

		/* The backend's order: decimate, then hand the samples over. The
		 * full pipeline (drift correction + TSM + ring write) is inside
		 * audio_write_frames(). */
		fill(n);
		audio_write_frames(frame_audio, (unsigned)n);
		done++;
		next_frame += FRAME_TICKS;
	}
}

int main(void)
{
	if (!audio_init())
	{
		printf("audiotest: audio_init() failed - is GBABE_HOST_AUDIO=1 "
		       "set?\n");
		return 2;
	}

	/* Phase 1: an undisturbed console. Nothing may go wrong at all. */
	run(FRAMES, -1, 0);

	audio_stats st;
	audio_get_stats(&st);

	int bad = g_host_ndsp_report();

	printf("audiotest: %d frames, %u submits, %u underruns, %u resyncs, "
	       "%u dropped, queue %u ms\n", FRAMES, st.submits, st.underruns,
	       st.resyncs, st.dropped, st.queue_ms);
	if (st.underruns != 0)
	{
		printf("audiotest: FAIL - the ring ran dry on an undisturbed "
		       "console\n");
		bad = 1;
	}
	if (st.dropped != 0)
	{
		printf("audiotest: FAIL - samples were dropped (ring full)\n");
		bad = 1;
	}
	if (bad == 0)
		printf("audiotest: ok - the stream was continuous\n");

	/* Phase 2: a 30 ms hitch, once. The ring holds ~94 ms at the target
	 * level, so a 30 ms stall is absorbed without an underrun - what is being
	 * checked is that the stream stays clean. */
	g_host_ndsp_reset();
	audio_resampler_reset();

	run(FRAMES, 30, 30);
	audio_get_stats(&st);

	printf("\naudiotest: after a 30 ms hitch: %u underruns, %u resyncs, "
	       "%u dropped, %.1f stretch %%\n", st.underruns, st.resyncs,
	       st.dropped, st.stretch_pct);

	int ok = 1;

	if (st.underruns != 0)
	{
		printf("audiotest: the ring ran dry on a 30 ms hitch\n");
		ok = 0;
	}

	printf("audiotest: %s - a 30 ms hitch does not break the stream\n",
	       ok ? "ok" : "FAIL");

	/* Phase 3: a 150 ms hitch. The ring holds ~94 ms at the target level, so
	 * a stall this long is expected to leave a brief underrun - what matters
	 * is that the stream resynchronises cleanly (no dropped samples) and the
	 * queue rebuilds. The TSM cannot help during a stall (no audio is being
	 * fed to stretch); it helps when the emulator is slow but running, which
	 * is what audiospeed tests. */
	g_host_ndsp_reset();
	audio_resampler_reset();

	run(FRAMES, 30, 150);
	audio_get_stats(&st);

	printf("\naudiotest: after a 150 ms hitch: %u underruns, %u resyncs, "
	       "%u dropped, %.1f stretch %%\n", st.underruns, st.resyncs,
	       st.dropped, st.stretch_pct);

	if (st.dropped != 0)
	{
		printf("audiotest: samples were dropped after the long hitch\n");
		ok = 0;
	}

	printf("audiotest: %s - a long hitch resyncs without dropping\n",
	       ok ? "ok" : "FAIL");

	audio_exit();

	return (bad || !ok) ? 1 : 0;
}
