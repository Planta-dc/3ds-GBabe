/**
 * The audio rate matcher, as arithmetic.
 *
 *   make -C tools/host resamptest
 *
 * Two things are checked, and neither needs a console:
 *
 *   audio_resample_step()  turns "the console is producing this fast, and the
 *                          queue is this full against this target" into "run
 *                          the resampler this fast". The step it returns is
 *                          only the ±0.5% drift correction; the stretch is
 *                          handled separately by the TSM. It has to be 1:1
 *                          when the console keeps up, and the stretch share
 *                          has to rise when the console falls behind.
 *   audio_resample()       does the resampling. At 1:1 it must be the identity
 *                          - a sample dropped or repeated per block would be a
 *                          31 ms periodic click - and at other rates it must
 *                          stay continuous across block boundaries, because a
 *                          block is 31 ms and a discontinuity there is exactly
 *                          the artefact this whole thing exists to prevent.
 *
 * NOT part of the 3DS build.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_resample.h"

static int failures;

static void check(const char *what, int ok)
{
	printf("%s: %s\n", what, ok ? "ok" : "FAIL");
	if (!ok)
		failures++;
}

/* ------------------------------------------------------------------------- */
/* The control law                                                           */
/* ------------------------------------------------------------------------- */

static void test_control(void)
{
	audio_resampler rs;
	memset(&rs, 0, sizeof rs);

	/* On target with a console that keeps up: no drift correction at all,
	 * so the step is exactly 1.0 and the output is bit-exact. */
	check("on target is 1:1",
	      audio_resample_step(&rs, 0.0f, 1.0f, 0, 0, 32768.0f, 0.016f)
	      == 1.0f);

	/* A slightly full queue asks for a tiny upward correction (within 0.5%). */
	{
		audio_resampler r2;
		memset(&r2, 0, sizeof r2);
		float step = audio_resample_step(&r2, 0.01f, 1.01f, 0, 0,
						 32768.0f, 0.016f);
		printf("full queue: step %.5f\n", step);
		check("a full queue corrects upwards (< 0.5%)",
		      step > 1.0f && step < 1.005f);
	}

	/* A slightly empty queue asks for a tiny downward correction. */
	{
		audio_resampler r3;
		memset(&r3, 0, sizeof r3);
		float step = audio_resample_step(&r3, -0.01f, 0.99f, 0, 0,
						 32768.0f, 0.016f);
		printf("empty queue: step %.5f\n", step);
		check("an empty queue corrects downwards (> -0.5%)",
		      step < 1.0f && step > 0.995f);
	}

	/* A slow console with stretch enabled: the deficit should rise and the
	 * slow (stretch share) should become positive. */
	{
		audio_resampler r4;
		memset(&r4, 0, sizeof r4);
		/* A console running at 95% supply with a draining queue: the
		 * deficit accumulates over several windows, and once the queue
		 * is more than half empty (err < -0.5) the stretch engages. */
		for (int i = 0; i < 60; i++)
			audio_resample_step(&r4, -0.7f, 0.3f, AUDIO_TSM_MAX,
					    387, 32768.0f, 0.0125f);
		printf("slow console: deficit %.3f, slow %.3f\n",
		       r4.deficit, r4.slow);
		check("a slow console accumulates a deficit", r4.deficit > 0.02f);
		check("a slow console starts stretching", r4.slow > 0.0f);
	}

	/* With stretch disabled (percent=0), no stretching should happen. */
	{
		audio_resampler r5;
		memset(&r5, 0, sizeof r5);
		for (int i = 0; i < 20; i++)
			audio_resample_step(&r5, -0.1f, 0.5f, 0,
					    387, 32768.0f, 0.0125f);
		check("stretch off means no stretch", r5.slow == 0.0f);
	}

	/* The step is always within ±0.5% regardless of the error. */
	{
		audio_resampler r6;
		memset(&r6, 0, sizeof r6);
		float s1 = audio_resample_step(&r6, 1.0f, 0.0f, AUDIO_TSM_MAX,
					       0, 32768.0f, 0.016f);
		audio_resampler r7;
		memset(&r7, 0, sizeof r7);
		float s2 = audio_resample_step(&r7, -1.0f, 2.0f, AUDIO_TSM_MAX,
					       0, 32768.0f, 0.016f);
		printf("clamps: %.5f..%.5f\n", s2, s1);
		check("the drift correction is limited to 0.5%",
		      s1 <= 1.005f && s2 >= 0.995f);
	}
}

/* ------------------------------------------------------------------------- */
/* The resampler                                                             */
/* ------------------------------------------------------------------------- */

#define BLOCK 72 /* what the decimator hands over per runFor() call */

/* A ramp that never wraps, so a dropped or duplicated sample is visible as a
 * step of 2 or 0 instead of 1. */
static void fill_ramp(int16_t *buf, unsigned frames, int *next)
{
	for (unsigned i = 0; i < frames; i++)
	{
		const int16_t v = (int16_t)((*next) & 0x7FFF);

		buf[i * 2] = v;
		buf[i * 2 + 1] = v;
		(*next)++;
	}
}

/* The stream matters, not the block: at 1:1 every input sample must come out
 * exactly once, in order. */
static void test_identity(void)
{
	static int16_t in[BLOCK * 2], out[BLOCK * 2];
	static int in_stream[BLOCK * 20];
	static int out_stream[BLOCK * 20];
	audio_resampler r;
	int next = 0;
	unsigned total = 0;
	int bad = 0;

	memset(&r, 0, sizeof r);

	for (int block = 0; block < 20; block++)
	{
		fill_ramp(in, BLOCK, &next);
		for (unsigned i = 0; i < BLOCK; i++)
			in_stream[block * BLOCK + i] = in[i * 2];

		const size_t n = audio_resample(&r, in, BLOCK, 1.0f, out);

		for (unsigned i = 0; i < n; i++)
			out_stream[total + i] = out[i * 2];

		total += n;
	}

	for (unsigned i = 0; i < total; i++)
		if (out_stream[i] != in_stream[i])
			bad++;

	printf("1:1: %u samples out of %d in, %d out of place\n",
	       total, BLOCK * 20, bad);

	check("at 1:1 every input sample comes out once, in order",
	      total == BLOCK * 20 && bad == 0);
}

/* A 200 Hz sine, which is what the discontinuity check has to look at: a ramp
 * *has* to jump when the resampler skips an input sample, and a sine does not.
 * The largest step of a sine at 32768 Hz is 2*pi*f/sr*amplitude, so anything
 * much beyond that is a click at a block boundary rather than the signal. */
static void test_rate(float step, const char *name, int expect_more,
		      int expect_less, unsigned *worst_step)
{
	static int16_t in[BLOCK * 2], out[BLOCK * 2];
	audio_resampler r;
	unsigned total = 0;
	int prev = -1;
	unsigned worst = 0;
	double phase = 0.0;

	memset(&r, 0, sizeof r);

	for (int block = 0; block < 300; block++)
	{
		for (unsigned i = 0; i < BLOCK; i++)
		{
			const int16_t v = (int16_t)(12000.0 *
						    sin(phase));
			in[i * 2] = in[i * 2 + 1] = v;
			phase += 2.0 * 3.14159265358979 * 200.0 / 32768.0;
		}

		const size_t n = audio_resample(&r, in, BLOCK, step, out);

		total += n;
		for (unsigned i = 0; i < n; i++)
		{
			const int v = out[i * 2];

			if (prev >= 0 && (unsigned)abs(v - prev) > worst)
				worst = (unsigned)abs(v - prev);
			prev = v;
		}
	}

	/* 300 blocks of 72 frames is 21600 input frames; a step of `s` produces
	 * about 21600/s. */
	const unsigned expect = (unsigned)((21600.0f) / step);
	const int within = (int)total > (int)expect - 100 &&
			   (int)total < (int)expect + 100;

	printf("%s: %u frames out of 21600 in (expect ~%u), worst step %u\n",
	       name, total, expect, worst);

	check(name, within);
	/* 2*pi*200/32768*12000 = 460 at 1:1; the Hermite kernel is better than
	 * linear, so a small correction should keep the worst step near that.
	 * A dropped or repeated block would be thousands. */
	check("... with no discontinuity at a block boundary", worst < 700);

	if (expect_more)
		check("... and it produced more samples than it was given",
		      total > 21600);
	if (expect_less)
		check("... and it produced fewer samples than it was given",
		      total < 21600);

	*worst_step = worst;
}

int main(void)
{
	unsigned worst = 0;

	test_control();
	test_identity();
	test_rate(1.0f, "1:1 on a sine", 0, 0, &worst);
	test_rate(0.96f, "stretched 4 %", 1, 0, &worst);
	test_rate(1.04f, "squeezed 4 %", 0, 1, &worst);

	/* The output buffer in emu_gambatte.cpp is AUDIO_OUT frames for at most
	 * BLOCK in, and a step anywhere in the ±0.5% clamp must fit in it.
	 * Overflowing it would not crash - audio_resample() stops at out_cap -
	 * it would silently drop samples and break the stream, which is worse. */
	{
		static int16_t in[BLOCK * 2], out[AUDIO_OUT * 2];
		audio_resampler r;
		int next = 0;

		memset(&r, 0, sizeof r);

		unsigned worst = 0;
		for (int block = 0; block < 200; block++)
		{
			fill_ramp(in, BLOCK, &next);

			const size_t n = audio_resample(&r, in, BLOCK,
							1.005f, out);

			if (n > worst)
				worst = n;
		}
		printf("worst block at full stretch (0.5 %%): %u frames\n", worst);
		check("the backend's AUDIO_OUT buffer is big enough",
		      worst <= AUDIO_OUT);
	}

	printf("resamp: %s\n", failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
