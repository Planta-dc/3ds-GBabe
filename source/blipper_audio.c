/** BreadBox blipper FIR resampler for 3ds-GBabe's audio pipeline.
 * See include/blipper_audio.h.
 *
 * MIT licensed (blipper.c is Expat/MIT, filter bank generated from it). */
#include "blipper_audio.h"

#include "../third_party/blipper/blipper.h"
#include "../third_party/blipper/blipper_filter_bank.h"

#include <string.h>

/* Process the input in chunks of this many samples. The blipper's
 * blipper_push_stereo_deltas takes a frame count, and we need a stack
 * array for the deltas. 2064 matches the backend's runFor() step size;
 * larger blocks are split into multiple calls (state carries across). */
#define BLIPPER_CHUNK 2064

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

void blipper_audio_push(blipper_audio *ba, const uint32_t *deltas,
                        unsigned frames)
{
    blipper_t *left = ba->left;
    blipper_t *diff = ba->difference;

    if (left == NULL || diff == NULL)
        return;

    /* The PSG is in delta output mode (setSoundDeltaOutput(true)), so
     * the buffer already holds raw per-sample deltas. No prefix-sum
     * recovery is needed - pass them straight to the blipper.
     *
     * The running sum (before XOR) is tracked by the PSG itself and
     * exposed via GB::soundRunningSum(). The blipper updates it in
     * place across calls.
     *
     * `deltas` is the caller's contiguous buffer (sound_buf from
     * runFor()), so no copy is needed. The blipper reads it in place.
     * Process in chunks only because blipper_push_stereo_deltas has
     * a per-call limit; the pointer advances instead of copying. */
    unsigned i = 0;

    while (i < frames)
    {
        unsigned n = frames - i;
        if (n > BLIPPER_CHUNK)
            n = BLIPPER_CHUNK;

        /* The blipper starts with ba->running_sum (the running sum
         * before the first delta of this chunk) and updates it to the
         * running sum after the last delta. */
        blipper_push_stereo_deltas(left, diff, deltas + i, n,
                                   &ba->running_sum);

        i += n;
    }
}

unsigned blipper_audio_drain(blipper_audio *ba, int16_t *out,
                            unsigned out_frames)
{
    blipper_t *left = ba->left;
    blipper_t *diff = ba->difference;

    if (left == NULL || diff == NULL)
        return 0;

    /* Read out what's available, up to the requested frame count. */
    unsigned avail = blipper_read_avail(left);
    if (avail > out_frames)
        avail = out_frames;

    if (avail > 0)
        blipper_read_stereo(left, diff, out, avail);

    /* Compensate the blipper's designed -8.5 dB passband gain. The
     * baked filter bank was designed for gambatte-libretro's audio
     * callback, which has its own gain stage downstream. 3ds-GBabe
     * feeds the output straight to CSND at 16-bit, so without
     * compensation the signal sits ~8.5 dB below where the previous
     * decimator chain left it - close enough to the 16-bit quantization
     * floor that the noise is audible as static.
     *
     * +8.5 dB = gain x 2.66. Saturating to int16: the blipper's own
     * output is already clamped, and a full-scale input produces
     * ~±11500, so x2.66 gives ~±30600, within range. */
    for (unsigned i = 0; i < avail; i++)
    {
        int32_t l = (int32_t)out[i * 2];
        int32_t r = (int32_t)out[i * 2 + 1];

        l = l * 266 / 100;
        r = r * 266 / 100;

        if (l > 32767) l = 32767;
        else if (l < -32768) l = -32768;
        if (r > 32767) r = 32767;
        else if (r < -32768) r = -32768;

        out[i * 2]     = (int16_t)l;
        out[i * 2 + 1] = (int16_t)r;
    }

    return avail;
}

unsigned blipper_audio_run(blipper_audio *ba, const uint32_t *deltas,
                           unsigned frames, int16_t *out, unsigned out_frames)
{
    blipper_audio_push(ba, deltas, frames);
    return blipper_audio_drain(ba, out, out_frames);
}
