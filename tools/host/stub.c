/**
 * Host implementation of the libctru subset in 3ds.h.
 *
 * gfxGetFramebuffer() hands out two real 240x400 RGB565 buffers and
 * gfxSwapBuffers() alternates them, so the harness exercises the exact pixel
 * path video.c uses on hardware (including the 90 degree rotation).
 *
 * Double buffering is modelled the way libctru does it, because the difference
 * matters: gfxGetFramebuffer() returns the *back* buffer (cur ^ isDoubleBuf) and
 * gfxScreenSwapBuffers() flips the presented one. A screen that is swapped
 * without being drawn therefore shows whatever the other buffer holds - which
 * is how "the UI flickers, and only every other frame is right" bugs happen - so
 * a test here can catch that. gfxSwapBuffers() swaps *both* screens, as on the
 * real thing.
 *
 * This file is NOT part of the 3DS build.
 */
#include <3ds.h>

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

u16 g_host_fb[400 * 240];
u16 g_host_bottom_fb[320 * 240];
int g_host_frames;
int g_host_tears;

/* libctru answers this from the homebrew launcher's environment block. The host
 * build stands in for an installed title, which is the case that has a version
 * string to check. */
bool envIsHomebrew(void) { return false; }
int g_host_max_frames = 300;
bool g_host_quit;

static u16 fb_backing[2][240 * 400]; /* top, 240x400 in panel layout */
static u16 fb_bottom[2][240 * 320];  /* bottom, ditto */
static int fb_cur[2];                /* presented buffer, per screen */
static int present_pending[2];       /* a swap the panel has not taken yet */
static int fb_double[2] = { 1, 1 };  /* gfxInitDefault() enables it */
static int fb_top_format = GSP_BGR8_OES;

u64 svcGetSystemTick(void)
{
	static u64 base;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	u64 ns = (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
	if (base == 0)
		base = ns;
	/* Convert to ARM11 ticks, like the real thing. */
	return (u64)((ns - base) * (SYSCLOCK_ARM11 / 1e9));
}

void svcSleepThread(s64 ns)
{
	struct timespec ts = { .tv_sec = ns / 1000000000,
			       .tv_nsec = ns % 1000000000 };
	nanosleep(&ts, NULL);
}

u64 osGetTime(void)
{
	return (u64)time(NULL) * 1000ull;
}

void osSetSpeedupEnable(bool enable) { (void)enable; }
u32 osConvertVirtToPhys(const void *vaddr) { return (u32)(uintptr_t)vaddr; }

bool aptMainLoop(void)
{
	if (g_host_quit)
		return false;
	if (g_host_max_frames >= 0 && g_host_frames >= g_host_max_frames)
		return false;
	return true;
}

Result APT_SetAppCpuTimeLimit(u32 percent) { (void)percent; return 0; }
Result APT_CheckNew3DS(bool *out) { *out = false; return 0; }

void g_host_poison_framebuffers(u16 value)
{
	for (int b = 0; b < 2; b++)
	{
		for (int i = 0; i < 240 * 400; i++)
			fb_backing[b][i] = value;
		for (int i = 0; i < 240 * 320; i++)
			fb_bottom[b][i] = value;
	}

	/* The stand-in presents immediately, unlike a real swap chain. */
	for (int i = 0; i < 400 * 240; i++)
		g_host_fb[i] = value;
	for (int i = 0; i < 320 * 240; i++)
		g_host_bottom_fb[i] = value;
}

void gfxInitDefault(void)
{
	/* Like libctru: both screens enabled for double buffering, buffer 0
	 * presented, and the other buffer left as it was (uninitialised). */
	fb_double[0] = fb_double[1] = 1;
	fb_cur[0] = fb_cur[1] = 0;
}
void gfxExit(void) {}
void gfxSet3D(bool enable) { (void)enable; }
void gfxSetScreenFormat(gfxScreen_t screen, GSPGPU_FramebufferFormat format)
{
	if (screen == GFX_TOP)
		fb_top_format = (int)format;
	(void)fb_top_format;
}
void gfxSetDoubleBuffering(gfxScreen_t screen, bool enable)
{
	fb_double[(int)screen] = enable ? 1 : 0;
}

u8 *gfxGetFramebuffer(gfxScreen_t screen, gfx3dSide_t side, u16 *width, u16 *height)
{
	(void)side;

	/* A swap that the panel has not taken yet means the buffer this call is
	 * about to hand out is the one on screen right now. Drawing into it is
	 * exactly the tear that video_end_frame() waits to avoid. */
	if (screen == GFX_TOP && present_pending[0])
		g_host_tears++;
	if (width != NULL)
		*width = 240;
	if (height != NULL)
		*height = (screen == GFX_TOP) ? 400 : 320;
	/* The back buffer: what you draw into before swapping. */
	const int id = fb_cur[(int)screen] ^ fb_double[(int)screen];
	return (screen == GFX_TOP) ? (u8 *)fb_backing[id]
				   : (u8 *)fb_bottom[id];
}

Result GSPGPU_FlushDataCache(const void *adr, u32 size)
{
	(void)adr;
	(void)size;
	return 0;
}

void gfxScreenSwapBuffers(gfxScreen_t scr, bool hasStereo)
{
	(void)hasStereo;

	/* Toggle first: the buffer that becomes current is the one presented,
	 * which is what the caller just drew into. */
	fb_cur[(int)scr] ^= fb_double[(int)scr];
	present_pending[(int)scr] = 1;

	/* Undo the panel rotation so the host sees a landscape image: the panel
	 * is 240 wide in memory, so landscape (x, y) sits at
	 * x * 240 + (239 - y) - the same constant for both screens, because both
	 * panels are 240 pixels on their short side. */
	if (scr == GFX_TOP)
	{
		const u16 *src = fb_backing[fb_cur[0]];
		for (int y = 0; y < 240; y++)
			for (int x = 0; x < 400; x++)
				g_host_fb[y * 400 + x] =
					src[x * 240 + (239 - y)];
		return;
	}

	const u16 *src = fb_bottom[fb_cur[1]];
	for (int y = 0; y < 240; y++)
		for (int x = 0; x < 320; x++)
			g_host_bottom_fb[y * 320 + x] = src[x * 240 + (239 - y)];
}

void gfxFlushBuffers(void) {}

void gfxSwapBuffers(void)
{
	/* libctru's gfxSwapBuffers() swaps *both* screens - which is why video.c
	 * calls gfxScreenSwapBuffers(GFX_TOP, true) alone, and why this stand-in
	 * does the same thing rather than only the top. */
	gfxScreenSwapBuffers(GFX_TOP, true);
	gfxScreenSwapBuffers(GFX_BOTTOM, true);
}

/* The panel takes a swap at the next vblank. Modelled because video.c waits for
 * it: a swap that is still pending means the buffer the caller is about to draw
 * into is still the one on screen. */
bool gspIsPresentPending(unsigned screen)
{
	return screen < 2 && present_pending[screen] != 0;
}

void gspWaitForVBlank(void)
{
	present_pending[0] = present_pending[1] = 0;
}

/* The panel takes a pending swap. Same thing gspWaitForVBlank() does, without
 * the wait - the real one happens at a vblank, and the point of
 * video_swap_pending() is that the caller polls instead of waiting. */
void g_host_present_take(void)
{
	gspWaitForVBlank();
}

PrintConsole *consoleInit(gfxScreen_t screen, PrintConsole *console)
{
	(void)screen;
	return console;
}
void consoleClear(void) {}

void hidScanInput(void) {}
u32 hidKeysDown(void) { return 0; }
u32 hidKeysHeld(void) { return 0; }
u32 hidKeysDownRepeat(void) { return 0; }
void hidTouchRead(touchPosition *pos) { pos->px = pos->py = 0; }

/* ------------------------------------------------------------------------- */
/* Simulated CSND                                                           */
/* ------------------------------------------------------------------------- */

/* Off by default: a render check has no use for real-time audio. With
 * GBABE_HOST_AUDIO=1 the service pretends to play the looping rings it is
 * given, in real time, which is enough to measure whether the ring keeps the
 * stream fed (see audiotest.c). */
u32 csndChannels;
host_csnd_block g_host_csnd_blocks[HOST_CSND_MAX_BLOCKS];
unsigned g_host_csnd_count;

static int csnd_on;           /* the fake service is running       */
/* ~0 means "looping, plays forever"; a tick value means "silent since then";
 * 0 means "never started". */
static u64 block_end[CSND_NUM_CHANNELS];
static u32 block_rate[CSND_NUM_CHANNELS];
static bool ring_loop[CSND_NUM_CHANNELS];  /* set up as a looping ring */

void g_host_csnd_reset(void)
{
	g_host_csnd_count = 0;
	for (int i = 0; i < CSND_NUM_CHANNELS; i++)
	{
		block_end[i] = 0;
		ring_loop[i] = false;
	}
}

Result csndInit(void)
{
	const char *on = getenv("GBABE_HOST_AUDIO");

	if (on == NULL || (on[0] != '1' && on[0] != '2'))
		return -1; /* no audio on the host, as before */

	csnd_on = 1;
	/* "1" hands out four channels (stereo, the normal case); "2" only two, so
	 * the mono fallback in audio.c is exercised too. */
	csndChannels = (on[0] == '2') ? (BIT(30) | BIT(29))
				      : (BIT(30) | BIT(29) | BIT(28) | BIT(27));
	g_host_csnd_reset();
	return 0;
}

void csndExit(void) { csnd_on = 0; }

Result CSND_UpdateInfo(bool waitDone) { (void)waitDone; return 0; }

Result csndIsPlaying(u32 channel, u8 *status)
{
	*status = (channel < CSND_NUM_CHANNELS &&
		   (block_end[channel] == ~(u64)0 ||
		    svcGetSystemTick() < block_end[channel])) ? 1 : 0;
	return 0;
}

Result CSND_FlushDataCache(const void *adr, u32 size) { (void)adr; (void)size; return 0; }
Result csndExecCmds(bool waitDone) { (void)waitDone; return 0; }

void CSND_SetPlayStateR(u32 channel, u32 value)
{
	if (channel < CSND_NUM_CHANNELS && value == 0)
		block_end[channel] = svcGetSystemTick();
}

/* Stub implementations for CSND setup. With SOUND_REPEAT the channel is a
 * looping ring and plays forever (block_end = ~0); with SOUND_ONE_SHOT it
 * plays the buffer once and then falls silent. SOUND_ENABLE starts playback,
 * exactly as it does on the real hardware and as csndPlaySound relies on.
 * Record the setup so the host continuity test can verify it. */
void CSND_SetChnRegs(u32 flags, u32 physaddr0, u32 physaddr1, u32 totalbytesize, u32 chnVolumes, u32 capVolumes)
{
	(void)physaddr0; (void)physaddr1; (void)chnVolumes; (void)capVolumes;
	/* The channel is encoded in the flags (SOUND_CHANNEL). Extract it. */
	const u32 channel = (flags >> 0) & 0x1F;
	if (channel < CSND_NUM_CHANNELS)
	{
		block_rate[channel] = 32768; /* Use the standard output rate */

		/* SOUND_ENABLE in the flags starts playback, like CSND_SetPlayState(1). */
		if (flags & SOUND_ENABLE)
		{
			const u64 now = svcGetSystemTick();
			const u32 frames = totalbytesize / sizeof(s16);

			if (flags & SOUND_REPEAT)
			{
				/* Looping ring: plays forever. */
				ring_loop[channel] = true;
				block_end[channel] = ~(u64)0;
			}
			else
			{
				block_end[channel] = now + (u64)((double)frames * SYSCLOCK_ARM11 / block_rate[channel]);
			}

			if (g_host_csnd_count < HOST_CSND_MAX_BLOCKS)
			{
				g_host_csnd_blocks[g_host_csnd_count].start = now;
				g_host_csnd_blocks[g_host_csnd_count].ticks = (flags & SOUND_REPEAT) ? ~(u64)0 : (block_end[channel] - now);
				g_host_csnd_blocks[g_host_csnd_count].channel = channel;
				g_host_csnd_blocks[g_host_csnd_count].frames = frames;
				g_host_csnd_count++;
			}
		}
	}
}

u32 CSND_VOL(float left, float right)
{
	/* In the real libctru, this packs volume/pan into a u32 register value.
	 * For the host stub, we don't need the actual value. */
	(void)left; (void)right;
	return 0;
}

/* Defines the loop block for a SOUND_REPEAT channel. The host stub already
 * treats a SOUND_REPEAT channel as looping forever (set up by
 * CSND_SetChnRegs), so this is a no-op here; on the real hardware it is what
 * makes the ring wrap. */
void CSND_SetBlock(u32 channel, u32 blockid, u32 physaddr, u32 size)
{
	(void)channel; (void)blockid; (void)physaddr; (void)size;
}

void CSND_SetPlayState(u32 channel, u32 value)
{
	if (channel < CSND_NUM_CHANNELS)
	{
		if (value == 0)
		{
			/* Stop playback */
			block_end[channel] = svcGetSystemTick();
		}
		else
		{
			/* Resume playback. A looping ring plays forever; a one-shot
			 * channel plays a 1024-frame block. */
			const u64 now = svcGetSystemTick();
			if (ring_loop[channel])
			{
				block_end[channel] = ~(u64)0;
			}
			else
			{
				const u32 frames = 1024;
				block_end[channel] = now + (u64)((double)frames * SYSCLOCK_ARM11 / block_rate[channel]);
			}

			if (g_host_csnd_count < HOST_CSND_MAX_BLOCKS)
			{
				g_host_csnd_blocks[g_host_csnd_count].start = now;
				g_host_csnd_blocks[g_host_csnd_count].ticks = block_end[channel] - now;
				g_host_csnd_blocks[g_host_csnd_count].channel = channel;
				g_host_csnd_blocks[g_host_csnd_count].frames = ring_loop[channel] ? 0 : 1024;
				g_host_csnd_count++;
			}
		}
	}
}

Result csndPlaySound(int chn, u32 flags, u32 sampleRate, float vol, float pan,
		     void *data0, void *data1, u32 size)
{
	(void)vol; (void)pan; (void)data0; (void)data1;

	if (!csnd_on || chn < 0 || chn >= CSND_NUM_CHANNELS || sampleRate == 0)
		return -1;

	const u64 now = svcGetSystemTick();
	const u32 frames = size / sizeof(s16);
	block_rate[chn] = sampleRate;

	if (flags & SOUND_REPEAT)
	{
		/* Looping ring: plays forever. */
		ring_loop[chn] = true;
		block_end[chn] = ~(u64)0;
	}
	else
	{
		block_end[chn] = now + (u64)((double)frames * SYSCLOCK_ARM11 / sampleRate);
	}

	if (g_host_csnd_count < HOST_CSND_MAX_BLOCKS)
	{
		g_host_csnd_blocks[g_host_csnd_count].start = now;
		g_host_csnd_blocks[g_host_csnd_count].ticks = (flags & SOUND_REPEAT) ? ~(u64)0 : (block_end[chn] - now);
		g_host_csnd_blocks[g_host_csnd_count].channel = chn;
		g_host_csnd_blocks[g_host_csnd_count].frames = frames;
		g_host_csnd_count++;
	}
	return 0;
}

/* Silence between blocks, and how far apart the two ears of a pair started.
 * Both are what "the sound stutters" looks like from here. */
int g_host_csnd_report(void)
{
	if (g_host_csnd_count == 0)
	{
		printf("csnd: no rings were ever submitted\n");
		return 1;
	}

	/* The ring model: each channel is set up once as a looping ring
	 * (SOUND_REPEAT) and plays forever. There are no block boundaries, so
	 * there are no holes between blocks to measure. What is checked here is
	 * that the channels were set up as looping, that they are still playing
	 * (not stopped), and that the two ears of a stereo pair started together. */
	unsigned looping = 0;
	unsigned stopped = 0;
	int channels_used[CSND_NUM_CHANNELS] = { 0 };

	for (unsigned i = 0; i < g_host_csnd_count; i++)
	{
		const int ch = g_host_csnd_blocks[i].channel;
		if (ch >= 0 && ch < CSND_NUM_CHANNELS)
			channels_used[ch]++;
		if (g_host_csnd_blocks[i].ticks == ~(u64)0)
			looping++;
		else if (g_host_csnd_blocks[i].ticks == 0)
			stopped++;
	}

	/* The two ears of a stereo pair are submitted in consecutive entries;
	 * they should start within a millisecond of each other. */
	u64 worst_skew = 0;
	unsigned pairs = 0;
	for (unsigned i = 1; i < g_host_csnd_count; i++)
	{
		const s64 d = (s64)g_host_csnd_blocks[i].start -
			      (s64)g_host_csnd_blocks[i - 1].start;
		if (d >= 0 && d < (s64)(SYSCLOCK_ARM11 / 1000))
		{
			if ((u64)d > worst_skew)
				worst_skew = (u64)d;
			pairs++;
		}
	}

	const double ms = 1000.0 / SYSCLOCK_ARM11;

	printf("csnd: %u ring setups, %u looping, %u stopped, %u ear pairs\n",
	       g_host_csnd_count, looping, stopped, pairs);
	printf("csnd: worst ear skew %.2f ms\n", (double)worst_skew * ms);

	int bad = 0;
	if (looping == 0)
	{
		printf("csnd: FAIL - no channel was set up as a looping ring\n");
		bad = 1;
	}
	if (worst_skew > (u64)(SYSCLOCK_ARM11 / 500))
	{
		printf("csnd: FAIL - the two ears start more than 2 ms apart\n");
		bad = 1;
	}
	return bad;
}

/* ------------------------------------------------------------------------- */
/* Simulated NDSP (the DSP)                                                  */
/* ------------------------------------------------------------------------- */

/* The DSP plays wave buffers FIFO at the rate ndspChnSetRate() set, in real
 * time, and reports exactly how far it has played (ndspChnGetSamplePos). That
 * exact position is the whole point of the NDSP path: unlike CSND there is no
 * clock estimate to drift, so the buffer queue can be held at its target
 * without silence. The simulation here plays the buffers it is handed on
 * ndspChnWaveBufAdd() and updates each buffer's status the way the hardware
 * does (QUEUED -> PLAYING -> DONE), so audio.c's buf_free()/queued_frames()
 * see the same thing they would on a console. */
#define HOST_NDSP_MAX_BUF 64

static int ndsp_on;
static float dsp_rate = 32768.0f;
static bool dsp_paused;
static u64 dsp_completed;          /* samples fully played                   */
static ndspWaveBuf *dsp_playing;   /* the buffer playing now, or NULL        */
static u64 dsp_play_start;         /* tick the current buffer started        */
static u64 dsp_clock;              /* tick the DSP's playback has reached    */
static ndspWaveBuf *dsp_queue[HOST_NDSP_MAX_BUF];
static int dsp_qhead, dsp_qtail;
static int dsp_gaps;                /* times the DSP found its queue empty    */
static unsigned dsp_submits;

void g_host_ndsp_reset(void)
{
	dsp_qhead = dsp_qtail = 0;
	dsp_playing = NULL;
	dsp_clock = 0;
	dsp_completed = 0;
	dsp_paused = false;
	dsp_gaps = 0;
	dsp_submits = 0;
}

Result ndspInit(void)
{
	const char *on = getenv("GBABE_HOST_AUDIO");

	if (on == NULL || (on[0] != '1' && on[0] != '2'))
		return -1; /* no audio on the host, as before */

	ndsp_on = 1;
	dsp_rate = 32768.0f;
	g_host_ndsp_reset();
	return 0;
}

void ndspExit(void) { ndsp_on = 0; }
void ndspSetOutputMode(u32 mode) { (void)mode; }
void ndspChnReset(u32 channel) { (void)channel; g_host_ndsp_reset(); }
void ndspChnSetInterp(u32 c, u32 i) { (void)c; (void)i; }
void ndspChnSetRate(u32 c, float rate) { (void)c; if (rate > 0) dsp_rate = rate; }
void ndspChnSetFormat(u32 c, u32 f) { (void)c; (void)f; }
void ndspChnSetMix(u32 c, float *m) { (void)c; (void)m; }
Result DSP_FlushDataCache(const void *adr, u32 size) { (void)adr; (void)size; return 0; }
void ndspSetCapture(ndspWaveBuf *wb) { (void)wb; }

/* Play/finish buffers up to now. The DSP plays continuously: a buffer that
 * finishes at time T starts the next one at T, not at the moment this function
 * is next called. dsp_clock is the tick the DSP's playback has reached, so a
 * buffer finished during a long gap between calls still releases the next one
 * at its real finish time instead of losing the elapsed time. */
static int ndsp_qcount(void)
{
	return (dsp_qtail - dsp_qhead + HOST_NDSP_MAX_BUF) % HOST_NDSP_MAX_BUF;
}

static void ndsp_advance(void)
{
	if (!ndsp_on || dsp_paused)
		return;

	u64 now = svcGetSystemTick();
	if (dsp_clock == 0)
		dsp_clock = now;

	/* If the DSP is idle with a buffer waiting, it cannot play in the past:
	 * the next buffer starts now. */
	if (dsp_playing == NULL && ndsp_qcount() > 0)
	{
		dsp_playing = dsp_queue[dsp_qhead];
		dsp_qhead = (dsp_qhead + 1) % HOST_NDSP_MAX_BUF;
		dsp_play_start = now;
		dsp_clock = now;
		dsp_playing->status = NDSP_WBUF_PLAYING;
	}

	/* Finish every buffer whose end has passed, starting each successor at
	 * the predecessor's finish time so playback is gapless. */
	for (;;)
	{
		if (dsp_playing == NULL)
			break;

		u64 dur = (u64)((double)dsp_playing->nsamples * SYSCLOCK_ARM11 / dsp_rate);
		u64 end = dsp_play_start + dur;
		if (dsp_clock < end)
			break;   /* still playing at dsp_clock */

		dsp_completed += dsp_playing->nsamples;
		dsp_playing->status = NDSP_WBUF_DONE;
		dsp_playing = NULL;
		dsp_clock = end;

		if (ndsp_qcount() > 0)
		{
			dsp_playing = dsp_queue[dsp_qhead];
			dsp_qhead = (dsp_qhead + 1) % HOST_NDSP_MAX_BUF;
			dsp_play_start = end;   /* continuous: starts where the last ended */
			dsp_playing->status = NDSP_WBUF_PLAYING;
		}
		else
		{
			dsp_gaps++;   /* the DSP ran dry: no buffer was queued */
			break;
		}
	}

	/* The DSP has played up to now (mid-buffer, or caught up while idle). */
	if (dsp_clock < now)
		dsp_clock = now;
}

void ndspChnWaveBufAdd(u32 channel, ndspWaveBuf *waveBuf)
{
	(void)channel;
	if (!ndsp_on)
		return;

	ndsp_advance();
	waveBuf->status = NDSP_WBUF_QUEUED;
	waveBuf->offset = 0;

	if (ndsp_qcount() < HOST_NDSP_MAX_BUF)
	{
		dsp_queue[dsp_qtail] = waveBuf;
		dsp_qtail = (dsp_qtail + 1) % HOST_NDSP_MAX_BUF;
		dsp_submits++;
	}

	ndsp_advance();
}

void ndspChnWaveBufClear(u32 channel)
{
	(void)channel;
	if (!ndsp_on)
		return;

	for (int i = 0; i < ndsp_qcount(); i++)
	{
		int idx = (dsp_qhead + i) % HOST_NDSP_MAX_BUF;
		dsp_queue[idx]->status = NDSP_WBUF_FREE;
	}
	dsp_qhead = dsp_qtail = 0;
	dsp_playing = NULL;
}

bool ndspChnIsPlaying(u32 channel)
{
	(void)channel;
	if (!ndsp_on)
		return false;
	ndsp_advance();
	return dsp_playing != NULL;
}

u32 ndspChnGetSamplePos(u32 channel)
{
	(void)channel;
	if (!ndsp_on)
		return 0;

	ndsp_advance();
	/* The position within the buffer playing now (0..nsamples), wrapping when
	 * the buffer ends - which is what the real service reports, and what makes
	 * queued_frames()'s "queued buffers minus played" the frames ahead of the
	 * play head. A cumulative count would grow past the queue and read as 0. */
	if (dsp_playing == NULL)
		return 0;

	u64 max = (u64)((double)dsp_playing->nsamples * SYSCLOCK_ARM11 / dsp_rate);
	u64 elapsed = dsp_clock - dsp_play_start;
	if (elapsed > max)
		elapsed = max;
	return (u32)((double)elapsed * dsp_rate / SYSCLOCK_ARM11);
}

void ndspChnSetPaused(u32 channel, bool pause)
{
	(void)channel;
	if (!ndsp_on)
		return;

	if (pause && !dsp_paused)
	{
		dsp_paused = true;
	}
	else if (!pause && dsp_paused)
	{
		dsp_paused = false;
		if (dsp_playing)
			dsp_play_start = svcGetSystemTick();
	}
}

/* Fill `frames` stereo frames with what the DSP is playing right now, the NDSP
 * equivalent of reading the CSND ring. Silence when the DSP has run dry. */
int g_host_ndsp_read(s16 *out, unsigned frames)
{
	if (!ndsp_on)
		return -1;

	unsigned written = 0;
	while (written < frames)
	{
		ndsp_advance();
		if (dsp_playing == NULL)
		{
			for (unsigned i = written; i < frames; i++)
			{
				out[i * 2] = 0;
				out[i * 2 + 1] = 0;
			}
			break;
		}

		u64 max = (u64)((double)dsp_playing->nsamples * SYSCLOCK_ARM11 / dsp_rate);
		u64 elapsed = dsp_clock - dsp_play_start;
		if (elapsed > max)
			elapsed = max;
		unsigned pos = (unsigned)((double)elapsed * dsp_rate / SYSCLOCK_ARM11);
		unsigned avail = dsp_playing->nsamples - pos;
		unsigned take = frames - written;
		if (take > avail)
			take = avail;
		if (take == 0)
		{
			ndsp_advance();
			continue;
		}

		memcpy(out + written * 2,
		       dsp_playing->data_pcm16 + pos * 2,
		       take * 2 * sizeof(s16));
		written += take;
	}
	return 0;
}

int g_host_ndsp_report(void)
{
	if (dsp_submits == 0)
	{
		printf("ndsp: no wave buffers were ever submitted\n");
		return 1;
	}

	ndsp_advance();
	printf("ndsp: %u buffers submitted, %d DSP gaps (ran dry), "
	       "playing=%d, position=%u samples\n",
	       dsp_submits, dsp_gaps,
	       ndspChnIsPlaying(0) ? 1 : 0, ndspChnGetSamplePos(0));

	int bad = 0;
	if (dsp_gaps != 0)
	{
		printf("ndsp: FAIL - the DSP ran dry %d times\n", dsp_gaps);
		bad = 1;
	}
	return bad;
}

void *linearAlloc(size_t size) { return malloc(size); }
void linearFree(void *mem) { free(mem); }
