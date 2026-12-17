/**
 * Full-app audio path on the host, driven by a real ROM and paced in real
 * time: emu_load() -> emu_run_frame() x N (one frame every 16.74 ms, like
 * the 3DS) -> the real audio.c pipeline (drift resampler, TSM, CSND ring)
 * against the host's real-time simulated CSND. Prints the audio stats
 * periodically so a stream that starves or stalls shows up.
 *
 *   GBABE_HOST_AUDIO=1 ./gbabe-dmgaudio <rom> [frames]
 *
 * NOT part of the 3DS build.
 */
#include <3ds.h>

#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#include "audio.h"
#include "emu.h"
#include "gb3ds.h"
#include "palette.h"

#ifdef GBABE_HOST_TESTS
#include "audio.h"
void audio_debug_ring(int16_t *out, unsigned frames);
#endif

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        fprintf(stderr, "usage: %s ROM [frames]\n", argv[0]);
        return 2;
    }

    const int frames = (argc > 2) ? atoi(argv[2]) : 600;
    /* Optional 3rd arg: console speed as a fraction of real time
     * (1.0 = full speed, 0.8 = the emulator takes 20% longer per frame,
     * so the CSND consumes faster than the game produces). */
    const double speed = (argc > 3) ? atof(argv[3]) : 1.0;

    config_defaults();
    palette_init();
    palette_set(g_cfg.palette);

    if (!audio_init())
    {
        fprintf(stderr, "dmgaudio: audio_init failed (set GBABE_HOST_AUDIO=1)\n");
        return 1;
    }
    audio_set_enabled(g_cfg.audio_on);

    const char *err = emu_load(argv[1]);
    if (err != NULL)
    {
        fprintf(stderr, "emu_load: %s\n", err);
        return 1;
    }

    const emu_info *info = emu_get_info();
    printf("loaded: %s (%s), speed=%.2f\n", info->title,
           info->cgb ? "CGB" : "DMG", speed);

    /* Real-time pacing: one emulated frame every 16.74 ms, the Game Boy
     * frame period. The host's simulated CSND consumes the ring in real
     * time, so the resampler/TSM control law sees exactly the timing the
     * 3DS gives it. */
    const u64 frame_ns = (u64)(16740000.0 / speed);
    u64 next_ns = (u64)svcGetSystemTick() * 1000000000ull / SYSCLOCK_ARM11
                  + frame_ns;

    for (int i = 0; i < frames; i++)
    {
        emu_run_frame();

        if (i % 30 == 29 || i == frames - 1)
        {
            audio_stats st;
            audio_get_stats(&st);
#ifdef GBABE_HOST_TESTS
            /* What the CSND is actually playing right now. */
            int16_t heard[512 * 2];
            audio_debug_ring(heard, 512);
            double sq = 0;
            for (int k = 0; k < 512; k++)
                sq += (double)heard[k * 2] * heard[k * 2] +
                      (double)heard[k * 2 + 1] * heard[k * 2 + 1];
            double rms = sqrt(sq / (512 * 2));
            printf("frame %4d: submits=%6u underruns=%4u resyncs=%4u "
                   "dropped=%7u queue=%4u ms fill=%5d/%d rate=%.3f "
                   "stretch=%.1f%% tsm=%u heard_rms=%.1f\n",
                   i + 1, st.submits, st.underruns, st.resyncs, st.dropped,
                   st.queue_ms, st.fill_frames, st.fill_target,
                   st.rate_meas, st.stretch_pct, st.tsm_jumps, rms);
#else
            printf("frame %4d: submits=%6u underruns=%4u resyncs=%4u "
                   "dropped=%7u queue=%4u ms fill=%5d/%d rate=%.3f "
                   "stretch=%.1f%% tsm=%u\n",
                   i + 1, st.submits, st.underruns, st.resyncs, st.dropped,
                   st.queue_ms, st.fill_frames, st.fill_target,
                   st.rate_meas, st.stretch_pct, st.tsm_jumps);
#endif
            fflush(stdout);
        }

        const u64 now_ns = (u64)svcGetSystemTick() * 1000000000ull
                           / SYSCLOCK_ARM11;
        if (now_ns < next_ns)
            svcSleepThread((s64)(next_ns - now_ns));
        else
            next_ns = now_ns + frame_ns;
    }

    audio_stats st;
    audio_get_stats(&st);
    printf("final: submits=%u underruns=%u resyncs=%u dropped=%u queue=%u ms\n",
           st.submits, st.underruns, st.resyncs, st.dropped, st.queue_ms);

    emu_unload();
    audio_exit();
    return 0;
}
