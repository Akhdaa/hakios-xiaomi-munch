/* Command-mode miss counters adapted from printlndarling/hakios-thyme 7fc62da. */
/* Synchronized layer clears adapted from printlndarling/hakios-thyme f50a469. */
/* Scan-out capture adapted from printlndarling/hakios-thyme e480170. */
/* Carrying unpresented rows adapted from printlndarling/hakios-thyme b0fe074. */
/* Command-mode tear avoidance adapted from printlndarling/hakios-thyme 62229fa. */
/* Async swap reporting adapted from xiongnemo/hakios-alioth 1102b85. */
/*
 * Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp), APSL 2.0.
 *
 * Swap and refresh pacing, opaque top-layer scan-out and composition worker scheduling
 * adapted from xiongnemo/hakios-alioth. AppleARMBacklight and its brightness
 * policy are also from xiongnemo/hakios-alioth.
 *
 * MiniIOMobileFramebuffer: a stand-in for Apple's display driver family, as seen by
 * IOMobileFramebuffer.framework (and through it by CoreAnimation's window server).
 *
 * The display is the framebuffer the boot loader left us (the one the kernel's text console
 * draws on). There is no hardware behind it that we drive: a "swap" copies the pixels of the
 * surfaces of its layers into that memory, and "vsync" is a timer.
 *
 * The protocol (selectors and the layout of the swap request) was worked out from the
 * user-space side of Darwin userland 16.5. Everything not implemented is logged once.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/OSAtomic.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <sys/sysctl.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/clock.h>
#include <kern/processor.h>
#include <mach/processor.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/proc.h>

extern "C" {
#include <console/video_console.h>
extern struct vc_info vinfo;            /* the boot framebuffer, as the text console knows it */
}

#include <IOKit/IOBufferMemoryDescriptor.h>

#include "MiniIOSurface.h"
#include "MiniFBStats.h"

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);
extern "C" bool hakios_soc_is(const char * soc);
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

/* IOConnectCallMethod selectors of the framebuffer user client (Darwin userland 16.5) */
enum {
	kFBMethodGetLayerDefaultSurface = 3,
	kFBMethodSwapBegin              = 4,
	kFBMethodSwapEnd                = 5,
	kFBMethodSwapWait               = 6,
	kFBMethodGetID                  = 7,
	kFBMethodGetDisplaySize         = 8,
	kFBMethodRequestPowerChange     = 12,
	kFBMethodSwapSignal             = 20,
	kFBMethodGetDigitalOutState     = 25,
	kFBMethodGetDotPitch            = 28,
	kFBMethodGetDisplayArea         = 29,
	kFBMethodSetColorRemapMode      = 51,
	kFBMethodSwapCancel             = 52,
	kFBMethodGetMatrix              = 54,
	kFBMethodSetMatrix              = 55,
	kFBMethodGetColorRemapMode      = 57,
	kFBMethodSwapSetColorMatrix     = 69,
	kFBMethodNotifications          = 72,
	kFBMethodChangeFrameInfo        = 73,
	kFBMethodSupportedFrameInfo     = 74,
	kFBMethodGetCurrentAbsoluteTime = 77,
	kFBMethodGetBlock               = 79,
	kFBMethodSwapCancelAll          = 81,
	kFBMethodGetProtectionOptions   = 82,
};

/* The swap request (IOMobileFramebufferSwapEnd): 0x46c bytes, of which we read these. */
#define SWAP_SIZE               0x46c
#define SWAP_ID                 0x50
#define SWAP_SURFACE(layer)     (0x54 + 4 * (layer))    /* surface number, 0 = none */
#define SWAP_SOURCE(layer)      (0x64 + 16 * (layer))   /* x, y, width, height in the surface */
#define SWAP_ENABLED(layer)     (0xa4 + 4 * (layer))
#define SWAP_DEST(layer)        (0xc4 + 16 * (layer))   /* x, y, width, height on the display */
#define SWAP_LAYERS_SET         0x104                   /* bit per layer given in this swap */
#define SWAP_LAYERS_CLEARED     0x108
#define SWAP_LAYERS             4

#define kFBNotifyVSync          5
#define kFBNotifyTypes          8
#define kFBRefreshHz            60                      /* unless boot-arg fb_hz says otherwise */

#define FRAME_TIMES             64                      /* milliseconds told apart between two frames */
#define FRAME_PAUSE             90                      /* from so many on, nothing was moving: not a slow frame */
#define SWAP_GPU_MS             500                     /* fence budget before the failed frame is dropped */
#define SWAP_HELD_MS            700                     /* a swap that cannot be taken by then is not shown at all */

#define FOURCC(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

static uint64_t gFBLogged[2];           /* selectors already reported */
static uint8_t  gFBCalls[128];          /* how many calls of each selector were traced */

/*
 * The display user space is told about. The system carries the identity of the iPhone X
 * (see the loader), and Darwin knows what screen that phone has: with any other size
 * MobileGestalt reports an unknown screen class and the user interface has no layout for it.
 * So the display is always the iPhone's, and a swap scales the picture to the panel that is
 * really there (in QEMU the loader makes the panel exactly this size and nothing is scaled).
 * Boot-args fbwidth= and fbheight= change the size reported.
 */
#define kFBDefaultWidth         1125
#define kFBDefaultHeight        2436
#define kFBDotsPerInch          458

static TUNABLE(uint32_t, gFBWidth, "fbwidth", kFBDefaultWidth);
static TUNABLE(uint32_t, gFBHeight, "fbheight", kFBDefaultHeight);
/*
 * Boot-arg fbscale=2: the same 375 x 812 points drawn at two pixels a point instead of three.
 * Everything that is drawn is drawn by the processor, and this is 2.25 times fewer pixels to
 * draw; the picture is then enlarged to the panel and is that much less sharp.
 */
#define kFBPointsWide           375
#define kFBPointsHigh           812
#define kFBDefaultScale         3
static TUNABLE(uint32_t, gFBScale, "fbscale", 0);
/*
 * The glass. On the POCO F4 the panel's corners are round and its camera sits in a hole, and pixels lit along their edges show
 * as a fringe (red, in the corner): Android keeps them black. Boot-args fb_corner=N, the corners' radius, and fb_hole=N, the
 * hole's, in panel pixels, around fb_hole_x=, fb_hole_y=; 0: none, the default. A device's configuration gives them
 * (devices/munch/configs/munch.config). Android's own numbers (dumpsys display): corners of 126, a hole of 23 around (540, 52). 126
 * took away too much of the picture on the phone, and the fringe is along the very edge: 60. Those pixels are never drawn (black
 * written over a finished frame showed as a flicker at 60 Hz, 2 November): they are black once, and the rows leave them out.
 */
static TUNABLE(uint32_t, gFBHoleX, "fb_hole_x", 540);
static TUNABLE(uint32_t, gFBHoleY, "fb_hole_y", 52);
#define kFBHoleX                ((int32_t) gFBHoleX)
#define kFBHoleY                ((int32_t) gFBHoleY)

/* A pixel at `weight' of 256 of its brightness */
static inline uint32_t
fade(uint32_t pixel, uint32_t weight)
{
	return ((pixel & 0xff00ff) * weight >> 8 & 0xff00ff) | ((pixel & 0x00ff00) * weight >> 8 & 0x00ff00) | (pixel & 0xff000000);
}

/* The largest n with n * n <= value */
static uint32_t
root_of(uint32_t value)
{
	uint32_t n = 0;

	while ((n + 1) * (n + 1) <= value) {
		n++;
	}
	return n;
}

static TUNABLE(uint32_t, gFBCorner, "fb_corner", 0);
static TUNABLE(uint32_t, gFBHole, "fb_hole", 0);
/*
 * Boot-arg fb_scan=1: where the panel's scan is, on the POCO F4, for fb_beam (hackios-xnu-kernel 2.3.3: frames written behind
 * the line being read, the moving bands gone). Its panel is in command mode: the display controller sends a frame to the
 * panel's own memory at each tearing signal, and what keeps the line count is a ping-pong block, not the interface, whose
 * timing engine runs only for a panel in video mode. Read only, a minute after the start: the interface INTF_1 (DSI0) and
 * ping-pongs 0 and 1 (dt qcom,sde-intf-off, qcom,sde-pp-off; registers as Android's sde_hw_pingpong.c has them), each
 * read twice 3 ms apart, and its frame count a second apart.
 */
static TUNABLE(uint32_t, gScan, "fb_scan", 0);
#define MUNCH_INTF1             0x0ae6b800UL
#define MUNCH_PP0               0x0ae71000UL
#define PP_TEAR_CHECK_EN        0x000
#define PP_SYNC_CONFIG_VSYNC    0x004
#define PP_SYNC_CONFIG_HEIGHT   0x008
#define PP_INT_COUNT_VAL        0x014           /* [31:16] frames, [15:0] the read pointer's line */
#define PP_LINE_COUNT           0x02c           /* [15:0] the write pointer's line */
#define PP_AUTOREFRESH_CONFIG   0x030
#define SCAN_INTF_ENGINE        0x000
#define SCAN_INTF_FRAMES        0x0ac
#define SCAN_INTF_LINE          0x0b0

extern "C" void loader_log_putc(char c);

/* A line in the kernel's log and in the loader's, which IOLog's do not reach */
static void
scanSay(const char * format, ...)
{
	char line[700];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char * c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	IOLog("%s", line);
}

static void
scanProbe(__unused void * arg, __unused wait_result_t wr)
{
	vm_offset_t page = 0;
	uint32_t a[2][6];

	IOSleep(60000);
	page = ml_io_map(MUNCH_INTF1 & ~0x3fffUL, 0x10000);
	if (page == 0) {
		return;
	}
	for (unsigned i = 0; i < 2; i++) {
		vm_offset_t intf = page + (MUNCH_INTF1 & 0x3fffUL), pp0 = page + (MUNCH_PP0 - (MUNCH_INTF1 & ~0x3fffUL));

		a[i][0] = *(volatile uint32_t *)(intf + SCAN_INTF_FRAMES);
		a[i][1] = *(volatile uint32_t *)(intf + SCAN_INTF_LINE);
		a[i][2] = *(volatile uint32_t *)(pp0 + PP_INT_COUNT_VAL);
		a[i][3] = *(volatile uint32_t *)(pp0 + PP_LINE_COUNT);
		a[i][4] = *(volatile uint32_t *)(pp0 + 0x800 + PP_INT_COUNT_VAL);
		a[i][5] = *(volatile uint32_t *)(pp0 + 0x800 + PP_LINE_COUNT);
		IOSleep(i == 0 ? 3 : 0);
	}
	{
		vm_offset_t intf = page + (MUNCH_INTF1 & 0x3fffUL), pp0 = page + (MUNCH_PP0 - (MUNCH_INTF1 & ~0x3fffUL));
		uint32_t pp0_frames = *(volatile uint32_t *)(pp0 + PP_INT_COUNT_VAL) >> 16, pp1_frames, intf_frames;

		pp1_frames = *(volatile uint32_t *)(pp0 + 0x800 + PP_INT_COUNT_VAL) >> 16;
		intf_frames = *(volatile uint32_t *)(intf + SCAN_INTF_FRAMES);
		scanSay("MiniIOMobileFramebuffer: fb_scan: intf1 engine %#x frames %u line %u then frames %u line %u; pp0 tear check %#x "
		    "vsync %#x height %#x autorefresh %#x count %#x line %#x then %#x %#x; pp1 tear check %#x autorefresh %#x count %#x line "
		    "%#x then %#x %#x\n", *(volatile uint32_t *)(intf + SCAN_INTF_ENGINE), a[0][0], a[0][1], a[1][0], a[1][1],
		    *(volatile uint32_t *)(pp0 + PP_TEAR_CHECK_EN), *(volatile uint32_t *)(pp0 + PP_SYNC_CONFIG_VSYNC),
		    *(volatile uint32_t *)(pp0 + PP_SYNC_CONFIG_HEIGHT), *(volatile uint32_t *)(pp0 + PP_AUTOREFRESH_CONFIG), a[0][2],
		    a[0][3], a[1][2], a[1][3], *(volatile uint32_t *)(pp0 + 0x800 + PP_TEAR_CHECK_EN),
		    *(volatile uint32_t *)(pp0 + 0x800 + PP_AUTOREFRESH_CONFIG), a[0][4], a[0][5], a[1][4], a[1][5]);
		IOSleep(1000);
		scanSay("MiniIOMobileFramebuffer: fb_scan: a second later: intf1 %u frames, pp0 %u, pp1 %u\n",
		    *(volatile uint32_t *)(intf + SCAN_INTF_FRAMES) - intf_frames,
		    ((*(volatile uint32_t *)(pp0 + PP_INT_COUNT_VAL) >> 16) - pp0_frames) & 0xffff,
		    ((*(volatile uint32_t *)(pp0 + 0x800 + PP_INT_COUNT_VAL) >> 16) - pp1_frames) & 0xffff);
	}
}

/*
 * Boot-arg fbsubtype=N with fbscale and fbwidth/fbheight: a screen of another iPhone's class -- its pixels (fbwidth x
 * fbheight, as given, not 375 x 812 points at fbscale), its scale and its artwork-device-subtype (the device tree's
 * /product, what MobileGestalt's screen class, corner radius and artwork come from). UIKit picks the status bar's look
 * by width, scale and corner radius together and has none for the iPhone X's 375 points at 2 ("No status bar visual
 * provider ... rdar://45025538", a red bar), and PosterBoard drew no wallpaper there (2 November). fbwidth=828
 * fbheight=1792 fbscale=2 fbsubtype=1792 is the iPhone XR's: 1.85 times fewer pixels than this one's to draw.
 */
static TUNABLE(uint32_t, gFBSubtype, "fbsubtype", 0);
/* Boot-arg fbtrace=N: log the first N calls of every selector (default 3). */
static TUNABLE(uint32_t, gFBTrace, "fbtrace", 3);
/*
 * Boot-arg fb_sleep (default 1): backboardd's power changes (IOMobileFramebufferRequestPowerChange: 0 off, else on, when it
 * blanks and unblanks the screen) go to the panel, which a phone driver puts to sleep and wakes again (the POCO F4's:
 * devices/munch/drivers/display/munch_dsi.c). Until then a blanked screen was a lit panel shown black frames.
 */
static TUNABLE(uint32_t, gFBSleep, "fb_sleep", 1);
/* fb_cmd_sync=1: stage single-buffer Munch composition and wait for a command-mode copy window (default 0). */
static TUNABLE(uint32_t, gCmdSync, "fb_cmd_sync", 0);
/* fb_clear_sync=1: compose a cleared layer on black before publishing the remaining layers (default 0). */
static TUNABLE(uint32_t, gClearSync, "fb_clear_sync", 0);
/* fb_scan_miss=1: log command-mode copy misses and flip timeouts every five seconds of swaps (default 0). */
static TUNABLE(uint32_t, gScanMiss, "fb_scan_miss", 0);
/* hdb_screen=1: allow a root-only RAM snapshot of the latched scan-out source (default 0). */
static TUNABLE(uint32_t, gHDBScreen, "hdb_screen", 0);
extern "C" bool hakios_munch_wait_copy(uint64_t copy_ns, uint32_t hz) __attribute__((weak));
/* Boot-arg fb_yuv=1: composite 420f and 420v video beneath the other swap layers (default 0). */
static TUNABLE(uint32_t, gYUV, "fb_yuv", 0);
static TUNABLE(uint32_t, gSwapAsync, "fb_swap_async", 0);
static TUNABLE(uint32_t, gSwapEarly, "fb_swap_early", 3);
static TUNABLE(uint32_t, gSwapWaitTruth, "fb_swap_wait", 0);
static TUNABLE(uint32_t, gVSyncLayout, "fb_vsync", 1);
static TUNABLE(uint32_t, gVSyncLead, "fb_vsync_lead", 3000);
static TUNABLE(uint32_t, gVSyncDark, "fb_vsync_dark", 1);
static TUNABLE(uint32_t, gRefreshIdle, "refresh_idle", 0);
static TUNABLE(uint32_t, gRefreshIdleMs, "refresh_idle_ms", 1500);
static uint32_t gPanelHz;
static bool gDisplayDark;
static uint64_t gTEAt;
static TUNABLE(uint32_t, gTouchSync, "touch_sync", 0);
static uint32_t gTouchPanelHz;
static uint64_t gTouchTEAt, gTouchTEAfter;
static thread_call_t gTouchRefreshCall;
extern "C" void hakios_touch_sync_reset(void) __attribute__((weak));
extern "C" uint64_t hakios_display_next_te(uint64_t now, uint64_t *period);
extern "C" void hakios_display_touch_activity(void);
static TUNABLE(uint32_t, gPresentNow, "fb_present_now", 2);
static TUNABLE(uint32_t, gPresentLead, "fb_present_lead", 0);
/* fb_back=1: put this early in the payload command line. Flip CPU compositions using a loader-reserved slot. */
static TUNABLE(uint32_t, gFBBack, "fb_back", 0);

class IOMobileFramebufferUserClient;
static IOLock * gVSyncClientLock;
static IOMobileFramebufferUserClient * gParkedVSync[8];
static IOMobileFramebufferUserClient * gFrameInfoClient;

static void frameInfoPresented(uint32_t id, uint64_t when);
static void resumeVSyncClients(void);
extern "C" void hakios_gpu_screen(bool on);
/* Based on xiongnemo/hakios-alioth 29f29481, itself after lingchenma/hackios-xnu-kernel-umi 32ca205 (devices/redmi-k40/overlays/xnu/files/bsd/dev/hakios.cpufreq.c). */
extern "C" void hakios_ddr_display(bool on) __attribute__((weak));
extern "C" bool hakios_screen_power(bool on) __attribute__((weak));
/* screen_power=1  Coordinate CPU, GPU and DDR transitions with the Munch panel. */
static TUNABLE(uint32_t, gScreenPower, "screen_power", 0);
extern "C" void hakios_gpu_scan_guard(uint32_t sid);
extern "C" uint64_t hakios_input_activity(void);
extern "C" int hakios_munch_flip_taken(void) __attribute__((weak));
extern "C" uint32_t hakios_munch_refresh_hz(void) __attribute__((weak));
extern "C" bool hakios_munch_refresh_idle(bool slow) __attribute__((weak));
extern "C" uint32_t hakios_munch_scan_line(void) __attribute__((weak));
extern "C" int hakios_munch_panel_power(bool on) __attribute__((weak));
extern "C" int hakios_munch_panel_power_coordinated(bool on, bool *awake) __attribute__((weak));
extern "C" uint32_t hakios_munch_panel_start(void) __attribute__((weak));
static uint32_t gMunchPanelHz;
static bool gFollowMunchPanel;
extern "C" bool hakios_munch_panel_queue_brightness(uint32_t value, uint32_t fadeMs) __attribute__((weak));
extern "C" void hakios_input_screen(bool on) __attribute__((weak));     /* drivers/input/hakios.input.c: Auto-Lock */

/*
 * Boot-arg fb_direct (default 0 until the owner has looked at it): direct scan-out, as xiongnemo/hakios-alioth's K40 does
 * it. A frame of CoreAnimation's alone (one layer, the display's size, all of it shown) is not copied and scaled into
 * the panel's buffer by the processors (8-10 ms a frame, up to 27: logs/munch-metal/coreanimation/uber/runH): VIG0 reads
 * the surface where CoreAnimation drew it, in a slot of Silicium's display memory (MiniIOSurfaceSetScanout()), and its
 * QSEED3 scales it to the panel (devices/munch/drivers/display/hakios.munch_flip.c). Tested once at the start by
 * INTF_1's signature of the frames it sends; any other frame is drawn here as before.
 */
extern "C" bool hakios_munch_pcc_probe(uint64_t phys, uint32_t stride, uint32_t width, uint32_t height) __attribute__((weak));
extern "C" void hakios_munch_pcc_set(const int32_t m[3][3], const int32_t c[3], bool on) __attribute__((weak));

/* fb_color=1: iOS color transforms on Munch. If the PCC probe fails, use composition. fb_color=2 forces composition. */
static TUNABLE(uint32_t, gFBColor, "fb_color", 0);
static TUNABLE(uint32_t, gFBDirect, "fb_direct", 0);
/* fb_opaque=1  skip lower layers when a full-screen BGRA top layer samples as opaque. */
static TUNABLE(uint32_t, gFBOpaque, "fb_opaque", 0);
/* fb_direct_use (default 1): the surface being scanned out reads as in use (IOSurfaceIsInUse) until the next is taken; 0: not */
static TUNABLE(uint32_t, gFBDirectUse, "fb_direct_use", 1);
static const uint64_t kMunchFBPhys = 0x9c000000;        /* Silicium's framebuffer ("Display Reserved", 0x2400000 bytes) */
static const uint64_t kMunchSlotsPhys = 0x9ca00000;     /* past the panel's buffer (4320 x 2400 bytes) */
static const uint64_t kMunchSlotBytes = 0xc80000;       /* two of them, within the reserved memory */
extern "C" int hakios_munch_flip_probe(uint64_t fb_phys, uint32_t stride, uint32_t width, uint32_t height) __attribute__((weak));
extern "C" int hakios_munch_flip_to(uint64_t phys, uint32_t timeout_us) __attribute__((weak));
extern "C" int hakios_munch_flip_wait(uint32_t timeout_us) __attribute__((weak));
extern "C" void hakios_munch_flip_issue(uint64_t phys) __attribute__((weak));
extern "C" void hakios_munch_scan_source(uint64_t phys, uint32_t w, uint32_t h, uint32_t stride) __attribute__((weak));
extern "C" uint32_t hakios_munch_flip_misr(unsigned frames) __attribute__((weak));
extern "C" void hakios_munch_flip_misr_off(void) __attribute__((weak));
extern "C" unsigned long gPhysBase, gPhysSize;

/*
 * A recording of the screen, for a machine one cannot look at while it runs (the phone is
 * reached only through the boot loader, before and after the kernel).
 * Boot-args rec_secs=N [rec_start=S] [rec_mb=M]: from S seconds after the first frame, for N
 * seconds, every frame that is shown is also kept -- one pixel of every REC_STEP in each
 * direction, three bytes a pixel -- in a piece of memory of M megabytes (default 480, which
 * is 520 frames) that is left in place when the kernel returns to the loader. The loader
 * hands it to the host ("xl recording"), where tools/recording.py makes a video of it.
 *
 *   struct rec_header, then per frame: struct rec_frame, width * height pixels (R, G, B)
 *
 * Boot-arg rec_ring=1: when the memory is full the recording does not stop but goes on over its
 * oldest frames, so that what it holds at the end is the last of the run: for something that
 * happens once in a long session, the run is ended right after it (five fingers) and the frames
 * before it are there. The header ("RWREC003") says where the oldest frame is (frames are all
 * the same size, one after the other) and when the recording began, in the kernel's time, for the
 * frames to be matched with what the window server's per-frame lines (glframes=1,
 * userland/src/eagl.c) say. rec_step=N (2 to 8, default 3) keeps one pixel of every N instead of 3:
 * N = 4 holds 1.8 times as many frames, 6 four times. The memory is taken from the system's for the
 * whole run: 640 MB of it under a long session of applications had Darwin killing processes for
 * memory, SpringBoard and the window server among them (two respring in one run); 256 did not.
 */
static TUNABLE(uint32_t, gRecSeconds, "rec_secs", 0);
static TUNABLE(uint32_t, gRecStart, "rec_start", 0);
static TUNABLE(uint32_t, gRecMegabytes, "rec_mb", 480);
static TUNABLE(uint32_t, gRecRing, "rec_ring", 0);
static TUNABLE(uint32_t, gRecStep, "rec_step", 3);
static TUNABLE(uint32_t, gDiff, "fb_diff", 0);
/*
 * Boot-arg fb_filter=0: the picture is scaled to the panel nearest neighbour, as it once was. The
 * iPhone's 1125 x 2436 on this panel's 1080 x 2400 is 45 columns and 36 rows fewer: nearest
 * neighbour leaves out every 25th column and every 67th row, and where one of them goes through a
 * letter or a slanting line, that is a step in it or a stroke a pixel thinner -- text and lines a
 * little crooked, here and there and never in the same places twice. By default every pixel of the
 * panel is worked out from the four of the picture around where it falls (bilinear).
 */
static TUNABLE(uint32_t, gFilter, "fb_filter", 2);
/*
 * fb_filter=2 (the default): nearest neighbour while frames come, bilinear once they stop. Bilinear costs: a frame
 * took 3.6 ms to scale onto the panel as a rule and 11 ms for one in ten, at any priority (fb_pri), against 1.7 and
 * 4.3 by nearest neighbour (touch_lat=1, 30 October) -- and at 120 Hz a refresh is 8.3 ms. What nearest neighbour
 * gets wrong (a column in 25 and a row in 67 left out) does not show while the picture moves; so a frame drawn so is
 * drawn again, filtered, when no other has come for SETTLE_MS: what stands still on the screen is the bilinear one.
 *
 * Frames that come slowly are filtered at once. The home screen's clock asks for 10 frames a second, and each was drawn
 * by nearest neighbour and 40 ms later by bilinear: 51 frames and 51 drawn again in 5 seconds, every edge of a still screen
 * moving back and forth (4 November, "the screen jerks all the time"). Nearest neighbour is for FAST_FRAMES in a row and on.
 */
#define SETTLE_MS       40
#define FAST_FRAMES     2
static TUNABLE(uint32_t, gRefreshHz, "fb_hz", kFBRefreshHz);
/*
 * Boot-arg fb_ca_hz=N: the refresh rate told to CoreAnimation (IOMFBDisplayRefresh) when it is not to be fb_hz's. On
 * this system CoreAnimation draws at half the rate it is told unless something asks it for more: told 120 it gave 60
 * (tools/frames.py: frames every 16.7 ms, with or without CADisableMinimumFrameDurationOnPhone, CA_FORCE_120HZ and
 * CA_ENABLE_HIGH_FRAME_RATE_RESTRICTION=0, 30 October). The refreshes themselves still come at fb_hz.
 */
static TUNABLE(uint32_t, gCARefreshHz, "fb_ca_hz", 0);
static TUNABLE(uint32_t, gOnTheBeat, "fb_beat", 1);
/*
 * Boot-arg fb_threads=N (1 to 8): so many processors scale a frame onto the panel together (see
 * drawRows()). Three by default: a frame is in the panel's memory 3 ms after its turn instead of 9
 * to 10 (the phone, 15 October; fb_threads=1 is how it was).
 */
static TUNABLE(uint32_t, gThreads, "fb_threads", 3);
/* fb_bind=1  bind the first three helpers to XNU CPUs 1-3 when they are online. */
static TUNABLE(uint32_t, gBind, "fb_bind", 0);
extern "C" processor_t thread_bind(processor_t processor);
/* fb_rows=1  take 48-row chunks dynamically when the job does not use beam timing. */
static TUNABLE(uint32_t, gRows, "fb_rows", 0);
/*
 * Boot-arg fb_pri=N: the scheduling priority of the threads that put frames on the panel (the presenter and its
 * helpers); 0 is the kernel's default for its threads. By default 92 (BASEPRI_PREEMPT): at the kernel's they lost the
 * processors to the window server's own real-time threads under load, and a frame took 3.6 ms to put on the panel
 * as a rule but 10.9 for one in ten (touch_lat=1, 30 October), more than the whole of a refresh at 120 Hz.
 */
static TUNABLE(uint32_t, gThreadPriority, "fb_pri", 92);
extern "C" kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void * parameter, integer_t priority,
    thread_t * new_thread);
/* a thread of the panel's, at fb_pri */
static kern_return_t
panel_thread_start(thread_continue_t continuation, void * parameter, thread_t * thread)
{
	if (gThreadPriority >= 1 && gThreadPriority <= 95) {
		return kernel_thread_start_priority(continuation, parameter, (integer_t) gThreadPriority, thread);
	}
	return kernel_thread_start(continuation, parameter, thread);
}
/* kern.hakios.fb_surface: the IOSurface on the panel, for a picture of what is there (SpringBoard's wallpaper_freeze=1) */
SYSCTL_DECL(_kern_hakios);
static uint32_t gShownSurface;
SYSCTL_UINT(_kern_hakios, OID_AUTO, fb_surface, CTLFLAG_RD | CTLFLAG_LOCKED, &gShownSurface, 0, "the IOSurface last put on the panel");
/*
 * kern.hakios.fb_brightness sets how much of each pixel's brightness is kept (256: all). Write
 * the sysctl to dim the pixels. AppleARMBacklight controls the panel's own DBV. Never under FB_DIM_LEAST.
 */
static uint32_t gBrightness = 256;
SYSCTL_UINT(_kern_hakios, OID_AUTO, fb_brightness, CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, &gBrightness, 0,
    "what of 256 of its brightness a pixel keeps");
#define FB_DIM_LEAST            24
static inline uint32_t
dimWeight(void)
{
	uint32_t w = __atomic_load_n(&gBrightness, __ATOMIC_RELAXED);

	return w >= 256 ? 256 : w < FB_DIM_LEAST ? FB_DIM_LEAST : w;
}

#define SWAP_QUEUE              2                       /* frames that may wait for the panel at most (fb_queue) */
static TUNABLE(uint32_t, gQueue, "fb_queue", 2);
static inline unsigned
swapQueue(void)
{
	return gQueue >= 1 && gQueue <= SWAP_QUEUE ? gQueue : 1;
}
/*
 * Boot-arg touch_lat=1: a line for every swap handed over ("tl: s ID at US") and for every frame
 * put on the panel ("tl: v ID ready US shown US done US": the GPU done with it, its beat come, the
 * pixels in the panel's memory), in microseconds of mach_absolute_time, for measuring how long a
 * touch takes to show (tools/latency.py; the touch's own lines: drivers/input/hakios.input.c).
 */
static TUNABLE(uint32_t, gTouchLat, "touch_lat", 0);

static inline uint64_t
micros(uint64_t absolute)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(absolute, &ns);
	return ns / 1000;
}

/*
 * Boot-arg fb_measure=1: how often the panel is really refreshed. The boot loader leaves the display controller running
 * and this driver only writes into the memory it scans, so fb_hz says how often frames are made, not how often the
 * panel shows one. The frame counter of the controller's DSI interface (SM7325's DPU: INTF_1 at 0x0ae36000,
 * INTF_FRAME_COUNT at 0xac, as Linux's catalogue for sc7280 has them) is read twice, a second apart, and the
 * difference printed. Reads only, once, a minute after the driver starts (what the kernel says in its first minute
 * does not come back with the phone's log), in a thread of its own; off by default.
 */
static TUNABLE(uint32_t, gMeasure, "fb_measure", 0);
/*
 * Boot-arg fb_stats=1: the pacing of the panel, every five seconds in which frames came, as a scanSay line ("fb: ..."),
 * which reaches the loader's live log as printf's and IOLog's do not: frames put on the panel, the time from each to the next in buckets
 * (rounded to the millisecond: to 17, to 34, to 50, past 50; half a second and more is a pause, not counted), median,
 * 95th percentile and longest, what the frames waited for the GPU, what their copy into the panel's memory took, and the
 * frames drawn again filtered. The GPU driver then writes its speed note every five seconds too (hakios.adreno.c).
 * Off by default: nothing changes. The arithmetic is in MiniFBStats.h, tested on the host.
 */
static TUNABLE(uint32_t, gFBStats, "fb_stats", 0);
#define DPU_SC7280_INTF1        0x0ae36000UL            /* SM7325 (sc7280): INTF_1, what the panel of redwood is on */
#define INTF_TIMING_ENGINE_EN   0x000
#define INTF_FRAME_COUNT        0x0ac
#define INTF_TE_COUNT           0x298                   /* SM8250 INTF_1 tear-check read-pointer frame count */
#define INTF_LINE_COUNT         0x0b0                   /* the line the interface is scanning (Linux's dpu_hw_intf.c) */
/*
 * Boot-arg fb_beam=0: frames written to the panel's memory whenever their beat comes, as before. The panel reads the
 * very memory this driver writes (one buffer, and it takes the scan 8.3 ms to read it, this driver 3 to write it): a
 * frame written across the line being read came out torn, a piece of the last frame and a piece of this one, moving
 * bands with doubled icons and text wherever something moved (3 November, seen on the phone and in screenshots).
 * Now each thread's share of the rows waits for the scan to have passed it and is written behind the line being read,
 * in time for the next scan to read all of the new frame: that scan shows the whole frame, nothing is ever read half
 * written. The line comes from the interface's own counter; reads only. It is looked at a minute after the driver
 * starts, with fb_measure's reads, and if it does not count as a line counter should, frames stay on their beat.
 */
static TUNABLE(uint32_t, gBeam, "fb_beam", 1);
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
static inline uint32_t refreshHz(void);

/*
 * Boot-arg fb_intf=PHYSICAL: the registers of the display interface the panel is on, for a port. Without it the SoC the kernel
 * was configured for says (hakios_kver, CONFIG_SOC): SM7325's address read on another SoC is somebody else's registers, or an
 * abort a minute after boot, so on a SoC not known here nothing is read and frames stay on their beat.
 */
static TUNABLE(uint64_t, gIntfPhysical, "fb_intf", 0);

static vm_offset_t
panelInterface(void)
{
	char version[128] = "";
	uint64_t physical = gIntfPhysical;

	if (physical == 0 && PE_parse_boot_argn("hakios_kver", version, sizeof(version))) {
		if (strnstr(version, "-sc7280-", sizeof(version)) != NULL) {
			physical = DPU_SC7280_INTF1;
		} else if (strnstr(version, "-sm8250-", sizeof(version)) != NULL) {
			physical = MUNCH_INTF1;         /* SM8250: INTF_1 (DSI0), what the POCO F4's panel is on (fb_scan) */
		}
	}
	return physical != 0 ? ml_io_map((vm_offset_t) (physical & ~0x3fffULL), 0x4000) + (vm_offset_t) (physical & 0x3fffULL) : 0;
}

static void
measurePanel(__unused void * arg, __unused wait_result_t wr)
{
	vm_offset_t intf;
	uint32_t on, first, second, firstTE = 0;
	bool measureTE = gMunchPanelHz != 0 && (gIntfPhysical == 0 || gIntfPhysical == MUNCH_INTF1);

	IOSleep(60000);
	intf = panelInterface();
	if (intf == 0) {
		IOLog("MiniIOMobileFramebuffer: fb_measure: no display interface known for this SoC (fb_intf=)\n");
		return;
	}
	on = *(volatile uint32_t *)(intf + INTF_TIMING_ENGINE_EN);
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	if (measureTE) {
		firstTE = *(volatile uint32_t *)(intf + INTF_TE_COUNT) >> 16;
	}
	IOSleep(1000);
	second = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	scanSay("MiniIOMobileFramebuffer: the panel: DSI interface's timing engine %s, %u refreshes in one second "
	    "(frames are made at %u a second: fb_hz)\n", (on & 1) ? "on" : "OFF", second - first, refreshHz());
	if (measureTE) {
		uint32_t secondTE = *(volatile uint32_t *)(intf + INTF_TE_COUNT) >> 16;

		scanSay("MiniIOMobileFramebuffer: munch panel_hz=%u, %u TEs in one second\n",
		    gMunchPanelHz, (secondTE - firstTE) & 0xffff);
	}
}

static inline uint32_t
refreshHz(void)
{
	if (gFollowMunchPanel) {
		return gMunchPanelHz;
	}
	return gPanelHz != 0 ? gPanelHz : gRefreshHz >= 1 && gRefreshHz <= 240 ? gRefreshHz : kFBRefreshHz;
}

/* Predict from a recent scan at the panel's rate, independently of fb_hz. */
uint64_t
hakios_display_next_te(uint64_t now, uint64_t *period)
{
	uint32_t hz = __atomic_load_n(&gTouchPanelHz, __ATOMIC_ACQUIRE);
	uint64_t after = __atomic_load_n(&gTouchTEAfter, __ATOMIC_ACQUIRE);
	uint64_t at = __atomic_load_n(&gTouchTEAt, __ATOMIC_ACQUIRE);

	if (hz == 0 || at == 0 || at <= after || at > now) {
		return 0;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC / hz, period);
	if (*period == 0 || now - at > 2 * *period ||
	    after != __atomic_load_n(&gTouchTEAfter, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	return at + ((now - at) / *period + 1) * *period;
}

/* The input lock may be held. The refresh worker owns the framebuffer lock. */
void
hakios_display_touch_activity(void)
{
	thread_call_t call = __atomic_load_n(&gTouchRefreshCall, __ATOMIC_ACQUIRE);

	if (call != NULL && !__atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE) &&
	    __atomic_load_n(&gTouchTEAfter, __ATOMIC_ACQUIRE) == UINT64_MAX) {
		thread_call_enter(call);
	}
}

static void
touchTiming(bool active)
{
	if (gTouchSync) {
		__atomic_store_n(&gTouchTEAfter, active ? mach_absolute_time() : UINT64_MAX, __ATOMIC_RELEASE);
		if (!active && hakios_touch_sync_reset != NULL) {
			hakios_touch_sync_reset();
		}
	}
}

static inline uint32_t
recStep(void)
{
	return gRecStep >= 2 && gRecStep <= 8 ? gRecStep : 3;
}
#define REC_STEP        recStep()

struct rec_header {
	char     magic[8];              /* "RWREC003" */
	uint32_t width, height;
	uint32_t frames;
	uint32_t oldest;                /* the place of the oldest frame (rec_ring; 0 until the memory has once been full) */
	uint64_t began;                 /* when the first frame was recorded, in nanoseconds of the kernel's time */
};
struct rec_frame {
	uint64_t nanoseconds;           /* since the first frame of the recording */
};

extern "C" uint64_t loader_recording[3];        /* { physical address, bytes, kernel address }: osfmk/arm64/loader_return.c */

static uint32_t
swapWord(const uint8_t * swap, unsigned offset)
{
	uint32_t value;

	memcpy(&value, swap + offset, sizeof(value));
	return value;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct RowJob;

class IOMobileFramebuffer : public IOService
{
	OSDeclareDefaultStructors(IOMobileFramebuffer);

public:
	IOLock *        fLock;
	uint8_t *       fBase;                  /* the draw target */
	uint8_t *       fBootBase;
	uint8_t *       fCmdShadow;
	bool            fCmdDrawing, fCmdValid;
	uint32_t        fCmdHz;
	uint32_t        fCmdFirst, fCmdEnd, fCmdPendingFirst, fCmdPendingEnd;
	uint64_t        fCmdCopyNs;
	uint32_t        fCmdLateCopies, fCmdLateDrops, fCmdFlipTimeouts;
	void cmdBegin(void);
	void cmdRows(uint32_t first, uint32_t end);
	bool cmdFinish(bool maySupersede = false);
	IOMemoryMap *   fBackMap[2];
	uint8_t *       fBackBase[2];
	uint64_t        fBackPhys[2];
	unsigned        fBackFront, fBackTraces; /* last confirmed composition and startup log count */
	bool            fBack, fBackPending, fBackPrepared;
	uint32_t        fBackSwapID;
	uint64_t        fBackLatchedAt, fStatBackSeedTime, fStatBackSeedMax, fStatBackWaitMax;
	uint64_t        fStatBackDrawTime, fStatBackDrawMax;
	uint32_t        fStatBackLatches, fStatBackTimeouts, fStatBackSeeds;
	uint32_t        fStatBackDraws;
	uint8_t *       fColorBuffer, *fColorScanout;
	bool            fColorPCC, fColorActive, fColorBuffered;
	uint32_t        fRemapMode;
	bool            fNightShiftSet, fColorFilterSet;
	int64_t         fNightShift[9], fColorFilter[9], fColorFilterPost[3];
	int32_t         fColorMatrix[3][3], fColorConstant[3];

	IOReturn colorCall(uint32_t selector, IOExternalMethodArguments * args);
	void colorApply(void);
	void colorBeginDraw(void);
	void colorFinishDraw(void);
	void colorWritePixels(void);
	void colorRefresh(void);
	uint32_t        fPanelWidth, fPanelHeight, fRowBytes;
	uint32_t        fWidth, fHeight;        /* the display as user space sees it */
	MiniIOSurface * fDefaultSurface;
	uint32_t        fSwapID;
	uint32_t        fSwapsShown;
	uint32_t        fLayersShown;           /* which layers the last swap had a surface in */
	bool            fGraphics;              /* the text console has been told to stop */
	/*
	 * A frame goes to the panel when the GPU is done with it: a thread of ours waits for that
	 * and copies it there, and whoever made the frame is back at the next one meanwhile. One
	 * frame waits at a time: the swap after it is held, in SwapEnd, until this one is being
	 * copied to the panel. Whoever draws is so at most two frames ahead of the panel, and
	 * needs a third surface to be that: CoreAnimation makes itself a new one for every frame.
	 * By default two frames may wait (boot-arg fb_queue=1: one, as before): CoreAnimation draws on a
	 * clock of its own, and a SwapEnd held past its next tick makes that tick late, the clock going
	 * on from there (rc.jobs.fps: 28% of the frames over 16.7 ms with two, 33% with one).
	 */
	IOLock *        fSwapLock;              /* around the next five */
	uint8_t         fSwap[SWAP_QUEUE][SWAP_SIZE];   /* the swaps on their way to the panel (fb_queue), from fSwapFirst on */
	MiniIOSurface * fSwapSurfaces[SWAP_QUEUE][SWAP_LAYERS]; /* ... their surfaces, held from SwapEnd on: their maker may let go of them */
	unsigned        fSwapFirst, fSwapsWaiting;
	uint64_t        fSwapSerial, fSwapComplete;
	uint32_t        fQueuedDirect[SWAP_QUEUE];
	uint32_t        fSwapRecent[8], fSwapRecentNext;
	uint32_t        fPanelSid, fEarlyPrev[2];
	uint32_t        fDirectHeldID, fDirectPendingID;
	MiniIOSurface * fDirectPending;         /* held until the engine confirms the flip */
	bool            fFlipPending;
	uint64_t        fFlipIssuedAt;
	uint64_t        fLastActivity;
	thread_call_t   fIdleCall;
	bool            fIdleSlow, fIdleFailed;
	/*
	 * ... and not whenever the GPU happens to be done, but on a beat of the refresh rate
	 * (boot-arg fb_beat=0: at once): frames then follow each other at an even pace whatever
	 * each took to draw, as long as there is one for every beat. The beat is this driver's own.
	 * (CoreAnimation does not go by the refresh notifications of this driver -- it never asks
	 * for them -- but by a clock of its own at the rate it reads here; and where the panel's
	 * scan is nobody can read: the display block's register clock is off.) It starts with a
	 * frame that comes later than a beat and a half after the one before -- the first after a
	 * pause, or every one of a renderer that does not keep up, the software one: such a frame
	 * is shown at once, a beat would only make it later still -- and gives way by an eighth of
	 * what a frame is early or late, so that frames are ready some six milliseconds before
	 * their beat: neither a slow one nor a quick one then lands on the wrong side of it.
	 */
	uint64_t        fBeat;                  /* the beat the last frame was shown on */
	vm_offset_t     fBeamIntf;              /* fb_beam: the DSI interface's registers, once they were seen to count */
	uint32_t        fBeamLines;             /* ... lines of a scan, blanking included */
	uint64_t        fBeamPeriod;            /* ... how long a scan takes */
	uint64_t        fBeamScan;              /* ... when the scan that shows the frame being written begins */
	uint64_t        fBeamShare;             /* ... how long a thread's share of the rows takes to write */
	uint64_t        fBeamRead;              /* ... how long the scan takes over its lines (a panel in command mode: less than fBeamPeriod) */
	uint64_t        fBeamAnchor;            /* ... when a scan was last seen to begin (a panel in command mode) */
	bool            fBeamCommand;           /* ... a panel in command mode: its line count runs only while a frame is sent, then rests */
	uint32_t        fStatScans, fStatScansMissed;   /* ... frames in time for the next scan, and those that were not */
	/* ... for each thread's share of the rows: how many, their time, begun after the scan reached them or not done before it left them, and done after it reached them */
	uint64_t        fStatShareTime[8];
	uint32_t        fStatShares[8], fStatShareTorn[8], fStatShareClose[8];
	uint32_t        fStatSettleReused;      /* ... frames not drawn again filtered: the GPU had their surface for the next frame */
	uint64_t        fReady;                 /* when the last frame was ready to be shown */
	uint32_t        fStatOnBeat;            /* frames that waited for a refresh, and for how long together */
	uint32_t        fStatSettled;           /* frames drawn again, filtered, once they stood still (fb_filter=2) */
	uint64_t        fStatBeatWait;
	uint32_t        fStatSurfaces[8];       /* the first different surfaces the bottom layer was given */
	uint32_t        fStatHeld, fStatLost;   /* swaps that waited for the one before; that gave up waiting */
	uint64_t        fSwapTime;              /* when the last swap was handed over */
	uint32_t        fStatSwapsLate;         /* swaps that came more than a refresh and a quarter after the one before (and no pause) */
	uint64_t        fStatWaiting;           /* how long frames waited for the GPU here */
	/* how the display is doing: frames and time spent drawing them here since fStatSince */
	uint32_t        fStatFrames;
	uint64_t        fStatSince, fStatDrawing;
	/* ... and how evenly: the time from each frame to the next, counted by the millisecond (the last count: longer) */
	uint64_t        fLastFrame;
	uint32_t        fFrameTimes[FRAME_TIMES + 1], fFramePauses, fFrameLongest;
	/* boot-arg fb_stats=1: the "fb:" line's period, since fFBStatsSince, and when the last frame went on the panel */
	struct fb_stats fFBStats;
	uint64_t        fFBStatsSince, fFBStatsLast;
	void reportFBStats(uint64_t now);
	/* boot-arg fb_diff=1: which pixels of the panel each frame changed (it costs: the panel's memory is slow to read) */
	bool            fDiff;
	uint64_t        fDiffPixels;
	uint32_t        fDiffLeft, fDiffTop, fDiffRight, fDiffBottom;
	/* the screen recording, if one was asked for */
	uint32_t *      fColumn;                /* drawLayer(): source column for every panel column */
	uint32_t        fCorner, fHole;         /* drawGlass() */
	uint16_t *      fGlassInset;            /* for each panel row, how many pixels at either end are not drawn */
	uint16_t *      fGlassHole;             /* ... and half the width of the hole in it, + 1; 0: none */
	bool            fGlassDrawn;
	uint16_t *      fColumnWeight;          /* ... with fb_filter: how much of the column after it, of 256 */
	uint32_t *      fBlendRow;              /* ... and a row of the picture blended from two (fBlendRowSize pixels) */
	uint32_t        fBlendRowSize;
	uint8_t *       fRecBase;
	uint64_t        fRecSize, fRecUsed;
	uint64_t        fFirstFrame, fRecFirst; /* when the first frame was shown, and the first recorded */
	bool            fRecDone;
	bool            fRecWrapped;            /* (rec_ring) the memory has been full once: frames go over the oldest */
	uint64_t        fRecCost, fRecCostMax;  /* what copying the recorded frames took (mach_absolute_time), and the worst */
	uint32_t        fRecCosted;             /* ... of how many frames: a line every 120 */

	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	void publishModes(void);
	void publishRefresh(void);
	MiniIOSurface * defaultSurface(void);
	IOReturn present(const uint8_t * swap);
	void completeSwap(uint64_t serial);
	void setPanelSwap(uint32_t sid, uint32_t retired);
	void updateScanGuard(void);
	void drainSwap(void);
	bool latchFlip(uint32_t timeout);
	bool swapPending(uint32_t id);
	void power(bool on, bool notifyGPU = true);
	int backlightDisplayPower(bool on, bool panelSleep, bool coordinated);
	void refreshWork(void);
	static void refreshFired(thread_call_param_t self, thread_call_param_t unused);
	void show(const uint8_t * swap, MiniIOSurface ** surfaces, uint64_t serial, uint32_t queuedDirect, bool &hides);
	void settle(const uint8_t * swap, MiniIOSurface ** surfaces, bool hides);
	bool fSettling;                 /* drawing the last frame again, filtered (fb_filter=2) */
	bool fFilterFrame;              /* this frame came slowly: filtered as it is (fb_filter=2) */
	void presenter(void);
	static void presenterMain(void * self, wait_result_t result);
	void reportFrameTimes(void);
	bool drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst, bool over);
	bool drawVideo(MiniIOSurface * s, const int32_t * src, const int32_t * dst, bool firstLayer);
	bool drawVideoLayers(const uint8_t * swap, MiniIOSurface ** surfaces);
	void drawGlass(void);
	void glassTables(void);
	void takeGraphics(void);
	bool munchBackStart(uint64_t phys);
	bool confirmBootScanout(void);
	void beginBack(void);
	void prepareBack(bool full);
	void issueBack(uint32_t id);
	void kernelPicture(const uint8_t * pixels, uint32_t columns, uint32_t rows, uint32_t rowBytes);
	bool directTest(bool &restored);
	bool munchMoreSlots(uint64_t *extra, unsigned &good, const uint64_t *reservation);
	bool munchSlotSeen(const char *what, uint64_t phys, uint8_t *ref, uint8_t *src, bool &restored);
	bool canScanDirect(void);
	bool opaqueTopCandidate(const uint8_t * swap, MiniIOSurface * s);
	bool topHides(const uint8_t * swap, MiniIOSurface * s);
	MiniIOSurface * likelyDirect(const uint8_t * swap, MiniIOSurface ** surfaces);
	MiniIOSurface * directSurface(const uint8_t * swap, MiniIOSurface ** surfaces, bool hides, bool account = true);
	bool            fDirect, fDirectOn;     /* tested (fb_direct); VIG0 is on a surface now */
	uint32_t        fDirectStride, fDirectWidth, fDirectHeight; /* the source geometry VIG0 has now */
	MiniIOSurface * fDirectHeld;            /* the surface being scanned out: held, and in use, until the next is taken */
	uint32_t        fStatDirect, fStatDirectMissed;
	uint32_t        fStatAsync, fStatAsyncNot, fStatAsyncFreed;
	uint32_t        fStatHidden, fStatHeldBack;
	uint32_t        fNoDirectFrames;         /* copy app frames while their drawables have mixed slot availability */
	uint32_t        fStatWhy[4];            /* frames not scanned out: no slot, visible lower layers, geometry */
	uint32_t        fWhyWidth, fWhyHeight, fWhyRow;
	void drawRows(const struct RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow);
	void takeRows(const struct RowJob * job, uint32_t * blendRow, unsigned drawer);
	uint64_t drawRowBand(const struct RowJob * job, uint32_t * blendRow, unsigned drawer);
	static void helperMain(void * self, wait_result_t result);
	static void beamProbeMain(void * self, wait_result_t result);
	void beamProbe(void);
	uint64_t beamNextScan(uint64_t now);
	void beamWait(const struct RowJob * job, int32_t lastRow);
	void beamShareDone(const struct RowJob * job, unsigned share, int32_t firstRow, int32_t lastRow, uint64_t began);
	/* the scaling shared out (fb_threads): fThreads drawers, the presenter and fThreads - 1 helpers */
	unsigned        fThreads;
	IOLock *        fHelperLock;
	const struct RowJob * fHelperJob;
	uint64_t        fHelperGeneration;
	unsigned        fHelpersBusy, fHelpersAssigned, fHelpersStarted;
	uint32_t *      fHelperBlend[7];
	volatile SInt32 fRowNext;
	uint64_t        fJobBegan;
	uint16_t        fJobChunks[8], fJobStartUs[8];
	void record(MiniIOSurface * s);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

/* The framebuffer is registered for the life of the kernel, like its presenter. */
static IOMobileFramebuffer * gBackFramebuffer;
static IOMobileFramebuffer * gCaptureFramebuffer;

static void
munchBackReservation(uint64_t (&slots)[2])
{
	DTEntry chosen;
	const void *property;
	unsigned int size;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "hakios-fb-slots", &property, &size) != kSuccess || size != sizeof(slots)) {
		return;
	}
	uint64_t range[2];
	memcpy(range, property, sizeof(range));
	uint64_t at = range[0], count = range[1];
	if (at == 0 || (at & 0xffff) != 0 || count == 0 || count > 2 || at > 0xc0000000ULL - count * kMunchSlotBytes) {
		return;
	}
	uint64_t end = at + count * kMunchSlotBytes;
	if ((at < 0x9e400000ULL && end > kMunchFBPhys) || (at < (uint64_t)gPhysBase + gPhysSize && end > gPhysBase)) {
		return;
	}
	memcpy(slots, range, sizeof(range));
}

static void
setNumber(OSDictionary * dict, const char * key, uint64_t value)
{
	OSNumber * n = OSNumber::withNumber(value, 32);

	if (n != NULL) {
		dict->setObject(key, n);
		n->release();
	}
}

/*
 * The modes of the display, the way CoreAnimation reads them (the properties TimingElements
 * and ColorElements; without a mode it draws nothing). One timing, the panel's size at
 * 60 Hz (boot-arg fb_hz=N: at N), with one colour mode, 8-bit RGB. The identifiers are what "the current mode"
 * (block 0x40) answers with.
 */
#define kFBTimingID     1
#define kFBColorID      1

/*
 * The refresh the window server clocks its frames by: the property IOMFBDisplayRefresh, a dictionary of the shortest
 * interval between refreshes, the longest, and the step between them (QuartzCore, windowserver-apple-display.cpp:
 * displayMinRefreshInterval, displayRefreshStepMachTime; CoreMedia's FPSupport: displayMaxRefreshInterval,
 * displayRefreshStep). Without it CoreAnimation takes a built-in panel for a 60 Hz one whatever its timing says: the
 * mode it makes is "internal_panel (fixed)" at 60, UIScreen's maximumFramesPerSecond is 60, and frames came at 60 on
 * the 120 Hz panel (userland/src/fps_info.m, 30 October).
 * The intervals are in units of 2^-32 of a second (32.32 fixed point), not in mach_absolute_time's: given 1/120 s in
 * the phone's ticks (160000 of 19.2 MHz) CoreAnimation answered a refresh rate of 26844 a second, which is
 * 2^32 / 160000. Only the step whose name says MachTime is in ticks. This panel does not vary its rate, so all of
 * them are the one interval, fb_hz's.
 */
void
IOMobileFramebuffer::publishRefresh(void)
{
	OSDictionary * refresh = OSDictionary::withCapacity(4);
	uint32_t told = gCARefreshHz >= 1 && gCARefreshHz <= 480 ? gCARefreshHz : refreshHz();
	uint64_t interval = (1ULL << 32) / told, ticks;

	if (refresh == NULL) {
		return;
	}
	nanoseconds_to_absolutetime(NSEC_PER_SEC / told, &ticks);
	setNumber(refresh, "displayMinRefreshInterval", interval);
	setNumber(refresh, "displayMaxRefreshInterval", interval);
	setNumber(refresh, "displayRefreshStep", interval);
	setNumber(refresh, "displayRefreshStepMachTime", ticks);
	setProperty("IOMFBDisplayRefresh", refresh);
	refresh->release();
	IOLog("MiniIOMobileFramebuffer: IOMFBDisplayRefresh: %u Hz (the panel: %u), an interval of %llu (2^-32 s), %llu ticks\n",
	    told, refreshHz(), interval, ticks);
}

void
IOMobileFramebuffer::publishModes(void)
{
	OSDictionary * timing = OSDictionary::withCapacity(8);
	OSDictionary * horizontal = OSDictionary::withCapacity(4);
	OSDictionary * vertical = OSDictionary::withCapacity(4);
	OSDictionary * color = OSDictionary::withCapacity(8);
	OSArray * timings = OSArray::withCapacity(1);
	OSArray * colors = OSArray::withCapacity(1);
	const uint32_t rate = refreshHz() << 16;                /* 16.16 fixed point */

	if (timing == NULL || horizontal == NULL || vertical == NULL || color == NULL || timings == NULL || colors == NULL) {
		return;
	}
	setNumber(color, "ID", kFBColorID);
	setNumber(color, "PixelEncoding", 0);                   /* RGB 4:4:4 */
	setNumber(color, "Depth", 8);
	setNumber(color, "Colorimetry", 1);
	setNumber(color, "EOTF", 1);
	setNumber(color, "DynamicRange", 0);
	setNumber(color, "Score", 1);
	color->setObject("IsVirtual", kOSBooleanFalse);
	colors->setObject(color);

	setNumber(horizontal, "Active", fWidth);
	setNumber(horizontal, "Total", fWidth);
	setNumber(horizontal, "SyncRate", rate);
	setNumber(horizontal, "PreciseSyncRate", rate);
	setNumber(vertical, "Active", fHeight);
	setNumber(vertical, "Total", fHeight);
	setNumber(vertical, "SyncRate", rate);
	setNumber(vertical, "PreciseSyncRate", rate);
	setNumber(timing, "ID", kFBTimingID);
	setNumber(timing, "Score", 1);
	timing->setObject("IsVirtual", kOSBooleanFalse);
	timing->setObject("IsOverscanned", kOSBooleanFalse);
	timing->setObject("HorizontalAttributes", horizontal);
	timing->setObject("VerticalAttributes", vertical);
	timing->setObject("ColorModes", colors);
	timings->setObject(timing);

	setProperty("TimingElements", timings);
	setProperty("ColorElements", colors);
	publishRefresh();
	OSSafeReleaseNULL(timings);
	OSSafeReleaseNULL(colors);
	OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horizontal);
	OSSafeReleaseNULL(vertical);
	OSSafeReleaseNULL(color);
}

bool
IOMobileFramebuffer::start(IOService * provider)
{
	thread_t thread;

	if (!IOService::start(provider)) {
		return false;
	}
	if (vinfo.v_baseaddr == 0 || vinfo.v_width == 0 || vinfo.v_height == 0 || vinfo.v_depth != 32) {
		IOLog("MiniIOMobileFramebuffer: no usable boot framebuffer (%ux%u, depth %u)\n", vinfo.v_width, vinfo.v_height,
		    vinfo.v_depth);
		return false;
	}
	if (hakios_munch_panel_start != NULL) {
		uint32_t explicitHz;

		gMunchPanelHz = hakios_munch_panel_start();
		gFollowMunchPanel = gMunchPanelHz != 0 && !PE_parse_boot_argn("fb_hz", &explicitHz, sizeof(explicitHz));
	}
	if (gBeam != 0 && kernel_thread_start(beamProbeMain, this, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "the panel's scan: looked at");
		thread_deallocate(thread);
	}
	if (gMeasure && kernel_thread_start(measurePanel, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	fLock = IOLockAlloc();
	fSwapLock = IOLockAlloc();
	if (gScan != 0 && hakios_soc_is("sm8250") && kernel_thread_start(scanProbe, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
	if (panel_thread_start(&IOMobileFramebuffer::presenterMain, this, &thread) != KERN_SUCCESS) {
		IOLog("MiniIOMobileFramebuffer: no thread to put frames on the panel with\n");
		return false;
	}
	thread_set_thread_name(thread, "frames to the panel");
	thread_deallocate(thread);
	fThreads = gThreads >= 1 && gThreads <= 8 ? gThreads : 1;
	fHelperLock = IOLockAlloc();
	for (unsigned i = 0; i + 1 < fThreads; i++) {
		if (panel_thread_start(&IOMobileFramebuffer::helperMain, this, &thread) != KERN_SUCCESS) {
			fThreads = i + 1;
			break;
		}
		thread_set_thread_name(thread, "frames to the panel: a helper");
		thread_deallocate(thread);
	}
	fBase = (uint8_t *) vinfo.v_baseaddr;
	fBootBase = fBase;
	fPanelWidth = vinfo.v_width;
	fPanelHeight = vinfo.v_height;
	fRowBytes = vinfo.v_rowbytes;
	fCorner = gFBCorner;
	fHole = gFBHole;
	glassTables();
	fWidth = gFBWidth ? gFBWidth : fPanelWidth;
	fHeight = gFBHeight ? gFBHeight : fPanelHeight;
	if (gFBScale != 0 && gFBScale != kFBDefaultScale) {
		static const char * const places[][2] = { { "/chosen", "display-scale" }, { "/product", "artwork-scale-factor" } };
		uint32_t scale = gFBScale;

		if (gFBSubtype == 0) {
			fWidth = kFBPointsWide * scale;
			fHeight = kFBPointsHigh * scale;
		} else {
			IORegistryEntry * product = IORegistryEntry::fromPath("/product", gIODTPlane);
			uint32_t subtype = gFBSubtype;

			if (product != NULL) {
				product->setProperty("artwork-device-subtype", &subtype, sizeof(subtype));
				product->release();
			}
		}
		/* what the loader's device tree says about the scale is where MobileGestalt has it from */
		for (unsigned i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
			IORegistryEntry * node = IORegistryEntry::fromPath(places[i][0], gIODTPlane);

			if (node != NULL) {
				node->setProperty(places[i][1], &scale, sizeof(scale));
				node->release();
			}
		}
	}
	fColumn = IONewZero(uint32_t, fPanelWidth);
	fColumnWeight = IONewZero(uint16_t, fPanelWidth);
	fDiff = gDiff != 0;
	fDiffLeft = fDiffTop = ~0u;
	IOLog("MiniIOMobileFramebuffer: display %ux%u on a panel of %ux%u (%u bytes per row)\n", fWidth, fHeight,
	    fPanelWidth, fPanelHeight, fRowBytes);

	if (gRecSeconds != 0) {
		/* one piece of physical memory: the loader will send it over USB as it lies */
		IOBufferMemoryDescriptor * memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
		    kIODirectionInOut | kIOMemoryPhysicallyContiguous, (mach_vm_size_t) gRecMegabytes << 20, ~0ULL);

		if (memory != NULL) {
			struct rec_header * header = (struct rec_header *) memory->getBytesNoCopy();

			fRecBase = (uint8_t *) header;
			fRecSize = (uint64_t) gRecMegabytes << 20;
			fRecUsed = sizeof(*header);
			bzero(header, sizeof(*header));
			memcpy(header->magic, "RWREC003", 8);
			header->width = fWidth / REC_STEP;
			header->height = fHeight / REC_STEP;
			loader_recording[0] = memory->getPhysicalSegment(0, NULL);
			loader_recording[1] = fRecUsed;
			loader_recording[2] = (uint64_t) (uintptr_t) fRecBase;
			IOLog("MiniIOMobileFramebuffer: recording %u s of the screen at %ux%u from second %u, into %u MB at %#llx%s\n",
			    gRecSeconds, header->width, header->height, gRecStart, gRecMegabytes, loader_recording[0],
			    gRecRing ? ", the last of it kept (rec_ring)" : "");
		} else {
			IOLog("MiniIOMobileFramebuffer: no memory for a recording of %u MB\n", gRecMegabytes);
		}
	}

	uint64_t backSlots[2] = {};
	if (gFBBack == 1 && hakios_soc_is("sm8250")) {
		munchBackReservation(backSlots);
	}
	if (gFBDirect != 0 && fRecBase == NULL && !fDiff) {
		bool restored = true;
		uint64_t extra[2];
		unsigned good = 0;

		if (directTest(restored) && munchMoreSlots(extra, good, backSlots)) {
			MiniIOSurfaceSetScanout(fWidth, fHeight, kMunchSlotsPhys, kMunchSlotBytes, 2);
			for (unsigned i = 0; i < good; i++) {
				MiniIOSurfaceAddScanoutSlot(extra[i]);
			}
			fDirect = true;
		}
	}

	if ((gFBColor == 1 || gFBColor == 2) && hakios_munch_pcc_probe != NULL && hakios_munch_pcc_set != NULL) {
		fColorPCC = gFBColor == 1 && !fFlipPending && hakios_munch_pcc_probe(kMunchFBPhys, fRowBytes, fPanelWidth, fPanelHeight);
		if (!fColorPCC) {
			fColorBuffer = IONew(uint8_t, (size_t)fRowBytes * fPanelHeight);
		}
		IOLog("MiniIOMobileFramebuffer: color transforms: %s\n", fColorPCC ? "DSPP0 PCC" :
		    fColorBuffer != NULL ? "composition fallback" : "no composition buffer");
	}
	if (gFBBack == 1) {
		fBack = backSlots[0] != 0 && !fFlipPending && munchBackStart(backSlots[0]);
		if (!fBack) {
			hakios_tl("fb_back: unavailable, using the boot framebuffer for CPU composition\n");
		}
		if (fBack || fFlipPending) {
			__atomic_store_n(&gBackFramebuffer, this, __ATOMIC_RELEASE);
		}
	}

	bool measurePacing = gVSyncLayout == 2 || gRefreshIdle;
	const bool stageCopy = (gCmdSync || gClearSync) && !fBack && hakios_munch_wait_copy != NULL;
	fCmdHz = gMunchPanelHz;
	if ((measurePacing || ((gTouchSync || stageCopy) && gMunchPanelHz == 0)) && hakios_munch_refresh_hz != NULL) {
		uint32_t configured;
		uint32_t measured = hakios_munch_refresh_hz();

		if (fCmdHz == 0) {
			fCmdHz = measured;
		}
		if (gTouchSync) {
			__atomic_store_n(&gTouchPanelHz, measured, __ATOMIC_RELEASE);
		}
		if (measurePacing && !PE_parse_boot_argn("fb_hz", &configured, sizeof(configured))) {
			gPanelHz = measured;
		}
		if (gRefreshIdle && measured == 120 && refreshHz() == 120 && hakios_munch_refresh_idle != NULL) {
			fIdleCall = thread_call_allocate_with_options(refreshFired, this, THREAD_CALL_PRIORITY_USER, 0);
			if (fIdleCall != NULL) {
				fLastActivity = mach_absolute_time();
				if (gTouchSync) {
					__atomic_store_n(&gTouchRefreshCall, fIdleCall, __ATOMIC_RELEASE);
				}
				thread_call_enter(fIdleCall);
			}
		}
		IOLog("MiniIOMobileFramebuffer: Munch scan-out measured %u Hz, pacing %u Hz, idle refresh %s\n",
		    measured, refreshHz(), fIdleCall != NULL ? "enabled" : "disabled");
	}
	if (gTouchSync && gMunchPanelHz != 0) {
		__atomic_store_n(&gTouchPanelHz, gMunchPanelHz, __ATOMIC_RELEASE);
	}
	/* The back-buffer and direct paths already publish with a hardware flip. */
	if (stageCopy && fCmdHz != 0 && fPanelHeight <= 4096 && fRowBytes <= 32768) {
		fCmdShadow = IONew(uint8_t, (size_t)fRowBytes * fPanelHeight);
		IOLog("MiniIOMobileFramebuffer: command-mode CPU copy staging %s\n",
		    fCmdShadow != NULL ? "enabled" : "allocation failed");
	}
	gVSyncClientLock = IOLockAlloc();
	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	/* for who draws with the GPU (userland/src/eagl.c): a frame need not be waited for before it is handed over */
	setProperty("HakiosWaitsForGPU", kOSBooleanTrue);
	publishModes();
	setName("disp0");
	registerService();
	return true;
}

static void
fillPixels(uint8_t * base, uint32_t rowBytes, uint32_t width, uint32_t height, uint32_t value)
{
	for (uint32_t y = 0; y < height; y++) {
		uint32_t * row = (uint32_t *) (base + (size_t) y * rowBytes);

		for (uint32_t x = 0; x < width; x++) {
			row[x] = value;
		}
	}
}

bool
IOMobileFramebuffer::confirmBootScanout(void)
{
	if (hakios_munch_flip_to(kMunchFBPhys, 100000)) {
		return true;
	}
	/* Leave the restore pending if the hardware does not confirm ownership. */
	fFlipPending = true;
	fFlipIssuedAt = mach_absolute_time();
	hakios_munch_scan_source(kMunchFBPhys, 0, 0, 0);
	return false;
}

/*
 * Probe both scan-out addresses with Alioth's unchanged/changed MISR test. Leave the console's
 * buffer on screen. Make the pixel change in the reserved slot while it is off-screen.
 */
bool
IOMobileFramebuffer::munchBackStart(uint64_t phys)
{
	const size_t bytes = (size_t) fRowBytes * fPanelHeight;

	if (bytes > kMunchSlotsPhys - kMunchFBPhys || (uint64_t) fPanelWidth * 4 > fRowBytes ||
	    hakios_munch_flip_probe == NULL || hakios_munch_flip_to == NULL || hakios_munch_flip_wait == NULL ||
	    hakios_munch_flip_issue == NULL || hakios_munch_scan_source == NULL || hakios_munch_flip_misr == NULL ||
	    hakios_munch_flip_misr_off == NULL ||
	    !hakios_munch_flip_probe(kMunchFBPhys, fRowBytes, fPanelWidth, fPanelHeight) || !confirmBootScanout()) {
		return false;
	}
	fBackPhys[0] = kMunchFBPhys;
	fBackPhys[1] = phys;
	for (unsigned i = 0; i < 2; i++) {
		IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(fBackPhys[i], bytes, kIODirectionInOut);

		if (md != NULL) {
			fBackMap[i] = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
			md->release();
		}
		if (fBackMap[i] == NULL) {
			OSSafeReleaseNULL(fBackMap[0]);
			return false;
		}
		fBackBase[i] = (uint8_t *)fBackMap[i]->getVirtualAddress();
	}

	memcpy(fBackBase[1], fBackBase[0], bytes);
	__asm__ volatile ("dsb sy" ::: "memory");
	uint32_t original = hakios_munch_flip_misr(2);
	bool taken = hakios_munch_flip_to(phys, 100000);
	uint32_t same = hakios_munch_flip_misr(2), changed = 0;
	bool restored = confirmBootScanout();
	bool changedTaken = false;
	if (taken && restored && original != 0 && original == same) {
		uint32_t *pixel = (uint32_t *)(fBackBase[1] + (size_t) (fPanelHeight / 2) * fRowBytes) + fPanelWidth / 2;

		*pixel ^= 0x00ffffffu;
		__asm__ volatile ("dsb sy" ::: "memory");
		changedTaken = hakios_munch_flip_to(phys, 100000);
		changed = hakios_munch_flip_misr(2);
		restored = confirmBootScanout();
	}
	uint32_t back = hakios_munch_flip_misr(2);
	hakios_munch_flip_misr_off();
	bool pass = changedTaken && changed != 0 && changed != original && restored && back == original;
	hakios_tl("fb_back: MISR boot %#x copy %#x changed %#x restored %#x, %s\n", original, same, changed, back,
	    pass ? "passed" : "failed");
	if (!pass) {
		OSSafeReleaseNULL(fBackMap[1]);
		OSSafeReleaseNULL(fBackMap[0]);
		return false;
	}
	hakios_tl("fb_back: CPU composition uses %#llx and %#llx (%ux%u, %u-byte stride)\n",
	    fBackPhys[0], fBackPhys[1], fPanelWidth, fPanelHeight, fRowBytes);
	return true;
}

void
IOMobileFramebuffer::takeGraphics(void)
{
	if (!fGraphics) {
		fGraphics = true;
		PE_initialize_console(NULL, kPEGraphicsMode);
		if (fBack) {
			/* Stop both text and boot progress before either CPU buffer can be reused. */
			PE_initialize_console(NULL, kPEReleaseScreen);
		}
	}
}

void
IOMobileFramebuffer::beginBack(void)
{
	assert(!fFlipPending);
	fBase = fBackBase[fBackFront ^ 1];
	fBackPrepared = false;
	fGlassDrawn = false;
}

/* The first writer decides whether it covers the whole image or needs the old pixels. */
void
IOMobileFramebuffer::prepareBack(bool full)
{
	if (!fBack || fBackPrepared || fBase == fColorBuffer) {
		return;
	}
	fBackPrepared = true;
	if (!full) {
		uint64_t began = mach_absolute_time();

		memcpy(fBase, fBackBase[fBackFront], (size_t) fRowBytes * fPanelHeight);
		uint64_t took = mach_absolute_time() - began;
		fStatBackSeeds++;
		fStatBackSeedTime += took;
		fStatBackSeedMax = MAX(fStatBackSeedMax, took);
	}
}

void
IOMobileFramebuffer::issueBack(uint32_t id)
{
	uint64_t phys = fBackPhys[fBackFront ^ 1];

	assert(!fFlipPending && fBase == fBackBase[fBackFront ^ 1] && fGraphics);
	fBase = fBootBase;
	__asm__ volatile ("dsb sy" ::: "memory");
	fBackPending = fFlipPending = true;
	fDirectPendingID = id;
	if (fBackTraces < 4) {
		fBackTraces++;
		uint64_t front = fDirectHeld != NULL ? fDirectHeld->scanPhys + fDirectHeld->info.offset : fBackPhys[fBackFront];

		hakios_tl("fb_back: draw %#llx, scan %#llx, queue flip for swap %u\n", phys, front, id);
	}
	fFlipIssuedAt = mach_absolute_time();
	if (fDirectOn) {
		hakios_munch_scan_source(phys, 0, 0, 0);
	} else {
		hakios_munch_flip_issue(phys);
	}
}

/*
 * fb_direct's test (hakios-alioth's aliothDirectTest()): the panel's size all of one colour, shown as it is, gives a
 * signature; the display's size all of that colour, scaled by VIG0, must give the same one, and of another colour
 * another; then back to the panel's buffer, which must give another again. Both slots are used, then cleared.
 */
bool
IOMobileFramebuffer::directTest(bool &restored)
{
	uint32_t stride = (fWidth * 4 + 63) & ~63u;
	size_t bytes = (size_t) stride * fHeight, panel = (size_t) fRowBytes * fPanelHeight;
	IOMemoryDescriptor * md;
	IOMemoryMap * map = NULL;

	if (!hakios_soc_is("sm8250") || hakios_munch_flip_probe == NULL || hakios_munch_scan_source == NULL ||
	    hakios_munch_flip_to == NULL || hakios_munch_flip_wait == NULL || hakios_munch_flip_misr == NULL ||
	    hakios_munch_flip_misr_off == NULL || bytes > kMunchSlotBytes || panel > kMunchSlotBytes ||
	    !hakios_munch_flip_probe(kMunchFBPhys, fRowBytes, fPanelWidth, fPanelHeight)) {
		hakios_tl("fb_direct: the display engine is not as expected, or a frame is too big: no direct scan-out\n");
		return false;
	}
	if (gFBBack == 1 && !confirmBootScanout()) {
		restored = false;
		return false;
	}
	md = IOMemoryDescriptor::withPhysicalAddress(kMunchSlotsPhys, 2 * kMunchSlotBytes, kIODirectionInOut);
	if (md != NULL) {
		map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
		md->release();
	}
	if (map == NULL) {
		hakios_tl("fb_direct: the slots cannot be mapped: no direct scan-out\n");
		return false;
	}
	uint8_t * ref = (uint8_t *) map->getVirtualAddress();
	bool pass = munchSlotSeen("fb_direct", kMunchSlotsPhys + kMunchSlotBytes, ref, ref + kMunchSlotBytes, restored);
	map->release();
	return pass;
}

/* Only the loader's reserved range is eligible for an extra slot. */
bool
IOMobileFramebuffer::munchMoreSlots(uint64_t *extra, unsigned &good, const uint64_t *reservation)
{
	uint32_t slots = 4, more = 0;
	uint64_t at = 0;

	PE_parse_boot_argn("fb_slots", &slots, sizeof(slots));
	if (slots <= 2) {
		return true;
	}
	if (reservation[0] != 0) {
		if (reservation[1] == 1) {
			hakios_tl("fb_slots: loader slot reserved for composition, keeping two CoreAnimation slots\n");
			return true;
		}
		at = reservation[0] + kMunchSlotBytes;
		more = (uint32_t)reservation[1] - 1;
	} else {
		PE_parse_boot_argn("fb_slots_pa", &at, sizeof(at));
		PE_parse_boot_argn("fb_slots_more", &more, sizeof(more));
	}
	if (at == 0 || more == 0) {
		hakios_tl("fb_slots: no loader reservation, keeping two slots\n");
		return true;
	}
	if (more > 2 || (at & 0xffff) != 0 || at > 0xc0000000ULL - more * kMunchSlotBytes ||
	    (at < 0x9e400000ULL && at + more * kMunchSlotBytes > kMunchFBPhys)) {
		hakios_tl("fb_slots: invalid loader range at %#llx (%u slots), keeping two slots\n", at, more);
		return true;
	}
	if (more > slots - 2) {
		more = slots - 2;
	}

	IOMemoryDescriptor *ref = IOMemoryDescriptor::withPhysicalAddress(kMunchSlotsPhys, kMunchSlotBytes,
	    kIODirectionInOut);
	IOMemoryDescriptor *mem = IOMemoryDescriptor::withPhysicalAddress(at, more * kMunchSlotBytes,
	    kIODirectionInOut);
	IOMemoryMap *refMap = ref != NULL ?
	    ref->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : NULL;
	IOMemoryMap *map = mem != NULL ?
	    mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache) : NULL;

	OSSafeReleaseNULL(ref);
	OSSafeReleaseNULL(mem);
	bool restored = true;
	if (refMap != NULL && map != NULL) {
		uint8_t *pixels = (uint8_t *) map->getVirtualAddress();
		uint8_t *refPixels = (uint8_t *) refMap->getVirtualAddress();
		for (unsigned i = 0; i < more && restored; i++) {
			uint64_t phys = at + i * kMunchSlotBytes;
			if (munchSlotSeen("fb_slots", phys, refPixels, pixels + i * kMunchSlotBytes, restored)) {
				extra[good++] = phys;
				hakios_tl("fb_slots: accepted extra slot at %#llx\n", phys);
			} else if (restored) {
				hakios_tl("fb_slots: rejected extra slot at %#llx\n", phys);
			}
		}
	} else {
		hakios_tl("fb_slots: cannot map loader range at %#llx, keeping two slots\n", at);
	}
	OSSafeReleaseNULL(map);
	OSSafeReleaseNULL(refMap);
	if (restored) {
		hakios_tl("fb_slots: %u slots ready for CoreAnimation\n", 2 + good);
	}
	return restored;
}

bool
IOMobileFramebuffer::munchSlotSeen(const char *what, uint64_t phys, uint8_t *ref, uint8_t *src, bool &restored)
{
	/*
	 * Two near-blacks a step apart, not the K40's blue and purple: the test shows nothing anyone notices at the start
	 * (the boot picture is black around the logo), and INTF_1's signature still tells one from the other.
	 */
	const uint32_t colour = 0xff010101, other = 0xff020202;
	uint32_t stride = (fWidth * 4 + 63) & ~63u;

	fillPixels(ref, fRowBytes, fPanelWidth, fPanelHeight, colour);
	__asm__ volatile ("dsb sy" ::: "memory");
	int shown = hakios_munch_flip_to(kMunchSlotsPhys, 100000);
	uint32_t a = hakios_munch_flip_misr(2);
	fillPixels(src, stride, fWidth, fHeight, colour);
	__asm__ volatile ("dsb sy" ::: "memory");
	hakios_munch_scan_source(phys, fWidth, fHeight, stride);
	int taken = hakios_munch_flip_wait(100000);
	uint32_t b = hakios_munch_flip_misr(2);
	uint32_t c = 0;
	bool writable = true;
	if (gFBBack == 1) {
		hakios_munch_scan_source(kMunchSlotsPhys, 0, 0, 0);
		writable = hakios_munch_flip_wait(100000);
	}
	if (writable) {
		fillPixels(src, stride, fWidth, fHeight, other);
		__asm__ volatile ("dsb sy" ::: "memory");
		if (gFBBack == 1) {
			hakios_munch_scan_source(phys, fWidth, fHeight, stride);
			writable = hakios_munch_flip_wait(100000);
		}
		c = writable ? hakios_munch_flip_misr(2) : 0;
	}
	hakios_munch_scan_source(kMunchFBPhys, 0, 0, 0);
	int back = hakios_munch_flip_wait(100000);
	uint32_t d = hakios_munch_flip_misr(2);
	hakios_munch_flip_misr_off();
	restored = back != 0;
	if (!restored) {
		fDirect = false;
		hakios_munch_scan_source(kMunchFBPhys, 0, 0, 0);
		if (!hakios_munch_flip_wait(100000) && gFBBack == 1) {
			fFlipPending = true;
			fFlipIssuedAt = mach_absolute_time();
		}
		hakios_tl("fb_slots: panel restore timed out after testing %#llx: no direct scan-out\n", phys);
		return false;
	}
	bzero(ref, kMunchSlotBytes);
	bzero(src, kMunchSlotBytes);
	__asm__ volatile ("dsb sy" ::: "memory");
	/* (no test that the panel buffer gives another signature: it may be as black as the test; `restored` says VIG0 went back) */
	bool pass = shown && taken && a != 0 && b == a && c != 0 && c != a;
	const char *result = pass ? "used" : "not used";
	if (strcmp(what, "fb_direct") == 0) {
		result = pass ? "frames are scanned out of CoreAnimation's surfaces" : "no direct scan-out";
	}
	hakios_tl("%s: test %#llx %ux%u -> %ux%u: panel-size %#x, scaled %#x (%s), other colour %#x (%s), "
	    "back %#x; %s\n", what, phys, fWidth, fHeight, fPanelWidth, fPanelHeight, a, b, b == a ? "same" : "DIFFERENT",
	    c, c != a ? "different" : "SAME", d, result);
	return pass;
}

/* oosexgang/hakios-xnu-kernel f995edf7: check both the stride and the mapped extent before reading rows. */
static bool
rowsFit(uint32_t stride, uint32_t rows, uint64_t rowBytes, uint64_t available)
{
	return rows != 0 && rowBytes != 0 && rowBytes <= stride &&
	       (uint64_t) (rows - 1) * stride + rowBytes <= available;
}

static bool
surfaceHolds(const MiniIOSurface * s, uint32_t rows, uint32_t columns)
{
	return s->info.offset <= s->info.allocSize &&
	       rowsFit(s->info.bytesPerRow, rows, (uint64_t) columns * 4, s->info.allocSize - s->info.offset);
}

/* Copy the confirmed source while its IOSurface and the software front buffer are pinned. */
static int
hdbFramebuffer SYSCTL_HANDLER_ARGS
{
	if (gHDBScreen != 1) {
		return ENOENT;
	}
	if (req->p == NULL || proc_suser(req->p) != 0) {
		return EPERM;
	}
	IOMobileFramebuffer *fb = __atomic_load_n(&gCaptureFramebuffer, __ATOMIC_ACQUIRE);
	if (fb == NULL) {
		return ENXIO;
	}
	struct {
		char magic[4];
		uint32_t width, height, stride;
	} header = { { 'H', 'K', 'F', 'B' }, 0, 0, 0 };
	uint8_t *snapshot = NULL;
	size_t pixels = 0;
	int error = 0;

	IOLockLock(fb->fLock);
	if (!fb->fGraphics || fb->fSwapsShown == 0 || __atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE) ||
	    !fb->latchFlip(40000)) {
		error = EAGAIN;
	} else {
		const MiniIOSurface *direct = fb->fDirectHeld;
		header.width = direct != NULL ? direct->info.width : fb->fPanelWidth;
		header.height = direct != NULL ? direct->info.height : fb->fPanelHeight;
		header.stride = header.width * 4;
		const uint32_t stride = direct != NULL ? direct->info.bytesPerRow : fb->fRowBytes;
		if (header.width == 0 || header.height == 0 || header.width > 4096 || header.height > 4096 ||
		    (uint64_t)header.stride * header.height > 16 * 1024 * 1024 ||
		    stride < header.stride || (direct != NULL && !surfaceHolds(direct, header.height, header.width))) {
			error = EOVERFLOW;
		} else {
			pixels = (size_t)header.stride * header.height;
			if (req->oldptr != USER_ADDR_NULL) {
				snapshot = (uint8_t *)IOMalloc(pixels);
				if (snapshot == NULL) {
					error = ENOMEM;
				} else {
					const uint8_t *base = direct != NULL ? direct->readPixels() :
					    fb->fBack ? fb->fBackBase[fb->fBackFront] : fb->fBootBase;

					for (uint32_t y = 0; y < header.height; y++) {
						memcpy(snapshot + (size_t)y * header.stride, base + (size_t)y * stride, header.stride);
					}
				}
			}
		}
	}
	IOLockUnlock(fb->fLock);
	if (error == 0 && req->oldptr == USER_ADDR_NULL) {
		error = SYSCTL_OUT(req, NULL, sizeof(header) + pixels);
	} else if (error == 0) {
		error = SYSCTL_OUT(req, &header, sizeof(header));
		if (error == 0) {
			error = SYSCTL_OUT(req, snapshot, pixels);
		}
	}
	if (snapshot != NULL) {
		IOFree(snapshot, pixels);
	}
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, hdb_framebuffer, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, hdbFramebuffer, "S,hdb_framebuffer", "debug snapshot of the confirmed scan-out source");

/* Layer 0's surface of the display's size, all of it shown over all of the display. */
static bool
wholeDisplay(const uint8_t * swap, MiniIOSurface * s, uint32_t width, uint32_t height)
{
	int32_t src[4], dst[4];

	memcpy(src, swap + SWAP_SOURCE(0), sizeof(src));
	memcpy(dst, swap + SWAP_DEST(0), sizeof(dst));
	return s != NULL && s->info.width == width && s->info.height == height && s->info.bytesPerElement == 4 &&
	       s->info.planeCount == 0 &&
	       !(src[2] > 0 && (src[0] != 0 || src[1] != 0 || (uint32_t) src[2] != width || (uint32_t) src[3] != height)) &&
	       !(dst[2] > 0 && (dst[0] != 0 || dst[1] != 0 || (uint32_t) dst[2] != width || (uint32_t) dst[3] != height)) &&
	       surfaceHolds(s, height, width);
}

/* Read the alpha of a 32 by 48 grid after the producer's fence has completed. */
static bool
surfaceOpaque(MiniIOSurface * s)
{
	uint32_t width = s->info.width, height = s->info.height, row = s->info.bytesPerRow;

	if (s->kpixels == NULL || width == 0 || height == 0) {
		return false;
	}
	const uint8_t * pixels = s->pixels();

	for (uint32_t gy = 0; gy < 48; gy++) {
		size_t y = (size_t) ((2 * gy + 1) * (uint64_t) height / 96);

		for (uint32_t gx = 0; gx < 32; gx++) {
			size_t x = (size_t) ((2 * gx + 1) * (uint64_t) width / 64);

			if (pixels[y * row + x * 4 + 3] != 0xff) {
				return false;
			}
		}
	}
	return true;
}

static bool
hasLowerLayers(const uint8_t * swap)
{
	bool others = false;

	for (unsigned layer = 1; layer < SWAP_LAYERS; layer++) {
		others = others || swapWord(swap, SWAP_SURFACE(layer)) != 0;
	}
	return others;
}

/* This check is safe at SwapEnd: it only reads the swap and surface metadata. */
bool
IOMobileFramebuffer::opaqueTopCandidate(const uint8_t * swap, MiniIOSurface * s)
{
	return gFBOpaque && !fDiff && s != NULL && swapWord(swap, SWAP_SURFACE(0)) != 0 &&
	       s->info.pixelFormat == FOURCC('B', 'G', 'R', 'A') && hasLowerLayers(swap) &&
	       wholeDisplay(swap, s, fWidth, fHeight);
}

/* CoreAnimation can put a full-screen CAMetalLayer or CAEAGLLayer above its own frame. */
bool
IOMobileFramebuffer::topHides(const uint8_t * swap, MiniIOSurface * s)
{
	return opaqueTopCandidate(swap, s) && surfaceOpaque(s);
}

bool
IOMobileFramebuffer::canScanDirect(void)
{
	return fDirect && !__atomic_load_n(&fColorActive, __ATOMIC_ACQUIRE) && fRecBase == NULL && !fDiff;
}

/* A whole-display surface in a slot can scan out if it is alone or hides the other layers. */
MiniIOSurface *
IOMobileFramebuffer::directSurface(const uint8_t * swap, MiniIOSurface ** surfaces, bool hides, bool account)
{
	MiniIOSurface * s = surfaces[0];

	if (!canScanDirect() || s == NULL || swapWord(swap, SWAP_SURFACE(0)) == 0) {
		return NULL;
	}
	if (account) {
		fWhyWidth = s->info.width;
		fWhyHeight = s->info.height;
		fWhyRow = s->info.bytesPerRow;
	}
	if (s->scanPhys == 0) {
		if (account) fStatWhy[0]++;
		return NULL;
	}
	if (!hides && hasLowerLayers(swap)) {
		if (account) fStatWhy[1]++;
		return NULL;
	}
	if (!wholeDisplay(swap, s, fWidth, fHeight)) {
		if (account) fStatWhy[2]++;
		return NULL;
	}
	return s;
}

/* SwapEnd can hand off a single-layer frame before reading any surface pixels. */
MiniIOSurface *
IOMobileFramebuffer::likelyDirect(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	return directSurface(swap, surfaces, false, false);
}

/* Keep a small copy of the frame that is about to be shown (the surface is the whole screen). */
void
IOMobileFramebuffer::record(MiniIOSurface * s)
{
	struct rec_header * header = (struct rec_header *) fRecBase;
	uint64_t now = mach_absolute_time(), since_first, since_start = 0, frame_size;
	struct rec_frame * frame;
	uint8_t * to;

	if (fFirstFrame == 0) {
		fFirstFrame = now;
	}
	if (fRecBase == NULL || fRecDone || s->info.width < fWidth || s->info.height < fHeight) {
		return;
	}
	/* a surface whose rows do not fit in its memory is not read */
	if (!surfaceHolds(s, fHeight, fWidth)) {
		return;
	}
	absolutetime_to_nanoseconds(now - fFirstFrame, &since_first);
	if (since_first < (uint64_t) gRecStart * NSEC_PER_SEC) {
		return;
	}
	if (fRecFirst == 0) {
		uint64_t began;

		fRecFirst = now;
		absolutetime_to_nanoseconds(now, &began);
		header->began = began;
		IOLog("MiniIOMobileFramebuffer: the recording begins at %llu.%03llu s of the kernel's time (mach_absolute_time)\n",
		    began / NSEC_PER_SEC, began / NSEC_PER_MSEC % 1000);
	}
	absolutetime_to_nanoseconds(now - fRecFirst, &since_start);
	frame_size = sizeof(*frame) + (uint64_t) header->width * header->height * 3;
	if (since_start > (uint64_t) gRecSeconds * NSEC_PER_SEC || (fRecUsed + frame_size > fRecSize && !gRecRing)) {
		fRecDone = true;
		IOLog("MiniIOMobileFramebuffer: recording finished: %u frames, %llu MB\n", header->frames, fRecUsed >> 20);
		return;
	}
	if (fRecUsed + frame_size > fRecSize) {
		/* (rec_ring) round again: over the oldest, which is the next one */
		fRecUsed = sizeof(*header);
		fRecWrapped = true;
	}
	frame = (struct rec_frame *) (fRecBase + fRecUsed);
	frame->nanoseconds = since_start;
	to = (uint8_t *) (frame + 1);
	for (uint32_t y = 0; y < header->height; y++) {
		const uint32_t * from = (const uint32_t *) (s->pixels() + (size_t) (y * REC_STEP + 1) * s->info.bytesPerRow);

		for (uint32_t x = 0; x < header->width; x++) {
			uint32_t pixel = from[x * REC_STEP + 1];        /* B G R A in memory */

			*to++ = (uint8_t) (pixel >> 16);
			*to++ = (uint8_t) (pixel >> 8);
			*to++ = (uint8_t) pixel;
		}
	}
	fRecUsed += frame_size;
	/* what the copy cost: it runs in the display's thread, between one frame and the next */
	now = mach_absolute_time() - now;
	fRecCost += now;
	fRecCostMax = now > fRecCostMax ? now : fRecCostMax;
	if (++fRecCosted == 120) {
		IOLog("MiniIOMobileFramebuffer: recording a frame took %llu us on average, %llu at worst (the last 120)\n",
		    micros(fRecCost) / 120, micros(fRecCostMax));
		fRecCost = fRecCostMax = 0;
		fRecCosted = 0;
	}
	if (!fRecWrapped) {
		header->frames++;
		loader_recording[1] = fRecUsed;
	} else {
		/* the memory full of frames: all of them are handed over, from the one after this */
		header->oldest = (uint32_t) ((fRecUsed - sizeof(*header)) / frame_size);
		if (header->oldest >= header->frames) {
			header->oldest = 0;
		}
		loader_recording[1] = sizeof(*header) + (uint64_t) header->frames * frame_size;
	}
}

MiniIOSurface *
IOMobileFramebuffer::defaultSurface(void)
{
	IOLockLock(fLock);
	if (fDefaultSurface == NULL) {
		fDefaultSurface = MiniIOSurfaceCreateSimple(fWidth, fHeight, FOURCC('B', 'G', 'R', 'A'));
	}
	IOLockUnlock(fLock);
	return fDefaultSurface;
}

/*
 * Two pixels mixed: `w` of 256 of the second. Two of the four channels at a time, in one word.
 */
static inline uint32_t
blend(uint32_t a, uint32_t b, uint32_t w)
{
	uint32_t rb = ((a & 0xff00ff) * (256 - w) + (b & 0xff00ff) * w) >> 8 & 0xff00ff;
	uint32_t ga = ((a >> 8 & 0xff00ff) * (256 - w) + (b >> 8 & 0xff00ff) * w) & 0xff00ff00;

	return rb | ga;
}

/*
 * Where the middle of the `i`th of `out` pixels falls among `in` of them, in 256ths of a pixel,
 * kept within the first and the last.
 */
static inline int64_t
sample_at(int64_t i, int64_t in, int64_t out)
{
	int64_t at = ((2 * i + 1) * in - out) * 128 / out;

	return at < 0 ? 0 : at > (in - 1) * 256 ? (in - 1) * 256 : at;
}

/*
 * The rows of one layer, from `y0` to `y1` (panel rows), as drawLayer() has worked them out:
 * scaling a whole frame takes one processor some 9 ms, so with boot-arg fb_threads=N it is shared
 * out between N of them, each with rows of its own and a row of blending of its own.
 */
/* A layer's rectangle on the panel, in pixels, further out than this is not drawn (the panel is a few thousand wide). */
#define DST_LIMIT       (1 << 24)

struct RowJob {
	const uint8_t * pixels;
	uint32_t        stride;
	int32_t         sx, sy, sw, sh, px0, py0, px1, py1, cx0, cx1;
	int32_t         ry0, ry1;       /* the rows of the rectangle that are on the panel: all that is looked at, whatever its size */
	bool            filter, unscaled, over, dynamic;
	uint64_t        scan;           /* fb_beam: when the scan that is to show the frame begins (0: write at once) */
};

/* Premultiplied source-over for CoreAnimation layers above a drawable. */
static inline uint32_t
pixel_over(uint32_t s, uint32_t d)
{
	uint32_t ia = 255 - (s >> 24), rb, ag;

	if (ia == 0) {
		return s;
	}
	if (ia == 255) {
		return d;               /* (alpha 0: nothing of it) */
	}
	rb = (d & 0x00ff00ff) * ia;
	ag = ((d >> 8) & 0x00ff00ff) * ia;
	rb = ((rb + 0x00800080 + ((rb >> 8) & 0x00ff00ff)) >> 8) & 0x00ff00ff;
	ag = (ag + 0x00800080 + ((ag >> 8) & 0x00ff00ff)) & 0xff00ff00;
	return s + (rb | ag);
}


void
IOMobileFramebuffer::drawRows(const RowJob * job, int32_t y0, int32_t y1, uint32_t * blendRow)
{
	const uint8_t * pixels = job->pixels;
	uint32_t stride = job->stride;
	int32_t sx = job->sx, sy = job->sy, sw = job->sw, sh = job->sh;
	int32_t px0 = job->px0, py0 = job->py0, px1 = job->px1, py1 = job->py1;
	bool filter = job->filter;
	uint32_t dim = dimWeight();             /* (one weight for the whole share: a frame is not dimmed in two steps) */

	for (int32_t y = y0; y < y1; y++) {
		const uint32_t * from;
		uint32_t * to;
		int32_t cx0 = job->cx0, cx1 = job->cx1, gap0 = 0, gap1 = 0;

		if (y < 0 || (uint32_t) y >= fPanelHeight) {
			continue;
		}
		to = (uint32_t *) (fBase + (size_t) y * fRowBytes);
		if (fGlassInset != NULL) {
			cx0 = cx0 > fGlassInset[y] ? cx0 : fGlassInset[y];
			cx1 = cx1 < (int32_t) fPanelWidth - fGlassInset[y] ? cx1 : (int32_t) fPanelWidth - fGlassInset[y];
			if (fGlassHole[y] != 0) {
				gap0 = kFBHoleX - (fGlassHole[y] - 1);
				gap1 = kFBHoleX + fGlassHole[y];
			}
		}
		if (cx0 >= cx1) {
			continue;               /* (a layer that is all in a corner) */
		}
		if (!job->over && job->unscaled && cx0 == px0 && cx1 == px1 && gap1 == 0) {
			/* not scaled at all */
			if (dim == 256) {
				memcpy(to + px0, pixels + (size_t) (sy + y - py0) * stride + (size_t) sx * 4, (size_t) sw * 4);
			} else {
				const uint32_t * __restrict in = (const uint32_t *) (pixels + (size_t) (sy + y - py0) * stride) + sx;
				uint32_t * __restrict out = to + px0;

				for (int32_t i = 0; i < sw; i++) {
					out[i] = fade(in[i], dim);
				}
			}
			continue;
		}
		if (filter) {
			int64_t at = sample_at(y - py0, sh, py1 - py0);
			uint32_t row = (uint32_t) (at >> 8), weight = (uint32_t) (at & 255);
			const uint32_t * upper = (const uint32_t *) (pixels + (size_t) (sy + row) * stride) + sx;

			if (weight == 0 || row + 1 >= (uint32_t) sh) {
				from = upper;
			} else {
				const uint32_t * lower = (const uint32_t *) (pixels + (size_t) (sy + row + 1) * stride) + sx;
				uint32_t first = fColumn[cx0], last = fColumn[cx1 - 1] + 1 < (uint32_t) sw ? fColumn[cx1 - 1] + 1 : fColumn[cx1 - 1];

				uint32_t * __restrict mixed = blendRow;

				for (uint32_t c = first; c <= last; c++) {
					uint32_t a = upper[c], b = lower[c];

					mixed[c] = a == b ? a : blend(a, b, weight);           /* (most of a screen is the same as next to it) */
				}
				from = blendRow;
			}
		} else {
			from = (const uint32_t *) (pixels + (size_t) (sy + (int64_t) (y - py0) * sh / (py1 - py0)) * stride);
		}
		if (fDiff) {
			for (int32_t x = cx0; x < cx1; x++) {
				uint32_t value = filter ? blend(from[fColumn[x]], from[fColumn[x] + (fColumnWeight[x] != 0)], fColumnWeight[x]) :
				    from[fColumn[x]];

				if (to[x] != value) {
					fDiffPixels++;
					fDiffLeft = (uint32_t) x < fDiffLeft ? (uint32_t) x : fDiffLeft;
					fDiffRight = (uint32_t) x > fDiffRight ? (uint32_t) x : fDiffRight;
					fDiffTop = (uint32_t) y < fDiffTop ? (uint32_t) y : fDiffTop;
					fDiffBottom = (uint32_t) y > fDiffBottom ? (uint32_t) y : fDiffBottom;
				}
			}
		}
		if (filter) {
			const uint32_t * __restrict column = fColumn + cx0;
			const uint16_t * __restrict weights = fColumnWeight + cx0;
			uint32_t * __restrict out = to + cx0;

			for (uint32_t i = 0, n = (uint32_t) (cx1 - cx0); i < n; i++) {
				uint32_t c = column[i], w = weights[i], a = from[c];

				if (gap1 != 0 && (int32_t) i + cx0 >= gap0 && (int32_t) i + cx0 < gap1) {
					continue;
				}
				uint32_t value = w == 0 || a == from[c + 1] ? a : blend(a, from[c + 1], w);

				value = dim == 256 ? value : fade(value, dim);
				out[i] = job->over ? pixel_over(value, out[i]) : value;
			}
		} else {
			for (int32_t x = cx0; x < cx1; x++) {
				if (gap1 == 0 || x < gap0 || x >= gap1) {
					uint32_t value = dim == 256 ? from[fColumn[x]] : fade(from[fColumn[x]], dim);

					to[x] = job->over ? pixel_over(value, to[x]) : value;
				}
			}
		}
		/*
		 * The corners' edge fades over three pixels, as Android's does: a hard edge on this panel's subpixels shows as a
		 * thin line of red. Not around the camera, where it looked like a blur.
		 */
		if (fGlassInset != NULL && fGlassInset[y] != 0) {
			for (int32_t k = 0; k < 3; k++) {
				uint32_t w = (uint32_t) (k + 1) * 64;

				if (fGlassInset[y] != 0 && cx0 + k < cx1 - k) {
					to[cx0 + k] = fade(to[cx0 + k], w);
					to[cx1 - 1 - k] = fade(to[cx1 - 1 - k], w);
				}
			}
		}
	}
}

/* With no beam deadline, let the next available drawer take the next rows. */
#define ROW_CHUNK       48

void
IOMobileFramebuffer::takeRows(const RowJob * job, uint32_t * blendRow, unsigned drawer)
{
	uint16_t chunks = 0;

	for (;;) {
		int32_t y = OSAddAtomic(ROW_CHUNK, &fRowNext);

		if (y >= job->ry1) {
			break;
		}
		if (chunks++ == 0 && gTouchLat) {
			uint64_t start = micros(mach_absolute_time() - fJobBegan);

			fJobStartUs[drawer] = (uint16_t) MIN(start, UINT16_MAX);
		}
		drawRows(job, y, y + MIN(ROW_CHUNK, job->ry1 - y), blendRow);
	}
	if (gTouchLat) {
		fJobChunks[drawer] = chunks;
	}
}

/* Fixed shares preserve the order and timing of the beam-safe bands. */
uint64_t
IOMobileFramebuffer::drawRowBand(const RowJob * job, uint32_t * blendRow, unsigned drawer)
{
	int32_t rows = job->ry1 - job->ry0;
	int32_t y0 = job->ry0 + (int32_t) ((int64_t) rows * drawer / fThreads);
	int32_t y1 = job->ry0 + (int32_t) ((int64_t) rows * (drawer + 1) / fThreads);

	beamWait(job, y1);
	uint64_t began = mach_absolute_time();

	if (gTouchLat && y0 < y1) {
		uint64_t start = micros(began - fJobBegan);

		fJobStartUs[drawer] = (uint16_t) MIN(start, UINT16_MAX);
		fJobChunks[drawer] = 1;
	}
	drawRows(job, y0, y1, blendRow);
	beamShareDone(job, drawer, y0, y1, began);
	return began;
}

/* A helper of the scaling (fb_threads): waits for rows to do, does them, says so. */
void
IOMobileFramebuffer::helperMain(void * self, wait_result_t result __unused)
{
	IOMobileFramebuffer * fb = (IOMobileFramebuffer *) self;
	unsigned index;
	uint64_t done = 0;

	IOLockLock(fb->fHelperLock);
	index = fb->fHelpersAssigned++;
	IOLockUnlock(fb->fHelperLock);
	if (gBind && index < 3 && index + 1 < processor_count) {
		processor_t processor = cpu_to_processor((int) index + 1);
		processor_basic_info_data_t info;
		mach_msg_type_number_t count = PROCESSOR_BASIC_INFO_COUNT;
		host_t host;

		if (processor != PROCESSOR_NULL &&
		    processor_info(processor, PROCESSOR_BASIC_INFO, &host, (processor_info_t) &info, &count) == KERN_SUCCESS &&
		    info.running) {
			thread_bind(processor);
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	__atomic_fetch_add(&fb->fHelpersStarted, 1, __ATOMIC_RELEASE);
	for (;;) {
		const RowJob * job;

		IOLockLock(fb->fHelperLock);
		while (fb->fHelperGeneration == done) {
			IOLockSleep(fb->fHelperLock, &fb->fHelperGeneration, THREAD_UNINT);
		}
		done = fb->fHelperGeneration;
		job = fb->fHelperJob;
		IOLockUnlock(fb->fHelperLock);
		if (job->dynamic) {
			fb->takeRows(job, fb->fHelperBlend[index], index + 1);
		} else {
			fb->drawRowBand(job, fb->fHelperBlend[index], index + 1);
		}
		if (fb->fBack) {
			/* Complete this core's WC stores before the presenter can expose the buffer to VIG0. */
			__asm__ volatile ("dsb sy" ::: "memory");
		}
		IOLockLock(fb->fHelperLock);
		fb->fHelpersBusy--;
		if (fb->fHelpersBusy == 0) {
			IOLockWakeup(fb->fHelperLock, &fb->fHelpersBusy, true);
		}
		IOLockUnlock(fb->fHelperLock);
	}
}

/* fb_beam: whether the interface's counters count as they should, and how many lines and how long a scan is. */
void
IOMobileFramebuffer::beamProbeMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->beamProbe();
}

void
IOMobileFramebuffer::beamProbe(void)
{
	vm_offset_t intf;
	uint32_t first, frames, line, lines = 0, smallest = ~0u;
	uint64_t began, ended, until;

	IOSleep(60000);
	intf = panelInterface();
	if (intf == 0) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: no display interface known for this SoC (fb_intf=): frames stay on their beat\n");
		return;
	}
	/*
	 * A panel in command mode (the POCO F4's): the timing engine is off, and the line count runs only while the display
	 * controller sends a frame to the panel's own memory -- from the frame in memory, at the panel's rate, faster than
	 * the beat -- and rests at 1 until the next (fb_scan, 6 November). Its scan is that sending: how long it takes is
	 * measured below, from the line count crossing a quarter and three quarters of the panel, and where the scan is
	 * while the count rests comes from when one was last seen to begin.
	 */
	fBeamCommand = !(*(volatile uint32_t *)(intf + INTF_TIMING_ENGINE_EN) & 1);
	/* a whole number of scans, from one frame's start to another's */
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &until);
	until += mach_absolute_time();
	while (*(volatile uint32_t *)(intf + INTF_FRAME_COUNT) == first && mach_absolute_time() < until) {
	}
	began = mach_absolute_time();
	first = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &until);
	until += began;
	uint64_t now, quarter = 0, threeQuarters = 0;
	uint32_t previous = ~0u;
	while ((now = mach_absolute_time()) < until) {
		line = *(volatile uint32_t *)(intf + INTF_LINE_COUNT);
		lines = line > lines ? line : lines;
		smallest = line < smallest ? line : smallest;
		if (threeQuarters == 0) {
			if (quarter != 0 && line < previous) {
				quarter = 0;            /* (the scan ended or began again before three quarters: another) */
			}
			if (quarter == 0 && previous < fPanelHeight / 4 && line >= fPanelHeight / 4) {
				quarter = now;
			} else if (quarter != 0 && line >= fPanelHeight * 3 / 4) {
				threeQuarters = now;
			}
		}
		previous = line;
	}
	IOSleep(450);
	frames = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT);
	nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &until);
	until += mach_absolute_time();
	while (*(volatile uint32_t *)(intf + INTF_FRAME_COUNT) == frames && mach_absolute_time() < until) {
	}
	ended = mach_absolute_time();
	frames = *(volatile uint32_t *)(intf + INTF_FRAME_COUNT) - first;
	if (frames == 0 || lines < fPanelHeight || lines > fPanelHeight * 2 || smallest > fPanelHeight / 4) {
		IOLog("MiniIOMobileFramebuffer: fb_beam: the interface's counters do not count as they should (%u frames, lines %u to %u): "
		    "frames stay on their beat\n", frames, smallest, lines);
		return;
	}
	fBeamLines = lines + 1;
	fBeamPeriod = (ended - began) / frames;
	fBeamRead = fBeamPeriod;
	if (fBeamCommand) {
		uint64_t half = threeQuarters - quarter;

		if (quarter == 0 || threeQuarters == 0 || half == 0 ||
		    half * fBeamLines / (fPanelHeight * 3 / 4 - fPanelHeight / 4) > fBeamPeriod) {
			IOLog("MiniIOMobileFramebuffer: fb_beam: the interface's timing engine is off and no frame was seen being "
			    "sent whole (lines %u to %u): frames stay on their beat\n", smallest, lines);
			return;
		}
		fBeamRead = half * fBeamLines / (fPanelHeight * 3 / 4 - fPanelHeight / 4);
		fBeamAnchor = quarter - fBeamRead * (fPanelHeight / 4) / fBeamLines;
	}
	absolutetime_to_nanoseconds(fBeamPeriod, &began);
	absolutetime_to_nanoseconds(fBeamRead, &ended);
	IOLog("MiniIOMobileFramebuffer: fb_beam: the panel's scan is %u lines, %llu us%s (%llu us of it sending): frames are "
	    "written behind it from now on\n", fBeamLines, began / NSEC_PER_USEC, fBeamCommand ? ", a panel in command mode" : "",
	    ended / NSEC_PER_USEC);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	fBeamIntf = intf;
}

/* When the next scan the frame can be whole for begins: the first share has to be written before that scan reaches it. */
uint64_t
IOMobileFramebuffer::beamNextScan(uint64_t now)
{
	uint32_t line = *(volatile uint32_t *)(fBeamIntf + INTF_LINE_COUNT);
	uint64_t scan;

	if (!fBeamCommand) {
		scan = now - fBeamPeriod * (line < fBeamLines ? line : fBeamLines - 1) / fBeamLines + fBeamPeriod;
	} else if (line > 1 && line < fBeamLines) {
		/* a frame being sent: where it began, and the next one a period later */
		fBeamAnchor = now - fBeamRead * line / fBeamLines;
		if (gTouchSync && (gIntfPhysical == 0 || gIntfPhysical == MUNCH_INTF1)) {
			__atomic_store_n(&gTouchTEAt, fBeamAnchor, __ATOMIC_RELEASE);
		}
		scan = fBeamAnchor + fBeamPeriod;
	} else {
		/* resting: the next sending is a whole number of periods after the last seen to begin */
		scan = fBeamAnchor + ((now - fBeamAnchor) / fBeamPeriod + 1) * fBeamPeriod;
	}
	/*
	 * The first share is written from its top down about as fast as the scan reads it, so it may begin just before the
	 * scan does: by what it takes longer than the scan takes over the same rows, and a little. (Its whole time as a
	 * margin lost a frame in eight: each too late for one scan waits for the next, and all behind it with it.)
	 */
	uint64_t over = fThreads != 0 ? fBeamRead / fThreads : 0;
	uint64_t margin = (fBeamShare > over ? fBeamShare - over : 0) + fBeamPeriod / 16;
	bool missed = false;

	if (now + margin > scan) {
		scan += fBeamPeriod;
		missed = true;
	}
	/* (one frame a scan: the last frame's scan has its own) */
	while (fBeamScan != 0 && scan < fBeamScan + fBeamPeriod / 2) {
		scan += fBeamPeriod;
	}
	fStatScans++;
	fStatScansMissed += missed;
	return scan;
}

/* fb_beam: a share of the rows that ends at lastRow waits for the scan before the frame's to have passed it. */
void
IOMobileFramebuffer::beamWait(const struct RowJob * job, int32_t lastRow)
{
	if (job->scan != 0) {
		/* (the lines of the blanking are counted before the first row, as far as one can tell: taken as a margin either way) */
		uint64_t lines = (uint64_t) lastRow + (fBeamLines - fPanelHeight);
		uint64_t passed = job->scan - fBeamPeriod + fBeamRead * lines / fBeamLines;

		if (mach_absolute_time() < passed) {
			clock_delay_until(passed);
		}
	}
}

/* fb_beam: what a share of the rows did against the scan it is for (a frame torn at the share's edge is seen here, not in a screenshot). */
void
IOMobileFramebuffer::beamShareDone(const struct RowJob * job, unsigned share, int32_t firstRow, int32_t lastRow, uint64_t began)
{
	uint64_t now = mach_absolute_time();

	__atomic_fetch_add(&fStatShareTime[share], now - began, __ATOMIC_RELAXED);
	__atomic_fetch_add(&fStatShares[share], 1, __ATOMIC_RELAXED);
	if (job->scan != 0) {
		uint64_t blank = fBeamLines - fPanelHeight;
		uint64_t top = job->scan + fBeamRead * ((uint64_t) firstRow + blank) / fBeamLines;
		uint64_t bottom = job->scan + fBeamRead * ((uint64_t) lastRow + blank) / fBeamLines;

		if (began > top || now > bottom) {
			__atomic_fetch_add(&fStatShareTorn[share], 1, __ATOMIC_RELAXED);
		} else if (now > top) {
			__atomic_fetch_add(&fStatShareClose[share], 1, __ATOMIC_RELAXED);
		}
	}
}

/* oosexgang/hakios-xnu-kernel 0b4843ab: project in 64 bits, then reject spans outside the panel. */
static bool
panelSpan(int32_t at, int32_t length, uint32_t display, uint32_t panel, int32_t & first, int32_t & last)
{
	int64_t from = (int64_t) at * panel / display;
	int64_t to = ((int64_t) at + length) * panel / display;

	if (from < -DST_LIMIT || to > DST_LIMIT || to <= from || to <= 0 || from >= panel) {
		return false;
	}
	first = (int32_t) from;
	last = (int32_t) to;
	return true;
}

static bool
planeHolds(const MiniIOSurface * s, const struct minisurf_plane & plane, uint32_t rows, uint32_t bytes)
{
	uint64_t offset = (uint64_t) s->info.offset + plane.offset;

	return offset <= s->info.allocSize &&
	       rowsFit(plane.bytesPerRow, rows, bytes, MIN((uint64_t) plane.size, s->info.allocSize - offset));
}

/* oosexgang/hakios-xnu-kernel 1f9ddebb and f995edf7: draw validated 8-bit bi-planar video using BT.601. */
bool
IOMobileFramebuffer::drawVideo(MiniIOSurface * s, const int32_t * src, const int32_t * dst, bool firstLayer)
{
	const struct minisurf_plane & luma = s->planes[0], & chroma = s->planes[1];
	const bool limited = s->info.pixelFormat == FOURCC('4', '2', '0', 'v');
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, px1, py0, py1;

	if (luma.bytesPerElement != 1 || chroma.bytesPerElement != 2 ||
	    luma.elementWidth != 1 || luma.elementHeight != 1 ||
	    chroma.elementWidth != 1 || chroma.elementHeight != 1 ||
	    luma.width == 0 || luma.height == 0 || chroma.width == 0 || chroma.height == 0) {
		return false;
	}
	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) luma.width;
		sh = (int32_t) luma.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	int64_t right = (int64_t) sx + sw, bottom = (int64_t) sy + sh;
	if (sx < 0 || sy < 0 || right > luma.width || bottom > luma.height ||
	    !planeHolds(s, luma, (uint32_t) bottom, (uint32_t) right) ||
	    !planeHolds(s, chroma, MIN((uint32_t) (bottom + 1) / 2, chroma.height),
	    2 * MIN((uint32_t) (right + 1) / 2, chroma.width)) ||
	    !panelSpan(dx, dw, fWidth, fPanelWidth, px0, px1) ||
	    !panelSpan(dy, dh, fHeight, fPanelHeight, py0, py1) || fColumn == NULL) {
		return false;
	}

	takeGraphics();
	prepareBack(firstLayer && !fDiff);      /* the first video layer blacks out the rest of the panel */
	const uint8_t * base = s->readPixels();
	const uint32_t dim = dimWeight();
	const int32_t cx0 = MAX(px0, 0), cx1 = MIN(px1, (int32_t) fPanelWidth);
	const RowJob timing = { .scan = fSettling ? 0 : fBeamScan };

	for (int32_t x = cx0; x < cx1; x++) {
		fColumn[x] = sx + (int64_t) (x - px0) * sw / (px1 - px0);
	}
	const int32_t cy0 = MAX(py0, 0), cy1 = MIN(py1, (int32_t) fPanelHeight);
	const int32_t end = firstLayer ? (int32_t) fPanelHeight : cy1;
	cmdRows(firstLayer ? 0 : cy0, end);
	for (int32_t y = firstLayer ? 0 : cy0; y < end; y++) {
		uint32_t * to = (uint32_t *) (fBase + (size_t) y * fRowBytes);

		beamWait(&timing, y + 1);
		if (firstLayer) {
			/* Transparent overlays outside the video show black instead of pixels from the previous swap. */
			if (y < cy0 || y >= cy1) {
				bzero(to, (size_t) fPanelWidth * sizeof(*to));
				continue;
			}
			if (cx0 != 0) {
				bzero(to, (size_t) cx0 * sizeof(*to));
			}
			if ((uint32_t) cx1 < fPanelWidth) {
				bzero(to + cx1, (fPanelWidth - cx1) * sizeof(*to));
			}
		}
		uint32_t row = sy + (int64_t) (y - py0) * sh / (py1 - py0);
		const uint8_t * yl = base + luma.offset + (size_t) row * luma.bytesPerRow;
		const uint8_t * cl = base + chroma.offset + (size_t) MIN(row / 2, chroma.height - 1) * chroma.bytesPerRow;
		int32_t left = cx0, right = cx1, gap0 = 0, gap1 = 0;

		if (fGlassInset != NULL) {
			left = MAX(left, (int32_t) fGlassInset[y]);
			right = MIN(right, (int32_t) fPanelWidth - fGlassInset[y]);
			if (fGlassHole[y] != 0) {
				gap0 = kFBHoleX - (fGlassHole[y] - 1);
				gap1 = kFBHoleX + fGlassHole[y];
			}
		}
		for (int32_t x = left; x < right; x++) {
			if (x >= gap0 && x < gap1) {
				continue;
			}
			uint32_t column = fColumn[x];
			uint32_t uv = 2 * MIN(column / 2, chroma.width - 1);
			int32_t yy = yl[column], cb = cl[uv] - 128, cr = cl[uv + 1] - 128;

			if (limited) {
				yy = ((yy - 16) * 298) >> 8;
				cb = cb * 255 / 224;
				cr = cr * 255 / 224;
			}
			uint32_t r = MIN(255, MAX(0, yy + (359 * cr >> 8)));
			uint32_t g = MIN(255, MAX(0, yy - ((88 * cb + 183 * cr) >> 8)));
			uint32_t b = MIN(255, MAX(0, yy + (454 * cb >> 8)));
			uint32_t pixel = 0xff000000u | r << 16 | g << 8 | b;

			to[x] = dim == 256 ? pixel : fade(pixel, dim);
		}
	}
	return true;
}

bool
IOMobileFramebuffer::drawVideoLayers(const uint8_t * swap, MiniIOSurface ** surfaces)
{
	bool drawn = false;

	for (int layer = SWAP_LAYERS - 1; layer >= 0; layer--) {
		MiniIOSurface * s = surfaces[layer];
		int32_t src[4], dst[4];

		if (s == NULL || s->info.planeCount != 2 ||
		    (s->info.pixelFormat != FOURCC('4', '2', '0', 'f') && s->info.pixelFormat != FOURCC('4', '2', '0', 'v'))) {
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		drawn = drawVideo(s, src, dst, !drawn) || drawn;
	}
	return drawn;
}

/*
 * Put a rectangle of a 32-bit surface on the screen. `dst` is in display coordinates; the
 * panel may be of another size, and the layer itself may be scaled: both are done in one
 * step, bilinear (or nearest neighbour: fb_filter=0).
 */
bool
IOMobileFramebuffer::drawLayer(MiniIOSurface * s, const int32_t * src, const int32_t * dst, bool over)
{
	int32_t sx = src[0], sy = src[1], sw = src[2], sh = src[3];
	int32_t dx = dst[0], dy = dst[1], dw = dst[2], dh = dst[3];
	int32_t px0, py0, px1, py1, cx0, cx1;
	bool filter = gFilter == 1 || (gFilter == 2 && (fSettling || fFilterFrame));
	RowJob job;

	if (sw <= 0 || sh <= 0) {
		sx = sy = 0;
		sw = (int32_t) s->info.width;
		sh = (int32_t) s->info.height;
	}
	if (dw <= 0 || dh <= 0) {
		dx = dy = 0;
		dw = (int32_t) fWidth;
		dh = (int32_t) fHeight;
	}
	if (sx < 0 || sy < 0 || (int64_t)sx + sw > s->info.width || (int64_t)sy + sh > s->info.height) {
		return false;
	}
	/* the rows and columns named must be in the surface's memory, whatever stride and size it was made with */
	if (!surfaceHolds(s, (uint32_t) (sy + sh), (uint32_t) (sx + sw))) {
		return false;
	}
	if (!panelSpan(dx, dw, fWidth, fPanelWidth, px0, px1) ||
	    !panelSpan(dy, dh, fHeight, fPanelHeight, py0, py1)) {
		return false;
	}
	prepareBack(!over && !fDiff && px0 <= 0 && py0 <= 0 && px1 >= (int32_t) fPanelWidth && py1 >= (int32_t) fPanelHeight);
	/* (blending, a row of the picture mixed from two: room for it, for every one who draws rows) */
	if (filter && fBlendRowSize < (uint32_t) sw) {
		if (fBlendRow != NULL) {
			IODelete(fBlendRow, uint32_t, fBlendRowSize);
		}
		for (unsigned i = 0; i + 1 < fThreads; i++) {
			if (fHelperBlend[i] != NULL) {
				IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
			}
		}
		fBlendRowSize = (uint32_t) sw;
		fBlendRow = IONew(uint32_t, fBlendRowSize);
		bool allocated = fBlendRow != NULL;

		for (unsigned i = 0; i + 1 < fThreads; i++) {
			fHelperBlend[i] = IONew(uint32_t, fBlendRowSize);
			allocated = allocated && fHelperBlend[i] != NULL;
		}
		if (!allocated) {
			/* every array that did get made is given back at the size it was made with, so that no later growth frees one with the wrong size */
			if (fBlendRow != NULL) {
				IODelete(fBlendRow, uint32_t, fBlendRowSize);
				fBlendRow = NULL;
			}
			for (unsigned i = 0; i + 1 < fThreads; i++) {
				if (fHelperBlend[i] != NULL) {
					IODelete(fHelperBlend[i], uint32_t, fBlendRowSize);
					fHelperBlend[i] = NULL;
				}
			}
			fBlendRowSize = 0;
		}
	}
	filter = filter && fBlendRow != NULL;
	/* which pixel of a source row each pixel of a panel row takes: worked out once, not 2.6 million times */
	cx0 = px0 < 0 ? 0 : px0;
	cx1 = (uint32_t) px1 > fPanelWidth ? (int32_t) fPanelWidth : px1;
	for (int32_t x = cx0; x < cx1; x++) {
		if (filter) {
			int64_t at = sample_at(x - px0, sw, px1 - px0);

			fColumn[x] = (uint32_t) (at >> 8);              /* (in the blended row: from sx on) */
			fColumnWeight[x] = (uint16_t) (fColumn[x] + 1 < (uint32_t) sw ? at & 255 : 0);
		} else {
			fColumn[x] = (uint32_t) (sx + (int64_t) (x - px0) * sw / (px1 - px0));
		}
	}
	job.pixels = s->readPixels();
	job.stride = s->info.bytesPerRow;
	job.sx = sx;
	job.sy = sy;
	job.sw = sw;
	job.sh = sh;
	job.px0 = px0;
	job.py0 = py0;
	job.px1 = px1;
	job.py1 = py1;
	job.cx0 = cx0;
	job.cx1 = cx1;
	job.ry0 = py0 < 0 ? 0 : py0;
	job.ry1 = py1 > (int32_t) fPanelHeight ? (int32_t) fPanelHeight : py1;
	cmdRows(job.ry0, job.ry1);
	job.filter = filter;
	job.over = over;
	job.unscaled = px1 - px0 == sw && py1 - py0 == sh && px0 >= 0 && (uint32_t) px1 <= fPanelWidth;
	job.scan = fSettling ? 0 : fBeamScan;
	job.dynamic = gRows && job.scan == 0;
	if (gTouchLat) {
		fJobBegan = mach_absolute_time();
		bzero(fJobChunks, sizeof(fJobChunks));
		bzero(fJobStartUs, sizeof(fJobStartUs));
	}
	if (fThreads <= 1 || fDiff || __atomic_load_n(&fHelpersStarted, __ATOMIC_ACQUIRE) + 1 < fThreads) {
		drawRows(&job, job.ry0, job.ry1, fBlendRow);
		if (gTouchLat && job.ry0 < job.ry1) {
			fJobChunks[0] = 1;
		}
		return true;
	}
	IOLockLock(fHelperLock);
	fHelperJob = &job;
	fRowNext = job.ry0;
	fHelpersBusy = fThreads - 1;
	fHelperGeneration++;
	IOLockWakeup(fHelperLock, &fHelperGeneration, false);
	IOLockUnlock(fHelperLock);
	if (job.dynamic) {
		takeRows(&job, fBlendRow, 0);
	} else {
		uint64_t wrote = drawRowBand(&job, fBlendRow, 0);

		wrote = mach_absolute_time() - wrote;
		/* (on the average, lately: one preempted now and then is no reason to give up a scan every time) */
		fBeamShare += (int64_t) (wrote - fBeamShare) / 8;
	}
	IOLockLock(fHelperLock);
	while (fHelpersBusy != 0) {
		IOLockSleep(fHelperLock, &fHelpersBusy, THREAD_UNINT);
	}
	IOLockUnlock(fHelperLock);
	return true;
}

/* Which pixels of each row are not drawn (drawRows()). */
void
IOMobileFramebuffer::glassTables(void)
{
	if (fCorner == 0 && fHole == 0) {
		return;
	}
	fGlassInset = IONew(uint16_t, fPanelHeight);
	fGlassHole = IONew(uint16_t, fPanelHeight);
	if (fGlassInset == NULL || fGlassHole == NULL) {
		fGlassInset = NULL;
		return;
	}
	bzero(fGlassInset, fPanelHeight * sizeof(uint16_t));
	bzero(fGlassHole, fPanelHeight * sizeof(uint16_t));
	for (uint32_t r = 0; r < fCorner && r < fPanelHeight / 2; r++) {
		uint32_t up = fCorner - r;

		fGlassInset[r] = fGlassInset[fPanelHeight - 1 - r] = (uint16_t) (fCorner - root_of(fCorner * fCorner - up * up));
	}
	for (int32_t dy = -(int32_t) fHole; dy <= (int32_t) fHole && fHole != 0; dy++) {
		int32_t y = kFBHoleY + dy;

		if (y >= 0 && (uint32_t) y < fPanelHeight) {
			fGlassHole[y] = (uint16_t) (root_of(fHole * fHole - (uint32_t) (dy * dy)) + 1);
		}
	}
}

/* Black where there is no glass to look through, once: no frame draws there afterwards. */
void
IOMobileFramebuffer::drawGlass(void)
{
	if (fGlassDrawn) {
		return;
	}
	fGlassDrawn = true;
	cmdRows(0, fPanelHeight);
	for (uint32_t r = 0; r < fCorner && r < fPanelHeight / 2; r++) {
		uint32_t up = fCorner - r, inset = fCorner - root_of(fCorner * fCorner - up * up);

		inset = inset > fPanelWidth / 2 ? fPanelWidth / 2 : inset;
		for (unsigned bottom = 0; bottom < 2; bottom++) {
			uint32_t * row = (uint32_t *) (fBase + (size_t) (bottom ? fPanelHeight - 1 - r : r) * fRowBytes);

			for (uint32_t x = 0; x < inset; x++) {
				row[x] = 0;
				row[fPanelWidth - 1 - x] = 0;
			}
		}
	}
	for (int32_t dy = -(int32_t) fHole; dy <= (int32_t) fHole && fHole != 0; dy++) {
		int32_t half = (int32_t) root_of(fHole * fHole - (uint32_t) (dy * dy)), y = kFBHoleY + dy;

		if (y < 0 || (uint32_t) y >= fPanelHeight) {
			continue;
		}
		for (int32_t x = kFBHoleX - half; x <= kFBHoleX + half; x++) {
			if (x >= 0 && (uint32_t) x < fPanelWidth) {
				((uint32_t *) (fBase + (size_t) y * fRowBytes))[x] = 0;
			}
		}
	}
}

/*
 * How evenly the frames of the last seconds came: how many followed the one before within the
 * time of one refresh at 120, 60, 40 and 30 a second, and the times half and 95 in 100 of them
 * stayed under. With the lock held.
 */
void
IOMobileFramebuffer::reportFrameTimes(void)
{
	static const uint32_t limits[] = { 10, 18, 26, 35, FRAME_TIMES + 1 };
	uint32_t within[sizeof(limits) / sizeof(limits[0])] = { 0 }, total = 0, sum = 0, half = 0, most = 0;

	for (uint32_t ms = 0; ms <= FRAME_TIMES; ms++) {
		for (uint32_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++) {
			if (ms < limits[i]) {
				within[i] += fFrameTimes[ms];
				break;
			}
		}
		total += fFrameTimes[ms];
	}
	for (uint32_t ms = 0; ms <= FRAME_TIMES && total != 0; ms++) {
		sum += fFrameTimes[ms];
		if (half == 0 && 2 * sum >= total) {
			half = ms + 1;
		}
		if (most == 0 && 100 * sum >= 95 * total) {
			most = ms + 1;
		}
	}
	if (total != 0) {
		IOLog("MiniIOMobileFramebuffer: from one frame to the next: %u times under 10 ms, %u under 18, %u under 26, %u under 35, "
		    "%u longer (the longest %u ms); half under %u ms, 95 in 100 under %u ms; %u pauses\n", within[0], within[1],
		    within[2], within[3], within[4], fFrameLongest, half, most, fFramePauses);
	}
	bzero(fFrameTimes, sizeof(fFrameTimes));
	fFramePauses = fFrameLongest = 0;
}

/* fSwapLock protects queue state, scan guards and the INTF_1 divider. */
void
IOMobileFramebuffer::updateScanGuard(void)
{
	if (gSwapAsync) {
		hakios_gpu_scan_guard(fSwapsWaiting != 0 && !__atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE) ? fPanelSid : 0);
	}
}

void
IOMobileFramebuffer::setPanelSwap(uint32_t sid, uint32_t retired)
{
	IOLockLock(fSwapLock);
	fPanelSid = sid;
	for (uint32_t & id : fSwapRecent) {
		if (id == retired) id = 0;
	}
	updateScanGuard();
	IOLockUnlock(fSwapLock);
}

void
IOMobileFramebuffer::drainSwap(void)
{
	IOLockLock(fSwapLock);
	fSwapFirst = (fSwapFirst + 1) % SWAP_QUEUE;
	fSwapsWaiting--;
	updateScanGuard();
	IOLockWakeup(fSwapLock, &fSwapsWaiting, true);
	IOLockUnlock(fSwapLock);
}

void
IOMobileFramebuffer::completeSwap(uint64_t serial)
{
	IOLockLock(fSwapLock);
	fSwapComplete = serial;
	IOLockWakeup(fSwapLock, &fSwapComplete, false);
	IOLockUnlock(fSwapLock);
}

bool
IOMobileFramebuffer::swapPending(uint32_t id)
{
	bool pending = false;

	if (gSwapWaitTruth && id != 0) {
		IOLockLock(fSwapLock);
		for (uint32_t recent : fSwapRecent) {
			pending |= recent == id;
		}
		IOLockUnlock(fSwapLock);
	}
	return pending;
}

/* Keep both the old scan-out surface and the new one pinned across a latch timeout. */
bool
IOMobileFramebuffer::latchFlip(uint32_t timeout)
{
	if (!fFlipPending) {
		return true;
	}
	if (!hakios_munch_flip_wait(timeout)) {
		if (gScanMiss) {
			fCmdFlipTimeouts++;
		}
		if (fBackPending) {
			fStatBackTimeouts++;
		}
		return false;
	}
	uint64_t now = mach_absolute_time();

	if (fBackPending) {
		fBackFront ^= 1;
		fBackLatchedAt = now;
		fStatBackLatches++;
		fStatBackWaitMax = MAX(fStatBackWaitMax, now - fFlipIssuedAt);
		setPanelSwap(0, fDirectPendingID);
		fBackPending = false;
	}
	if (micros(now - fFlipIssuedAt) > 150 && micros(now - fFlipIssuedAt) < 20000) {
		__atomic_store_n(&gTEAt, now, __ATOMIC_RELEASE);
		if (gTouchSync) {
			__atomic_store_n(&gTouchTEAt, now, __ATOMIC_RELEASE);
		}
	}
	if (fDirectHeld != NULL) {
		if (gFBDirectUse || gSwapAsync) MiniIOSurfaceUse(fDirectHeld, -1);
		MiniIOSurfaceDrop(fDirectHeld);
	}
	fDirectHeld = fDirectPending;
	fDirectPending = NULL;
	fFlipPending = false;
	fDirectOn = fDirectHeld != NULL;
	setPanelSwap(fDirectOn ? fDirectHeld->sid : 0, fDirectHeldID);
	fDirectHeldID = fDirectOn ? fDirectPendingID : 0;
	frameInfoPresented(fDirectPendingID, now);
	return true;
}

void
IOMobileFramebuffer::refreshFired(thread_call_param_t self, thread_call_param_t)
{
	((IOMobileFramebuffer *)self)->refreshWork();
}

void
IOMobileFramebuffer::refreshWork(void)
{
	IOLockLock(fSwapLock);
	if (!fIdleFailed && !__atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE)) {
		uint64_t deadline, idle;
		uint64_t lastInput = hakios_input_activity();
		uint64_t last = MAX(fLastActivity, lastInput);

		nanoseconds_to_absolutetime((uint64_t)MAX(gRefreshIdleMs, 200u) * NSEC_PER_MSEC, &idle);
		deadline = last + idle;
		bool slow = mach_absolute_time() >= deadline && fSwapsWaiting == 0;

		if (slow != fIdleSlow) {
			touchTiming(false);
			fIdleFailed = !hakios_munch_refresh_idle(slow);
			if (!fIdleFailed) {
				fIdleSlow = slow;
				if (!slow) {
					touchTiming(true);
				}
				hakios_tl("framebuffer: idle scan-out %u Hz\n", slow ? 60 : 120);
			}
		}
		if (fIdleFailed && gTouchSync) {
			__atomic_store_n(&gTouchRefreshCall, NULL, __ATOMIC_RELEASE);
		}
		if (!fIdleFailed) {
			uint64_t poll;

			clock_interval_to_deadline(50, kMillisecondScale, &poll);
			thread_call_enter_delayed(fIdleCall, slow || deadline < poll ? poll : deadline);
		}
	}
	IOLockUnlock(fSwapLock);
}

/* Restore full-rate scan-out before sleep and before accepting a new frame. */
void
IOMobileFramebuffer::power(bool on, bool notifyGPU)
{
	IOLockLock(fSwapLock);
	const bool wasDark = __atomic_exchange_n(&gDisplayDark, !on, __ATOMIC_ACQ_REL);
	__atomic_store_n(&gTEAt, 0, __ATOMIC_RELEASE);
	touchTiming(false);
	if (fIdleCall != NULL) {
		if (fIdleSlow && hakios_munch_refresh_idle(false)) {
			fIdleSlow = false;
		}
		fLastActivity = mach_absolute_time();
		if (on) {
			thread_call_enter(fIdleCall);
		} else {
			thread_call_cancel(fIdleCall);
		}
	}
	if (on && !fIdleSlow && !fIdleFailed) {
		touchTiming(true);
	}
	updateScanGuard();
	IOLockUnlock(fSwapLock);
	if (notifyGPU) {
		if (hakios_ddr_display != NULL) {
			hakios_ddr_display(on);
		}
		hakios_gpu_screen(on);
	}
	if (on) {
		if (wasDark && fCmdShadow != NULL) {
			fCmdValid = false;
			fBeamScan = 0;
		}
		if (fBack) (void)latchFlip(40000);
		if (fColorPCC) colorApply();
		if (fColorBuffered) colorRefresh();
		resumeVSyncClients();
	}
}

/* SwapEnd queues work, then waits only as far as the selected direct-swap mode requires. */
IOReturn
IOMobileFramebuffer::present(const uint8_t * swap)
{
	AbsoluteTime deadline;

	uint64_t now = mach_absolute_time(), period, pause;

	/* (a frame that is late on the panel was late here already, or it was not: for telling whose it is) */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz() * 5 / 4, &period);
	nanoseconds_to_absolutetime(FRAME_PAUSE * NSEC_PER_MSEC, &pause);
	clock_interval_to_deadline(SWAP_HELD_MS, kMillisecondScale, &deadline);
	if (gTouchLat) {
		hakios_tl("tl: s %u at %llu\n", swapWord(swap, SWAP_ID), micros(now));
	}
	IOLockLock(fSwapLock);
	fLastActivity = now;
	if (fIdleSlow && hakios_munch_refresh_idle(false)) {
		fIdleSlow = false;
		if (!__atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE)) {
			touchTiming(true);
		}
	}
	fStatSwapsLate += fSwapTime != 0 && now - fSwapTime > period && now - fSwapTime < pause;
	fSwapTime = now;
	fStatHeld += fSwapsWaiting >= swapQueue();
	while (fSwapsWaiting >= swapQueue()) {
		if (IOLockSleepDeadline(fSwapLock, &fSwapsWaiting, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    fSwapsWaiting >= swapQueue()) {
			fStatLost++;                    /* (the GPU has stopped answering: the frame before is waiting for it) */
			IOLockUnlock(fSwapLock);
			return kIOReturnTimeout;
		}
	}
	unsigned slot = (fSwapFirst + fSwapsWaiting) % SWAP_QUEUE;

	memcpy(fSwap[slot], swap, SWAP_SIZE);
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

		fSwapSurfaces[slot][layer] = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
	}
	MiniIOSurface * direct = likelyDirect(swap, fSwapSurfaces[slot]);
	/* The presenter must consume a candidate's pixels before returning the swap to its producer. */
	bool waitForSwap = (direct != NULL && gSwapAsync == 0) || opaqueTopCandidate(swap, fSwapSurfaces[slot][0]);
	uint64_t serial = ++fSwapSerial;
	uint32_t sid = swapWord(swap, SWAP_ID);

	fQueuedDirect[slot] = direct != NULL && gSwapAsync ? direct->sid : 0;
	if (fQueuedDirect[slot] != 0) {
		MiniIOSurfaceUse(direct, 1);
		__atomic_fetch_add(&fStatAsync, 1, __ATOMIC_RELAXED);
	} else if (gSwapAsync != 0) {
		__atomic_fetch_add(&fStatAsyncNot, 1, __ATOMIC_RELAXED);
	}
	if (gSwapWaitTruth) {
		fSwapRecent[fSwapRecentNext++ % (sizeof(fSwapRecent) / sizeof(fSwapRecent[0]))] = sid;
	}
	fSwapsWaiting++;
	updateScanGuard();
	IOLockWakeup(fSwapLock, fSwap, true);
	while (waitForSwap && fSwapComplete < serial) {
		if (IOLockSleepDeadline(fSwapLock, &fSwapComplete, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    fSwapComplete < serial) {
			IOLockUnlock(fSwapLock);
			return kIOReturnTimeout;
		}
	}
	IOLockUnlock(fSwapLock);
	return kIOReturnSuccess;
}

void
IOMobileFramebuffer::presenterMain(void * self, wait_result_t result __unused)
{
	((IOMobileFramebuffer *) self)->presenter();
}

void
IOMobileFramebuffer::presenter(void)
{
	static uint8_t swap[SWAP_SIZE];         /* (one thread) */
	MiniIOSurface * surfaces[SWAP_LAYERS] = { NULL };
	bool unsettled = false;                 /* the frame on the panel was drawn unfiltered, and its surfaces are held */
	bool hides = false;                     /* reuse the presenter's opacity decision when settling a frame */
	uint64_t lastFrame = 0, settleTime;
	unsigned fastFrames = 0;
	uint32_t shownDrawn[SWAP_LAYERS] = { 0 };       /* what the GPU had last been asked to draw into the surfaces on the panel */

	nanoseconds_to_absolutetime(SETTLE_MS * NSEC_PER_MSEC, &settleTime);

	for (;;) {
		IOLockLock(fSwapLock);
		while (fSwapsWaiting == 0) {
			uint64_t deadline;

			if (!unsettled) {
				IOLockSleep(fSwapLock, fSwap, THREAD_UNINT);
				continue;
			}
			clock_interval_to_deadline(SETTLE_MS, NSEC_PER_MSEC, &deadline);
			if (IOLockSleepDeadline(fSwapLock, fSwap, deadline, THREAD_UNINT) == THREAD_TIMED_OUT && fSwapsWaiting == 0) {
				IOLockUnlock(fSwapLock);
				/* the frame's surfaces again, by their IDs: they were let go of as soon as the frame was on the panel */
				for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
					uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));

					surfaces[layer] = sid != 0 ? MiniIOSurfaceCopy(sid) : NULL;
				}
				/*
				 * Not from a surface the GPU has been asked to draw into since: CoreAnimation has it back, and the
				 * next frame in it half drawn, tile by tile, is what the panel would get (bands of the picture with
				 * pieces missing, at the start of a gesture; the next frame comes in a moment anyway).
				 */
				{
					bool reused = false;

					for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
						reused = reused || (surfaces[layer] != NULL && surfaces[layer]->drawn != shownDrawn[layer]);
					}
					if (reused) {
						fStatSettleReused++;
					} else {
						settle(swap, surfaces, hides);
					}
				}
				for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
					if (surfaces[layer] != NULL) {
						MiniIOSurfaceDrop(surfaces[layer]);
						surfaces[layer] = NULL;
					}
				}
				unsettled = false;
				IOLockLock(fSwapLock);
			}
		}
		IOLockUnlock(fSwapLock);
		/* the frame before is done with now, settled or not */
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
				surfaces[layer] = NULL;
			}
		}
		IOLockLock(fSwapLock);
		memcpy(swap, fSwap[fSwapFirst], SWAP_SIZE);
		memcpy(surfaces, fSwapSurfaces[fSwapFirst], sizeof(surfaces));
		uint32_t queuedDirect = fQueuedDirect[fSwapFirst];
		uint64_t serial = fSwapSerial - fSwapsWaiting + 1;
		IOLockUnlock(fSwapLock);
		{
			uint64_t now = mach_absolute_time();

			fastFrames = lastFrame != 0 && now - lastFrame <= settleTime ? fastFrames + 1 : 0;
			fFilterFrame = fastFrames < FAST_FRAMES;
			for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
				shownDrawn[layer] = surfaces[layer] != NULL ? surfaces[layer]->drawn : 0;
			}
			show(swap, surfaces, serial, queuedDirect, hides);
			lastFrame = mach_absolute_time();
		}
		unsettled = gFilter == 2 && !fFilterFrame;
		/*
		 * The surfaces are let go of as soon as their pixels are in the panel's memory, not when the next frame comes:
		 * held, they were in use to CoreAnimation, which had no surface to draw the next frame into while that one
		 * waited for its beat (up to a refresh) -- its swaps came 9.6 ms apart at the median, not 8.3 (3 November,
		 * touch_lat=1). The filtered frame once they stop (fb_filter=2) takes them again by their IDs.
		 */
		for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
			if (surfaces[layer] != NULL) {
				MiniIOSurfaceDrop(surfaces[layer]);
				surfaces[layer] = NULL;
			}
		}
		MiniIOSurfaceClearKept();               /* (the next frame is some milliseconds away) */
	}
}

void
IOMobileFramebuffer::cmdBegin(void)
{
	if (fCmdShadow == NULL || (!gCmdSync && !gClearSync)) {
		return;
	}
	fCmdFirst = fPanelHeight;
	fCmdEnd = 0;
	if (!fCmdValid) {
		memcpy(fCmdShadow, fBootBase, (size_t)fRowBytes * fPanelHeight);
		fCmdValid = true;
		fCmdFirst = 0;
		fCmdEnd = fPanelHeight;
		fCmdPendingEnd = 0;
	}
	fBase = fCmdShadow;
	fCmdDrawing = true;
}

void
IOMobileFramebuffer::cmdRows(uint32_t first, uint32_t end)
{
	if (fCmdDrawing && end > first) {
		fCmdFirst = MIN(first, fCmdFirst);
		fCmdEnd = MAX(end, fCmdEnd);
	}
}

bool
IOMobileFramebuffer::cmdFinish(bool maySupersede)
{
	if (!fCmdDrawing) {
		return true;
	}
	fCmdDrawing = false;
	fBase = fBootBase;
	if (fCmdPendingEnd != 0) {
		fCmdFirst = MIN(fCmdFirst, fCmdPendingFirst);
		fCmdEnd = MAX(fCmdEnd, fCmdPendingEnd);
	}
	if (fCmdEnd <= fCmdFirst) {
		return true;
	}
	uint32_t rows = fCmdEnd - fCmdFirst;
	uint64_t estimate = fCmdCopyNs ? fCmdCopyNs : 1800000ULL;

	if (rows >= fPanelHeight / 4) {
		estimate = MAX(estimate, 1800000ULL);
	}
	bool window = true;
	if (!fDirectOn) {
		const uint64_t waitBegan = mach_absolute_time();
		window = hakios_munch_wait_copy(estimate, fCmdHz);
		fStatBeatWait += mach_absolute_time() - waitBegan;
		fStatScans++;
		fStatScansMissed += !window;
	}
	if (!window && maySupersede) {
		IOLockLock(fSwapLock);
		const bool newer = fSwapsWaiting > 1; /* the queue still contains this swap */
		IOLockUnlock(fSwapLock);
		if (newer) {
			if (gScanMiss) {
				fCmdLateDrops++;
			}
			fCmdPendingFirst = fCmdFirst;
			fCmdPendingEnd = fCmdEnd;
			return false;
		}
	}
	if (!window && gScanMiss) {
		fCmdLateCopies++;
	}
	fCmdPendingEnd = 0;
	const size_t offset = (size_t)fCmdFirst * fRowBytes;
	const uint64_t copyBegan = mach_absolute_time();
	memcpy(fBootBase + offset, fCmdShadow + offset, (size_t)rows * fRowBytes);
	__asm__ volatile("dsb sy" ::: "memory");
	if (rows >= fPanelHeight / 2) {
		uint64_t elapsed;

		absolutetime_to_nanoseconds(mach_absolute_time() - copyBegan, &elapsed);
		fCmdCopyNs = fCmdCopyNs == 0 ? elapsed : (fCmdCopyNs * 7 + elapsed) / 8;
	}
	return true;
}

/*
 * The frame on the panel once more, filtered (fb_filter=2): the same layers from the same surfaces where show() put
 * them, nothing else (no turn to wait for, no swap to hand on, nothing counted). Its surfaces were held since.
 */
void
IOMobileFramebuffer::settle(const uint8_t * swap, MiniIOSurface ** surfaces, bool hides)
{
	int32_t src[4], dst[4];

	IOLockLock(fLock);
	if (!fGraphics || (hides && surfaces[0] == NULL) || __atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE) ||
	    (fBack ? (swapWord(swap, SWAP_ID) != fBackSwapID || !latchFlip(40000)) : fFlipPending) || fDirectOn) {
		IOLockUnlock(fLock);
		return;
	}
	if (fBack) beginBack();
	cmdBegin();
	colorBeginDraw();
	fSettling = true;
	bool drawnLayer = !hides && gYUV && drawVideoLayers(swap, surfaces);
	for (int layer = hides ? 0 : SWAP_LAYERS - 1; layer >= 0; layer--) {
		MiniIOSurface * s = surfaces[layer];

		if (s == NULL || s->info.bytesPerElement != 4 || s->info.planeCount != 0) {
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		drawnLayer = drawLayer(s, src, dst, drawnLayer) || drawnLayer;
	}
	fSettling = false;
	if (fBack) {
		prepareBack(false);
		drawGlass();
	}
	colorFinishDraw();
	cmdFinish();
	if (fBack) {
		issueBack(0);
		(void)latchFlip(40000);
	}
	fStatSettled++;
	fFBStats.settled++;             /* (fb_stats=1; counted either way, printed only then) */
	IOLockUnlock(fLock);
}

/* A swap's surfaces onto the panel, once the GPU is done with them. */
void
IOMobileFramebuffer::show(const uint8_t * swap, MiniIOSurface ** surfaces, uint64_t serial, uint32_t queuedDirect, bool &hides)
{
	uint32_t set = swapWord(swap, SWAP_LAYERS_SET);
	uint32_t swapID = swapWord(swap, SWAP_ID);
	uint64_t began = mach_absolute_time(), nanos, ready, shown, drawn, waited, waitNanos, backDrawn = 0;
	uint32_t layers = 0, timeouts = 0;
	MiniIOSurface * recorded = NULL;
	bool report, backFrame = false, backTaken = true;

	hides = false;
	for (unsigned layer = 0; layer < SWAP_LAYERS; layer++) {
		if (surfaces[layer] != NULL && !MiniIOSurfaceDrawn(surfaces[layer], SWAP_GPU_MS)) {
			timeouts++;
			IOLog("MiniIOMobileFramebuffer: swap %u: surface %u GPU wait failed (%u ms budget)\n",
			    swapWord(swap, SWAP_ID), swapWord(swap, SWAP_SURFACE(layer)), SWAP_GPU_MS);
		}
	}
	waited = mach_absolute_time() - began;
	fStatWaiting += waited;
	if (timeouts != 0) {
		if (queuedDirect != 0) MiniIOSurfaceUse(surfaces[0], -1);
		drainSwap();
		completeSwap(serial);
		IOLockLock(fSwapLock);
		for (uint32_t & id : fSwapRecent) {
			if (id == swapID) id = 0;
		}
		IOLockUnlock(fSwapLock);
		return;
	}
	IOLockLock(fLock);
	if (__atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE) || !latchFlip(40000)) {
		if (queuedDirect != 0) MiniIOSurfaceUse(surfaces[0], -1);
		drainSwap();
		completeSwap(serial);
		setPanelSwap(fPanelSid, swapID);
		IOLockUnlock(fLock);
		return;
	}
	began = ready = mach_absolute_time();
	uint32_t lineReady = gTouchLat && hakios_munch_scan_line != NULL ? hakios_munch_scan_line() : 0;

	if (gTouchLat) {
		bzero(fJobChunks, sizeof(fJobChunks));
		bzero(fJobStartUs, sizeof(fJobStartUs));
	}
	hides = topHides(swap, surfaces[0]);
	MiniIOSurface * direct = directSurface(swap, surfaces, hides);

	/* Keep app drawables on the same path while some of them have no scan-out slot. */
	if (gFBOpaque && canScanDirect() && hasLowerLayers(swap) && wholeDisplay(swap, surfaces[0], fWidth, fHeight) &&
	    surfaces[0]->scanPhys == 0) {
		fNoDirectFrames = 30;
	} else if (fNoDirectFrames != 0 && direct != NULL && hides) {
		direct = NULL;
		fStatHeldBack++;
	}
	fStatHidden += hides;
	bool colorCompose = __atomic_load_n(&fColorActive, __ATOMIC_RELAXED);
	fBeamScan = direct == NULL && !fBack && fCmdShadow == NULL && !colorCompose && fBeamIntf != 0 ? beamNextScan(began) : 0;
	if (fBeamScan != 0) {
		/* (on the panel when that scan reads it: that is the beat now, kept by the panel) */
		fStatOnBeat++;
	} else if (direct == NULL && !fBack && fCmdShadow == NULL && gOnTheBeat) {
		uint64_t period, aim, next;

		nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
		aim = period * 3 / 8;
		next = fReady;
		fReady = began;
		if (fBeat == 0 || began - next > period * 3 / 2) {
			fBeat = began;
		} else {
			for (next = fBeat + period; next < began; next += period) {
			}
			if (next - began > aim) {
				next -= (next - began - aim) / 8;
			} else {
				next += (aim - (next - began)) / 8;
			}
			clock_delay_until(next);
			fBeat = next;
			fStatOnBeat++;
			fStatBeatWait += mach_absolute_time() - began;
			began = mach_absolute_time();
		}
	}
	shown = began;
	if (fLastFrame != 0) {
		absolutetime_to_nanoseconds(began - fLastFrame, &nanos);
		nanos /= NSEC_PER_MSEC;
		if (nanos >= FRAME_PAUSE) {
			fFramePauses++;
		} else {
			fFrameTimes[nanos < FRAME_TIMES ? nanos : FRAME_TIMES]++;
			fFrameLongest = nanos > fFrameLongest ? (uint32_t) nanos : fFrameLongest;
		}
	}
	fLastFrame = began;
	report = fSwapsShown < 8;
	if (report) {
		IOLog("MiniIOMobileFramebuffer: swap %u (#%u): surfaces %u %u %u %u, layers set 0x%x cleared 0x%x\n",
		    swapWord(swap, SWAP_ID), fSwapsShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)),
		    swapWord(swap, SWAP_SURFACE(2)), swapWord(swap, SWAP_SURFACE(3)), set, swapWord(swap, SWAP_LAYERS_CLEARED));
	}
	if (direct != NULL) {
		uint64_t phys = direct->scanPhys + direct->info.offset;
		uint32_t sid = direct->sid;
		bool triple = fEarlyPrev[1] != 0 && fEarlyPrev[0] != fEarlyPrev[1] &&
		    sid != fEarlyPrev[0] && sid != fEarlyPrev[1];

		fEarlyPrev[1] = fEarlyPrev[0];
		fEarlyPrev[0] = sid;
		takeGraphics();
		__asm__ volatile ("dsb sy" ::: "memory");
		if (queuedDirect == 0 && (gFBDirectUse || gSwapAsync)) {
			MiniIOSurfaceUse(direct, 1);
		}
		fDirectPending = MiniIOSurfaceCopy(sid);
		fDirectPendingID = swapID;
		fFlipPending = true;
		fFlipIssuedAt = mach_absolute_time();
		if (!fDirectOn || hakios_munch_flip_issue == NULL || direct->info.bytesPerRow != fDirectStride ||
		    direct->info.width != fDirectWidth || direct->info.height != fDirectHeight) {
			hakios_munch_scan_source(phys, direct->info.width, direct->info.height, direct->info.bytesPerRow);
			fDirectStride = direct->info.bytesPerRow;
			fDirectWidth = direct->info.width;
			fDirectHeight = direct->info.height;
		} else {
			hakios_munch_flip_issue(phys);
		}
		bool sendEnded = false;
		if (gSwapEarly == 3 && !triple && fDirectHeld != NULL && hakios_munch_scan_line != NULL &&
		    hakios_munch_flip_taken != NULL) {
			uint64_t limit;

			clock_interval_to_deadline(10, kMillisecondScale, &limit);
			do {
				sendEnded = hakios_munch_scan_line() >= fPanelHeight;
				if (sendEnded || hakios_munch_flip_taken()) {
					break;
				}
				delay_for_interval(100, NSEC_PER_USEC);
			} while (mach_absolute_time() < limit);
		}
		if (gSwapAsync >= 2 && sendEnded) {
			setPanelSwap(direct->sid, 0);
			fStatAsyncFreed++;
		}
		if (gSwapEarly == 2 || ((gSwapEarly == 1 || gSwapEarly == 3) && triple) ||
		    (gSwapEarly == 3 && sendEnded)) {
			completeSwap(serial);
		}
		if (latchFlip(40000)) {
			fStatDirect++;
		} else {
			fStatDirectMissed++;
		}
		layers = 1;
		gShownSurface = sid;
		for (unsigned i = 0; i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid) {
				fStatSurfaces[i] = sid;
				break;
			}
		}
	}
	const bool clear = direct == NULL && gClearSync && (fBack || fCmdShadow != NULL) &&
	    (set & 1) && swapWord(swap, SWAP_SURFACE(0)) == 0 &&
	    (fGraphics || (swapWord(swap, SWAP_SURFACE(1)) | swapWord(swap, SWAP_SURFACE(2)) |
	    swapWord(swap, SWAP_SURFACE(3))) != 0);
	if (direct == NULL) {
		if (fBack) beginBack();
		cmdBegin();
		colorBeginDraw();
		if (clear) {
			/* Clear the composition target before blending any surviving layers. */
			takeGraphics();
			prepareBack(true);
			fillPixels(fBase, fRowBytes, fPanelWidth, fPanelHeight, 0);
			cmdRows(0, fPanelHeight);
		}
	}
	bool drawnLayer = direct == NULL && !hides && gYUV && drawVideoLayers(swap, surfaces);
	for (int layer = SWAP_LAYERS - 1; direct == NULL && layer >= 0; layer--) {
		uint32_t sid = swapWord(swap, SWAP_SURFACE(layer));
		int32_t src[4], dst[4];
		MiniIOSurface * s;

		layers |= sid != 0 ? 1u << layer : 0;
		/* the frames' surfaces: is it a few, in turn? */
		for (unsigned i = 0; layer == 0 && sid != 0 && i < 8; i++) {
			if (fStatSurfaces[i] == 0 || fStatSurfaces[i] == sid) {
				fStatSurfaces[i] = sid;
				break;
			}
		}
		if (sid == 0) {
			/* the bottom layer taken away: nothing is shown, the screen is black */
			if (!clear && layer == 0 && layers == 0 && (set & 1) && fGraphics) {
				prepareBack(true);
				cmdRows(0, fPanelHeight);
				for (uint32_t y = 0; y < fPanelHeight; y++) {
					bzero(fBase + (size_t) y * fRowBytes, (size_t) fPanelWidth * 4);
				}
			}
			continue;
		}
		memcpy(src, swap + SWAP_SOURCE(layer), sizeof(src));
		memcpy(dst, swap + SWAP_DEST(layer), sizeof(dst));
		s = surfaces[layer];
		if (report) {
			IOLog("MiniIOMobileFramebuffer: swap %u layer %u: surface %u%s (%ux%u '%c%c%c%c') "
			    "from %d,%d %dx%d to %d,%d %dx%d, layers set 0x%x\n", swapWord(swap, SWAP_ID), (unsigned)layer, sid,
			    s ? "" : " MISSING", s ? s->info.width : 0, s ? s->info.height : 0,
			    s ? (int) (s->info.pixelFormat >> 24 & 0xff) : '?', s ? (int) (s->info.pixelFormat >> 16 & 0xff) : '?',
			    s ? (int) (s->info.pixelFormat >> 8 & 0xff) : '?', s ? (int) (s->info.pixelFormat & 0xff) : '?',
			    src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3], set);
		}
		if (s == NULL || (layer > 0 && hides)) {
			continue;
		}
		if (s->info.bytesPerElement == 4 && s->info.planeCount == 0) {
			takeGraphics();
			drawnLayer = drawLayer(s, src, dst, drawnLayer) || drawnLayer;
			if (layer == 0) {
				recorded = s;   /* (recorded once the frame is in the panel's memory: see below) */
				gShownSurface = sid;
			}
		}
	}
	if (direct == NULL) {
		prepareBack(false);
		drawGlass();
		colorFinishDraw();
		const bool copied = cmdFinish(!fDirectOn);
		if (queuedDirect != 0) MiniIOSurfaceUse(surfaces[0], -1);
		if (!copied) {
			drainSwap();
			completeSwap(serial);
			setPanelSwap(fPanelSid, swapID);
			IOLockUnlock(fLock);
			return;
		}
		if (fBack && fGraphics) {
			backFrame = true;
			fBackSwapID = swapID;
			backDrawn = mach_absolute_time() - shown;
			fStatBackDraws++;
			fStatBackDrawTime += backDrawn;
			fStatBackDrawMax = MAX(fStatBackDrawMax, backDrawn);
			issueBack(swapID);
			/* Release the queue slot while waiting for TE. Source references survive through recording below. */
			drainSwap();
			completeSwap(serial);
			backTaken = latchFlip(40000);
			if (backTaken) shown = fBackLatchedAt;
		} else if (fDirectOn) {
			__asm__ volatile ("dsb sy" ::: "memory");
			fFlipPending = true;
			fDirectPendingID = swapID;
			fFlipIssuedAt = mach_absolute_time();
			hakios_munch_scan_source(kMunchFBPhys, 0, 0, 0);
			(void)latchFlip(40000);
		} else {
			if (fBack) fBase = fBootBase;    /* the text console still owns the boot image */
			uint64_t when = mach_absolute_time();

			if ((gPresentNow == 1 || (gPresentNow == 2 && (layers & ~1u))) && fBeamScan > when) {
				/* The copy is written behind this scan. Report when it will be read. */
				when = fBeamScan;
			}
			frameInfoPresented(swapID, when);
		}
		if (!backFrame) setPanelSwap(fPanelSid, swapID);
	}
	if (!backFrame) {
		drainSwap();
		completeSwap(serial);
	}
	drawn = mach_absolute_time();
	if (recorded != NULL && backTaken) {
		record(recorded);
	}
	fSwapsShown++;
	if (fNoDirectFrames != 0) {
		fNoDirectFrames--;
	}
	if (gTouchLat) {
		uint32_t lineDone = hakios_munch_scan_line != NULL ? hakios_munch_scan_line() : 0;

		hakios_tl("tl: v %u ready %llu shown %llu done %llu surface %u rows %u@%u %u@%u %u@%u %u@%u "
		    "%u@%u %u@%u %u@%u %u@%u line %u %u\n", swapID, micros(ready), micros(shown), micros(drawn),
		    swapWord(swap, SWAP_SURFACE(0)), fJobChunks[0], fJobStartUs[0], fJobChunks[1], fJobStartUs[1],
		    fJobChunks[2], fJobStartUs[2], fJobChunks[3], fJobStartUs[3], fJobChunks[4], fJobStartUs[4],
		    fJobChunks[5], fJobStartUs[5], fJobChunks[6], fJobStartUs[6], fJobChunks[7], fJobStartUs[7],
		    lineReady, lineDone);
	}
	if (layers != fLayersShown) {
		IOLog("MiniIOMobileFramebuffer: swap #%u: surfaces in layers 0x%x now (0x%x before): %u %u %u %u\n", fSwapsShown, layers,
		    fLayersShown, swapWord(swap, SWAP_SURFACE(0)), swapWord(swap, SWAP_SURFACE(1)), swapWord(swap, SWAP_SURFACE(2)),
		    swapWord(swap, SWAP_SURFACE(3)));
		fLayersShown = layers;
	}

	/* every five seconds in which something was drawn: how many frames, and what each cost here */
	fStatFrames++;
	fStatDrawing += mach_absolute_time() - began;
	if (fStatSince == 0) {
		fStatSince = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - fStatSince, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t drawing, waiting, beat;
		unsigned different;

		absolutetime_to_nanoseconds(fStatDrawing, &drawing);
		absolutetime_to_nanoseconds(fStatWaiting, &waiting);
		absolutetime_to_nanoseconds(fStatBeatWait, &beat);
		IOLog("MiniIOMobileFramebuffer: %u frames in %llu ms (%llu a second), %llu us each in the driver, after %llu us "
		    "waiting for the GPU and, %u of them, %llu us for the next refresh; %u swaps waited for the frame before, "
		    "%u gave up; %u swaps came a refresh late themselves; %u frames drawn again filtered; %u of %u too late for the next scan\n", fStatFrames, nanos / NSEC_PER_MSEC,
		    fStatFrames * NSEC_PER_SEC / nanos, drawing / fStatFrames / NSEC_PER_USEC,
		    waiting / fStatFrames / NSEC_PER_USEC, fStatOnBeat, fStatOnBeat ? beat / fStatOnBeat / NSEC_PER_USEC : 0,
		    fStatHeld, fStatLost, fStatSwapsLate, fStatSettled, fStatScansMissed, fStatScans);
		if (gScanMiss && (fCmdLateCopies || fCmdLateDrops || fCmdFlipTimeouts)) {
			hakios_tl("fbshow: command TE misses: %u copied without a window, %u superseded, %u flip timeouts\n",
			    fCmdLateCopies, fCmdLateDrops, fCmdFlipTimeouts);
			fCmdLateCopies = fCmdLateDrops = fCmdFlipTimeouts = 0;
		}
		fStatScans = fStatScansMissed = 0;
		if (fBeamIntf != 0) {
			char shares[8 * 24] = "";
			size_t at = 0;

			for (unsigned share = 0; share < fThreads && share < 8; share++) {
				uint64_t took;

				absolutetime_to_nanoseconds(fStatShareTime[share], &took);
				at += (size_t) snprintf(shares + at, sizeof(shares) - at, " %llu/%u/%u", fStatShares[share] != 0 ? took / fStatShares[share] / NSEC_PER_USEC : 0,
				    fStatShareTorn[share], fStatShareClose[share]);
				fStatShareTime[share] = 0;
				fStatShares[share] = fStatShareTorn[share] = fStatShareClose[share] = 0;
			}
			IOLog("MiniIOMobileFramebuffer: shares of the rows, us each/torn/close:%s; %u not drawn again, their surface taken for the next frame\n", shares, fStatSettleReused);
			fStatSettleReused = 0;
		}
		fStatSwapsLate = 0;
		for (different = 0; different < 8 && fStatSurfaces[different] != 0; different++) {
		}
		if (different == 8 && fStatFrames > 8) {
			uint32_t made, freed, again;
			uint64_t making, freeing;

			/* (CoreAnimation has made itself a new surface for every frame: see "the frames' surfaces" above) */
			MiniIOSurfaceCost(&made, &making, &freed, &freeing, &again);
			IOLog("MiniIOMobileFramebuffer: the frames came in surfaces %u, %u, %u, %u, %u and on, none twice; in that time "
			    "%u surfaces of all kinds were made, in %llu us each (%u of them of memory kept from one before), and %u "
			    "freed, in %llu us each\n", fStatSurfaces[0], fStatSurfaces[1], fStatSurfaces[2], fStatSurfaces[3],
			    fStatSurfaces[4], made, making, again, freed, freeing);
		}
		if (gSwapAsync != 0) {
			uint32_t async = __atomic_exchange_n(&fStatAsync, 0, __ATOMIC_RELAXED);
			uint32_t fallback = __atomic_exchange_n(&fStatAsyncNot, 0, __ATOMIC_RELAXED);

			hakios_tl("fb_swap_async=%u: %u swaps finished on queue, %u used normal pacing; %u scan-out surfaces, "
			    "%u guards released at send completion before latch\n", gSwapAsync, async, fallback, different, fStatAsyncFreed);
			fStatAsyncFreed = 0;
		}
		bzero(fStatSurfaces, sizeof(fStatSurfaces));
		fStatHeld = fStatLost = fStatOnBeat = fStatSettled = 0;
		fStatWaiting = fStatBeatWait = 0;
		reportFrameTimes();
		if (fBack) {
			hakios_tl("fb_back: %u composition flips latched, %u latch waits timed out; longest latch %llu us; "
			    "%u CPU compositions average/max %llu/%llu us, %u seed copies average/max %llu/%llu us\n",
			    fStatBackLatches, fStatBackTimeouts, micros(fStatBackWaitMax), fStatBackDraws,
			    fStatBackDraws ? micros(fStatBackDrawTime) / fStatBackDraws : 0, micros(fStatBackDrawMax),
			    fStatBackSeeds, fStatBackSeeds ? micros(fStatBackSeedTime) / fStatBackSeeds : 0, micros(fStatBackSeedMax));
			fStatBackLatches = fStatBackTimeouts = fStatBackDraws = fStatBackSeeds = 0;
			fStatBackDrawTime = fStatBackDrawMax = fStatBackSeedTime = fStatBackSeedMax = fStatBackWaitMax = 0;
		}
		if (gFBOpaque) {
			hakios_tl("fb_opaque: %u frames hid lower layers, %u eligible frames copied after a slotless drawable\n",
			    fStatHidden, fStatHeldBack);
			fStatHidden = fStatHeldBack = 0;
		}
		if (fDirect) {
			hakios_tl("fb_direct: %u of %u frames scanned out of their surface, %u of them not taken in 40 ms; not: %u without "
			    "a slot, %u with other layers, %u of other geometry (layer 0 last %ux%u, %u bytes a row; display %ux%u)\n",
			    fStatDirect + fStatDirectMissed, fStatFrames, fStatDirectMissed, fStatWhy[0], fStatWhy[1], fStatWhy[2],
			    fWhyWidth, fWhyHeight, fWhyRow, fWidth, fHeight);
			fStatDirect = fStatDirectMissed = 0;
			bzero(fStatWhy, sizeof(fStatWhy));
		}
		if (fDiff) {
			IOLog("MiniIOMobileFramebuffer: %llu pixels of the panel changed a frame, all within %u,%u to %u,%u\n",
			    fDiffPixels / fStatFrames, fDiffLeft, fDiffTop, fDiffRight, fDiffBottom);
			fDiffPixels = 0;
			fDiffLeft = fDiffTop = ~0u;
			fDiffRight = fDiffBottom = 0;
		}
		fStatFrames = 0;
		fStatDrawing = 0;
		fStatSince = 0;
	}
	IOLockUnlock(fLock);
	if (gFBStats && backTaken) {
		/* (the presenter's thread alone shows and settles frames: fFBStats needs no lock) */
		uint64_t ns;

		if (fFBStatsLast != 0) {
			absolutetime_to_nanoseconds(shown - fFBStatsLast, &ns);
			fb_stats_interval(&fFBStats, ns / NSEC_PER_USEC > UINT32_MAX ? UINT32_MAX : (uint32_t) (ns / NSEC_PER_USEC));
		}
		fFBStatsLast = shown;
		absolutetime_to_nanoseconds(waited, &waitNanos);
		absolutetime_to_nanoseconds(backFrame ? backDrawn : drawn - shown, &ns);
		fb_stats_frame(&fFBStats, (uint32_t) (waitNanos / NSEC_PER_USEC), timeouts, (uint32_t) (ns / NSEC_PER_USEC));
		if (fFBStatsSince == 0) {
			fFBStatsSince = shown;
		}
		reportFBStats(mach_absolute_time());
	}
}

/* fb_stats=1: the "fb:" line, once five seconds have passed since the period began (one frame at least came in it). */
void
IOMobileFramebuffer::reportFBStats(uint64_t now)
{
	struct fb_stats * s = &fFBStats;
	uint64_t ns;
	uint32_t median, most;

	absolutetime_to_nanoseconds(now - fFBStatsSince, &ns);
	if (ns < 5 * NSEC_PER_SEC || s->frames == 0) {
		return;
	}
	fb_stats_sort(s);
	median = fb_stats_percentile(s, 50);
	most = fb_stats_percentile(s, 95);
	/* through scanSay (loader_log_putc): a plain printf reaches only the kernel's message buffer, not the live log */
	scanSay("fb: %u frames on the panel in %llu.%llu s; intervals to 17 ms %u, to 34 %u, to 50 %u, past 50 %u; "
	    "median %u.%u ms, 95th %u.%u ms, longest %u.%u ms; waiting for the GPU %u.%u ms on average, %u.%u at most "
	    "(%u timeouts); the CPU copy %u.%u ms on average, %u.%u at most; settle redraws %u; %u pauses of 500 ms or more\n",
	    s->frames, ns / NSEC_PER_SEC, ns % NSEC_PER_SEC / (NSEC_PER_SEC / 10), s->bucket[0], s->bucket[1], s->bucket[2],
	    s->bucket[3], median / 1000, median % 1000 / 100, most / 1000, most % 1000 / 100, s->longest_us / 1000,
	    s->longest_us % 1000 / 100, (uint32_t) (s->wait_us / s->frames / 1000), (uint32_t) (s->wait_us / s->frames % 1000 / 100),
	    s->wait_max_us / 1000, s->wait_max_us % 1000 / 100, s->timeouts, (uint32_t) (s->copy_us / s->frames / 1000),
	    (uint32_t) (s->copy_us / s->frames % 1000 / 100), s->copy_max_us / 1000, s->copy_max_us % 1000 / 100, s->settled,
	    s->pauses);
	fb_stats_reset(s);
	fFBStatsSince = now;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class IOMobileFramebufferUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

	task_t                  fTask;
	IOMobileFramebuffer *   fOwner;
	IOLock *                fLock;
	mach_port_t             fPorts[kFBNotifyTypes];
	mach_vm_address_t       fCallbacks[kFBNotifyTypes];
	io_user_reference_t     fRefcons[kFBNotifyTypes];
	thread_call_t           fVSyncCall;
	uint64_t                fVSyncCount;
	uint64_t                fVSyncTime;             /* when the refresh being waited for is due */
	bool                    fVSyncRunning;
	bool                    fVSyncParked;
	bool                    fClosed;
	uint32_t                fFrameInfoMask;

	static void vsyncFired(thread_call_param_t self, thread_call_param_t unused);
	void vsync(void);
	void armVSync(void);
	void startVSync(void);
	IOReturn method(uint32_t selector, IOExternalMethodArguments * args);

public:
	void frameInfo(uint32_t id, uint64_t when, uint64_t delta);
	void resumeVSync(void);
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

/* Type 3 delivers a swap ID followed by the requested timing fields. */
#define kFBNotifyFrameInfo 3
static const char * const kFrameInfoTags[] = {
	"Presentation_time", "Presentation_delta", "Requested_presentation", "Performance_headroom",
	"Thermal_throttle", "Min_FrameTime", "Max_FrameTime", "Vbl_FrameTime",
};
#define kFrameInfoTagCount (sizeof(kFrameInfoTags) / sizeof(kFrameInfoTags[0]))

static void
frameInfoPresented(uint32_t id, uint64_t when)
{
	static uint64_t previous;
	uint64_t lead, delta = when > previous && previous != 0 ? when - previous : 0;
	IOMobileFramebufferUserClient * client;

	if (id == 0 || gVSyncClientLock == NULL) {
		return;
	}
	previous = when;
	nanoseconds_to_absolutetime((uint64_t)gPresentLead * NSEC_PER_USEC, &lead);
	IOLockLock(gVSyncClientLock);
	client = gFrameInfoClient;
	if (client != NULL) client->retain();
	IOLockUnlock(gVSyncClientLock);
	if (client != NULL) {
		client->frameInfo(id, when > lead ? when - lead : when, delta);
		client->release();
	}
}

void
IOMobileFramebufferUserClient::frameInfo(uint32_t id, uint64_t when, uint64_t delta)
{
	OSAsyncReference64 ref;
	io_user_reference_t args[2 + kFrameInfoTagCount];
	uint32_t n = 0;
	uint64_t period;

	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
	IOLockLock(fLock);
	if (!fClosed && fFrameInfoMask && fCallbacks[kFBNotifyFrameInfo] && fPorts[kFBNotifyFrameInfo] != NULL) {
		setAsyncReference64(ref, fPorts[kFBNotifyFrameInfo], fCallbacks[kFBNotifyFrameInfo],
		    fRefcons[kFBNotifyFrameInfo], fTask);
		const uint64_t values[kFrameInfoTagCount] = { when, delta, when, 0, 0, period, period, period };

		args[n++] = fFrameInfoMask;
		args[n++] = id;
		for (unsigned i = 0; i < kFrameInfoTagCount; i++) {
			if (fFrameInfoMask & (1u << i)) args[n++] = values[i];
		}
		sendAsyncResult64WithOptions(ref, kIOReturnSuccess, args, n, kIOUserNotifyOptionCanDrop);
	}
	IOLockUnlock(fLock);
}

static bool
parkVSyncClient(IOMobileFramebufferUserClient * client)
{
	if (gVSyncClientLock == NULL) {
		return false;
	}
	bool parked = false;

	IOLockLock(gVSyncClientLock);
	if (__atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE)) {
		for (auto & entry : gParkedVSync) {
			if (entry == NULL) {
				client->retain();
				entry = client;
				parked = true;
				break;
			}
		}
	}
	IOLockUnlock(gVSyncClientLock);
	return parked;
}

static void
resumeVSyncClients(void)
{
	IOMobileFramebufferUserClient * clients[sizeof(gParkedVSync) / sizeof(gParkedVSync[0])];

	if (gVSyncClientLock == NULL) {
		return;
	}
	IOLockLock(gVSyncClientLock);
	memcpy(clients, gParkedVSync, sizeof(clients));
	bzero(gParkedVSync, sizeof(gParkedVSync));
	IOLockUnlock(gVSyncClientLock);
	for (auto client : clients) {
		if (client != NULL) {
			client->resumeVSync();
			client->release();
		}
	}
}

void
IOMobileFramebufferUserClient::resumeVSync(void)
{
	IOLockLock(fLock);
	fVSyncParked = false;
	startVSync();
	IOLockUnlock(fLock);
}

/* oosexgang/hakios-xnu-kernel 49f42e6b: either half of the subscription may arrive last. Held under fLock. */
void
IOMobileFramebufferUserClient::startVSync(void)
{
	if (!fClosed && !fVSyncRunning && !fVSyncParked &&
	    fCallbacks[kFBNotifyVSync] != 0 && fPorts[kFBNotifyVSync] != NULL) {
		fVSyncRunning = true;
		armVSync();
	}
}

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	/* oosexgang/hakios-xnu-kernel b12ed454: the connection can outlive its owner. */
	fTask = owningTask;
	task_reference(fTask);
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService * provider)
{
	fOwner = OSDynamicCast(IOMobileFramebuffer, provider);
	if (fOwner == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fLock = IOLockAlloc();
	fVSyncCall = thread_call_allocate(&IOMobileFramebufferUserClient::vsyncFired, this);
	return fLock != NULL && fVSyncCall != NULL;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fLock != NULL) {
		IOLockLock(fLock);
		fClosed = true;
		if (gVSyncClientLock != NULL) {
			unsigned releases = 0;

			IOLockLock(gVSyncClientLock);
			if (gFrameInfoClient == this) {
				gFrameInfoClient = NULL;
				releases++;
			}
			for (auto & entry : gParkedVSync) {
				if (entry == this) {
					entry = NULL;
					releases++;
				}
			}
			IOLockUnlock(gVSyncClientLock);
			IOLockUnlock(fLock);
			while (releases-- != 0) release();
		} else {
			IOLockUnlock(fLock);
		}
	}
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::free(void)
{
	if (fVSyncCall != NULL) {
		thread_call_cancel_wait(fVSyncCall);
		thread_call_free(fVSyncCall);
		fVSyncCall = NULL;
	}
	for (unsigned i = 0; i < kFBNotifyTypes; i++) {
		if (fPorts[i] != NULL) {
			releaseNotificationPort(fPorts[i]);
			fPorts[i] = NULL;
		}
	}
	if (fLock != NULL) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	if (fTask != NULL) {
		task_deallocate(fTask);
		fTask = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	mach_port_t old;

	IOLog("MiniIOMobileFramebuffer: notification port for type %u\n", (unsigned) type);
	if (type >= kFBNotifyTypes) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fLock);
	old = fPorts[type];
	fPorts[type] = port;
	if (type == kFBNotifyVSync) {
		startVSync();
	}
	IOLockUnlock(fLock);
	if (old != NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

void
IOMobileFramebufferUserClient::vsyncFired(thread_call_param_t self, thread_call_param_t unused)
{
	((IOMobileFramebufferUserClient *) self)->vsync();
}

/* With the lock held. */
void
IOMobileFramebufferUserClient::armVSync(void)
{
	uint64_t period, now = mach_absolute_time();

	/* Keep to the measured TE phase when a flip has just established it. */
	nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &period);
	uint64_t anchor = __atomic_load_n(&gTEAt, __ATOMIC_ACQUIRE);
	if (anchor != 0 && anchor <= now && period != 0) {
		uint64_t lead;

		nanoseconds_to_absolutetime((uint64_t)gVSyncLead * NSEC_PER_USEC, &lead);
		lead %= period;
		uint64_t base = anchor > lead ? anchor - lead : anchor;

		fVSyncTime = base + ((now - base) / period + 1) * period;
		thread_call_enter_delayed(fVSyncCall, fVSyncTime);
		return;
	}
	fVSyncTime += period;
	if (fVSyncTime <= now || fVSyncTime > now + 2 * period) {
		fVSyncTime = now + period;
	}
	thread_call_enter_delayed(fVSyncCall, fVSyncTime);
}

/*
 * One refresh: tell the client, which gets three 64-bit numbers as six 32-bit halves --
 * the time of this refresh, the same again (the time it was presented), and a counter.
 */
void
IOMobileFramebufferUserClient::vsync(void)
{
	OSAsyncReference64 ref;
	io_user_reference_t args[6];
	uint64_t now;

	IOLockLock(fLock);
	now = fVSyncTime;
	if (fClosed || fCallbacks[kFBNotifyVSync] == 0 || fPorts[kFBNotifyVSync] == NULL) {
		fVSyncRunning = false;
	} else if (gVSyncDark && __atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE) && parkVSyncClient(this)) {
		fVSyncRunning = false;
		fVSyncParked = true;
	} else {
		fVSyncCount++;
		setAsyncReference64(ref, fPorts[kFBNotifyVSync], fCallbacks[kFBNotifyVSync], fRefcons[kFBNotifyVSync], fTask);
		if (gVSyncLayout == 2) {
			uint64_t interval;

			nanoseconds_to_absolutetime(NSEC_PER_SEC / refreshHz(), &interval);
			args[0] = (uint32_t)fVSyncCount;
			args[1] = fVSyncCount >> 32;
			args[2] = (uint32_t)now;
			args[3] = now >> 32;
			args[4] = (uint32_t)interval;
			args[5] = interval >> 32;
		} else {
			args[0] = (uint32_t)now;
			args[1] = now >> 32;
			args[2] = (uint32_t)now;
			args[3] = now >> 32;
			args[4] = (uint32_t)fVSyncCount;
			args[5] = fVSyncCount >> 32;
		}
		armVSync();
		/*
		 * sent with the lock held: registerNotificationPort() swaps the port under this lock and
		 * only then lets go of the old one, so the port in `ref` cannot be released while it is sent to
		 * (the send does not wait: a full queue drops the message)
		 */
		IOReturn sent = sendAsyncResult64WithOptions(ref, kIOReturnSuccess, args, 6, kIOUserNotifyOptionCanDrop);
		if (gTouchLat) {
			/* "tl: y COUNT due US at US SENT": the refresh told to the window server, when it was due, when it went, and
			 * whether it went (0) or was dropped on a full queue -- for the window server's idle gaps (tools/frames.py) */
			hakios_tl("tl: y %llu due %llu at %llu %#x\n", fVSyncCount, micros(now), micros(mach_absolute_time()), sent);
		}
	}
	IOLockUnlock(fLock);
}

/*
 * The whole picture's color, as a real iPhone's display hardware applies it (iOS 16.5's dyld cache): the colour remap mode (51; backboardd for Classic and Smart Invert: 1
 * inverted, 3 grayscale, 4 both, 0 neither), Night Shift's matrix (55, CoreBrightness, index 9) and the colour
 * filters' / Reduce White Point's (69, Accessibility: 0x88 bytes, byte 0 "disabled", the 3x3 at 0x20 row by row, the
 * offsets after it at 0x68). iOS's numbers are s31.32; an all-zero matrix is no matrix. Put together, Night Shift
 * first, then the filter, then grayscale (Rec. 709) and invert (1 - x), into one affine transform. The
 * PCC applies it after either scan-out source, or composition applies it to the final pixels.
 */
static void
colorMultiply(int64_t r[3][3], const int64_t a[3][3], const int64_t b[3][3])   /* r = a b, in s15.16 */
{
	int64_t t[3][3];

	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			t[i][j] = (a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j]) >> 16;
		}
	}
	memcpy(r, t, sizeof(t));
}

static int32_t
colorToPCC(int64_t v)                                   /* s15.16 -> the PCC's 1.0 = 0x8000, within its 18 bits */
{
	v >>= 1;
	return (int32_t) (v < -0x20000 ? -0x20000 : v > 0x1ffff ? 0x1ffff : v);
}

static int32_t
colorConstantToPCC(int64_t v)                           /* the constant: the same units in 16 bits, white 0x7fff */
{
	v >>= 1;
	return (int32_t) (v < -0x8000 ? -0x8000 : v > 0x7fff ? 0x7fff : v);
}

/* Clamp converted inputs before multiplying matrices supplied by user space. */
static int64_t
colorCoefficient(int64_t value)
{
	const int64_t limit = 64LL << 16;
	return MIN(MAX(value >> 16, -limit), limit);
}

/* fb_night: percent of the stage-9 transform, blended with identity in s31.32. */
static TUNABLE(uint32_t, gFBNight, "fb_night", 65);

static int64_t
nightShiftCoefficient(int64_t value, int64_t identity)
{
	uint32_t percent = gFBNight;

	if (percent >= 100) {
		return value;
	}
	/* Keep the full signed input range and round half away from identity. */
	uint64_t delta = value < identity ? (uint64_t)identity - (uint64_t)value : (uint64_t)value - (uint64_t)identity;
	int64_t scaled = (int64_t)(delta / 100 * percent + (delta % 100 * percent + 50) / 100);

	return value < identity ? identity - scaled : identity + scaled;
}

/* fLock also serializes the PCC flush against source changes and the panel's power state. */
void
IOMobileFramebuffer::colorApply(void)
{
	const int64_t one = 1 << 16;
	int64_t m[3][3] = { { one, 0, 0 }, { 0, one, 0 }, { 0, 0, one } }, s[3][3], c[3] = { 0, 0, 0 };
	uint32_t mode;
	bool night, filter, gray, invert, identity = true;
	int32_t pm[3][3], pc[3];

	mode = fRemapMode;
	night = fNightShiftSet;
	filter = fColorFilterSet;
	if (night) {
		for (int i = 0; i < 9; i++) {
			s[i / 3][i % 3] = colorCoefficient(nightShiftCoefficient(fNightShift[i], i % 4 == 0 ? 1LL << 32 : 0));
		}
		colorMultiply(m, s, m);
	}
	if (filter) {
		for (int i = 0; i < 9; i++) {
			s[i / 3][i % 3] = colorCoefficient(fColorFilter[i]);
		}
		colorMultiply(m, s, m);
		for (int i = 0; i < 3; i++) {
			c[i] = colorCoefficient(fColorFilterPost[i]);
		}
	}
	gray = mode == 3 || mode == 4;
	invert = mode == 1 || mode == 4;
	if (gray) {
		static const int64_t w[3] = { 13933, 46871, 4732 };     /* 0.2126, 0.7152, 0.0722 in 1/65536 */
		int64_t y[3][3], cy = (w[0] * c[0] + w[1] * c[1] + w[2] * c[2]) >> 16;

		for (int i = 0; i < 3; i++) {
			for (int j = 0; j < 3; j++) {
				y[i][j] = w[j];
			}
			c[i] = cy;
		}
		colorMultiply(m, y, m);
	}
	if (invert) {
		for (int i = 0; i < 3; i++) {
			for (int j = 0; j < 3; j++) {
				m[i][j] = -m[i][j];
			}
			c[i] = one - c[i];
		}
	}
	for (int i = 0; i < 3; i++) {
		for (int j = 0; j < 3; j++) {
			pm[i][j] = colorToPCC(m[i][j]);
			identity = identity && pm[i][j] == (i == j ? 0x8000 : 0);
		}
		pc[i] = colorConstantToPCC(c[i]);
		identity = identity && pc[i] == 0;
	}
	memcpy(fColorMatrix, pm, sizeof(pm));
	memcpy(fColorConstant, pc, sizeof(pc));
	if (fColorPCC) {
		if (!__atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE)) {
			hakios_munch_pcc_set(pm, pc, !identity);
		}
	} else {
		__atomic_store_n(&fColorActive, !identity, __ATOMIC_RELEASE);
		if (fColorBuffered && !__atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE)) {
			colorRefresh();
		}
	}
	{
		/* (said when what is on changes: Night Shift's ramps send a matrix every frame, 250 of them in 2 s) */
		static uint32_t said = ~0u;
		uint32_t now = mode << 3 | (night ? 4 : 0) | (filter ? 2 : 0) | (identity ? 1 : 0);

		if (now != said) {
			said = now;
			hakios_tl("munch color: remap mode %u, night shift %s, filter %s -> %s (R from R G B %#x %#x %#x, constant %#x)\n",
			    mode, night ? "on" : "off", filter ? "on" : "off", identity ? "identity" : fColorPCC ? "PCC" : "composition",
			    (uint32_t) pm[0][0] & 0x3ffff, (uint32_t) pm[0][1] & 0x3ffff, (uint32_t) pm[0][2] & 0x3ffff,
			    (uint32_t) pc[0] & 0xffff);
		}
	}
}

/* The caller holds fLock for both the stored request and display programming. */
IOReturn
IOMobileFramebuffer::colorCall(uint32_t selector, IOExternalMethodArguments * args)
{
	const uint64_t *in = args->scalarInput;
	bool any;

	switch (selector) {
	case kFBMethodSetColorRemapMode:
		if (in == NULL || args->scalarInputCount < 1) return kIOReturnBadArgument;
		fRemapMode = (uint32_t)in[0];
		colorApply();
		break;

	case kFBMethodGetColorRemapMode:
		if (args->scalarOutput == NULL || args->scalarOutputCount < 1) return kIOReturnBadArgument;
		args->scalarOutput[0] = fRemapMode;
		args->scalarOutputCount = 1;
		break;

	case kFBMethodSetMatrix:                         /* stage 9: Night Shift, 3x3 s31.32 */
		if (in == NULL || args->scalarInputCount < 1 || args->structureInput == NULL ||
		    args->structureInputSize < sizeof(fNightShift)) {
			return kIOReturnBadArgument;
		}
		if (in[0] != 9) break;
		memcpy(fNightShift, args->structureInput, sizeof(fNightShift));
		any = false;
		for (int i = 0; i < 9; i++) {
			any = any || fNightShift[i] != 0;
		}
		fNightShiftSet = any;
		colorApply();
		break;

	case kFBMethodGetMatrix:
		if (args->structureOutput != NULL && args->structureOutputSize != 0) {
			bzero(args->structureOutput, args->structureOutputSize);
			if (in != NULL && args->scalarInputCount >= 1 && in[0] == 9 && args->structureOutputSize >= sizeof(fNightShift)) {
				memcpy(args->structureOutput, fNightShift, sizeof(fNightShift));
			}
		}
		break;

	case kFBMethodSwapSetColorMatrix: {
		const uint8_t *bytes = (const uint8_t *)args->structureInput;

		if (bytes == NULL || args->structureInputSize < 0x68 + sizeof(fColorFilterPost)) return kIOReturnBadArgument;
		memcpy(fColorFilter, bytes + 0x20, sizeof(fColorFilter));
		memcpy(fColorFilterPost, bytes + 0x68, sizeof(fColorFilterPost));
		any = false;
		for (int i = 0; i < 9; i++) {
			any = any || fColorFilter[i] != 0;
		}
		fColorFilterSet = bytes[0] == 0 && any;
		colorApply();
		break;
	}

	default:
		return kIOReturnUnsupported;
	}
	return kIOReturnSuccess;
}

/*
 * Keep the untransformed composition for partial updates and blended layers.
 * fBase is only redirected while the presenter and its row helpers draw.
 */
void
IOMobileFramebuffer::colorBeginDraw(void)
{
	if (!__atomic_load_n(&fColorActive, __ATOMIC_RELAXED) && !(fBack && fColorBuffered)) return;
	if (!fColorBuffered) {
		memcpy(fColorBuffer, fBack ? fBackBase[fBackFront] : fBase, (size_t)fRowBytes * fPanelHeight);
	}
	fColorScanout = fBase;
	fBase = fColorBuffer;
}

void
IOMobileFramebuffer::colorFinishDraw(void)
{
	if (fColorScanout == NULL) return;
	fBase = fColorScanout;
	fColorScanout = NULL;
	fColorBuffered = true;
	cmdRows(0, fPanelHeight);
	colorWritePixels();
}

/* Color selectors and wake can refresh the last software composition without a new swap. */
void
IOMobileFramebuffer::colorRefresh(void)
{
	if (gFBBack == 1 && !latchFlip(40000)) return;
	if (fBack) {
		if (!fGraphics || fDirectOn) return;
		beginBack();
	}
	cmdBegin();
	colorWritePixels();
	cmdRows(0, fPanelHeight);
	cmdFinish();
	if (fBack) {
		issueBack(0);
		(void)latchFlip(40000);
	}
}

void
IOMobileFramebuffer::colorWritePixels(void)
{
	if (!__atomic_load_n(&fColorActive, __ATOMIC_RELAXED)) {
		memcpy(fBase, fColorBuffer, (size_t)fRowBytes * fPanelHeight);
		fColorBuffered = false;
		return;
	}
	for (uint32_t y = 0; y < fPanelHeight; y++) {
		const uint32_t *from = (const uint32_t *)(fColorBuffer + (size_t)y * fRowBytes);
		uint32_t *to = (uint32_t *)(fBase + (size_t)y * fRowBytes);

		for (uint32_t x = 0; x < fPanelWidth; x++) {
			uint32_t pixel = from[x], out = pixel & 0xff000000;
			int32_t rgb[3] = { (int32_t)(pixel >> 16 & 255), (int32_t)(pixel >> 8 & 255), (int32_t)(pixel & 255) };

			for (unsigned i = 0; i < 3; i++) {
				const int32_t *m = fColorMatrix[i];
				int32_t channel = (m[0] * rgb[0] + m[1] * rgb[1] + m[2] * rgb[2] +
				    fColorConstant[i] * 255 + 0x4000) >> 15;
				out |= (uint32_t)MIN(MAX(channel, 0), 255) << (16 - 8 * i);
			}
			to[x] = out;
		}
	}
	fGlassDrawn = false;
	drawGlass();
}

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	IOLockLock(fLock);
	bool closed = fClosed;
	IOLockUnlock(fLock);
	if (closed) {
		return kIOReturnNotOpen;
	}
	IOReturn ret = method(selector, args);

	/* oosexgang/hakios-xnu-kernel 49f42e6b: a successful call owns the wake right, which we never keep. */
	if (ret == kIOReturnSuccess && args->asyncWakePort != MACH_PORT_NULL) {
		releaseAsyncReference64(args->asyncReference);
	}
	return ret;
}

IOReturn
IOMobileFramebufferUserClient::method(uint32_t selector, IOExternalMethodArguments * args)
{
	const uint64_t * in = args->scalarInput;
	uint64_t * out = args->scalarOutput;
	MiniIOSurface * s;

	if (selector < 128 && gFBCalls[selector] < gFBTrace) {
		char procname[32] = "?";

		gFBCalls[selector]++;
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniIOMobileFramebuffer: %s[%d] selector %u (scalars %u in [0x%llx 0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", procname, proc_selfpid(), selector, args->scalarInputCount,
		    args->scalarInputCount > 0 ? in[0] : 0, args->scalarInputCount > 1 ? in[1] : 0,
		    args->scalarInputCount > 2 ? in[2] : 0, args->scalarInputCount > 3 ? in[3] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}

	if (fOwner->fColorPCC || fOwner->fColorBuffer != NULL) {
		switch (selector) {
		case kFBMethodSetColorRemapMode:
		case kFBMethodGetColorRemapMode:
		case kFBMethodSetMatrix:
		case kFBMethodGetMatrix:
		case kFBMethodSwapSetColorMatrix: {
			IOLockLock(fOwner->fLock);
			IOReturn result = fOwner->colorCall(selector, args);
			IOLockUnlock(fOwner->fLock);
			return result;
		}
		default:
			break;
		}
	}

	switch (selector) {
	case kFBMethodGetDisplaySize:                   /* out: width, height */
		if (args->scalarOutputCount < 2) {
			return kIOReturnBadArgument;
		}
		out[0] = fOwner->fWidth;
		out[1] = fOwner->fHeight;
		args->scalarOutputCount = 2;
		return kIOReturnSuccess;

	case kFBMethodGetID:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetDotPitch:                      /* out: pixels per inch */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = kFBDotsPerInch * fOwner->fWidth / kFBDefaultWidth;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodGetLayerDefaultSurface:           /* in: size wanted (or 0, 0); out: a send right for the surface */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		s = fOwner->defaultSurface();
		if (s == NULL) {
			return kIOReturnNoMemory;
		}
		out[0] = MiniIOSurfaceMakeSendRight(fTask, s);
		args->scalarOutputCount = 1;
		return out[0] != 0 ? kIOReturnSuccess : kIOReturnNoMemory;

	case kFBMethodSwapBegin:                        /* out: the number of the new swap */
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = OSIncrementAtomic(&fOwner->fSwapID) + 1;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kFBMethodSwapEnd:
		if (args->structureInput == NULL || args->structureInputSize < SWAP_SIZE) {
			IOLog("MiniIOMobileFramebuffer: swap request of %u bytes, expected %u\n", args->structureInputSize, SWAP_SIZE);
			return kIOReturnBadArgument;
		}
		return fOwner->present((const uint8_t *) args->structureInput);

	case kFBMethodSwapWait:                         /* a swap is on the screen as soon as it is made */
		if (gTouchLat) {
			hakios_tl("tl: w %llu %#llx %#llx at %llu\n", args->scalarInputCount > 0 ? in[0] : 0,
			    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, micros(mach_absolute_time()));
		}
		return args->scalarInputCount > 0 && fOwner->swapPending((uint32_t)in[0]) ? kIOReturnBusy : kIOReturnSuccess;
	case kFBMethodSwapSignal:
		return kIOReturnSuccess;
	case kFBMethodRequestPowerChange: {     /* in: the state wanted (0: off) */
		uint64_t state = args->scalarInputCount > 0 ? in[0] : ~0ULL;
		int error = -1;
		char procname[32] = "?";

		proc_selfname(procname, sizeof(procname));

		uint32_t panelSleep = gFBSleep, explicitSleep;
		if (!PE_parse_boot_argn("fb_sleep", &explicitSleep, sizeof(explicitSleep))) {
			PE_parse_boot_argn("panel_sleep", &panelSleep, sizeof(panelSleep));
		}
		const bool coordinated = gScreenPower == 1 && hakios_soc_is("sm8250") &&
		    hakios_screen_power != NULL && hakios_munch_panel_power_coordinated != NULL;
		if (state != ~0ULL) {
			IOLockLock(fOwner->fLock);
			error = fOwner->backlightDisplayPower(state != 0, panelSleep != 0, coordinated);
			if (coordinated && hakios_input_screen != NULL) {
				hakios_input_screen(!__atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE));
			}
			IOLockUnlock(fOwner->fLock);
			if (!coordinated && hakios_input_screen != NULL) {
				hakios_input_screen(state != 0);
			}
		}
		IOLog("MiniIOMobileFramebuffer: %s[%d] asks for power state %llu: the panel %s\n", procname, proc_selfpid(), state,
		    error == 0 ? (state != 0 ? "woken" : "put to sleep") : error < 0 ? "left as it is (no panel driver, or fb_sleep=0)" :
		    "transition failed");
		return coordinated && error > 0 ? kIOReturnIOError : kIOReturnSuccess;
	}

	case kFBMethodSwapCancel:
	case kFBMethodSwapCancelAll:
		return kIOReturnSuccess;

	case kFBMethodChangeFrameInfo: {
		IOMobileFramebufferUserClient * old = NULL;

		if (args->scalarInputCount < 2 || in[0] != kFBNotifyFrameInfo || gVSyncClientLock == NULL) {
			return kIOReturnSuccess;
		}
		IOLockLock(fLock);
		if (!fClosed) {
			fFrameInfoMask = (uint32_t)in[1] & ((1u << kFrameInfoTagCount) - 1);
			IOLockLock(gVSyncClientLock);
			if (fFrameInfoMask != 0 && gFrameInfoClient != this) {
				old = gFrameInfoClient;
				retain();
				gFrameInfoClient = this;
			} else if (fFrameInfoMask == 0 && gFrameInfoClient == this) {
				old = this;
				gFrameInfoClient = NULL;
			}
			IOLockUnlock(gVSyncClientLock);
		}
		IOLockUnlock(fLock);
		OSSafeReleaseNULL(old);
		return kIOReturnSuccess;
	}

	case kFBMethodNotifications:                    /* in: callback (0 = off), its argument, type, 0 */
		if (args->scalarInputCount < 3 || in[2] >= kFBNotifyTypes) {
			return kIOReturnBadArgument;
		}
		IOLockLock(fLock);
		fCallbacks[in[2]] = in[0];
		fRefcons[in[2]] = in[1];
		if (in[2] == kFBNotifyVSync) {
			startVSync();
		}
		IOLockUnlock(fLock);
		return kIOReturnSuccess;

	case kFBMethodSupportedFrameInfo:
		if (args->scalarOutputCount >= 1) {
			out[0] = gVSyncClientLock != NULL ? kFrameInfoTagCount : 0;
			args->scalarOutputCount = 1;
		}
		if (args->structureOutput != NULL) {
			uint64_t index = args->scalarInputCount != 0 ? in[0] : 0;

			bzero(args->structureOutput, args->structureOutputSize);
			if (index < kFrameInfoTagCount && gVSyncClientLock != NULL) {
				strlcpy((char *)args->structureOutput, kFrameInfoTags[index], args->structureOutputSize);
			}
		}
		return kIOReturnSuccess;

	case kFBMethodGetBlock:                         /* in: which block; out: its bytes */
		if (args->structureOutput == NULL) {
			return kIOReturnBadArgument;
		}
		bzero(args->structureOutput, args->structureOutputSize);
		if (args->scalarInputCount >= 1 && in[0] == 0x40 && args->structureOutputSize >= 12) {
			/* the current mode: its colour and timing identifiers */
			uint32_t ids[2] = { kFBColorID, kFBTimingID };

			memcpy((uint8_t *) args->structureOutput + 4, ids, sizeof(ids));
		}
		return kIOReturnSuccess;

	case kFBMethodGetCurrentAbsoluteTime:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = mach_absolute_time();
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 128 && !(gFBLogged[selector / 64] & (1ULL << (selector % 64)))) {
		gFBLogged[selector / 64] |= 1ULL << (selector % 64);
		IOLog("MiniIOMobileFramebuffer: selector %u not implemented (scalars %u in [0x%llx 0x%llx 0x%llx], %u out; "
		    "structure %u in, %u out)\n", selector, args->scalarInputCount, args->scalarInputCount > 0 ? in[0] : 0,
		    args->scalarInputCount > 1 ? in[1] : 0, args->scalarInputCount > 2 ? in[2] : 0, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize);
	}
	/* a request that only sets something is accepted; one that wants an answer gets zeros */
	if (args->scalarOutputCount != 0) {
		bzero(out, args->scalarOutputCount * sizeof(out[0]));
	}
	if (args->structureOutput != NULL && args->structureOutputSize != 0) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	return kIOReturnSuccess;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * IOMobileFramebuffer.framework counts the displays it should wait for by looking for
 * children of /arm-io in the device tree whose device_type is "display-subsystem".
 */
static void
publishDisplayNode(void)
{
	IORegistryEntry * armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	IORegistryEntry * node;
	OSDictionary * props;
	OSData * data;

	if (armio == NULL) {
		IOLog("MiniIOMobileFramebuffer: no /arm-io in the device tree\n");
		return;
	}
	node = OSTypeAlloc(IORegistryEntry);
	props = OSDictionary::withCapacity(4);
	if (node != NULL && props != NULL) {
		data = OSData::withBytes("display-subsystem", sizeof("display-subsystem"));
		props->setObject("device_type", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("redwood,framebuffer", sizeof("redwood,framebuffer"));
		props->setObject("compatible", data);
		OSSafeReleaseNULL(data);
		data = OSData::withBytes("disp0", sizeof("disp0"));
		props->setObject("name", data);
		OSSafeReleaseNULL(data);
		if (node->init(props)) {
			node->setName("disp0");
			node->attachToParent(armio, gIODTPlane);
		}
	}
	OSSafeReleaseNULL(props);
	OSSafeReleaseNULL(node);
	armio->release();
}

/*
 * The graphics accelerator. There is none, but CoreAnimation waits half a minute for a
 * service of this class to appear before it looks for a GPU at all (once per process). An
 * accelerator without the properties that name its Metal and OpenGL ES drivers is passed
 * over by both, which leaves CoreAnimation with its software renderer, as before.
 *
 * (2026-12-13, ported from xiongnemo/hakios-alioth 678f84d) Boot-arg metal_plugin=1 (off by default): the accelerator
 * names the port's Metal plug-in, so that Apple's own Metal finds the port's driver by itself
 * (MTLCreateSystemDefaultDevice -> MTLRegisterDevices -> getMetalPluginClassForService, 20F66): MetalPluginName
 * "AliothMetal" is /System/Library/Extensions/AliothMetal.bundle (a link to /redwood/lib/AliothMetal.bundle),
 * MetalPluginClassName "AliothMetalPlugin" its class, which decides in each process whether it is given the device
 * (userland src/alioth_metal_plugin.m). Both are strings -- Metal drops anything else -- and set before
 * registerService(): a process asks once, at its first call, and keeps the answer. Never the OpenGL ES keys, and only
 * this one service names a plug-in (two devices would abort MTLCreateSystemDefaultDevice). munch: metal_driver=hakios
 * (HakiosMetal) wins when both are asked for.
 * backboardd is never told: a read of either name by backboardd finds nothing (copyProperty below -- every read of one
 * property from user space comes through it), so its CoreAnimation finds no Metal device and composites with OpenGL
 * ES, as before. A read of the whole table (ioreg) still shows the names; Metal does not read it that way.
 * Nor SpringBoard, unless the boot-arg metal_procs= names it.
 */
static TUNABLE(uint32_t, gMetalPlugin, "metal_plugin", 0);
static bool gMetalPluginSpringBoard;    /* metal_procs= names SpringBoard: its reads are answered (publishAccelerator) */
static bool gMetalPluginNamed;          /* this boot's accelerator names AliothMetal (not HakiosMetal) */

#define kAliothMetalPluginName          "AliothMetal"
#define kAliothMetalPluginClassName     "AliothMetalPlugin"

class IOAcceleratorES : public IOService
{
	OSDeclareDefaultStructors(IOAcceleratorES);

public:
	using IOService::copyProperty;
	virtual OSPtr<OSObject> copyProperty(const char * aKey) const APPLE_KEXT_OVERRIDE;
	virtual OSPtr<OSObject> copyProperty(const OSString * aKey) const APPLE_KEXT_OVERRIDE;
	virtual OSPtr<OSObject> copyProperty(const OSSymbol * aKey) const APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

/* whether `key` is one of the plug-in's two names and the process asking is backboardd (or SpringBoard, not named) */
static bool
acceleratorHidesKey(const char * key)
{
	char procname[32] = "";

	if (!gMetalPluginNamed || key == NULL ||
	    (strcmp(key, "MetalPluginName") != 0 && strcmp(key, "MetalPluginClassName") != 0)) {
		return false;
	}
	proc_selfname(procname, sizeof(procname));
	return strcmp(procname, "backboardd") == 0 || (strcmp(procname, "SpringBoard") == 0 && !gMetalPluginSpringBoard);
}

/* whether `name` is one of the comma-separated entries of `list` */
static bool
acceleratorNameListed(const char * list, const char * name)
{
	size_t n = strlen(name);
	const char * p = list;

	while (*p != '\0') {
		size_t len = 0;

		while (p[len] != '\0' && p[len] != ',') {
			len++;
		}
		if (len == n && strncmp(p, name, n) == 0) {
			return true;
		}
		p += len;
		if (*p == ',') {
			p++;
		}
	}
	return false;
}

OSPtr<OSObject>
IOAcceleratorES::copyProperty(const char * aKey) const
{
	if (acceleratorHidesKey(aKey)) {
		return nullptr;
	}
	return IOService::copyProperty(aKey);
}

OSPtr<OSObject>
IOAcceleratorES::copyProperty(const OSString * aKey) const
{
	if (aKey != NULL && acceleratorHidesKey(aKey->getCStringNoCopy())) {
		return nullptr;
	}
	return IOService::copyProperty(aKey);
}

OSPtr<OSObject>
IOAcceleratorES::copyProperty(const OSSymbol * aKey) const
{
	if (aKey != NULL && acceleratorHidesKey(aKey->getCStringNoCopy())) {
		return nullptr;
	}
	return IOService::copyProperty(aKey);
}

static void
publishAccelerator(IOService * provider)
{
	IOAcceleratorES * accelerator = OSTypeAlloc(IOAcceleratorES);

	if (accelerator != NULL && accelerator->init() && accelerator->attach(provider)) {
		uint32_t metal = 0;
		char driver[32] = "";
		bool selected = PE_parse_boot_arg_str("metal_driver", driver, sizeof(driver));

		accelerator->setName("sgx");
		/*
		 * Alioth registers a device in each eligible app. Publish the accelerator bundle
		 * for an explicit metal_driver=hakios selection.
		 */
		if (selected && strcmp(driver, "hakios") == 0 &&
		    PE_parse_boot_argn("metal", &metal, sizeof(metal)) && metal != 0) {
			accelerator->setProperty("MetalPluginName", "HakiosMetal");
			accelerator->setProperty("MetalPluginClassName", "HakiosMetalDevice");
			IOLog("MiniIOMobileFramebuffer: metal=%u: the accelerator names HakiosMetal as its Metal plug-in\n", metal);
		} else if (gMetalPlugin == 1) {
			char procs[256] = "";

			if (PE_parse_boot_argn("metal_procs", procs, sizeof(procs))) {
				gMetalPluginSpringBoard = acceleratorNameListed(procs, "SpringBoard");
			}
			accelerator->setProperty("MetalPluginName", kAliothMetalPluginName);
			accelerator->setProperty("MetalPluginClassName", kAliothMetalPluginClassName);
			gMetalPluginNamed = true;
			IOLog("MiniIOMobileFramebuffer: metal_plugin=1: the accelerator names the Metal plug-in %s (class %s), "
			    "not to backboardd%s\n", kAliothMetalPluginName, kAliothMetalPluginClassName,
			    gMetalPluginSpringBoard ? "" : " nor SpringBoard");
		}
		accelerator->registerService();
	}
	OSSafeReleaseNULL(accelerator);
}

/*
 * alioth: the panel's brightness for iOS. CoreBrightness (in backboardd) looks for a service that
 * conforms to AppleARMBacklight and has "backlight-control"; without "new-backlight-architecture" it
 * takes the legacy path and sets "brightness" (a device level within IODisplayParameters' min..max) and
 * "FadePeriod" (seconds, 16.16) through IORegistryEntrySetCFProperties -- as the OnePlus 10 Pro port
 * found and does (iOSPlus10, patch 0250, NegroniBacklight.cpp; its notes: never block in setProperties,
 * and never publish "digital-dimming-min-nits", which turns on per-frame dimming). The level is the
 * Munch panel's DBV, 1..0x7ff by DCS 0x51. The panel driver queues DBV writes and enables its
 * 11-bit range (B7 4F). The framebuffer's RequestPowerChange uses the Munch panel's sleep/wake calls.
 * Boot args: fb_backlight=1, panel_level=N (the panel's starting DBV, 300 by default),
 * panel_bl_curve=1 (iOS's level to the panel as it is, not squared).
 */
extern "C" uint32_t hakios_bl_auto_pct;
extern "C" uint32_t hakios_bl_auto_target, hakios_bl_auto_given;
extern "C" uint32_t hakios_bl_dim_ms;
extern "C" uint32_t hakios_bl_panel_dim;

#define ALIOTH_BL_MAX           0x7ff
#define ALIOTH_BL_INIT          300
/*
 * (11-19) a fade's step: a frame at 120 Hz (33 until 11-18: a fast brightening went up in jumps of a few DBV). The
 * panel is written only when the DBV changes (apply()), so a slow ramp costs no more DSI commands than before.
 */
#define ALIOTH_BL_STEP_MS       8
#define ALIOTH_BL_NITS_MAX      500             /* (nominal light at DBV 0x7ff, outside high-brightness mode) */
#define ALIOTH_BL_NITS_MIN      2               /* (its dimmest step, about; CoreBrightness's lMinPanel / lMinProduct) */
/*
 * (11-19) 5000 until 11-18, which squeezed CoreBrightness's slow ramps: it dims over 6-39 s ("2.0 nits over 38.9 s")
 * and brightens over 2.5-4 s, logs of 10-31 .. 11-01. A minute now: its own times.
 */
#define ALIOTH_BL_FADE_MAX_MS   60000

class AppleARMBacklight : public IOService
{
	OSDeclareDefaultStructors(AppleARMBacklight);

	IOWorkLoop *            fWL;
	IOTimerEventSource *    fTimer;
	IOSimpleLock *          fState;         /* the requests below */
	uint32_t                fTarget;        /* iOS's level (published) */
	uint32_t                fTargetDbv, fFadeFromDbv, fLastLitDbv; /* (11-19) the panel's: a fade runs in these */
	uint64_t                fFadeStart, fFadePeriod;
	bool                    fDisplayOn, fPowerEdge;
	uint32_t                fLogged;
	/* the work loop's */
	bool                    fKnown;
	uint32_t                fLevel, fChanges, fWrites;
	uint64_t                fLastLog;

	static void timerFired(OSObject * owner, IOTimerEventSource * sender);
	void step(void);
	void apply(uint32_t level, bool final);
	void publish(uint32_t level);
	uint32_t dbvOf(uint32_t level);

public:
	bool                    fCurve;

	bool startBacklight(uint32_t initial);
	IOReturn setProperties(OSObject * properties) APPLE_KEXT_OVERRIDE;
	void displayPower(bool on);
};

OSDefineMetaClassAndStructors(AppleARMBacklight, IOService);

static AppleARMBacklight * gBacklight;
static int64_t gLastAutoNits;                           /* (11-18) hakios_bl_auto_reapply()'s: 16.16 nits, 0 none */

/*
 * iOS's level to the panel's DBV: squared (boot-arg panel_bl_curve=1: as it is). The data volume is new at every
 * boot, so iOS starts at its default, half way (1055): linear that was too bright in a dark room; squared it is a
 * quarter of the panel's light, and the slider's lower half has finer steps. Never 0 (the display is on: never dark).
 */
uint32_t
AppleARMBacklight::dbvOf(uint32_t level)
{
	uint32_t dbv = fCurve ? (uint32_t) ((uint64_t) level * level / ALIOTH_BL_MAX) : level;

	return dbv == 0 ? 1 : MIN(dbv, (uint32_t) ALIOTH_BL_MAX);
}

/* log2 of x (1 .. 2^20), 16.16 */
static uint32_t
bl_log2(uint32_t x)
{
	uint32_t msb = 31 - (uint32_t) __builtin_clz(x), r = msb << 16;
	uint64_t y = ((uint64_t) x << 30) >> msb;       /* x / 2^msb in 2.30: [1, 2) */

	for (uint32_t bit = 1u << 15; bit != 0; bit >>= 1) {
		y = (y * y) >> 30;
		if (y >= 2ULL << 30) {
			y >>= 1;
			r |= bit;
		}
	}
	return r;
}

/*
 * (11-19, the owner: "can the auto-brightness change more smoothly?") A fade's DBV at t of period, in even steps of
 * the light's logarithm -- the eye's terms: every step the same share brighter or darker. Until 11-18 a fade ran in
 * even steps of iOS's level (the DBV's square root): in a dark room the first steps of a brightening were +11% of
 * the light each at 30 a second, the top of a ramp crept. The DBV nearest to the even point.
 */
static uint32_t
bl_fade(uint32_t from, uint32_t to, uint64_t t, uint64_t period)
{
	from = from < 1 ? 1 : MIN(from, (uint32_t) ALIOTH_BL_MAX);
	to = to < 1 ? 1 : MIN(to, (uint32_t) ALIOTH_BL_MAX);
	if (period == 0 || t >= period || from == to) {
		return to;
	}
	int64_t lf = bl_log2(from), lt = bl_log2(to);
	/* (|lt - lf| < 2^20, t < a minute of ticks < 2^31: the product fits) */
	int64_t want = lf + (lt - lf) * (int64_t) t / (int64_t) period;
	uint32_t lo = MIN(from, to), hi = MAX(from, to), top = hi;

	while (lo < hi) {                       /* the largest DBV whose log2 is at most want */
		uint32_t mid = (lo + hi + 1) / 2;

		if ((int64_t) bl_log2(mid) <= want) {
			lo = mid;
		} else {
			hi = mid - 1;
		}
	}
	if (lo < top && (int64_t) bl_log2(lo + 1) - want < want - (int64_t) bl_log2(lo)) {
		lo++;
	}
	return lo;
}

void
AppleARMBacklight::publish(uint32_t level)
{
	OSDictionary * b = OSDictionary::withCapacity(3), * p = OSDictionary::withCapacity(1);

	if (b != NULL && p != NULL) {
		OSNumber * n;

		/* (min 0: with 1 there, CoreBrightness sent nothing but "brightness -1") */
		n = OSNumber::withNumber(0ULL, 32); b->setObject("min", n); OSSafeReleaseNULL(n);
		n = OSNumber::withNumber(ALIOTH_BL_MAX, 32); b->setObject("max", n); OSSafeReleaseNULL(n);
		n = OSNumber::withNumber(level, 32); b->setObject("value", n); OSSafeReleaseNULL(n);
		p->setObject("brightness", b);
		setProperty("IODisplayParameters", p);
	}
	OSSafeReleaseNULL(b);
	OSSafeReleaseNULL(p);
}

bool
AppleARMBacklight::startBacklight(uint32_t initial)
{
	fState = IOSimpleLockAlloc();
	fWL = IOWorkLoop::workLoop();
	fTimer = IOTimerEventSource::timerEventSource(this, &AppleARMBacklight::timerFired);
	if (fState == NULL || fWL == NULL || fTimer == NULL || fWL->addEventSource(fTimer) != kIOReturnSuccess) {
		return false;
	}
	fDisplayOn = true;
	fTarget = initial;
	if (fCurve) {
		uint32_t squared = initial * ALIOTH_BL_MAX;

		fTarget = root_of(squared);
		if (fTarget * fTarget < squared) {
			fTarget++;
		}
	}
	fTargetDbv = fLastLitDbv = fFadeFromDbv = initial;
	setProperty("backlight-control", true);
	/*
	 * The legacy path: CoreBrightness sends the slider's level ("brightness"). Its auto-brightness ramps, in nits,
	 * end in its own model there (every step "brightness 0.5", 2026-10-30): backboardd hands them to us itself, as
	 * "brightness-nits" (src/inject.c, ramp_to()). Boot-arg panel_bl_nits=1 publishes "new-backlight-architecture"
	 * instead, on which CoreBrightness would send nits for everything -- but then it waits for display hardware this
	 * phone has not ("Modules not ready") and the screen stopped drawing at the home screen (2026-10-30).
	 */
	uint32_t nits_path = 0;
	PE_parse_boot_argn("panel_bl_nits", &nits_path, sizeof(nits_path));
	/* (11-18) the auto-brightness in dim light, % of Apple's target (munch_dsi.c, kern.hakios.bl_auto_pct) */
	uint32_t auto_pct = 0;
	if (PE_parse_boot_argn("bl_auto_pct", &auto_pct, sizeof(auto_pct)) && auto_pct >= 10 && auto_pct <= 100) {
		hakios_bl_auto_pct = auto_pct;
		hakios_tl("backlight: auto-brightness at %u%% of Apple's target in dim light (bl_auto_pct)\n", auto_pct);
	}
	/* (11-19) the longest a dimming fade takes, ms (munch_dsi.c, kern.hakios.bl_dim_ms) */
	uint32_t dim_ms = 0;
	if (PE_parse_boot_argn("bl_dim_ms", &dim_ms, sizeof(dim_ms)) && dim_ms <= ALIOTH_BL_FADE_MAX_MS) {
		hakios_bl_dim_ms = dim_ms;
	}
	/* (11-20) the panel's own smoothing of brightness changes (munch_dsi.c, kern.hakios.bl_panel_dim) */
	uint32_t panel_dim = 0;
	if (PE_parse_boot_argn("bl_panel_dim", &panel_dim, sizeof(panel_dim))) {
		hakios_bl_panel_dim = panel_dim != 0;
	}
	if (nits_path) {
		setProperty("new-backlight-architecture", true);
	}
	publish(fTarget);
	/*
	 * What the panel gives in nits, for CoreBrightness (_DisplayCreateWithID reads this dictionary off the
	 * backlight, as floats): without it the panel's light is taken to be 0, 0.5 and 1 nit at the slider's bottom,
	 * middle and top, hardwareAccessibleMaxNits is 1, and every auto-brightness target came out 1 nit whatever the
	 * light -- under a torch at 4000 lux as in the dark (2026-10-30). The slider's level goes to the panel squared
	 * (step() below), and the DBV is about linear in light: 500 nits at the top, a quarter of that half way, the
	 * dimmest step about 2. The currents are only for CoreBrightness's power estimate (nits = mA x the factor).
	 */
	OSDictionary * cal = OSDictionary::withCapacity(10);
	if (cal != NULL) {
		static const struct { const char * key; uint32_t value; } values[] = {
			{ "lMaxPanel", ALIOTH_BL_NITS_MAX }, { "lMidPanel", ALIOTH_BL_NITS_MAX / 4 }, { "lMinPanel", ALIOTH_BL_NITS_MIN },
			{ "lMaxProduct", ALIOTH_BL_NITS_MAX }, { "lMidProduct", ALIOTH_BL_NITS_MAX / 4 },
			{ "lMinProduct", ALIOTH_BL_NITS_MIN },
			{ "current-for-max-backlight", 20 }, { "current-for-mid-backlight", 5 },
			{ "hardware-max-current-limit", 25 }, { "milliAmps2NitsScaleFactor", ALIOTH_BL_NITS_MAX / 20 },
		};
		/* (in 16.16: it divides what it reads by 65536 -- 500 plain was 0.0076 nits) */
		for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
			OSNumber * n = OSNumber::withNumber((unsigned long long) values[i].value << 16, 32);
			cal->setObject(values[i].key, n);
			OSSafeReleaseNULL(n);
		}
		setProperty("backlight-calibration-parameters", cal);
		OSSafeReleaseNULL(cal);
	}
	registerService();
	hakios_tl("backlight: AppleARMBacklight up: the panel's DBV 1..%u by DCS 0x51; %u to start with (panel DBV)\n", ALIOTH_BL_MAX,
	    initial);
	/*
	 * Set now: CoreBrightness asks for no level of its own until the slider is moved ("brightness -1"), and
	 * the UEFI leaves the panel bright -- too bright in a dark room.
	 */
	fTimer->setTimeoutUS(1);
	return true;
}

/* (the work loop) final: the end of a fade */
void
AppleARMBacklight::apply(uint32_t level, bool final)
{
	/* A queued step can fail in the panel worker. Let it check every final target. */
	if (!final && fKnown && level == fLevel) {
		return;
	}
	/* Munch blanks with the panel's power sequence. The next lit step must be queued again. */
	if (level == 0) {
		fKnown = false;
		return;
	}
	bool queued = hakios_munch_panel_queue_brightness(level, 0);
	uint64_t now = mach_absolute_time(), second;

	fChanges++;
	nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
	if (!queued || !fKnown || fWrites++ < 8 || (final && now - fLastLog >= second / 4) || now - fLastLog >= second) {
		hakios_tl("backlight: queue panel DBV %u%s (%u requests since the last line)\n", level, queued ? "" : " FAILED", fChanges);
		fLastLog = now;
		fChanges = 0;
	}
	if (queued) {
		fKnown = true;
		fLevel = level;
	}
}

void
AppleARMBacklight::step(void)
{
	uint64_t now = mach_absolute_time();
	IOInterruptState is = IOSimpleLockLockDisableInterrupt(fState);
	bool on = fDisplayOn, edge = fPowerEdge;
	uint32_t to = fTargetDbv, from = fFadeFromDbv, lit = fLastLitDbv;
	uint64_t t = now - fFadeStart, period = fFadePeriod;

	fPowerEdge = false;
	IOSimpleLockUnlockEnableInterrupt(fState, is);

	if (!on) {
		if (edge) {
			apply(0, true);
			hakios_tl("backlight: the display off: suspend DBV updates\n");
		}
		return;
	}
	uint32_t level = to;                    /* (the panel's DBV, dbvOf() above) */
	bool more = false;

	if (period != 0 && t < period) {
		level = bl_fade(from, to, t, period);
		more = true;
	}
	if (edge) {
		level = to != 0 ? to : lit;     /* the level from before the display went off, until iOS sets one */
		more = false;
		hakios_tl("backlight: the display on: panel DBV %u\n", level);
	}
	level = level == 0 ? 1 : level;         /* (the display is on: never dark) */
	apply(level, !more);
	if (more) {
		fTimer->setTimeoutMS(ALIOTH_BL_STEP_MS);
	}
}

void
AppleARMBacklight::timerFired(OSObject * owner, IOTimerEventSource * sender)
{
	(void) sender;
	((AppleARMBacklight *) owner)->step();
}

IOReturn
AppleARMBacklight::setProperties(OSObject * properties)
{
	OSDictionary * d = OSDynamicCast(OSDictionary, properties);

	if (d == NULL) {
		return kIOReturnBadArgument;
	}
	OSNumber * b = OSDynamicCast(OSNumber, d->getObject("brightness"));
	OSNumber * f = OSDynamicCast(OSNumber, d->getObject("FadePeriod"));
	OSNumber * nits = OSDynamicCast(OSNumber, d->getObject("brightness-nits"));

	if (fLogged < 24) {
		char name[32];

		fLogged++;
		proc_selfname(name, sizeof(name));
		hakios_tl("backlight: %s sets %u keys: brightness %d FadePeriod %#x brightness-nits %#x\n", name, d->getCount(),
		    b ? (int) b->unsigned32BitValue() : -1, f ? f->unsigned32BitValue() : 0, nits ? nits->unsigned32BitValue() : 0);
	}
	uint32_t to, to_dbv;                    /* iOS's level, the panel's DBV */
	int64_t asked_nits = nits != NULL ? (int32_t) nits->unsigned32BitValue() : 0;

	/* (11-18) for hakios_bl_auto_reapply(): the last auto-brightness target, or 0 once the slider set a level */
	if (asked_nits > 0) {
		gLastAutoNits = asked_nits;
	} else if (b != NULL && (int32_t) b->unsigned32BitValue() >= 0) {
		gLastAutoNits = 0;
	}
	if (asked_nits > 0) {
		/*
		 * (11-18) Apple's target dimmed between the ends by kern.hakios.bl_auto_pct (munch_dsi.c): with d = t - min
		 * and span = max - min, min + d * (p + (1 - p) * d / span) -- the bottom (min, the panel's dimmest that
		 * CoreBrightness is told of) and the top (max) stay Apple's own, the owner said (11-18); just above the
		 * bottom p of the rise, less dimming as the light goes up. At or below min: as asked. (11-18 first form
		 * t * (p + (1 - p) * t / max) kept only the top: a dark room got p of Apple's dimmest.)
		 */
		uint32_t pct = hakios_bl_auto_pct;

		hakios_bl_auto_target = (uint32_t) MIN(((uint64_t) asked_nits * 100) >> 16, (uint64_t) UINT32_MAX);
		if (pct < 100) {
			uint64_t max = (uint64_t) ALIOTH_BL_NITS_MAX << 16, min = (uint64_t) ALIOTH_BL_NITS_MIN << 16;
			uint64_t t = MIN((uint64_t) asked_nits, max);
			int64_t was = asked_nits;

			if (t > min) {
				uint64_t d = t - min, span = max - min;

				/* (16.16: d < 2^25, pct * span < 2^32 -- the product fits) */
				asked_nits = (int64_t) (min + d * (pct * span + (100 - pct) * d) / (100 * span));
			} else {
				asked_nits = (int64_t) t;
			}
			if (fLogged < 24) {
				fLogged++;
				hakios_tl("backlight: Apple's target %lld.%02lld nits -> %lld.%02lld (bl_auto_pct %u)\n", was >> 16,
				    ((was & 0xffff) * 100) >> 16, asked_nits >> 16, ((asked_nits & 0xffff) * 100) >> 16, pct);
			}
		}
		hakios_bl_auto_given = (uint32_t) MIN(((uint64_t) asked_nits * 100) >> 16, (uint64_t) UINT32_MAX);
		/*
		 * nits in 16.16 (CoreBrightness's _SetBLDriverNitsValue): the DBV is about linear in light, the panel's
		 * 500 at the top (the calibration above); the panel is given that DBV (11-19: as it is, not by way of
		 * iOS's level), and iOS's level, published, is its root where the levels are squared (dbvOf())
		 */
		uint64_t dbv = MIN((uint64_t) asked_nits * ALIOTH_BL_MAX / ((uint64_t) ALIOTH_BL_NITS_MAX << 16), (uint64_t) ALIOTH_BL_MAX);
		uint64_t root = 0;

		to_dbv = dbv == 0 ? 1 : (uint32_t) dbv;
		if (fCurve) {
			for (uint64_t bit = 1ULL << 22; bit != 0; bit >>= 1) {
				if ((root + bit) * (root + bit) <= dbv * ALIOTH_BL_MAX) {
					root += bit;
				}
			}
			dbv = root;
		}
		to = dbv == 0 ? 1 : (uint32_t) MIN(dbv, (uint64_t) ALIOTH_BL_MAX);
	} else if (b != NULL) {
		int32_t v = (int32_t) b->unsigned32BitValue();

		if (v < 0) {
			return kIOReturnSuccess;        /* ("brightness -1": no level asked for) */
		}
		/* (the slider's bottom is the dimmest light, not none: 0 is for the display going off) */
		to = v < 1 ? 1 : MIN((uint32_t) v, (uint32_t) ALIOTH_BL_MAX);
		to_dbv = dbvOf(to);
	} else {
		return kIOReturnSuccess;
	}
	uint64_t ms = f != NULL ? ((uint64_t) f->unsigned32BitValue() * 1000) >> 16 : 0, period, now = mach_absolute_time();
	uint32_t dim_ms = hakios_bl_dim_ms;

	ms = MIN(ms, (uint64_t) ALIOTH_BL_FADE_MAX_MS);
	IOInterruptState is = IOSimpleLockLockDisableInterrupt(fState);
	uint32_t cur = fTargetDbv;

	if (fFadePeriod != 0 && now - fFadeStart < fFadePeriod) {
		/* (a fade under way: the new one starts where the panel is now; bl_fade is about 200 multiplications) */
		cur = bl_fade(fFadeFromDbv, fTargetDbv, now - fFadeStart, fFadePeriod);
	}
	/* (11-19) a fade that dims: at most kern.hakios.bl_dim_ms (munch_dsi.c says why); brightening as asked */
	if (to_dbv < cur && dim_ms != 0) {
		ms = MIN(ms, (uint64_t) dim_ms);
	}
	nanoseconds_to_absolutetime(ms * NSEC_PER_MSEC, &period);
	fFadeFromDbv = cur;
	fTarget = to;
	fTargetDbv = to_dbv;
	fFadeStart = now;
	fFadePeriod = period;
	if (to != 0 && fDisplayOn) {
		fLastLitDbv = to_dbv;
	}
	IOSimpleLockUnlockEnableInterrupt(fState, is);
	publish(to);
	fTimer->setTimeoutUS(1);
	return kIOReturnSuccess;
}

/*
 * (11-18) bl_auto_pct changed (munch_dsi.c's sysctl): CoreBrightness's last target again, through the same road, so a
 * new share shows at once rather than at the next ramp -- which, in a room whose light does not change, may not come
 * for minutes, and tuning by eye needs the answer now. Only when the panel's level last came from that road: after
 * the slider ("brightness"), the slider's level stays. A one-second fade.
 */
extern "C" void
hakios_bl_auto_reapply(void)
{
	AppleARMBacklight * bl = gBacklight;
	int64_t nits = gLastAutoNits;

	if (bl == NULL || nits <= 0) {
		return;
	}
	OSDictionary * d = OSDictionary::withCapacity(2);
	OSNumber * n = OSNumber::withNumber((unsigned long long) (uint32_t) nits, 32);
	OSNumber * f = OSNumber::withNumber((unsigned long long) (1u << 16), 32);

	if (d != NULL && n != NULL && f != NULL) {
		d->setObject("brightness-nits", n);
		d->setObject("FadePeriod", f);
		bl->setProperties(d);
	}
	OSSafeReleaseNULL(n);
	OSSafeReleaseNULL(f);
	OSSafeReleaseNULL(d);
}

void
AppleARMBacklight::displayPower(bool on)
{
	IOInterruptState is = IOSimpleLockLockDisableInterrupt(fState);
	bool changed = fDisplayOn != on;

	if (changed) {
		fDisplayOn = on;
		fPowerEdge = true;
	}
	IOSimpleLockUnlockEnableInterrupt(fState, is);
	if (changed) {
		fTimer->setTimeoutUS(1);
	}
}

static void
publishBacklight(IOService * provider)
{
	uint32_t on = 0, initial = ALIOTH_BL_INIT, curve = 2;

	PE_parse_boot_argn("fb_backlight", &on, sizeof(on));
	PE_parse_boot_argn("panel_level", &initial, sizeof(initial));
	PE_parse_boot_argn("panel_bl_curve", &curve, sizeof(curve));
	if (!on || hakios_munch_panel_queue_brightness == NULL || gBacklight != NULL) {
		return;
	}
	AppleARMBacklight * bl = OSTypeAlloc(AppleARMBacklight);

	if (bl == NULL || !bl->init() || !bl->attach(provider)) {
		OSSafeReleaseNULL(bl);
		return;
	}
	bl->fCurve = curve != 1;
	if (!bl->startBacklight(MIN(MAX(initial, 1u), (uint32_t) ALIOTH_BL_MAX))) {
		hakios_tl("backlight: not set up\n");
		bl->detach(provider);
		bl->release();
		return;
	}
	gBacklight = bl;                /* (keeps the reference) */
}

/* With fLock held across the DDR, panel and framebuffer power edge. */
int
IOMobileFramebuffer::backlightDisplayPower(bool on, bool panelSleep, bool coordinated)
{
	bool panelAwake = !__atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE);
	int error = -1;
	static uint32_t logged;

	if (logged++ < 16) {
		hakios_tl("backlight: the framebuffer's power change: %s\n", on ? "on" : "off");
	}
	if (on && coordinated) {
		if (!hakios_screen_power(true)) {
			return EIO;
		}
		hakios_gpu_screen(true);
	}
	if (!on) {
		if (gBacklight != NULL) {
			gBacklight->displayPower(false);
		}
		power(false, !coordinated);
	}
	if (panelSleep) {
		if (coordinated) {
			error = hakios_munch_panel_power_coordinated(on, &panelAwake);
		} else if (hakios_munch_panel_power != NULL) {
			error = hakios_munch_panel_power(on);
		}
	}
	if (coordinated) {
		/* A failed edge can leave the panel blanked with the active DDR vote. */
		const bool lit = error <= 0 ? on : panelAwake;
		if (lit) {
			power(true, false);
		} else {
			if (on) {
				power(false, false);
			}
			hakios_screen_power(false);
			hakios_gpu_screen(false);
		}
	} else if ((on && error <= 0) || (!on && error > 0)) {
		power(true);
	}
	if (gBacklight != NULL && !__atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE)) {
		gBacklight->displayPower(true);
	}
	return error;
}

/*
 * A picture from inside the kernel (the GPU driver's first ones): rows of 32-bit pixels, put at
 * the top left corner of the panel as they are and cut to its size.
 */
static void
copyKernelPicture(uint8_t *base, uint32_t stride, const uint8_t *pixels, uint32_t columns, uint32_t rows, uint32_t rowBytes)
{
	for (uint32_t y = 0; y < rows; y++) {
		memcpy(base + (size_t) y * stride, pixels + (size_t) y * rowBytes, (size_t) columns * 4);
	}
}

void
IOMobileFramebuffer::kernelPicture(const uint8_t *pixels, uint32_t columns, uint32_t rows, uint32_t rowBytes)
{
	IOLockLock(fLock);
	if (!__atomic_load_n(&gDisplayDark, __ATOMIC_ACQUIRE) && latchFlip(40000)) {
		if (fBack) {
			takeGraphics();
			beginBack();
			colorBeginDraw();
			prepareBack(columns == fPanelWidth && rows == fPanelHeight);
		}
		cmdBegin();
		copyKernelPicture(fBase, fRowBytes, pixels, columns, rows, rowBytes);
		cmdRows(0, rows);
		cmdFinish();
		if (fBack) {
			drawGlass();
			colorFinishDraw();
			fBackSwapID = 0;
			issueBack(0);
			(void)latchFlip(40000);
		}
	}
	IOLockUnlock(fLock);
}

extern "C" void
MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes)
{
	uint32_t columns = width < vinfo.v_width ? width : (uint32_t) vinfo.v_width;
	uint32_t rows = height < vinfo.v_height ? height : (uint32_t) vinfo.v_height;

	if (vinfo.v_baseaddr == 0 || vinfo.v_depth != 32) {
		return;
	}
	IOMobileFramebuffer *fb = __atomic_load_n(&gBackFramebuffer, __ATOMIC_ACQUIRE);
	if (fb != NULL) {
		fb->kernelPicture(pixels, columns, rows, rowBytes);
	} else {
		copyKernelPicture((uint8_t *)vinfo.v_baseaddr, vinfo.v_rowbytes, pixels, columns, rows, rowBytes);
	}
}

void
MiniIOMobileFramebufferStart(IOService * provider)
{
	IOMobileFramebuffer * fb = OSTypeAlloc(IOMobileFramebuffer);

	if (fb == NULL || !fb->init() || !fb->attach(provider)) {
		OSSafeReleaseNULL(fb);
		return;
	}
	if (fb->start(provider)) {
		if (gHDBScreen == 1) {
			__atomic_store_n(&gCaptureFramebuffer, fb, __ATOMIC_RELEASE);
		}
		publishDisplayNode();
		publishAccelerator(provider);
		publishBacklight(fb);
	} else {
		fb->detach(provider);
	}
	fb->release();
}
