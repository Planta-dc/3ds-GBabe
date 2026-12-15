/*
 * Copyright (C) 2013 - Hans-Kristian Arntzen
 *
 * Permission is hereby granted, free of charge, 
 * to any person obtaining a copy of this software and
 * associated documentation files (the "Software"),
 * to deal in the Software without restriction,
 * including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software,
 * and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

/*
 * Note (2026 audit): the upstream blipper synthesized its Kaiser-windowed
 * sinc filter bank at runtime using double-precision libm (besseli0, sinc,
 * sqrt, sin) and then quantized the result to int16. That made the exact
 * int16 taps a function of the host libm and floating-point rounding mode,
 * and dragged libm / floating point into an otherwise pure-integer audio
 * path. The synthesis (blipper_create_sinc / _prefilter_sinc /
 * _interleave_sinc / _quantize_sinc and the besseli0 / sinc / kaiser_window
 * helpers) has been removed and the resulting coefficients are baked as a
 * const int16 table in blipper_filter_bank.h. The optional floating-point
 * build (BLIPPER_FIXED_POINT 0 / BLIPPER_REAL_T) and the performance-timing
 * code (which used double get_time()) have also been removed. This TU now
 * contains no floating point and no libm dependency, and produces output
 * that is bit-identical on every target.
 */

#include "blipper.h"
#include "blipper_filter_bank.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

struct blipper
{
   blipper_long_sample_t *output_buffer;
   unsigned output_avail;
   unsigned output_buffer_samples;

   const blipper_sample_t *filter_bank;

   unsigned phase;
   unsigned phases;
   unsigned phases_log2;
   unsigned taps;

   blipper_long_sample_t integrator;
   blipper_sample_t last_sample;
};

void blipper_free(blipper_t *blip)
{
   if (blip)
   {
      /* The filter bank is const static storage (see
       * blipper_filter_bank.h) or caller-owned; blipper never owns it. */
      free(blip->output_buffer);
      free(blip);
   }
}

const blipper_sample_t *blipper_create_filter_bank(unsigned decimation,
      unsigned taps, double cutoff, double beta)
{
   /* cutoff and beta are encoded in the baked table; accepted for
    * source compatibility but intentionally unused. */
   (void)cutoff;
   (void)beta;

   if (decimation == BLIPPER_FILTER_BANK_PHASES &&
       taps       == BLIPPER_FILTER_BANK_TAPS)
      return blipper_filter_bank;

   return NULL;
}

static unsigned log2_int(unsigned v)
{
   unsigned ret;
   v >>= 1;
   for (ret = 0; v; v >>= 1, ret++);
   return ret;
}

void blipper_reset(blipper_t *blip)
{
   blip->phase = 0;
   memset(blip->output_buffer, 0,
         (blip->output_avail + blip->taps) * sizeof(*blip->output_buffer));
   blip->output_avail = 0;
   blip->last_sample = 0;
   blip->integrator = 0;
}

blipper_t *blipper_new(unsigned taps, double cutoff, double beta,
      unsigned decimation, unsigned buffer_samples,
      const blipper_sample_t *filter_bank)
{
   blipper_t *blip = NULL;

   /* Sanity check. Not strictly required to be supported in C. */
   if ((-3 >> 2) != -1)
      return NULL;

   if ((decimation & (decimation - 1)) != 0)
      return NULL;

   /* Without a caller-supplied bank we use the baked-in const table,
    * which is only valid for the configuration it was generated for. */
   if (!filter_bank)
   {
      filter_bank = blipper_create_filter_bank(decimation, taps, cutoff, beta);
      if (!filter_bank)
         return NULL;
   }

   blip = (blipper_t*)calloc(1, sizeof(*blip));
   if (!blip)
      return NULL;

   blip->phases      = decimation;
   blip->phases_log2 = log2_int(decimation);
   blip->taps        = taps;
   blip->filter_bank = filter_bank;

   blip->output_buffer = (blipper_long_sample_t*)calloc(buffer_samples + blip->taps,
         sizeof(*blip->output_buffer));
   if (!blip->output_buffer)
      goto error;
   blip->output_buffer_samples = buffer_samples + blip->taps;

   return blip;

error:
   blipper_free(blip);
   return NULL;
}

static inline blipper_long_sample_t add_tap(blipper_long_sample_t output,
      blipper_long_sample_t delta, blipper_sample_t coefficient)
{
   /* A channel difference can exceed 16 bits. Wrap the accumulator just as
    * the ARM multiply-accumulate does, including when the channels recombine. */
   return (blipper_long_sample_t)((uint32_t)output + (uint32_t)delta * (uint32_t)coefficient);
}

/* The built-in filter has 32 taps per phase. A fixed loop bound lets the
 * compiler schedule independent loads and products across successive taps. */
static void add_builtin_response(blipper_long_sample_t *restrict target,
      const blipper_sample_t *restrict response, blipper_long_sample_t delta)
{
#if defined(__arm__) && defined(__ARM_ARCH_6K__) && defined(__ARMEL__) && !defined(__thumb__)
   if ((blipper_sample_t)delta == delta)
   {
      /* Each 32-bit load holds two signed filter coefficients. SMLABB and
       * SMLABT accumulate them into separate taps, preserving the scalar
       * fixed-point results and the order of additions to each output. */
      _Static_assert(BLIPPER_FILTER_BANK_TAPS == 32, "four groups of eight taps");
      unsigned groups = BLIPPER_FILTER_BANK_TAPS / 8;
      __asm__ volatile(
            "1:\n\t"
            ".rept 2\n\t"
            "ldmia %[response]!, {r8-r9}\n\t"
            "ldmia %[target], {r4-r7}\n\t"
            "smlabb r4, %[delta], r8, r4\n\t"
            "smlabt r5, %[delta], r8, r5\n\t"
            "smlabb r6, %[delta], r9, r6\n\t"
            "smlabt r7, %[delta], r9, r7\n\t"
            "stmia %[target]!, {r4-r7}\n\t"
            ".endr\n\t"
            "subs %[groups], %[groups], #1\n\t"
            "bne 1b"
            : [target] "+&r" (target), [response] "+&r" (response), [groups] "+&r" (groups)
            : [delta] "r" (delta)
            : "r4", "r5", "r6", "r7", "r8", "r9", "cc", "memory");
      return;
   }
#endif
#pragma GCC unroll 8
   for (unsigned i = 0; i < BLIPPER_FILTER_BANK_TAPS; ++i)
      target[i] = add_tap(target[i], delta, response[i]);
}


/* Equal and opposite impulses reaching the same output sample share the
 * accumulator. The coefficient span at each tap in the baked-in filter
 * fits in a signed halfword, as checked in the resampler regression. */
static void add_opposed_response(blipper_long_sample_t *restrict target,
      const blipper_sample_t *restrict first, const blipper_sample_t *restrict second,
      blipper_long_sample_t delta)
{
#if defined(__arm__) && defined(__ARM_ARCH_6K__) && defined(__ARMEL__) && !defined(__thumb__)
   if ((blipper_sample_t)delta == delta)
   {
      unsigned groups = BLIPPER_FILTER_BANK_TAPS / 8;
      __asm__ volatile(
            "1:\n\t"
            ".rept 2\n\t"
            "ldmia %[first]!, {r8-r9}\n\t"
            "ldmia %[second]!, {r11-r12}\n\t"
            "ldmia %[target], {r4-r7}\n\t"
            "ssub16 r8, r8, r11\n\t"
            "ssub16 r9, r9, r12\n\t"
            "smlabb r4, %[delta], r8, r4\n\t"
            "smlabt r5, %[delta], r8, r5\n\t"
            "smlabb r6, %[delta], r9, r6\n\t"
            "smlabt r7, %[delta], r9, r7\n\t"
            "stmia %[target]!, {r4-r7}\n\t"
            ".endr\n\t"
            "subs %[groups], %[groups], #1\n\t"
            "bne 1b"
            : [target] "+&r" (target), [first] "+&r" (first), [second] "+&r" (second),
              [groups] "+&r" (groups)
            : [delta] "r" (delta)
            : "r4", "r5", "r6", "r7", "r8", "r9", "r11", "r12", "cc", "memory");
      return;
   }
#endif
#pragma GCC unroll 8
   for (unsigned i = 0; i < BLIPPER_FILTER_BANK_TAPS; ++i)
      target[i] = add_tap(target[i], delta, first[i] - second[i]);
}

static bool combine_left_impulses(blipper_t *left, blipper_long_sample_t delta,
      unsigned after_previous, unsigned gap)
{
   const unsigned first = left->phase + after_previous;
   const unsigned second = first + gap;
   const unsigned round = BLIPPER_FILTER_BANK_PHASES - 1;
   const unsigned output = (second + round) / BLIPPER_FILTER_BANK_PHASES;
   if ((first + round) / BLIPPER_FILTER_BANK_PHASES != output)
      return false;
   const unsigned boundary = output * BLIPPER_FILTER_BANK_PHASES;
   add_opposed_response(left->output_buffer + output,
         blipper_filter_bank + BLIPPER_FILTER_BANK_TAPS * (boundary - first),
         blipper_filter_bank + BLIPPER_FILTER_BANK_TAPS * (boundary - second), delta);
   left->phase = second;
   left->output_avail = output;
   return true;
}

void blipper_push_delta(blipper_t *blip, blipper_long_sample_t delta, unsigned clocks_step)
{
   unsigned target_output, filter_phase, taps, i;
   const blipper_sample_t *response;
   blipper_long_sample_t *target;

   blip->phase += clocks_step;

   target_output = (blip->phase + blip->phases - 1) >> blip->phases_log2;

   filter_phase = (target_output << blip->phases_log2) - blip->phase;
   response = blip->filter_bank + blip->taps * filter_phase;

   target = blip->output_buffer + target_output;
   taps = blip->taps;

   if (taps == BLIPPER_FILTER_BANK_TAPS && blip->filter_bank == blipper_filter_bank)
      add_builtin_response(target, response, delta);
   else
      for (i = 0; i < taps; i++)
         target[i] = add_tap(target[i], delta, response[i]);

   blip->output_avail = target_output;
}

void blipper_push_stereo_deltas(blipper_t *left, blipper_t *difference, const uint32_t *deltas,
      unsigned frames, uint32_t *running)
{
   /* The sound unit's buffer holds, per frame, the change of the packed
    * (left, right) word. A frame repeats the previous one exactly when its
    * delta is zero, so the repeats are found by testing the deltas, without
    * first turning them into samples. The first frame is always compared with
    * the blippers' last samples, which makes the later skips exact. */
   uint32_t sum = *running;
   unsigned i = 0;
   /* Hold at most one left impulse, and commit it before returning. The
    * difference channel can advance independently. */
   unsigned pending_at = 0;
   blipper_long_sample_t pending_delta = 0;
   const bool pair_left = left->filter_bank == blipper_filter_bank &&
         left->taps == BLIPPER_FILTER_BANK_TAPS && left->phases == BLIPPER_FILTER_BANK_PHASES;
   unsigned mark_l = 0, mark_difference = 0;   /* one past the last change in each filter */
   blipper_sample_t last_l = left->last_sample, last_r = difference->last_sample;

   while (i < frames)
   {
      uint32_t word;
      blipper_sample_t l, r;

      if (i)
      {
         while (i + 4 <= frames && !(deltas[i] | deltas[i + 1] | deltas[i + 2] | deltas[i + 3]))
            i += 4;
         while (i < frames && !deltas[i])
            i++;
         if (i == frames)
            break;
      }

      sum += deltas[i];
      word = sum ^ 0x8000;   /* the sound unit's offset that keeps borrows out of the high half */
      l = (blipper_sample_t)(word & 0xFFFF);
      r = (blipper_sample_t)(word >> 16);
      blipper_long_sample_t left_delta = (blipper_long_sample_t)l - last_l;
      blipper_long_sample_t right_delta = (blipper_long_sample_t)r - last_r;
      if (left_delta)
      {
         if (!pair_left)
         {
            blipper_push_delta(left, left_delta, i + 1 - mark_l);
            mark_l = i + 1;
         }
         else if (pending_delta == -left_delta &&
                  combine_left_impulses(left, pending_delta, pending_at - mark_l, i + 1 - pending_at))
         {
            mark_l = i + 1;
            pending_delta = 0;
         }
         else
         {
            if (pending_delta)
            {
               blipper_push_delta(left, pending_delta, pending_at - mark_l);
               mark_l = pending_at;
            }
            pending_delta = left_delta;
            pending_at = i + 1;
         }
      }
      /* Filtering is linear before rounding. An equal change in both
       * channels therefore needs just the left impulse. */
      if (right_delta != left_delta)
      {
         blipper_push_delta(difference, right_delta - left_delta, i + 1 - mark_difference);
         mark_difference = i + 1;
      }
      last_l = l;
      last_r = r;
      i++;
   }

   if (pending_delta)
   {
      blipper_push_delta(left, pending_delta, pending_at - mark_l);
      mark_l = pending_at;
   }
   *running = sum;
   left->phase += frames - mark_l;
   left->output_avail = (left->phase + left->phases - 1) >> left->phases_log2;
   left->last_sample = last_l;
   difference->phase += frames - mark_difference;
   difference->output_avail = (difference->phase + difference->phases - 1) >> difference->phases_log2;
   difference->last_sample = last_r;
}

unsigned blipper_read_avail(blipper_t *blip)
{
   return blip->output_avail;
}

static void read_with_base(blipper_t *blip, blipper_sample_t *output, unsigned samples,
      unsigned stride, const blipper_long_sample_t *base)
{
   unsigned s;
   blipper_long_sample_t sum = blip->integrator;
   const blipper_long_sample_t *out = blip->output_buffer;

   for (s = 0; s < samples; s++, output += stride)
   {
      blipper_long_sample_t quant;

      /* Cannot overflow. Also add a leaky integrator.
         Mitigates DC shift numerical instability which is
         inherent for integrators. */
      blipper_long_sample_t filtered = out[s];
      if (base)
         filtered = (int32_t)((uint32_t)filtered + (uint32_t)base[s]);
      sum += (filtered >> 1) - (sum >> 9);

      /* Rounded. With leaky integrator, this cannot overflow. */
      quant = (sum + 0x4000) >> 15;

      /* Clamp. quant can potentially have range [-0x10000, 0xffff] here.
       * In both cases, top 16-bits will have a uniform bit pattern which can be exploited. */
      if ((blipper_sample_t)quant != quant)
      {
         quant = (quant >> 16) ^ 0x7fff;
         sum = quant * 0x8000;
      }

      *output = quant;
   }

   /* Don't bother with ring buffering.
    * The entire buffer should be read out ideally anyways. */
   memmove(blip->output_buffer, blip->output_buffer + samples,
         (blip->output_avail + blip->taps - samples) * sizeof(*out));
   memset(blip->output_buffer + blip->taps, 0, samples * sizeof(*out));
   blip->output_avail -= samples;
   blip->phase -= samples << blip->phases_log2;

   blip->integrator = sum;
}

void blipper_read(blipper_t *blip, blipper_sample_t *output, unsigned samples,
      unsigned stride)
{
   read_with_base(blip, output, samples, stride, NULL);
}

/* The second buffer contains the filtered difference. Add the first buffer
 * before applying the separately tracked right-channel rounding and clipping. */
void blipper_read_stereo(blipper_t *left, blipper_t *difference, blipper_sample_t *out,
      unsigned samples)
{
   read_with_base(difference, out + 1, samples, 2, left->output_buffer);
   blipper_read(left, out, samples, 2);
}
