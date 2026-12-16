/**
 * Are the Game Boy instruments properly emulated?
 *
 * The blipper is the last stage of instrument reconstruction: Gambatte
 * emits the PSG's sound-unit values as deltas at 2 097 152 Hz, and the
 * blipper's 64:1 FIR decimates and reconstructs them to 32 768 Hz stereo.
 * This checks that the *instruments* survive that conversion, not just that
 * the filter has a flat passband:
 *
 *   - square wave: a 440 / 880 / 1000 Hz square in comes out at the same
 *     frequency, ~50 % duty, at the blipper's designed gain;
 *   - noise: a pseudo-random channel comes out as noise, with no tonal peak
 *     (a strong autocorrelation maximum would mean a tone leaked through);
 *   - wave channel: a 16-step programmed wave comes out at the step rate.
 *
 * Frequency is measured by autocorrelation (the lag of the first strong
 * peak is the period); duty is the share of samples above the midpoint.
 *
 *   make -C tools/host instrumenttest
 *
 * NOT part of the 3DS build.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "blipper_audio.h"

static int failures;

static void check(const char *what, int ok)
{
	printf("%s: %s\n", what, ok ? "ok" : "FAIL");
	if (!ok)
		failures++;
}

#define IN_RATE  2097152.0
#define OUT_RATE 32768u
#define FRAME    35112u           /* one Game Boy frame at 2 MHz        */
#define MAX_OUT  (FRAME / 64 + 2)
#define FRAMES   60               /* a second of audio                  */

/* ------------------------------------------------------------------------- */
/* Signal generators (delta output mode, like the PSG)                      */
/* ------------------------------------------------------------------------- */

static uint32_t rng_state = 0x12345678u;
static uint32_t rng(void)
{
	rng_state ^= rng_state << 13;
	rng_state ^= rng_state >> 17;
	rng_state ^= rng_state << 5;
	return rng_state;
}

/* Pack a mono value into the blipper's 32-bit word: left in low 16 bits,
 * right in high 16 bits (both the same for a mono instrument). The running
 * sum is the sound-unit value, XORed with 0x8000 to keep it unsigned. */
static int32_t pack(int16_t v)
{
	return ((int32_t)(uint16_t)v << 16) |
	       ((int32_t)(uint16_t)(v ^ 0x8000));
}

/* A square wave at `freq` Hz, amplitude `amp`, mono. Returns the delta
 * sequence in `buf` and advances `*rs` (the running sum) to the value after
 * the last sample. */
static void gen_square(uint32_t *buf, unsigned n, double freq, double amp,
		      int32_t *rs)
{
	const double period = IN_RATE / freq;
	const double half = period / 2.0;

	for (unsigned i = 0; i < n; i++)
	{
		const double phase = fmod((double)i, period);
		const int16_t v = (phase < half) ? (int16_t)amp : -(int16_t)amp;
		const int32_t word = pack(v);
		buf[i] = (uint32_t)(word - *rs);
		*rs = word;
	}
}

/* White noise, amplitude `amp`, mono. `freq` is unused (noise has no pitch).
 * Bipolar: values spread across [-amp, +amp]. */
static void gen_noise(uint32_t *buf, unsigned n, double freq, double amp,
		      int32_t *rs)
{
	(void)freq;
	for (unsigned i = 0; i < n; i++)
	{
		const int16_t v = (int16_t)(((int32_t)(rng() & 0x7FFF) - 0x4000) *
					    amp / 16384.0);
		const int32_t word = pack(v);
		buf[i] = (uint32_t)(word - *rs);
		*rs = word;
	}
}

/* A 16-step programmable wave: the value at step s, repeated for one input
 * sample each. Step rate = freq. Mono. `amp` scales the step values. */
static void gen_wave(uint32_t *buf, unsigned n, double freq, double amp,
		     int32_t *rs)
{
	const double period = IN_RATE / freq;   /* one full 16-step cycle */
	for (unsigned i = 0; i < n; i++)
	{
		const double phase = fmod((double)i, period);
		const int s = (int)(phase / (period / 16.0));
		const int16_t v = (s < 8) ? (int16_t)(s * 3000.0 * amp / 30000.0) :
					 (int16_t)((15 - s) * 3000.0 * amp / 30000.0);
		const int32_t word = pack(v);
		buf[i] = (uint32_t)(word - *rs);
		*rs = word;
	}
}

/* ------------------------------------------------------------------------- */
/* Running a signal through the blipper                                     */
/* ------------------------------------------------------------------------- */

static int16_t frame_new[MAX_OUT * 2];
static int32_t out_left[MAX_OUT * FRAMES];

static unsigned run_signal(void (*gen)(uint32_t *, unsigned, double, double,
					 int32_t *),
			   double freq, double amp)
{
	static uint32_t in[FRAME];
	blipper_audio ba;
	int32_t rs = 0x8000;
	unsigned n_new = 0;

	blipper_audio_init(&ba);

	for (int f = 0; f < FRAMES; f++)
	{
		gen(in, FRAME, freq, amp, &rs);
		const unsigned n = blipper_audio_run(&ba, in, FRAME, frame_new,
						     MAX_OUT);
		for (unsigned i = 0; i < n; i++)
			out_left[n_new + i] = frame_new[i * 2];
		n_new += n;
	}

	return n_new;
}

/* ------------------------------------------------------------------------- */
/* Measurements                                                              */
/* ------------------------------------------------------------------------- */

/* Frequency of a periodic signal by rising crossings of the mean. The
 * median interval between consecutive crossings is the period - robust to a
 * missed or double-counted crossing near a filtered transition, which a raw
 * count over a fixed window is not. Returns 0 if there are fewer than two
 * crossings. */
static double measure_freq(const int32_t *x, unsigned n, unsigned skip)
{
	unsigned count = n - skip;
	if (count < 128)
		return 0.0;

	double mean = 0.0;
	for (unsigned i = 0; i < count; i++)
		mean += (double)x[skip + i];
	mean /= (double)count;

	/* Collect rising-crossing positions. */
	static unsigned crossings[4096];
	unsigned nc = 0;
	int prev_side = 0;
	for (unsigned i = 0; i < count && nc < 4096; i++)
	{
		const int side = (x[skip + i] > mean) ? 1 : -1;
		if (prev_side == -1 && side == 1)
			crossings[nc++] = i;
		prev_side = side;
	}
	if (nc < 2)
		return 0.0;

	/* Intervals between consecutive crossings, then the median. */
	static unsigned intervals[4095];
	for (unsigned i = 0; i < nc - 1; i++)
		intervals[i] = crossings[i + 1] - crossings[i];

	/* Median (selection sort on a small array). */
	for (unsigned i = 0; i < nc - 1; i++)
		for (unsigned j = i + 1; j < nc - 1; j++)
			if (intervals[j] < intervals[i])
			{
				const unsigned t = intervals[i];
				intervals[i] = intervals[j];
				intervals[j] = t;
			}
	const unsigned median = intervals[(nc - 1) / 2];
	if (median == 0)
		return 0.0;
	return (double)OUT_RATE / (double)median;
}

/* Tonal content of a signal by autocorrelation: the strongest peak (after
 * lag 0) relative to the lag-0 energy. A periodic signal (a tone) has a
 * strong peak; noise has a flat, low profile. Returns the peak ratio
 * (0..1) and the frequency it corresponds to, or 0 frequency if none. */
static double measure_tone(const int32_t *x, unsigned n, unsigned skip,
			   double *freq_out)
{
	*freq_out = 0.0;
	const unsigned win = 8192;
	unsigned count = (n - skip < win) ? (n - skip) : win;
	if (count < 128)
		return 0.0;

	double mean = 0.0;
	for (unsigned i = 0; i < count; i++)
		mean += (double)x[skip + i];
	mean /= (double)count;

	/* Lag-0 energy (variance, roughly). */
	double e0 = 0.0;
	for (unsigned i = 0; i < count; i++)
	{
		const double a = (double)x[skip + i] - mean;
		e0 += a * a;
	}
	if (e0 <= 0.0)
		return 0.0;

	/* Search lags for 20 Hz .. 4000 Hz. */
	const unsigned min_lag = (unsigned)(OUT_RATE / 4000.0);
	unsigned max_lag = (unsigned)(OUT_RATE / 20.0);
	if (max_lag >= count)
		max_lag = count - 1;

	double best_r = 0.0;
	unsigned best_lag = 0;
	for (unsigned lag = min_lag; lag <= max_lag; lag++)
	{
		double r = 0.0;
		for (unsigned i = 0; i + lag < count; i++)
		{
			const double a = (double)x[skip + i] - mean;
			const double b = (double)x[skip + i + lag] - mean;
			r += a * b;
		}
		r /= (double)(count - lag);
		if (r > best_r)
		{
			best_r = r;
			best_lag = lag;
		}
	}

	if (best_lag == 0)
		return 0.0;
	*freq_out = (double)OUT_RATE / (double)best_lag;
	return best_r / e0;
}

/* Share of samples above the midpoint (midpoint = 0 for a bipolar signal). */
static double measure_duty(const int32_t *x, unsigned n, unsigned skip)
{
	unsigned above = 0, total = 0;
	for (unsigned i = skip; i < n; i++)
	{
		if (x[i] > 0)
			above++;
		total++;
	}
	return total ? (double)above / (double)total : 0.0;
}

/* Peak absolute amplitude. */
static int measure_peak(const int32_t *x, unsigned n, unsigned skip)
{
	int peak = 0;
	for (unsigned i = skip; i < n; i++)
		if (x[i] > peak)
			peak = x[i];
	return peak;
}

/* ------------------------------------------------------------------------- */
/* Tests                                                                     */
/* ------------------------------------------------------------------------- */

static void check_square(double freq)
{
	rng_state = 0x12345678u;
	const unsigned n = run_signal(gen_square, freq, 30000.0);

	const double measured = measure_freq(out_left, n, 4096);
	const double duty = measure_duty(out_left, n, 4096);
	const int peak = measure_peak(out_left, n, 4096);

	printf("  square %6.0f Hz: measured %7.1f Hz, duty %.2f, peak %d\n",
	       freq, measured, duty, peak);

	int ok = 1;
	if (fabs(measured - freq) > freq * 0.02)   /* within 2 % */
		ok = 0;
	if (fabs(duty - 0.5) > 0.10)              /* ~50 % duty */
		ok = 0;
	/* At the blipper's -8.5 dB gain, a 30000 square comes out ~11500. */
	if (peak < 8000 || peak > 16000)
		ok = 0;

	char label[64];
	snprintf(label, sizeof label, "a %.0f Hz square comes out at %.0f Hz",
		 freq, freq);
	check(label, ok);
}

static void check_noise(void)
{
	rng_state = 0x12345678u;
	const unsigned n = run_signal(gen_noise, 0.0, 30000.0);

	double tone_freq = 0.0;
	const double tone_ratio = measure_tone(out_left, n, 4096, &tone_freq);
	const int peak = measure_peak(out_left, n, 4096);

	printf("  noise: tone ratio %.4f at %.1f Hz, peak %d\n",
	       tone_ratio, tone_freq, peak);

	/* Noise should have no strong tonal peak: the autocorrelation peak
	 * should be a small fraction of the lag-0 energy. A high ratio means
	 * a tone leaked through. The raw-RNG noise is spread over the full
	 * range, so its peak is small relative to a full-scale tone. */
	check("a noise channel has no tonal peak", tone_ratio < 0.2);
	check("a noise channel has signal", peak > 2000);
}

static void check_wave(void)
{
	rng_state = 0x12345678u;
	/* A 16-step wave at 1000 Hz: a full cycle is 16 steps, each 1/16000 s,
	 * so the cycle repeats at 1000 Hz. amp=30000 keeps the step peak within
	 * int16 (the blipper then scales it by ~0.25, so the output peak is
	 * well under full scale). */
	const unsigned n = run_signal(gen_wave, 1000.0, 30000.0);

	const double measured = measure_freq(out_left, n, 4096);
	const int peak = measure_peak(out_left, n, 4096);

	printf("  wave 1000 Hz: measured %7.1f Hz, peak %d\n",
	       measured, peak);

	int ok = 1;
	if (fabs(measured - 1000.0) > 20.0)
		ok = 0;
	/* The pattern's peak maps to ~21000 input, ~5250 after the blipper;
	 * require a clearly present signal without demanding a full-scale tone. */
	if (peak < 2000)
		ok = 0;

	check("a 16-step wave comes out at its step rate", ok);
}

int main(void)
{
	printf("square waves:\n");
	check_square(440.0);
	check_square(880.0);
	check_square(1000.0);

	printf("\nnoise:\n");
	check_noise();

	printf("\nwave channel:\n");
	check_wave();

	printf("\ninstrument: %s\n", failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
