/**
 * Variable-rate cubic resampler for the audio FIFO. See include/resamp.h for
 * why the port needs one at all.
 *
 * MIT licensed.
 */
#include "resamp.h"

/* +-20 %: the range is set by which mistake is worse. A console running a Game
 * Boy Color game at 55 fps is a game running at 92 %, and its sound should slow
 * down with it - that is what the hardware being imitated does when it is short
 * of time. Refusing to correct past 4 % (which is what this did) does not keep
 * the pitch right, it drains the queue and turns a slightly slow game into a
 * stream of holes, which is exactly what the console log was showing. */
#define STEP_MIN  (RESAMP_UNITY - RESAMP_UNITY / 5)
#define STEP_MAX  (RESAMP_UNITY + RESAMP_UNITY / 5)

/* Level trim: a queue a whole target too full asks for 1/64 (1.6 %) on top of
 * the measured rate. Deliberately slow - the rate is measured, not inferred
 * from the level, and the level sawtooths by a whole block as blocks are
 * submitted, so this exists only to remove bias between the two clocks. */
#define TRIM_GAIN 64

/* Inside this band the rate is exactly 1:1 and nothing is resampled at all, so
 * a console that is keeping up gets bit-exact audio through here: a sample in is
 * a sample out, no interpolation, no rounding. Half a percent is invisible in
 * pitch terms and wide enough to swallow the small permanent offset the level
 * trim settles at (the queue's natural mean is not exactly its target, because
 * when a block is submitted is a deadline and not a tick). */
#define SNAP (RESAMP_UNITY / 200)

int32_t resamp_control_step(int32_t fill_ema, int32_t target, int32_t rate_q16)
{
	if (target <= 0)
		return RESAMP_UNITY;

	/* Feedforward: the rate the emulator is actually producing samples at,
	 * already in the units resamp_run() wants. This used to be inferred from
	 * the queue level instead, and the queue level is a sawtooth - it drops a
	 * whole 1024-frame block every 31 ms - so the loop spent its life pinned
	 * against the clamps, modulating the pitch by several percent at the
	 * block rate. Measured on the host, a full-speed console was being
	 * stretched 0.5 % on average with a 5 % peak-to-peak wobble. */
	int64_t step = (rate_q16 > 0) ? rate_q16 : RESAMP_UNITY;

	/* Feedback: the slow bias, from a level that has been smoothed far
	 * longer than the block period (see audio_rate_step()). */
	step += ((int64_t)(fill_ema - target) * RESAMP_UNITY) /
		((int64_t)target * TRIM_GAIN);

	if (step > RESAMP_UNITY - SNAP && step < RESAMP_UNITY + SNAP)
		step = RESAMP_UNITY;
	if (step < STEP_MIN)
		step = STEP_MIN;
	if (step > STEP_MAX)
		step = STEP_MAX;
	return (int32_t)step;
}

void resamp_reset(resamp *r)
{
	r->step = RESAMP_UNITY;
	r->pos = 0;
	r->carry[0] = r->carry[1] = 0;
	r->started = false;
}

void resamp_set_step(resamp *r, int32_t step_q16)
{
	if (step_q16 < STEP_MIN)
		step_q16 = STEP_MIN;
	if (step_q16 > STEP_MAX)
		step_q16 = STEP_MAX;
	r->step = step_q16;
}

/* Catmull-Rom cubic interpolation. Given four control points p0, p1, p2, p3
 * and a fraction t in [0, 1), interpolate between p1 and p2.
 *
 * Linear interpolation (the previous implementation) is a triangular filter:
 * it attenuates high frequencies severely and introduces aliasing when the
 * step is not 1:1, which is exactly the regime this resampler operates in
 * (97% speed means step ~0.97). The result was a hollow, phasey sound with
 * audible harshness. Cubic interpolation has a much flatter passband and
 * far less aliasing, at the cost of a few more multiplies per sample.
 *
 * The formula is the standard Catmull-Rom spline:
 *   result = 0.5 * ((2*p1) + (-p0+p2)*t + (2*p0-5*p1+4*p2-p3)*t^2
 *                    + (-p0+3*p1-3*p2+p3)*t^3)
 * computed in fixed-point Q16.16 with t in 1/256ths.
 */
static int16_t cubic_lerp(int16_t p0, int16_t p1, int16_t p2, int16_t p3,
                          int32_t frac)
{
	/* t in Q16.16: frac is in 1/256, so t_q16 = frac * 256. */
	int32_t t_q16 = frac * 256;

	/* t^2 and t^3 in Q16.16. */
	int64_t t2_q16 = ((int64_t)t_q16 * t_q16) >> 16;
	int64_t t3_q16 = (t2_q16 * t_q16) >> 16;

	int64_t c0 = (int32_t)(-p0 + p2);
	int64_t c1 = (int32_t)(2 * p0 - 5 * p1 + 4 * p2 - p3);
	int64_t c2 = (int32_t)(-p0 + 3 * p1 - 3 * p2 + p3);

	/* result = p1 + 0.5*c0*t + 0.5*c1*t^2 + 0.5*c2*t^3
	 *
	 * All terms in Q16.16:
	 *   p1 * 65536
	 *   + (c0 * t_q16) / 2
	 *   + (c1 * t2_q16) / 2
	 *   + (c2 * t3_q16) / 2
	 */
	int64_t result = (int64_t)(int32_t)p1 * 65536;
	result += (c0 * t_q16) / 2;
	result += (c1 * t2_q16) / 2;
	result += (c2 * t3_q16) / 2;

	result >>= 16;

	if (result > 32767) return 32767;
	if (result < -32768) return -32768;
	return (int16_t)result;
}

unsigned resamp_run(resamp *r, const int16_t *in, unsigned frames,
		    int16_t *out, unsigned out_cap)
{
	if (frames == 0 || out_cap == 0 || r->step <= 0)
		return 0;

	/* Virtual array (same layout as the original linear resampler):
	 *   index 0: carry (last frame of the previous block)
	 *   index 1: in[0]
	 *   index 2: in[1]
	 *   ...
	 * So in[i] is at virtual index i + 1.
	 *
	 * pos starts at RESAMP_UNITY (1.0) so idx=1, and the first output is
	 * p1 = virtual[1] = in[0]. This matches the linear resampler exactly,
	 * so at 1:1 the output stream is bit-identical.
	 *
	 * For cubic we need 4 points: p0 = virtual[idx-1], p1 = virtual[idx],
	 * p2 = virtual[idx+1], p3 = virtual[idx+2]. Two edge cases need
	 * clamping:
	 *   idx = 0:       p0 = virtual[-1] doesn't exist -> clamp p0 = p1
	 *   idx = frames-1: p3 = virtual[frames+1] doesn't exist -> clamp p3 = p2
	 * Each block has at most one sample at each edge, so the clamped
	 * quadratic degeneracy is inaudible (31 ms apart).
	 */
	if (!r->started)
	{
		/* At stream start, carry = in[0] so the first output (idx=1,
		 * frac=0, p1 = virtual[1] = in[0]) is correct, and the carry
		 * itself is the same value (no discontinuity). */
		r->carry[0] = in[0];
		r->carry[1] = in[1];
		r->pos = RESAMP_UNITY;
		r->started = true;
	}

	unsigned written = 0;
	int32_t pos = r->pos;

	for (;;)
	{
		const uint32_t idx = (uint32_t)(pos >> 16);

		/* Stop at the same point as the linear resampler: idx >= frames
		 * means p2 = virtual[idx+1] = in[idx] would be past the block. */
		if (idx >= frames || written >= out_cap)
			break;

		const int32_t frac = (pos >> 8) & 0xFF;

		/* Read virtual[idx-1], virtual[idx], virtual[idx+1], virtual[idx+2]
		 * into p0, p1, p2, p3. virtual[0] = carry, virtual[k] = in[k-1]
		 * for k >= 1. */
		int16_t p0_l, p0_r, p1_l, p1_r, p2_l, p2_r, p3_l, p3_r;

		if (idx == 0)
		{
			/* p0 doesn't exist: clamp to p1. */
			p1_l = r->carry[0]; p1_r = r->carry[1];
			p0_l = p1_l;         p0_r = p1_r;
			p2_l = in[0];        p2_r = in[1];
			p3_l = in[2];        p3_r = in[3];
		}
		else if (idx == 1)
		{
			/* p0 = carry, p1 = in[0], p2 = in[1], p3 = in[2] */
			p0_l = r->carry[0]; p0_r = r->carry[1];
			p1_l = in[0];        p1_r = in[1];
			p2_l = in[2];        p2_r = in[3];
			p3_l = in[4];        p3_r = in[5];
		}
		else if (idx + 1 >= frames)
		{
			/* Last output of the block: p3 doesn't exist, clamp to p2.
			 * p0 = in[idx-2], p1 = in[idx-1], p2 = in[idx], p3 = p2. */
			p0_l = in[(idx - 2) * 2];     p0_r = in[(idx - 2) * 2 + 1];
			p1_l = in[(idx - 1) * 2];     p1_r = in[(idx - 1) * 2 + 1];
			p2_l = in[idx * 2];           p2_r = in[idx * 2 + 1];
			p3_l = p2_l;                  p3_r = p2_r;
		}
		else
		{
			/* All four points are real samples.
			 * p0 = in[idx-2], p1 = in[idx-1], p2 = in[idx], p3 = in[idx+1] */
			p0_l = in[(idx - 2) * 2];     p0_r = in[(idx - 2) * 2 + 1];
			p1_l = in[(idx - 1) * 2];     p1_r = in[(idx - 1) * 2 + 1];
			p2_l = in[idx * 2];           p2_r = in[idx * 2 + 1];
			p3_l = in[(idx + 1) * 2];     p3_r = in[(idx + 1) * 2 + 1];
		}

		out[written * 2]     = cubic_lerp(p0_l, p1_l, p2_l, p3_l, frac);
		out[written * 2 + 1] = cubic_lerp(p0_r, p1_r, p2_r, p3_r, frac);
		written++;

		pos += r->step;
	}

	/* The next block's virtual[0] is this block's last frame. */
	r->carry[0] = in[(frames - 1) * 2];
	r->carry[1] = in[(frames - 1) * 2 + 1];

	/* pos is measured from the start of the virtual array. After consuming
	 * `frames` input frames, the virtual array has advanced by `frames`, so
	 * shift pos by frames * 65536. */
	r->pos = pos - (int32_t)(frames << 16);

	/* Defensive: a wildly large step could leave the position past the block
	 * (only reachable if the clamp above is ever removed). */
	if (r->pos < 0)
		r->pos = 0;

	return written;
}
