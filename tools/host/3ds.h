/**
 * Minimal stand-in for libctru, used only by tools/host to compile and run the
 * GBabe sources on a PC. Prototypes are copied from the real libctru headers
 * so a successful link here means the front-end only uses APIs that exist.
 *
 * This file is NOT part of the 3DS build.
 */
#pragma once

/* libctru's own headers are C++-safe; this stand-in was written for the C
 * front-end, and the Gambatte backend is C++ and calls into some of it (a tick
 * counter, a sleep). Without these guards those calls fail to link as
 * "undefined reference to svcGetSystemTick()" - with a C signature mangled at
 * the call site and a plain one at the definition. */
#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;

typedef s32 Result;

#define R_SUCCEEDED(r) ((r) >= 0)
#define R_FAILED(r) ((r) < 0)

#define BIT(n) (1u << (n))

typedef enum
{
	GFX_TOP = 0,
	GFX_BOTTOM = 1,
} gfxScreen_t;

typedef enum
{
	GFX_LEFT = 0,
	GFX_RIGHT = 1,
} gfx3dSide_t;

typedef enum
{
	GSP_BGR8_OES = 1,
	GSP_RGB565_OES = 2,
	GSP_RGB5_A1_OES = 3,
	GSP_RGBA4_OES = 4,
} GSPGPU_FramebufferFormat;

typedef enum
{
	KEY_A = BIT(0),
	KEY_B = BIT(1),
	KEY_SELECT = BIT(2),
	KEY_START = BIT(3),
	KEY_DRIGHT = BIT(4),
	KEY_DLEFT = BIT(5),
	KEY_DUP = BIT(6),
	KEY_DDOWN = BIT(7),
	KEY_R = BIT(8),
	KEY_L = BIT(9),
	KEY_X = BIT(10),
	KEY_Y = BIT(11),
	KEY_TOUCH = BIT(12),
	KEY_CPAD_RIGHT = BIT(28),
	KEY_CPAD_LEFT = BIT(29),
	KEY_CPAD_UP = BIT(30),
	KEY_CPAD_DOWN = BIT(31),
} Key;

typedef struct
{
	u16 px, py;
} touchPosition;

typedef struct
{
	const char *name;
} PrintConsole;

/* CSND */
typedef enum
{
	CSND_ENCODING_PCM8 = 0,
	CSND_ENCODING_PCM16 = 1,
} CSND_Encoding;

#define CSND_LOOPMODE_MANUAL 0
#define CSND_LOOPMODE_NORMAL 1
#define CSND_LOOPMODE_ONESHOT 2
#define CSND_LOOPMODE_NORELOAD 3

#define CSND_NUM_CHANNELS 32

/* Simulated CSND service (see stub.c). Only active when the environment
 * variable GBABE_HOST_AUDIO is set to 1: the render checks do not want the
 * audio thread's real-time behaviour. */
extern u32 csndChannels;

typedef struct
{
	u64 start;      /* svcGetSystemTick() when it was submitted  */
	u64 ticks;      /* how long it plays                        */
	int channel;
	u32 frames;     /* BLOCK_BYTES / sizeof(s16)                */
} host_csnd_block;

#define HOST_CSND_MAX_BLOCKS 4096
extern host_csnd_block g_host_csnd_blocks[HOST_CSND_MAX_BLOCKS];
extern unsigned g_host_csnd_count;

/* Prints what the fake service saw and returns 0 when it saw a continuous
 * stream: no silence between blocks, and both ears of a block started
 * together. */
int g_host_csnd_report(void);
void g_host_csnd_reset(void);

#define SOUND_FORMAT(v) ((v) << 12)
#define SOUND_LOOPMODE(v) ((v) << 10)
#define SOUND_REPEAT SOUND_LOOPMODE(CSND_LOOPMODE_NORMAL)

/* libctru's own value and, importantly, its own *type*: an integer constant
 * (include/3ds/os.h). It used to be a double here, which hid two bugs that the
 * console found - %.0f of it printed 0, and SYSCLOCK_ARM11 * 30 overflowed a
 * 32-bit int - because a double never mismatches a %f nor overflows. */
#define SYSCLOCK_ARM11 268111856u
#define SYSCLOCK_SOC 16756991.0

/* Host-only output buffer so the harness can dump what would be on screen. */
extern u16 g_host_fb[400 * 240];
/* Frames that started drawing into the top screen while the panel was still
 * showing that buffer: what a tear is. Must stay 0. */
extern int g_host_tears;
/* Bottom screen, un-rotated to 320x240 landscape, after the last present. */
extern u16 g_host_bottom_fb[320 * 240];

/* Fills every framebuffer libctru would hand out with `value`, like the
 * uninitialised linearAlloc() memory a real 3DS starts with, so a test can tell
 * "the code cleared this" apart from "the code never wrote here". */
void g_host_poison_framebuffers(u16 value);
extern int g_host_frames;
extern int g_host_max_frames;
extern bool g_host_quit;

u64   svcGetSystemTick(void);
void  svcSleepThread(s64 ns);
u64   osGetTime(void);
void  osSetSpeedupEnable(bool enable);
u32   osConvertVirtToPhys(const void *vaddr);

/* libctru: true when launched by a homebrew loader. The host stands in for an
 * installed title. */
bool  envIsHomebrew(void);

bool  aptMainLoop(void);
Result APT_SetAppCpuTimeLimit(u32 percent);
Result APT_CheckNew3DS(bool *out);

void  gfxInitDefault(void);
void  gfxExit(void);
void  gfxSet3D(bool enable);
void  gfxSetScreenFormat(gfxScreen_t screen, GSPGPU_FramebufferFormat format);
void  gfxSetDoubleBuffering(gfxScreen_t screen, bool enable);
u8   *gfxGetFramebuffer(gfxScreen_t screen, gfx3dSide_t side, u16 *width, u16 *height);
void  gfxFlushBuffers(void);
void  gfxSwapBuffers(void);
void  gfxScreenSwapBuffers(gfxScreen_t scr, bool hasStereo);
void  gspWaitForVBlank(void);
/* The panel takes a pending swap, without waiting for one (test hook). */
void  g_host_present_take(void);
bool  gspIsPresentPending(unsigned screen);
Result GSPGPU_FlushDataCache(const void *adr, u32 size);

PrintConsole *consoleInit(gfxScreen_t screen, PrintConsole *console);
void  consoleClear(void);

void  hidScanInput(void);
u32   hidKeysDown(void);
u32   hidKeysHeld(void);
u32   hidKeysDownRepeat(void);
void  hidTouchRead(touchPosition *pos);

Result csndInit(void);
void   csndExit(void);
Result CSND_UpdateInfo(bool waitDone);
Result csndIsPlaying(u32 channel, u8 *status);
Result CSND_FlushDataCache(const void *adr, u32 size);
Result csndExecCmds(bool waitDone);

/* Sound flags (from libctru) */
#define SOUND_CHANNEL(n)     ((u32)(n) & 0x1F)
#define SOUND_ENABLE         BIT(14)
#define SOUND_ONE_SHOT       SOUND_LOOPMODE(CSND_LOOPMODE_ONESHOT)
#define SOUND_FORMAT_16BIT   SOUND_FORMAT(CSND_ENCODING_PCM16)
#define CSND_TIMER(n)        (0x3FEC3FC / ((u32)(n)))

void   CSND_SetPlayStateR(u32 channel, u32 value);
void   CSND_SetChnRegs(u32 flags, u32 physaddr0, u32 physaddr1, u32 totalbytesize, u32 chnVolumes, u32 capVolumes);
void   CSND_SetBlock(u32 channel, u32 blockid, u32 physaddr, u32 size);
u32    CSND_VOL(float left, float right);
void   CSND_SetPlayState(u32 channel, u32 value);
Result csndPlaySound(int chn, u32 flags, u32 sampleRate, float vol, float pan,
                     void *data0, void *data1, u32 size);

/* NDSP (the DSP). The 3DS audio path plays through these; CSND above is only
 * the no-firmware fallback. The host stands in for the DSP the same way it
 * stands in for CSND: with GBABE_HOST_AUDIO=1 it pretends to play the wave
 * buffers it is given, in real time, tracking an exact sample position, so
 * the buffer-queue path audio.c uses can be measured without a console. */
typedef struct
{
    u32 status;
    s16 *data_pcm16;
    u8  *data_pcm8;
    u32 nsamples;      /* stereo frames in the buffer                */
    u32 offset;        /* samples played into the buffer so far      */
} ndspWaveBuf;

enum
{
    NDSP_WBUF_FREE = 0,
    NDSP_WBUF_DONE,
    NDSP_WBUF_QUEUED,
    NDSP_WBUF_PLAYING,
};

#define NDSP_OUTPUT_MONO   0
#define NDSP_OUTPUT_STEREO 1

#define NDSP_INTERP_DISABLED  0
#define NDSP_INTERP_LINEAR    1
#define NDSP_INTERP_POLYPHASE 2

#define NDSP_FORMAT_STEREO_PCM16 0

Result ndspInit(void);
void   ndspExit(void);
void   ndspSetOutputMode(u32 mode);
void   ndspChnReset(u32 channel);
void   ndspChnSetInterp(u32 channel, u32 interp);
void   ndspChnSetRate(u32 channel, float rate);
void   ndspChnSetFormat(u32 channel, u32 format);
void   ndspChnSetMix(u32 channel, float *mix);
void   ndspChnWaveBufAdd(u32 channel, ndspWaveBuf *waveBuf);
void   ndspChnWaveBufClear(u32 channel);
bool   ndspChnIsPlaying(u32 channel);
u32    ndspChnGetSamplePos(u32 channel);
void   ndspChnSetPaused(u32 channel, bool pause);
void   ndspSetCapture(ndspWaveBuf *waveBuf);
Result DSP_FlushDataCache(const void *adr, u32 size);

/* What the simulated DSP is playing right now, read back for the host audio
 * tests (the NDSP equivalent of reading the CSND ring). Fills `frames` stereo
 * frames from the current playback position. Returns 0 on success. */
int g_host_ndsp_read(s16 *out, unsigned frames);
/* Report on the simulated DSP's queue, like g_host_csnd_report(): 0 when the
 * stream was continuous. */
int g_host_ndsp_report(void);
void g_host_ndsp_reset(void);

void *linearAlloc(size_t size);
void  linearFree(void *mem);

#ifdef __cplusplus
}
#endif
