/** BreadBox blipper FIR resampler for 3ds-GBabe's audio pipeline.
 * See include/blipper_audio.h.
 *
 * MIT licensed (blipper.c is Expat/MIT, filter bank generated from it). */
#include "blipper_audio.h"

#include "../third_party/blipper/blipper.h"
#include "../third_party/blipper/blipper_filter_bank.h"

#include <string.h>

void blipper_audio_init(blipper_audio *ba)
{
    /* The blipper's baked filter bank is for (decimation=64, taps=32).
     * cutoff/beta are encoded in the table and accepted for compatibility. */
    const blipper_sample_t *bank = blipper_create_filter_bank(
        BLIPPER_DECIMATION, BLIPPER_FILTER_BANK_TAPS, 0.85, 6.5);

    ba->left = blipper_new(BLIPPER_FILTER_BANK_TAPS, 0.85, 6.5,
                           BLIPPER_DECIMATION, 4096, bank);
    ba->difference = blipper_new(BLIPPER_FILTER_BANK_TAPS, 0.85, 6.5,
                                 BLIPPER_DECIMATION, 4096, bank);
    ba->running_sum = 0x8000;

    if (ba->left == NULL || ba->difference == NULL)
        return;

    blipper_reset(ba->left);
    blipper_reset(ba->difference);
}

unsigned blipper_audio_run(blipper_audio *ba, const uint32_t *samples,
                           unsigned frames, int16_t *out, unsigned out_frames)
{
    blipper_t *left = ba->left;
    blipper_t *diff = ba->difference;

    if (left == NULL || diff == NULL)
        return 0;

    /* The PSG produces prefix-summed samples: output[i] = (running_sum += delta) ^ 0x8000,
     * where running_sum carries across calls (it is the PSG's rsum_).
     *
     * The blipper expects raw deltas and a running sum (before XOR). We recover
     * both from the output:
     *   sum[i]     = output[i] ^ 0x8000   (running sum after this delta)
     *   delta[i]   = sum[i] - sum[i-1]   (with sum[-1] = base_sum from prev call)
     *   running    = sum[last]          (carried to next call) */
    uint32_t base_sum = ba->running_sum;
    uint32_t prev_sum = base_sum;
    uint32_t deltas[2064];

    if (frames > 2064)
        frames = 2064;

    for (unsigned i = 0; i < frames; i++) {
        uint32_t sum = samples[i] ^ 0x8000;
        deltas[i] = sum - prev_sum;
        prev_sum = sum;
    }

    ba->running_sum = prev_sum;

    /* Push the deltas into the blipper pair. The blipper reconstructs the
     * sample values from running_sum + deltas, computes per-channel deltas,
     * and filters them. */
    blipper_push_stereo_deltas(left, diff, deltas, frames, &ba->running_sum);

    /* Read out what's available, up to the requested frame count. */
    unsigned avail = blipper_read_avail(left);
    if (avail > out_frames)
        avail = out_frames;

    if (avail > 0)
        blipper_read_stereo(left, diff, out, avail);

    return avail;
}
