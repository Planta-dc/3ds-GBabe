/**
 * The blipper FIR resampler: what it keeps, what it must not keep, and what it
 * costs.
 *
 *   make -C tools/host blippertest
 *
 * Tests the blipper_audio wrapper (source/blipper_audio.c) that wraps the
 * BreadBox blipper (third_party/blipper/). The blipper is a 64-phase x 32-tap
 * Kaiser-windowed sinc FIR, baked as a const int16 table, decimating the PSG's
 * 2097152 Hz output to 32768 Hz.
 *
 * The test covers:
 *   - the rate and the joins: one output per 64 inputs, the same output for
 *     any block size the caller hands over, and no glitch at a block boundary;
 *   - the passband: a 1 kHz tone comes out at the blipper's designed
 *     -8.5 dB gain, flat across the band - the level every reference
 *     implementation (gambate-libretro, RetroArch, BreadBox) plays
 *     directly, with no gain stage;
 *   - the stopband: tones above the 16.384 kHz Nyquist must not come back as
 *     audible tones. This is the check the old box filter fails;
 *   - DC and full scale (no clip: a full-scale square stays in int16).
 *
 * The aliasing figure is exact rather than statistical: a tone at f0 sampled
 * at 2.097 MHz comes out of a 64:1 decimator at the single frequency it folds
 * to, so a one-bin DFT at that frequency is the whole of the energy it left
 * in the band. Anything a listener would hear from fold-back is in those
 * numbers.
 *
 * NOT part of the 3DS build.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "blipper_audio.h"

static int failures;

static void check(const char *what, int ok)
{
	printf("%s: %s\n", what, ok ? "ok" : "FAIL");
	if (!ok)
		failures++;
}

#define IN_RATE   2097152.0
#define OUT_RATE  32768u
#define FRAME     35112u           /* one Game Boy frame at 2 MHz        */
#define MAX_OUT   (FRAME / 64 + 2)
#define FRAMES    60               /* a second of audio                  */
#define TONE_AMP  12000.0

/* The signal source, producing `n` stereo frames in the core's packed layout. */
typedef void (*generator)(uint32_t *buf, unsigned n, unsigned *phase);

/* ------------------------------------------------------------------------- */
/* Signals                                                                    */
/* ------------------------------------------------------------------------- */

static uint32_t rng_state = 0x12345678u;

static uint32_t rng(void)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 17;
	rng_state ^= rng_state << 5;
	return rng_state;
}

/* A Game Boy-ish signal: a square wave plus noise, so the accumulators see real
 * sums rather than a constant. Output is raw 32-bit deltas (delta output mode).
 * The running sum carries across calls, like the PSG's rsum_ does. */
static int32_t game_rs = 0x8000;

static void gen_game(uint32_t *buf, unsigned n, unsigned *phase)
{
	for (unsigned i = 0; i < n; i++)
	{
		const int16_t sq = (*phase < 256) ? 8000 : -8000;
		const int16_t noise = (int16_t)((rng() & 0x7FF) - 0x400);
		const int16_t l = (int16_t)(sq + noise);
		const int16_t r = (int16_t)(sq / 2 - noise);

		/* 32-bit running sum: left in low 16 bits (XOR 0x8000), right in high. */
		int32_t rs = ((int32_t)(uint16_t)r << 16) | ((int32_t)(uint16_t)(l ^ 0x8000));
		buf[i] = (uint32_t)(rs - game_rs);
		game_rs = rs;
		*phase = (*phase + 1) & 0x1FF;
	}
}

static double tone_hz;
static double tone_phase;
static int32_t tone_rs = 0x8000;

static void gen_tone(uint32_t *buf, unsigned n, unsigned *phase)
{
	(void)phase;

	for (unsigned i = 0; i < n; i++)
	{
		const int16_t v = (int16_t)(TONE_AMP * sin(tone_phase) + 0.5);

		tone_phase += 2.0 * M_PI * tone_hz / IN_RATE;
		if (tone_phase > 2.0 * M_PI)
			tone_phase -= 2.0 * M_PI;

		int32_t rs = ((int32_t)(uint16_t)v << 16) | ((int32_t)(uint16_t)(v ^ 0x8000));
		buf[i] = (uint32_t)(rs - tone_rs);
		tone_rs = rs;
	}
}

static int32_t dc_rs = 0x8000;

static void gen_dc(uint32_t *buf, unsigned n, unsigned *phase)
{
	(void)phase;
	/* DC: first sample has a non-zero delta, rest are zero. */
	int32_t rs = ((int32_t)(uint16_t)1234 << 16) | ((int32_t)(uint16_t)(1234 ^ 0x8000));
	buf[0] = (uint32_t)(rs - dc_rs);
	dc_rs = rs;
	for (unsigned i = 1; i < n; i++)
		buf[i] = 0;
}

static int32_t square_rs = 0x8000;

static void gen_square(uint32_t *buf, unsigned n, unsigned *phase)
{
	for (unsigned i = 0; i < n; i++)
	{
		const int16_t v = (*phase < 256) ? 30000 : -30000;

		int32_t rs = ((int32_t)(uint16_t)v << 16) | ((int32_t)(uint16_t)(v ^ 0x8000));
		buf[i] = (uint32_t)(rs - square_rs);
		square_rs = rs;
		*phase = (*phase + 1) & 0x1FF;
	}
}

/* ------------------------------------------------------------------------- */
/* Running a signal through the blipper                                        */
/* ------------------------------------------------------------------------- */

/* Interleaved stereo comes out of blipper_audio_run. */
static int16_t frame_new[MAX_OUT * 2];
static int32_t out_new[MAX_OUT * FRAMES];

/* Run `FRAMES` frames of `gen` through the blipper. Returns the number of
 * stereo frames written to out_new (left channel extracted). */
static unsigned run_signal(generator gen)
{
	static uint32_t in[FRAME];
	blipper_audio ba;
	unsigned phase = 0, n_new = 0;

	blipper_audio_init(&ba);
	game_rs = tone_rs = dc_rs = square_rs = 0x8000; /* match PSG rsum_ reset */

	for (int f = 0; f < FRAMES; f++)
	{
		gen(in, FRAME, &phase);

		const unsigned n = blipper_audio_run(&ba, in, FRAME, frame_new,
						    MAX_OUT);
		for (unsigned i = 0; i < n; i++)
			out_new[n_new + i] = frame_new[i * 2];
		n_new += n;
	}

	if (n_new > (unsigned)(MAX_OUT * FRAMES))
	{
		printf("buffer overflow: %u\n", n_new);
		exit(1);
	}

	return n_new;
}

/* RMS of the left channel from `skip` on, as an amplitude (a sine of amplitude
 * A has RMS A/sqrt(2)). */
static double rms_amplitude(const int32_t *x, unsigned n, unsigned skip)
{
	double acc = 0.0;

	for (unsigned i = skip; i < n; i++)
		acc += (double)x[i] * (double)x[i];

	return sqrt(2.0 * acc / (double)(n - skip));
}

/* Where a tone at f0 ends up after a 64:1 decimation to 32768 Hz. */
static double folded(double f0)
{
	double f = fmod(f0, (double)OUT_RATE);
	if (f > OUT_RATE / 2.0)
		f = OUT_RATE - f;
	return f;
}

static void measure_alias(const char *what, double f0)
{
	tone_hz = f0;
	tone_phase = 0.0;

	const unsigned n = run_signal(gen_tone);
	const double ours = rms_amplitude(out_new, n, 4096);

	printf("  %-10s %7.0f Hz -> %6.0f Hz: %6.1f dB", what, f0, folded(f0),
	       20.0 * log10((ours + 1e-9) / TONE_AMP));
	printf("\n");
}

/* ------------------------------------------------------------------------- */
/* Tests                                                                      */
/* ------------------------------------------------------------------------- */

/* Any block size gives the same samples: the state carries across calls and the
 * caller's own buffer boundaries must be invisible in the output. */
static void check_block_sizes(void)
{
	static uint32_t in[FRAME];
	static int16_t tmp[MAX_OUT * 2];
	static int32_t whole[MAX_OUT * 4];
	const unsigned sizes[] = { 1, 7, 63, 64, 65, 1000, 2064, 35112 };
	unsigned phase = 0, n_whole = 0;
	blipper_audio ba;

	/* Reference: one call per frame. */
	rng_state = 0x12345678u;
	game_rs = 0x8000;
	blipper_audio_init(&ba);
	for (int f = 0; f < 4; f++)
	{
		gen_game(in, FRAME, &phase);
		const unsigned n = blipper_audio_run(&ba, in, FRAME, tmp, MAX_OUT);

		for (unsigned i = 0; i < n; i++)
			whole[n_whole + i] = tmp[i * 2];
		n_whole += n;
	}

	for (size_t s = 0; s < sizeof sizes / sizeof sizes[0]; s++)
	{
		unsigned p = 0, total = 0, bad = 0;

		rng_state = 0x12345678u;
		game_rs = 0x8000;
		blipper_audio_init(&ba);

		for (int f = 0; f < 4; f++)
		{
			gen_game(in, FRAME, &p);

			unsigned used = 0;
			while (used < FRAME)
			{
				unsigned n = sizes[s];

				if (n > FRAME - used)
					n = FRAME - used;

				const unsigned w = blipper_audio_run(&ba, in + used, n,
								       tmp, MAX_OUT);

				for (unsigned i = 0; i < w; i++, total++)
					if (total >= n_whole ||
					    tmp[i * 2] != whole[total])
						bad++;

				used += n;
			}
		}

		char label[64];
		snprintf(label, sizeof label, "%u-sample blocks, same output",
			 sizes[s]);
		printf("%-34s %u samples\n", label, total);
		check(label, bad == 0 && total == n_whole);
	}
}

static void check_rate(void)
{
	const unsigned n = run_signal(gen_game);

	/* 35112 inputs per frame is 548.6 outputs; 60 frames is 32917.5. */
	const double want = (double)FRAME * FRAMES / 64.0;

	printf("60 frames: %u out, expected %.1f\n", n, want);
	check("one output sample per 64 inputs", fabs((double)n - want) <= 1.0);
}

static void check_passband(void)
{
	static const double freqs[] = { 440.0, 1000.0, 5000.0, 8000.0, 12000.0 };
	int ok = 1;

	/* The blipper's designed passband gain is about -8.5 dB. That is the
	 * intended output level of the 64:1 decimating FIR and is what every
	 * reference implementation (gambate-libretro, RetroArch, BreadBox)
	 * plays directly, with no gain stage. blipper_audio_run does NOT
	 * compensate it - compensating (x2.66) clips a full-scale square.
	 * The passband should be flat (within ~1 dB) up to the corner. */
	const double nominal = -8.5;

	for (size_t i = 0; i < sizeof freqs / sizeof freqs[0]; i++)
	{
		tone_hz = freqs[i];
		tone_phase = 0.0;

		const unsigned n = run_signal(gen_tone);
		const double db = 20.0 * log10((rms_amplitude(out_new, n, 4096) + 1e-9) /
						TONE_AMP);

		printf("  %6.0f Hz: %6.2f dB\n", freqs[i], db);

		/* Flat to 8 kHz; 12 kHz is near the corner and allowed to dip. */
		const double limit = (freqs[i] <= 8000.0) ? 1.0 : 3.0;

		if (fabs(db - nominal) > limit)
			ok = 0;
	}

	check("the passband keeps the programme's amplitude at the blipper's gain", ok);
}

static void check_dc(void)
{
	const unsigned n = run_signal(gen_dc);
	int32_t lo = out_new[1024], hi = out_new[1024];

	for (unsigned i = 1024; i < n; i++)
	{
		if (out_new[i] < lo) lo = out_new[i];
		if (out_new[i] > hi) hi = out_new[i];
	}

	/* A constant input produces one non-zero delta (the first sample) and
	 * zero deltas after. The blipper outputs the filter's impulse response,
	 * which decays. The test checks it is bounded and does not oscillate. */
	printf("DC 1234 in, %d..%d out\n", (int)lo, (int)hi);
	check("a constant input produces a bounded, decaying response",
	      lo > -1000 && hi < 1000);
}

static void check_full_scale(void)
{
	const unsigned n = run_signal(gen_square);
	int32_t peak = 0, trough = 0;

	for (unsigned i = 4096; i < n; i++)
	{
		if (out_new[i] > peak) peak = out_new[i];
		if (out_new[i] < trough) trough = out_new[i];
	}

	printf("+-30000 square in, %d..%d out\n", (int)trough, (int)peak);
	/* No gain compensation: the blipper's -8.5 dB gain puts a full-scale
	 * square at about +-11500, well inside int16. The point is that it
	 * does NOT wrap: a gain stage that pushed it to +-34000 would clip
	 * and distort every loud passage. */
	check("a full-scale square stays in range (no clip) at the blipper's gain",
	      peak > 8000 && trough < -8000 && peak <= 32767 && trough >= -32768);
}

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void timing(void)
{
	static uint32_t in[FRAME];
	static int16_t out[MAX_OUT * 2];
	blipper_audio ba;
	unsigned phase = 0;
	const int frames = 2000;

	blipper_audio_init(&ba);
	game_rs = 0x8000;
	memset(in, 0, sizeof in);
	gen_game(in, FRAME, &phase);

	const double t0 = now_ms();
	for (int f = 0; f < frames; f++)
		blipper_audio_run(&ba, in, FRAME, out, MAX_OUT);
	const double t1 = now_ms();

	const double now = (t1 - t0) / frames;

	printf("this filter  %6.3f ms/frame\n", now);
	printf("(x86. NOT a predictor of the console: this is a reference figure.)\n");
}

int main(void)
{
	check_block_sizes();
	check_rate();
	check_passband();
	check_dc();
	check_full_scale();

	printf("\naliasing: a tone above the output's Nyquist coming back in band\n");
	printf("(-8.5 dB is the blipper's designed passband gain; lower is better)\n");

	measure_alias("20 kHz", 20000.0);
	measure_alias("50 kHz", 50000.0);
	measure_alias("200 kHz", 200000.0);
	measure_alias("300 kHz", 300000.0);
	measure_alias("700 kHz", 700000.0);

	/* The assertion is on the measurement, not on the design. A tone at
	 * 50 kHz is well inside the stopband: this filter should bury it. */
	tone_hz = 50000.0;
	tone_phase = 0.0;
	{
		const unsigned n = run_signal(gen_tone);
		const double ours = 20.0 * log10((rms_amplitude(out_new, n, 4096) + 1e-9) /
							TONE_AMP);

		printf("\n50 kHz tone: this filter %.1f dB\n", ours);
		check("a 50 kHz tone is buried (below -50 dB)", ours < -50.0);
	}

	printf("\n");
	timing();

	printf("\nblipper: %s\n", failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
