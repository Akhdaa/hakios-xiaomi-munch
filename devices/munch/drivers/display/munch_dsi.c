/*
 * Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/xnu/files/bsd/dev/alioth_dsi.c), APSL 2.0.
 * Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/xnu/files/iokit/Kernel/MiniIOMobileFramebuffer.cpp), APSL 2.0.
 *
 * DSI commands for the POCO F4's L11R 38 08 0a panel. Refresh and tear-check support adapted from
 * xiongnemo/hakios-alioth (alioth_dsi.c), using Xiaomi's munch-s-oss L11R timing data.
 * Auto-brightness and panel dimming controls are from xiongnemo/hakios-alioth.
 *
 * Brightness. The panel keeps its own level: a DCS command, "set display brightness"
 * (0x51) with two bytes, high byte first, 1 to 2047 (Android's dt, dsi-panel-l11r-38-08-0a-dsc-cmd.dtsi:
 * mi,mdss-dsi-bl-dcs-big-endian-type; its HBM commands write 51 07 FF for the top of the normal range). The boot chain has
 * left the display running, DSI0 in command mode at 0xae94000, and nobody here drives it. So one packet goes through the
 * DSI host's own command FIFO, as Android's dsi_ctrl_hw_cmn_kickoff_fifo_command() has it (techpack/display/msm/dsi/
 * dsi_ctrl_hw_cmn.c, qcom,mdss-dsi-dma-trigger = "trigger_sw"): no memory, no SMMU.
 *
 * When: between two frames. The display controller sends each frame to the panel's memory in a burst of some 8.6 ms of
 * the 16.5 of a refresh, and its interface's line count runs only during it (MiniIOMobileFramebuffer.cpp, fb_beam). A packet
 * triggered during a burst stayed behind it for good, the host stuck (status 0x7: the command engine, its DMA and the MDP's
 * stream all busy; the old tree's attempt, 2 November). Here the packet is triggered the moment a burst is seen to end,
 * with eight milliseconds before the next one; the packet itself takes microseconds.
 *
 *   panel=1    inspect the bus clocks and the DSI host registers without writing them.
 *   panel=2    ... and brightness: panel_level= (700 of 2047 if not given) once the system is up, 40 s after the start,
 *              and then sysctl kern.hakios.panel_brightness (1 to 2047)
 *   panel=3    ... and first 300, 1500, 600, 2047, four seconds each, to be seen from outside, then panel_level
 *   panel_hs=1   Send brightness writes in high-speed mode. Default is low-power mode.
 *   panel_11bit=0 Leave the panel's DBV at the boot chain's 10 bits (default 1: Xiaomi's B7 4F before the first write).
 *   fb_backlight=1 with panel>=2: AppleARMBacklight runs fades and queues panel DBV updates.
 *   panel_level defaults to 300 when fb_backlight=1.
 *   bl_dim_ms=0..60000  Set the downward fade limit in milliseconds (zero uses the requested duration).
 *   bl_panel_dim=1  Enable the panel's own dimming in the brightness worker after a wake settles.
 *
 * Auto-refresh suspension adapted from printlndarling/hakios-thyme a423d78.
 *
 *   panel_pause=1: Pause DPU tear check, auto-refresh and DSI during fb_sleep (default 0).
 *   panel_hz=0|60|90|120: Keep UEFI timing at 0, or request a low-power timing switch.
 *   panel_te120=40..66: the tear count at 120 Hz (default 64; 56 = Xiaomi's 7 ms transfer).
 *   mdp_clk=400|300|0  MDP MHz at panel_hz=120 (default 400 after an MMCX vote, 0 keeps the inherited setting).
 *   ddr_vote=0..16383  MC0 and SH0 bandwidth vote for the CPU and 400 MHz MDP paths (default 16383, 0 skips).
 *   panel_check=0  Skip the 120 Hz clock dump and TE/frame measurement (enabled by default at 120 Hz).
 *   panel_dcs=0: disable all DCS writes. panel=1 still permits the read-only probe.
 *
 * Brightness, timing switches and sleep share the FIFO and a lock. A transfer that fails to finish in 20 ms
 * disables further DCS writes until the next boot.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.version.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void loader_log_putc(char c);
extern void loader_log_line(const char *line);
extern int hakios_munch_rpmh_arc_level(const char *res, unsigned corner);
extern int hakios_munch_rpmh_bcm_vote(const char *res, unsigned vote_x, unsigned vote_y);
extern void hakios_screen_note_ddr_vote(uint32_t vote) __attribute__((weak));

SYSCTL_DECL(_kern_hakios);

static LCK_GRP_DECLARE(panel_lock_group, "munch-panel");
static LCK_MTX_DECLARE(panel_lock, &panel_lock_group);

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[300];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	return printf("%s", line);
}

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

/* the bus clocks without which the display's registers hang the bus (Android's gcc-kona.c, dispcc-kona.c) */
#define GCC_PHYS                0x00100000UL
#define GCC_SIZE                0x10000UL
#define GCC_DISP_AHB_CBCR       0xb00c
#define DISPCC_PHYS             0x0af00000UL
#define DISPCC_SIZE             0x4000UL
#define DISPCC_MDSS_AHB_CBCR    0x2080
#define DISPCC_MDSS_GDSCR       0x3000
#define DISPCC_PLL0             0x0000
#define DISPCC_PLL1             0x1000
#define DISPCC_PCLK0_RCGR       0x2098
#define DISPCC_MDP_RCGR         0x20c8
#define DISPCC_VSYNC_RCGR       0x20f8
#define DISPCC_BYTE0_RCGR       0x2110
#define RCG_CMD_UPDATE          (1u << 0)
#define CBCR_OFF                (1u << 31)
#define GDSC_POWER_ON           (1u << 31)

/* DSI0's host (dsi_ctrl_hw_cmn.c, dsi_ctrl_reg.h) */
#define DSI_PHYS                0x0ae94000UL
#define DSI_SIZE                0x400UL
#define DSI_CTRL                0x004
#define DSI_STATUS              0x008
#define DSI_FIFO_STATUS         0x00c
#define DSI_DMA_CTRL            0x03c
#define DSI_MDP_CTRL            0x040
#define DSI_DMA_CMD_LENGTH      0x04c
#define DSI_TRIG_CTRL           0x084
#define DSI_DMA_SW_TRIGGER      0x090
#define DSI_INT_CTRL            0x110
#define DSI_TPG_CTRL            0x15c
#define DSI_TPG_DMA_INIT        0x17c
#define DSI_TPG_FIFO_RESET      0x1ec
#define DSI_VERSION             0x1f4
#define DSI_CTRL_CMD_ON         ((1u << 0) | (1u << 2))
#define DMA_TRIGGER_MASK        0xfu
#define DMA_TRIGGER_SW          4u
#define DMA_CTRL_EMBEDDED       (1u << 28)
#define DMA_CTRL_LOW_POWER      (1u << 26)
#define STATUS_BUSY             7u              /* the command engine, its DMA, the MDP's stream */
#define INT_DMA_DONE            1u
#define INT_ENABLES             0xaaaaaaaau     /* the odd bits enable, the even ones are statuses, cleared by a 1 */
#define TPG_FIFO_MODE           (1u << 1 | 1u << 2 | 3u << 16)

/* DPU INTF_1 for DSI0. The boot firmware configures the tear check and auto-refresh. */
#define INTF1_PHYS              0x0ae6b800UL
#define INTF_FRAME_COUNT        0x0ac
#define INTF_LINE_COUNT         0x0b0
#define TEAR_CHECK_EN           0x284
#define TEAR_SYNC_CONFIG_VSYNC  0x288
#define TEAR_SYNC_CONFIG_HEIGHT 0x28c
#define TEAR_VSYNC_INIT_VAL     0x294
#define TEAR_INT_COUNT_VAL      0x298   /* [31:16] panel TE count */
#define TEAR_SYNC_THRESH        0x29c
#define TEAR_START_POS          0x2a0
#define TEAR_LINE_COUNT         0x2b0   /* [15:0] lines sent in the current transfer */
#define TEAR_AUTOREFRESH_CONFIG 0x2b4
#define TEAR_COUNT_MASK         0x7ffffu
#define TEAR_COUNTER_AND_PIN    ((1u << 19) | (1u << 20))

#define BRIGHTNESS_MAX          2047
#define BRIGHTNESS_PANEL_MAX    1023    /* what the panel reads of DBV (10 bits), see hakios_munch_panel_queue_brightness() */
#define BRIGHTNESS_FADE_MAX_MS  60000u
#define BRIGHTNESS_STEP_MS      8

static vm_offset_t dsi, intf, dispcc;
static uint32_t hs;                                             /* boot-arg panel_hs=1: the packet in high speed */
static bool usable;
static uint32_t panel_pause;
static bool panel_paused;
static uint32_t saved_autorefresh, saved_tear, saved_dsi_ctrl;
static uint32_t level;
static uint32_t start_level = 700;      /* boot-arg panel_level: what the panel is set to once the system is up */
static int brightness = -1;
static uint32_t requested_brightness;
/* The worker may wait for DSI under panel_lock. Submitting a target only takes this lock. */
static LCK_MTX_DECLARE(brightness_request_lock, &panel_lock_group);
static bool brightness_ramp;
static uint8_t panel_ctrl;
static uint64_t panel_dim_ready_at;

/*
 * (11-18, the owner: "the auto-brightness is still too bright in this light") How much of Apple's own auto-brightness
 * target the panel shows between its ends, in percent: AppleARMBacklight (iokit/Kernel/MiniIOMobileFramebuffer.cpp)
 * takes CoreBrightness's target t (nits) to min + d * (p + (1 - p) * d / (max - min)), d = t - min -- Apple's bottom
 * (the panel's 2 nits) and top (500) unchanged, the owner said, p of the rise just above the bottom, less dimming as
 * the light goes up. 100 = Apple's curve as it is; the owner's pick is 40 (the daily boot-args). Boot-arg
 * bl_auto_pct=N sets it at boot; sysctl kern.hakios.bl_auto_pct (10..100, writable: usbsh/netsh
 * "sysctl kern.hakios.bl_auto_pct=60") changes it at once. The slider (auto-brightness off) is not touched.
 */
uint32_t hakios_bl_auto_pct = 100;
extern void hakios_bl_auto_reapply(void);       /* iokit/Kernel/MiniIOMobileFramebuffer.cpp */

static int
bl_auto_pct_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int value = (int) hakios_bl_auto_pct;
	int error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (value < 10 || value > 100) {
		return EINVAL;
	}
	hakios_bl_auto_pct = (uint32_t) value;
	printf("backlight: auto-brightness at %d%% of Apple's target in dim light\n", value);
	hakios_bl_auto_reapply();               /* (11-18) shown now, not at the next ramp */
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, bl_auto_pct, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0,
    bl_auto_pct_sysctl, "I", "the auto-brightness's share of Apple's target in dim light, percent (10..100)");
/*
 * (11-18) The last auto-brightness step, in hundredths of a nit: what CoreBrightness asked for and what the panel was
 * given after bl_auto_pct (MiniIOMobileFramebuffer.cpp setProperties) -- read while tuning, since the kernel log
 * keeps only the first 24 backlight lines of a boot. 0 until the first ramp.
 */
uint32_t hakios_bl_auto_target, hakios_bl_auto_given;
SYSCTL_UINT(_kern_hakios, OID_AUTO, bl_auto_target, CTLFLAG_RD | CTLFLAG_LOCKED, &hakios_bl_auto_target, 0,
    "the last auto-brightness target CoreBrightness asked for, 1/100 nit");
SYSCTL_UINT(_kern_hakios, OID_AUTO, bl_auto_given, CTLFLAG_RD | CTLFLAG_LOCKED, &hakios_bl_auto_given, 0,
    "what the panel was given for it after bl_auto_pct, 1/100 nit");
/*
 * (11-19, the owner: "dimming is too slow, and every step shows; brightening is much better") The longest a fade
 * that DIMS the panel may take, ms (MiniIOMobileFramebuffer.cpp setProperties): CoreBrightness dims over 6-39 s and
 * brightens over 2.5-4 s, and near the bottom one DBV step is ~12% of the light (8 -> 9) -- spread over half a
 * minute, a step a second, each one seen. Brightening keeps CoreBrightness's own time. Boot-arg bl_dim_ms=N; sysctl
 * kern.hakios.bl_dim_ms=N (writable: usbsh/netsh) from the next fade; 0 = CoreBrightness's own time (capped at 60 s).
 * (11-20) 3000: the owner tried 4, 2 and 6 s by eye (rounds/bright-dim.ps1) and picked 3.
 */
uint32_t hakios_bl_dim_ms = 3000;
SYSCTL_UINT(_kern_hakios, OID_AUTO, bl_dim_ms, CTLFLAG_RW | CTLFLAG_LOCKED, &hakios_bl_dim_ms, 0,
    "the longest a dimming fade of the backlight may take, ms (0: CoreBrightness's own time)");
/*
 * (11-20, the owner: "the lower the brightness, the less smooth the dimming, the last few levels most") The panel's DBV
 * is linear in light, so at the bottom one step is 10-12% of it (8 -> 9 at 2 nits) and a fade shows each one. The
 * panel can smooth a change of DBV itself: WRCTRLD (DCS 0x53) bit 3, DD, beside BCTRL (bit 5). Its on-command leaves
 * DD off (53 20); Xiaomi's kernel turns it on 120 ms after the first brightness of a wake (the DT's
 * mi,mdss-dsi-dimmingon-command 15 01 .. 53 28, hs mode; mi,mdss-panel-on-dimming-delay 0x78). Ours never did.
 * bl_panel_dim=1 (boot-arg; sysctl kern.hakios.bl_panel_dim=1/0 live): the Munch worker handles 53 28,
 * and waits 120 ms after wake before enabling dimming again.
 * Off by default until the owner has seen the low levels with it.
 */
uint32_t hakios_bl_panel_dim;
SYSCTL_UINT(_kern_hakios, OID_AUTO, bl_panel_dim, CTLFLAG_RW | CTLFLAG_LOCKED, &hakios_bl_panel_dim, 0,
    "the panel's own smoothing of brightness changes (DCS 53 28): 1 on, 0 off; from the next backlight write");
static uint32_t panel_11bit = 1;        /* panel_11bit=0: leave the panel's DBV at 10 bits and scale to them */
static bool eleven_bit_on;
static uint32_t brightness_generation, brightness_fade_ms;
static uint32_t brightness_running_generation, brightness_from;
static uint64_t brightness_fade_start, brightness_fade_period;
static bool brightness_resume;
static unsigned brightness_retries;
static thread_call_t brightness_call;
static bool brightness_unavailable;
static enum { PANEL_AWAKE, PANEL_BLANKED, PANEL_ASLEEP } power_state;
static bool restore_timing;
static bool dsi_failed;
static uint32_t panel_hz, panel_dcs = 1;

struct panel_timing {
	uint32_t hz, vsync_count;
	uint8_t dcs60, dcsd1, post_wait_ms;
};

/*
 * L11R timing@0..2, vtotal 3592/2996/2416. The DCS values and delays are from Xiaomi.
 * The tear counts are alioth's UEFI/transfer tuning for the 19.2 MHz clock. Keeping
 * the 60 Hz count and allowing a whole 2400-line transfer at the other rates are
 * independent of Android's video porches. Validate all three counts on munch.
 */
static const struct panel_timing panel_timings[] = {
	{  60, 133, 0x00, 0x2e, 12 },
	{  90,  87, 0x10, 0x6e,  9 },
	{ 120,  64, 0x10, 0x2e,  0 },
};
static const struct panel_timing *active_timing;
static uint32_t sent, waits_long;

static bool
clock_on(const char *name, vm_offset_t cbcr)
{
	uint32_t was = rd(cbcr);

	say("munch-panel: %s: %#x\n", name, was);
	if (was & CBCR_OFF) {
		say("munch-panel: %s is off: nothing is touched\n", name);
		return false;
	}
	return true;
}

static bool
look(void)
{
	vm_offset_t gcc = ml_io_map(GCC_PHYS, GCC_SIZE), page;
	uint32_t power;

	if (gcc == 0 || !clock_on("the display's clock controller's bus clock", gcc + GCC_DISP_AHB_CBCR)) {
		return false;
	}
	if (dispcc == 0) {
		dispcc = ml_io_map(DISPCC_PHYS, DISPCC_SIZE);
	}
	if (dispcc == 0) {
		return false;
	}
	power = rd(dispcc + DISPCC_MDSS_GDSCR);
	say("munch-panel: the display block's power switch: %#x\n", power);
	if (!(power & GDSC_POWER_ON)) {
		say("munch-panel: the display block has no power: nothing more is read\n");
		return false;
	}
	if (!clock_on("the display block's bus clock", dispcc + DISPCC_MDSS_AHB_CBCR)) {
		return false;
	}
	dsi = ml_io_map(DSI_PHYS, DSI_SIZE);
	page = ml_io_map(INTF1_PHYS & ~0x3fffUL, 0x4000);
	if (dsi == 0 || page == 0) {
		return false;
	}
	intf = page + (INTF1_PHYS & 0x3fffUL);
	say("munch-panel: DSI host version %#x, ctrl %#x, status %#x, fifo status %#x, dma ctrl %#x, mdp ctrl %#x, trigger ctrl "
	    "%#x, interrupts %#x, tpg %#x; the interface's line %u\n", rd(dsi + DSI_VERSION), rd(dsi + DSI_CTRL), rd(dsi + DSI_STATUS),
	    rd(dsi + DSI_FIFO_STATUS), rd(dsi + DSI_DMA_CTRL), rd(dsi + DSI_MDP_CTRL), rd(dsi + DSI_TRIG_CTRL), rd(dsi + DSI_INT_CTRL),
	    rd(dsi + DSI_TPG_CTRL), rd(intf + INTF_LINE_COUNT));
	return true;
}

/*
 * Wait up to 50 ms for the burst counter to return to rest (0 or 1) and the DSI host to go idle.
 * While blanked or asleep, the line may stay at rest if TE pulses stopped. Interrupts stay disabled
 * on success so the caller can submit the command before the next burst.
 */
static bool
burst_ended(boolean_t *interrupts)
{
	uint64_t until, now;
	bool running = false;

	/* Wake commands run with the host on and the DPU stream still paused. */
	if (panel_paused) {
		*interrupts = ml_set_interrupts_enabled(FALSE);
		if ((rd(dsi + DSI_STATUS) & STATUS_BUSY) == 0) {
			return true;
		}
		(void)ml_set_interrupts_enabled(*interrupts);
		return false;
	}
	nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &until);
	until += mach_absolute_time();
	/* a burst under way, with interrupts on */
	while (rd(intf + INTF_LINE_COUNT) <= 1) {
		if (mach_absolute_time() >= until) {
			/* A sleeping panel can stop producing TEs. Require an idle host after a full quiet interval. */
			if (power_state != PANEL_AWAKE) {
				*interrupts = ml_set_interrupts_enabled(FALSE);
				if (rd(intf + INTF_LINE_COUNT) <= 1 && (rd(dsi + DSI_STATUS) & STATUS_BUSY) == 0) {
					return true;
				}
				(void)ml_set_interrupts_enabled(*interrupts);
			}
			return false;
		}
	}
	*interrupts = ml_set_interrupts_enabled(FALSE);
	while ((now = mach_absolute_time()) < until) {
		uint32_t line = rd(intf + INTF_LINE_COUNT);

		if (line > 1) {
			running = true;
		} else if (running && (rd(dsi + DSI_STATUS) & STATUS_BUSY) == 0) {
			return true;                    /* (interrupts stay off: the caller triggers at once and turns them on) */
		}
	}
	(void)ml_set_interrupts_enabled(*interrupts);
	return false;
}

/*
 * The DMA's done, cleared, and nothing else: the statuses are cleared by writing them 1, and the boot chain's own
 * display driver, which goes on sending frames from its core, waits for its frames' done (bits 8 and 10, set when found:
 * 0x500). Writing back what was read cleared those as well, and it waited for good: one packet went through, and the
 * frames' stream stopped behind it (6 and 7 November, the second packet always stuck at status 0x7).
 */
static void
dma_done_clear(void)
{
	wr(dsi + DSI_INT_CTRL, (rd(dsi + DSI_INT_CTRL) & INT_ENABLES) | INT_DMA_DONE);
}

/*
 * Embedded DSI DMA over the command FIFO. Each packet starts with a four-byte
 * header. Short writes put their parameter bytes in it. Long writes set bit 30
 * and put the payload length in the low 16 bits. The final packet sets bit 31.
 */
static int
send_packets_locked(const uint32_t *words, unsigned count, bool high_speed)
{
	uint32_t dma_ctrl, saved_dma, saved_length, saved_tpg;
	boolean_t interrupts;
	int error = 0;

	if ((rd(dsi + DSI_CTRL) & DSI_CTRL_CMD_ON) != DSI_CTRL_CMD_ON ||
	    (rd(dsi + DSI_TRIG_CTRL) & DMA_TRIGGER_MASK) != DMA_TRIGGER_SW) {
		say("munch-panel: firmware DSI command mode or software trigger is off\n");
		return ENXIO;
	}
	if (!burst_ended(&interrupts)) {
		waits_long++;
		say("munch-panel: no idle interval in 50 ms (line %u, status %#x), DCS %#x deferred\n",
		    rd(intf + INTF_LINE_COUNT), rd(dsi + DSI_STATUS), words[0]);
		return EAGAIN;
	}
	saved_dma = rd(dsi + DSI_DMA_CTRL);
	saved_length = rd(dsi + DSI_DMA_CMD_LENGTH);
	saved_tpg = rd(dsi + DSI_TPG_CTRL);
	dma_done_clear();
	wr(dsi + DSI_TPG_CTRL, TPG_FIFO_MODE);
	for (unsigned i = 0; i < count; i++) {
		wr(dsi + DSI_TPG_DMA_INIT, words[i]);
	}
	if (count & 1) {
		wr(dsi + DSI_TPG_DMA_INIT, 0);
	}
	dma_ctrl = (saved_dma | DMA_CTRL_EMBEDDED) & ~DMA_CTRL_LOW_POWER;
	wr(dsi + DSI_DMA_CTRL, dma_ctrl | (high_speed ? 0 : DMA_CTRL_LOW_POWER));
	wr(dsi + DSI_DMA_CMD_LENGTH, count * sizeof(*words));
	__builtin_arm_dsb(15);
	wr(dsi + DSI_DMA_SW_TRIGGER, 1);
	__builtin_arm_dsb(15);
	(void)ml_set_interrupts_enabled(interrupts);
	for (unsigned waited = 0; !(rd(dsi + DSI_INT_CTRL) & INT_DMA_DONE); waited++) {
		if (waited == 200) {
			uint32_t status = rd(dsi + DSI_STATUS);

			dsi_failed = true;
			usable = false;
			__atomic_store_n(&brightness_unavailable, true, __ATOMIC_RELAXED);
			say("munch-panel: DCS %#x DMA timeout (status %#x, interrupts %#x), writes disabled\n",
			    words[0], status, rd(dsi + DSI_INT_CTRL));
			if (rd(dsi + DSI_STATUS) & STATUS_BUSY) {
				return EIO;  /* Leave an active engine alone. */
			}
			error = EIO;
			break;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	dma_done_clear();
	wr(dsi + DSI_TPG_CTRL, 0);
	wr(dsi + DSI_TPG_FIFO_RESET, 1);
	delay_for_interval(1, NSEC_PER_USEC);
	wr(dsi + DSI_TPG_FIFO_RESET, 0);
	wr(dsi + DSI_DMA_CTRL, saved_dma);
	wr(dsi + DSI_DMA_CMD_LENGTH, saved_length);
	wr(dsi + DSI_TPG_CTRL, saved_tpg);
	__builtin_arm_dsb(15);
	if (error == 0) {
		sent++;
	}
	return error;
}

/* One embedded DCS packet, with room for the header and the FIFO's even-word padding. */
static int
munch_dsi_dcs_write_locked(const uint8_t *buf, unsigned len, bool high_speed, uint8_t force_type)
{
	uint32_t words[16];
	unsigned count = 1;
	uint8_t type;

	if (buf == NULL || len == 0 || len > (sizeof(words) - sizeof(words[0]))) {
		return EINVAL;
	}
	type = force_type ? force_type : len == 1 ? 0x05 : len == 2 ? 0x15 : 0x39;
	words[0] = 1u << 31 | (uint32_t)type << 16;
	if (type == 0x05 || type == 0x15) {
		words[0] |= buf[0] | (len >= 2 ? (uint32_t)buf[1] << 8 : 0u);
	} else {
		words[0] |= 1u << 30 | len;
		for (unsigned i = 0; i < len; i += 4) {
			/* Preserve the Munch DMA packet's 0xff byte padding. */
			uint32_t word = UINT32_MAX;

			for (unsigned b = 0; b < 4 && i + b < len; b++) {
				word = (word & ~(0xffu << (8 * b))) | (uint32_t)buf[i + b] << (8 * b);
			}
			words[count++] = word;
		}
	}
	return send_packets_locked(words, count, high_speed);
}

static int
panel_write_control_locked(uint8_t ctrl, uint8_t type)
{
	const uint8_t command[] = { 0x53, ctrl };
	static unsigned failures;
	int error;

	if (panel_ctrl == ctrl && type == 0) {
		return 0;
	}
	error = munch_dsi_dcs_write_locked(command, sizeof(command), false, type);
	if (error == 0) {
		panel_ctrl = ctrl;
	}
	if (error == 0 || failures++ < 4) {
		say("munch-panel: DCS 53 %02x: %s\n", ctrl, error == 0 ? "done" : "FAILED");
	}
	return error;
}

static int
send_brightness_locked(uint32_t value)
{
	const uint8_t command[] = { 0x51, (uint8_t)(value >> 8), (uint8_t)value };

	if (panel_11bit && !eleven_bit_on) {
		/*
		 * The L11R's 11-bit DBV, as Xiaomi's panel-on sequence sets it ("3.3 11Bit Dimming Setting" in
		 * dsi-panel-l11r-38-08-0a-dsc-cmd.dtsi): F0 5A 5A, B0 01, B7 4F, F0 A5 A5. The boot chain leaves the panel
		 * reading 10 bits, so 1024..2047 showed as 0..1023 (run10: 60% on the slider looked like 10%).
		 */
		const uint32_t eleven[] = {
			0x40390003, 0xff5a5af0, 0x40390002, 0xffff01b0, 0x40390002, 0xffff4fb7, 0xc0390003, 0xffa5a5f0,
		};
		int error = send_packets_locked(eleven, 8, false);

		if (error != 0) {
			return error;
		}
		eleven_bit_on = true;
		say("munch-panel: 11-bit brightness on (B7 4F)\n");
	}
	return munch_dsi_dcs_write_locked(command, sizeof(command), hs != 0, 0);
}

static int
send_short_locked(uint8_t command)
{
	int error = munch_dsi_dcs_write_locked(&command, 1, false, 0);

	return error == EAGAIN ? munch_dsi_dcs_write_locked(&command, 1, false, 0) : error;
}

/* One 56-byte batch fits the host's 64-byte FIFO. Only the final packet has the last flag. */
static void
panel_switch_words(const struct panel_timing *timing, uint32_t words[14])
{
	const uint32_t packets[] = {
		0x40390002, 0xffff0060 | (uint32_t)timing->dcs60 << 8,
		0x40390003, 0xff5a5af0,
		0x40390003, 0xff5a5afc,
		0x40390002, 0xffff16b0,
		0x40390002, 0xffff00d1 | (uint32_t)timing->dcsd1 << 8,
		0x40390003, 0xffa5a5fc,
		0xc0390003, 0xffa5a5f0,
	};

	for (unsigned i = 0; i < sizeof(packets) / sizeof(packets[0]); i++) {
		words[i] = packets[i];
	}
}

/*
 * Whether every TE carries a frame: TEs counted by the tear check against frames the interface sent,
 * over half a second, and of a few frames where in the TE period the transfer ran (write pointer
 * against TE). With the display clock controller's sources of the MDP and DSI clocks (Linux
 * dispcc-sm8250.c: DISP_CC 0xaf00000, PLL0 0x0, PLL1 0x1000 (Lucid: L 0x4, ALPHA 0x40), RCGs mdp 0x20c8,
 * pclk0 0x2098, byte0 0x2110, vsync 0x20f8; CFG = RCGR + 4: [4:0] half-integer divider, [10:8] source).
 * At 120 Hz, panel_check=0 skips this measurement.
 */
static uint64_t
lucid_hz(uint32_t pll)
{
	uint32_t l = rd(dispcc + pll + 0x4) & 0xffff, a = rd(dispcc + pll + 0x40) & 0xffff;
	return (19200000ULL * l) + (19200000ULL * a >> 16);
}

static void
print_rcg(const char *name, uint32_t rcgr, bool mnd)
{
	volatile uint32_t *r = (volatile uint32_t *)(dispcc + rcgr);
	uint32_t cmd = r[0], cfg = r[1], src = cfg >> 8 & 7, div2 = (cfg & 0x1f) + 1;

	if (mnd) {
		say("munch clocks: %s cmd %#x cfg %#x (source %u, divider %u/2) m %#x n %#x d %#x\n", name, cmd, cfg, src, div2,
		    r[2], r[3], r[4]);
	} else {
		say("munch clocks: %s cmd %#x cfg %#x (source %u, divider %u/2)\n", name, cmd, cfg, src, div2);
	}
}

static void
munch_panel_check(uint32_t hz)
{
	uint32_t on = 1, te0, te1, f0, f1;
	uint64_t t0, t1, ns;

	PE_parse_boot_argn("panel_check", &on, sizeof(on));
	if (!on) {
		return;
	}
	if (dispcc != 0) {
		uint64_t p0 = lucid_hz(DISPCC_PLL0), p1 = lucid_hz(DISPCC_PLL1);
		uint32_t mdp = rd(dispcc + DISPCC_MDP_RCGR + 4), src = mdp >> 8 & 7, div2 = (mdp & 0x1f) + 1;
		uint64_t parent = src == 1 ? p0 : src == 4 ? p1 : src == 0 ? 19200000 : 0;

		say("munch clocks: disp_cc PLL0 %llu Hz (mode %#x), PLL1 %llu Hz (mode %#x); MDP %llu Hz\n", p0,
		    rd(dispcc + DISPCC_PLL0), p1, rd(dispcc + DISPCC_PLL1), parent * 2 / div2);
		print_rcg("mdp", DISPCC_MDP_RCGR, false);
		print_rcg("pclk0", DISPCC_PCLK0_RCGR, true);
		print_rcg("byte0", DISPCC_BYTE0_RCGR, false);
		print_rcg("vsync", DISPCC_VSYNC_RCGR, false);
	}
	say("munch panel %u Hz: tear check thresh %#x start %u init %u height %#x, autorefresh %#x\n", hz,
	    rd(intf + TEAR_SYNC_THRESH), rd(intf + TEAR_START_POS), rd(intf + TEAR_VSYNC_INIT_VAL), rd(intf + TEAR_SYNC_CONFIG_HEIGHT),
	    rd(intf + TEAR_AUTOREFRESH_CONFIG));

	/* a few frames, sampled every few microseconds: TE, and when the write pointer starts and stops */
	{
		uint32_t prev_te = rd(intf + TEAR_INT_COUNT_VAL) >> 16, prev_wr = rd(intf + TEAR_LINE_COUNT) & 0xffff;
		uint64_t start, sample_ticks, te_at = 0, write_te_at = 0, last_move = 0;
		uint32_t max_wr = 0;
		bool writing = false;
		char line[480];
		int n = snprintf(line, sizeof(line), "munch panel %u Hz: 60 ms of TEs (TE@us) and transfers "
		    "(w+start/w-end us after TE, lines):", hz);

		nanoseconds_to_absolutetime(2 * NSEC_PER_USEC, &sample_ticks);
		start = mach_absolute_time();
		for (;;) {
			uint64_t now = mach_absolute_time(), us;
			uint32_t te = rd(intf + TEAR_INT_COUNT_VAL) >> 16, line_count = rd(intf + TEAR_LINE_COUNT) & 0xffff;

			absolutetime_to_nanoseconds(now - start, &ns);
			us = ns / 1000;
			if (us > 60000 || n > (int)sizeof(line) - 40) {
				break;
			}
			if (te != prev_te) {
				prev_te = te;
				te_at = us;
				n += snprintf(line + n, sizeof(line) - (size_t)n, " TE@%llu", us);
			}
			if (line_count != prev_wr) {
				if (!writing && line_count < 64) {
					writing = true;
					write_te_at = te_at;
					n += snprintf(line + n, sizeof(line) - (size_t)n, " w+%llu", us - write_te_at);
				}
				max_wr = line_count > max_wr ? line_count : max_wr;
				last_move = us;
				prev_wr = line_count;
			} else if (writing && us - last_move > 300) {
				writing = false;
				n += snprintf(line + n, sizeof(line) - (size_t)n, " w-%llu(%u)", last_move - write_te_at, max_wr);
				max_wr = 0;
			}
			while (mach_absolute_time() - now < sample_ticks) {
			}
		}
		line[n++] = '\n';
		line[n] = '\0';
		loader_log_line(line);
	}

	te0 = rd(intf + TEAR_INT_COUNT_VAL) >> 16;
	f0 = rd(intf + INTF_FRAME_COUNT);
	t0 = mach_absolute_time();
	delay_for_interval(500, NSEC_PER_MSEC);
	te1 = rd(intf + TEAR_INT_COUNT_VAL) >> 16;
	f1 = rd(intf + INTF_FRAME_COUNT);
	t1 = mach_absolute_time();
	absolutetime_to_nanoseconds(t1 - t0, &ns);
	say("munch panel %u Hz: in %llu ms %u TEs, %u frames sent (INTF frame count %#x -> %#x)\n", hz, ns / 1000000,
	    (te1 - te0) & 0xffff, f1 - f0, f0, f1);
}

/*
 * UEFI's 300 MHz MDP transfers 1080 x 2400 at one pixel per clock in about 8.64 ms.
 * The 120 Hz panel's TE period is about 8.23 ms. Use the same 600 MHz PLL1 with
 * a 1.5 divider for 400 MHz, after an ACTIVE MMCX NOM vote for this kernel.
 */
static void
munch_mdp_clock(void)
{
	uint32_t mhz = 400, cfg, want, i;
	vm_offset_t rcg = dispcc + DISPCC_MDP_RCGR;

	PE_parse_boot_argn("mdp_clk", &mhz, sizeof(mhz));
	if (mhz != 400 && mhz != 300) {
		return;
	}
	cfg = rd(rcg + 4);
	if ((cfg >> 8 & 7) != 4 || lucid_hz(DISPCC_PLL1) != 600000000ULL) {
		say("munch clocks: MDP not from a 600 MHz PLL1 (cfg %#x): left alone\n", cfg);
		return;
	}
	if (rd(rcg) & RCG_CMD_UPDATE) {
		say("munch clocks: MDP update already pending (cfg %#x): left alone\n", cfg);
		return;
	}
	want = (cfg & ~0x1fu) | (mhz == 400 ? 2u : 3u); /* half-integer divider: 2 * divider - 1 */
	if (mhz == 400) {
		/* Repeat the votes even when the loader inherited the 400 MHz divider. */
		int error = hakios_munch_rpmh_arc_level("mmcx.lvl", 256); /* NOM */
		uint32_t ddr = 0x3fff;

		if (error != 0) {
			say("munch clocks: no MMCX NOM vote (%d): MDP left at cfg %#x\n", error, cfg);
			return;
		}
		PE_parse_boot_argn("ddr_vote", &ddr, sizeof(ddr));
		if (ddr != 0 && ddr <= 0x3fff) {
			int mc0 = hakios_munch_rpmh_bcm_vote("MC0", ddr, ddr);
			int sh0 = hakios_munch_rpmh_bcm_vote("SH0", ddr, ddr);

			if (mc0 == 0 && sh0 == 0 && hakios_screen_note_ddr_vote != NULL) {
				hakios_screen_note_ddr_vote(ddr);
			}
		}
	}
	if (want == cfg) {
		say("munch clocks: MDP %u MHz already selected (cfg %#x)\n", mhz, cfg);
		return;
	}
	wr(rcg + 4, want);
	__builtin_arm_dsb(15);
	wr(rcg, rd(rcg) | RCG_CMD_UPDATE);
	for (i = 0; i < 500 && (rd(rcg) & RCG_CMD_UPDATE); i++) {
		delay_for_interval(1, NSEC_PER_USEC);
	}
	uint32_t readback = rd(rcg + 4);

	say("munch clocks: MDP %u MHz (cfg %#x -> %#x, update %s)\n", mhz, cfg, readback,
	    (rd(rcg) & RCG_CMD_UPDATE) ? "STILL PENDING" : readback != want ? "MISMATCH" : "taken");
}

static bool
tear_check_active(uint32_t sync)
{
	return (rd(intf + TEAR_CHECK_EN) & 1) &&
	    (sync & TEAR_COUNTER_AND_PIN) == TEAR_COUNTER_AND_PIN && (sync & TEAR_COUNT_MASK) != 0;
}

static uint32_t
panel_tear_count(const struct panel_timing *timing)
{
	uint32_t te120 = 0;

	/* The default 64 gives 8.0 ms for 2400 lines. Xiaomi's L11R timing asks for 7 ms, about 56. */
	if (timing->hz == 120 && PE_parse_boot_argn("panel_te120", &te120, sizeof(te120)) && te120 >= 40 && te120 <= 66) {
		return te120;
	}
	return timing->vsync_count;
}

static int
switch_timing_locked(const struct panel_timing *timing)
{
	uint32_t words[14], sync = rd(intf + TEAR_SYNC_CONFIG_VSYNC), updated, readback;
	int error;

	if (!tear_check_active(sync)) {
		say("munch-panel: external tear check inactive (sync %#x), refresh switch skipped\n", sync);
		return ENXIO;
	}
	panel_switch_words(timing, words);
	error = send_packets_locked(words, sizeof(words) / sizeof(words[0]), false);
	if (error == EAGAIN) {
		error = send_packets_locked(words, sizeof(words) / sizeof(words[0]), false);
	}
	if (error != 0) {
		say("munch-panel: refresh switch to %u Hz failed (%d)\n", timing->hz, error);
		return error;
	}
	uint32_t count = panel_tear_count(timing);

	updated = (sync & ~TEAR_COUNT_MASK) | count;
	wr(intf + TEAR_SYNC_CONFIG_VSYNC, updated);
	__builtin_arm_dsb(15);
	if (timing->post_wait_ms != 0) {
		delay_for_interval(timing->post_wait_ms, NSEC_PER_MSEC);
	}
	readback = rd(intf + TEAR_SYNC_CONFIG_VSYNC);
	say("munch-panel: %u Hz switch sent, tear check %#x -> %#x (readback %#x)\n",
	    timing->hz, sync, updated, readback);
	if ((readback & TEAR_COUNT_MASK) != count) {
		say("munch-panel: tear count verification failed after the DCS switch, pacing left unchanged\n");
		return EIO;
	}
	return 0;
}

static int wake_locked(bool inherited);

/* A prior kernel in this loader session may have left 120 Hz selected or put the panel to sleep. */
static int
start_timing_locked(const struct panel_timing *timing)
{
	uint32_t sync = rd(intf + TEAR_SYNC_CONFIG_VSYNC);

	if (timing->hz == 120 && tear_check_active(sync) &&
	    rd(intf + TEAR_AUTOREFRESH_CONFIG) == 0x80000001u) {
		uint32_t frames = rd(intf + INTF_FRAME_COUNT), te = rd(intf + TEAR_INT_COUNT_VAL) >> 16;
		uint64_t start = mach_absolute_time(), elapsed;

		delay_for_interval(40, NSEC_PER_MSEC);
		absolutetime_to_nanoseconds(mach_absolute_time() - start, &elapsed);
		te = ((rd(intf + TEAR_INT_COUNT_VAL) >> 16) - te) & 0xffffu;
		if (te == 0 && rd(intf + INTF_FRAME_COUNT) == frames && rd(intf + INTF_LINE_COUNT) <= 1 &&
		    (rd(dsi + DSI_STATUS) & STATUS_BUSY) == 0) {
			power_state = PANEL_ASLEEP;
			int error = wake_locked(true);

			say("munch-panel: no TE or frame in 40 ms, startup wake result %d\n", error);
			if (error != 0) {
				return error;
			}
		} else if ((sync & TEAR_COUNT_MASK) == panel_tear_count(timing) &&
		    (uint64_t)te * NSEC_PER_SEC >= elapsed * 95 && (uint64_t)te * NSEC_PER_SEC <= elapsed * 150) {
			say("munch-panel: already at 120 Hz (vsync_count %u)\n", sync & TEAR_COUNT_MASK);
			return 0;
		}
	}
	return switch_timing_locked(timing);
}

/* Called before the framebuffer starts its presenter and publishes the display timing. */
uint32_t
hakios_munch_panel_start(void)
{
	const struct panel_timing *timing = NULL;
	uint32_t hz;

	if (panel_hz == 0 || panel_dcs == 0 || level == 1 || !hakios_soc_is("sm8250")) {
		return 0;
	}
	for (unsigned i = 0; i < sizeof(panel_timings) / sizeof(panel_timings[0]); i++) {
		if (panel_timings[i].hz == panel_hz) {
			timing = &panel_timings[i];
			break;
		}
	}
	if (timing == NULL) {
		say("munch-panel: unsupported panel_hz=%u\n", panel_hz);
		return 0;
	}
	lck_mtx_lock(&panel_lock);
	if (active_timing == NULL && !dsi_failed && (intf != 0 || look()) &&
	    start_timing_locked(timing) == 0) {
		active_timing = timing;
		if (timing->hz == 120) {
			munch_mdp_clock();
			munch_panel_check(timing->hz);
		}
	}
	hz = active_timing != NULL ? active_timing->hz : 0;
	lck_mtx_unlock(&panel_lock);
	return hz;
}

static int
apply_brightness_locked(uint32_t value)
{
	int error;

	if (!usable) {
		return ENXIO;
	}
	if (power_state != PANEL_AWAKE) {
		return EAGAIN;
	}
	error = send_brightness_locked(value);
	if (error == 0) {
		brightness = (int)value;
	}
	return error;
}

int
hakios_munch_panel_brightness(uint32_t value)
{
	int error;

	if (value < 1 || value > BRIGHTNESS_MAX) {
		return EINVAL;
	}
	lck_mtx_lock(&panel_lock);
	error = brightness_ramp ? EBUSY : apply_brightness_locked(value);
	lck_mtx_unlock(&panel_lock);
	return error;
}

/* The latest panel DBV wins. Keep the DSI wait off the caller's thread. */
bool
hakios_munch_panel_queue_brightness(uint32_t value, uint32_t fade_ms)
{
	const uint32_t span = BRIGHTNESS_MAX - 1;

	if (brightness_call == NULL || __atomic_load_n(&brightness_unavailable, __ATOMIC_RELAXED) ||
	    value < 1 || value > BRIGHTNESS_MAX) {
		return false;
	}
	/*
	 * With panel_11bit=0 the panel stays in the boot chain's 10-bit DBV, where 1024..2047 came out as 0..1023 (run10:
	 * above 60% on the slider it looked like 10%, below it like 100%): scale the queued DBV to 1..1023 then.
	 */
	if (!panel_11bit) {
		value = 1 + (uint32_t)((uint64_t)(value - 1) * (BRIGHTNESS_PANEL_MAX - 1) / span);
	}
	if (brightness_ramp) {
		lck_mtx_lock(&brightness_request_lock);
		requested_brightness = value;
		brightness_fade_ms = MIN(fade_ms, BRIGHTNESS_FADE_MAX_MS);
		brightness_generation++;
		thread_call_enter(brightness_call);
		lck_mtx_unlock(&brightness_request_lock);
	} else {
		__atomic_store_n(&requested_brightness, value, __ATOMIC_RELAXED);
		thread_call_enter(brightness_call);
	}
	return true;
}

/* log2 of x (1 .. 2^20), 16.16 */
static uint32_t
brightness_log2(uint32_t x)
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
 * Interpolate in log DBV so each step changes the light by the same proportion.
 * Find the nearest panel DBV to the interpolated value.
 */
static uint32_t
brightness_fade(uint32_t from, uint32_t to, uint64_t t, uint64_t period)
{
	from = from < 1 ? 1 : MIN(from, (uint32_t) BRIGHTNESS_MAX);
	to = to < 1 ? 1 : MIN(to, (uint32_t) BRIGHTNESS_MAX);
	if (period == 0 || t >= period || from == to) {
		return to;
	}
	int64_t lf = brightness_log2(from), lt = brightness_log2(to);
	/* (|lt - lf| < 2^20, t < a minute of ticks < 2^31: the product fits) */
	int64_t want = lf + (lt - lf) * (int64_t) t / (int64_t) period;
	uint32_t lo = MIN(from, to), hi = MAX(from, to), top = hi;

	while (lo < hi) {                       /* the largest DBV whose log2 is at most want */
		uint32_t mid = (lo + hi + 1) / 2;

		if ((int64_t) brightness_log2(mid) <= want) {
			lo = mid;
		} else {
			hi = mid - 1;
		}
	}
	if (lo < top && (int64_t) brightness_log2(lo + 1) - want < want - (int64_t) brightness_log2(lo)) {
		lo++;
	}
	return lo;
}

/*
 * The timed DBV step runs in the existing Munch DCS worker. Only
 * the last successful DBV is used as a starting point when a fade is replaced.
 * panel_lock is held here, including across the transfer.
 */
static void
brightness_step_locked(void)
{
	uint64_t now = mach_absolute_time(), elapsed, deadline;
	uint32_t target, generation, value;
	uint32_t dim_ms = __atomic_load_n(&hakios_bl_dim_ms, __ATOMIC_RELAXED);
	bool resumed = brightness_resume, panel_dim, settling;
	int error = 0, ctrl_error = 0;

	if (!usable || power_state != PANEL_AWAKE) {
		return;
	}
	lck_mtx_lock(&brightness_request_lock);
	generation = brightness_generation;
	target = requested_brightness == 0 ? start_level : requested_brightness;
	if (generation != brightness_running_generation) {
		uint32_t fade_ms = brightness_fade_ms;

		brightness_running_generation = generation;
		brightness_from = brightness > 0 ? (uint32_t)brightness : start_level;
		brightness_fade_start = now;

		if (target < brightness_from && dim_ms != 0) {
			fade_ms = MIN(fade_ms, dim_ms);
		}
		nanoseconds_to_absolutetime((uint64_t)fade_ms * NSEC_PER_MSEC, &brightness_fade_period);
		brightness_retries = 0;
	}
	lck_mtx_unlock(&brightness_request_lock);
	if (resumed) {
		brightness_fade_period = 0;
	}
	elapsed = now - brightness_fade_start;
	value = brightness_fade(brightness_from, target, elapsed, brightness_fade_period);
	panel_dim = __atomic_load_n(&hakios_bl_panel_dim, __ATOMIC_RELAXED) != 0;
	settling = panel_dim && now < panel_dim_ready_at;

	if (panel_dim || panel_ctrl == 0x28) {
		ctrl_error = panel_write_control_locked(panel_dim && !settling ? 0x28 : 0x20, 0);
	}
	if (usable && (resumed || (int)value != brightness)) {
		error = apply_brightness_locked(value);
		brightness_resume = error != 0 && resumed;
		if (dim_ms != 0 || panel_dim) {
			static unsigned writes, changes;
			static uint64_t last_log;
			uint64_t second;
			bool final = elapsed >= brightness_fade_period;

			nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
			changes++;
			if (error != 0 || writes < 8 || (final && now - last_log >= second / 4) || now - last_log >= second) {
				say("munch-panel: DBV %u%s (%u writes since last log)\n", value, error == 0 ? "" : " FAILED", changes);
				last_log = now;
				changes = 0;
			}
			if (error == 0 && writes < 8) {
				writes++;
			}
		} else if (error == 0 && (elapsed >= brightness_fade_period || resumed)) {
			say("munch-panel: brightness target %u applied\n", value);
		}
	}
	if (error == 0) {
		error = ctrl_error;
	}
	if (error == 0) brightness_retries = 0;
	if ((error == 0 && elapsed < brightness_fade_period) ||
	    (error == EAGAIN && ++brightness_retries <= 3)) {
		clock_interval_to_deadline(BRIGHTNESS_STEP_MS, NSEC_PER_MSEC, &deadline);
	} else if (error == 0 && settling) {
		deadline = panel_dim_ready_at;
	} else {
		return;
	}
	lck_mtx_lock(&brightness_request_lock);
	if (generation == brightness_generation) {
		thread_call_enter_delayed(brightness_call, deadline);
	}
	lck_mtx_unlock(&brightness_request_lock);
}

static void
brightness_worker(__unused thread_call_param_t a, __unused thread_call_param_t b)
{
	if (brightness_ramp) {
		lck_mtx_lock(&panel_lock);
		brightness_step_locked();
		lck_mtx_unlock(&panel_lock);
		return;
	}
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		uint32_t value;
		int error;

		lck_mtx_lock(&panel_lock);
		value = __atomic_load_n(&requested_brightness, __ATOMIC_RELAXED);
		if (!usable || power_state != PANEL_AWAKE || value == 0 || (int)value == brightness) {
			lck_mtx_unlock(&panel_lock);
			return;
		}
		error = apply_brightness_locked(value);
		lck_mtx_unlock(&panel_lock);
		if (error == 0) {
			say("munch-panel: DBV %u applied\n", value);
		}
		if (error != EAGAIN) {
			return;
		}
	}
}

static void
pause_scanout_locked(void)
{
	saved_autorefresh = rd(intf + TEAR_AUTOREFRESH_CONFIG);
	saved_tear = rd(intf + TEAR_CHECK_EN);
	saved_dsi_ctrl = rd(dsi + DSI_CTRL);
	wr(intf + TEAR_AUTOREFRESH_CONFIG, 0);
	__builtin_arm_dsb(15);
	/* Allow the in-flight command transfer to finish at any supported rate. */
	delay_for_interval(20, NSEC_PER_MSEC);
	wr(intf + TEAR_CHECK_EN, 0);
	__builtin_arm_dsb(15);
	wr(dsi + DSI_CTRL, saved_dsi_ctrl & ~1u);
	__builtin_arm_dsb(15);
	panel_paused = true;
	say("munch-panel: scan-out paused dsi=%#x tear=%#x auto=%#x\n", rd(dsi + DSI_CTRL),
	    rd(intf + TEAR_CHECK_EN), rd(intf + TEAR_AUTOREFRESH_CONFIG));
}

static void
restore_scanout_locked(void)
{
	if (!panel_paused) {
		return;
	}
	wr(intf + TEAR_CHECK_EN, saved_tear);
	wr(intf + TEAR_AUTOREFRESH_CONFIG, saved_autorefresh);
	__builtin_arm_dsb(15);
	panel_paused = false;
	say("munch-panel: scan-out restored dsi=%#x tear=%#x auto=%#x\n", rd(dsi + DSI_CTRL),
	    rd(intf + TEAR_CHECK_EN), rd(intf + TEAR_AUTOREFRESH_CONFIG));
}

/* Ported from xiongnemo/hakios-alioth 54a5119, 43092fd and 81faafd
 * overlays/xnu/files/bsd/dev/alioth_dsi.c. The existing full scan-out pause owns
 * these registers when panel_pause is enabled.
 */
extern uint32_t hakios_touch_dark_idle;
extern int lx_station_ps(int on) __attribute__((weak_import));
static bool panel_dark;
static bool autorefresh_disabled;
static uint32_t sleep_autorefresh;
static thread_call_t census_call, wifi_ps_call;
static uint32_t census_frames;
static uint64_t census_at;

bool hakios_munch_panel_dark(void);
bool
hakios_munch_panel_dark(void)
{
	return __atomic_load_n(&panel_dark, __ATOMIC_ACQUIRE);
}

static void
panel_dark_set(bool dark)
{
	__atomic_store_n(&panel_dark, dark, __ATOMIC_RELEASE);
	if (!dark) {
		wakeup(&hakios_touch_dark_idle);
	}
}

static void
census_work(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t ns;
	uint32_t frames;

	lck_mtx_lock(&panel_lock);
	if (power_state == PANEL_ASLEEP) {
		frames = rd(intf + INTF_FRAME_COUNT);
		absolutetime_to_nanoseconds(mach_absolute_time() - census_at, &ns);
		say("munch-panel: disp_census: %u frames in %llu ms asleep, autorefresh %#x\n",
		    frames - census_frames, ns / NSEC_PER_MSEC, rd(intf + TEAR_AUTOREFRESH_CONFIG));
		if (ns < 2 * NSEC_PER_SEC) {
			uint64_t later;

			nanoseconds_to_absolutetime(30 * NSEC_PER_SEC, &later);
			thread_call_enter_delayed(census_call, census_at + later);
		}
	}
	lck_mtx_unlock(&panel_lock);
}

static void
wifi_ps_work(__unused thread_call_param_t p0, thread_call_param_t p1)
{
	int error = lx_station_ps((uintptr_t)p1 != 0);

	if (error != 0 && (uintptr_t)p1 != 0) {
		say("munch-panel: wifi_ps_dark: station power save unavailable (%d)\n", error);
	}
}

static void
panel_sleep_features(void)
{
	uint32_t option = 0;
	uint64_t later;

	if (!panel_paused && !autorefresh_disabled &&
	    PE_parse_boot_argn("disp_off_ar", &option, sizeof(option)) && option == 1) {
		sleep_autorefresh = rd(intf + TEAR_AUTOREFRESH_CONFIG);
		if ((sleep_autorefresh & (1u << 31)) != 0) {
			wr(intf + TEAR_AUTOREFRESH_CONFIG, sleep_autorefresh & ~(1u << 31));
			__builtin_arm_dsb(15);
			autorefresh_disabled = true;
		}
	}
	if (PE_parse_boot_argn("disp_census", &option, sizeof(option)) && option == 1) {
		if (census_call == NULL) {
			census_call = thread_call_allocate_with_options(census_work, NULL, THREAD_CALL_PRIORITY_USER, 0);
		}
		if (census_call != NULL) {
			census_frames = rd(intf + INTF_FRAME_COUNT);
			census_at = mach_absolute_time();
			nanoseconds_to_absolutetime(NSEC_PER_SEC, &later);
			thread_call_enter_delayed(census_call, census_at + later);
		}
	}
	if (wifi_ps_call == NULL && lx_station_ps != NULL &&
	    PE_parse_boot_argn("wifi_ps_dark", &option, sizeof(option)) && option == 1) {
		wifi_ps_call = thread_call_allocate_with_options(wifi_ps_work, NULL, THREAD_CALL_PRIORITY_USER,
		    THREAD_CALL_OPTIONS_ONCE);
	}
	if (wifi_ps_call != NULL) {
		thread_call_enter1(wifi_ps_call, (thread_call_param_t)(uintptr_t)1);
	}
}

/* Display off and sleep in follow the L11R delays. Keep a blanked state if only the first write completes. */
static int
sleep_locked(void)
{
	int error;

	if (power_state == PANEL_AWAKE) {
		error = send_short_locked(0x28);
		if (error != 0) {
			return error;
		}
		power_state = PANEL_BLANKED;
		panel_dark_set(true);
		delay_for_interval(20, NSEC_PER_MSEC);
	}
	if (panel_ctrl == 0x28 || (brightness_ramp && __atomic_load_n(&hakios_bl_panel_dim, __ATOMIC_RELAXED))) {
		error = panel_write_control_locked(0x20, 0x39);
		if (error != 0) {
			return error;
		}
	}
	error = send_short_locked(0x10);
	if (error == 0) {
		power_state = PANEL_ASLEEP;
		delay_for_interval(120, NSEC_PER_MSEC);
		if (panel_pause == 1) {
			pause_scanout_locked();
		}
		panel_sleep_features();
	}
	return error;
}

static int
wake_locked(bool inherited)
{
	int error;

	if (panel_paused) {
		wr(dsi + DSI_CTRL, saved_dsi_ctrl);
		__builtin_arm_dsb(15);
		delay_for_interval(2, NSEC_PER_MSEC);
	}

	if (power_state == PANEL_ASLEEP) {
		error = send_short_locked(0x11);
		if (error != 0) {
			return error;
		}
		power_state = PANEL_BLANKED;
		restore_timing = active_timing != NULL;
		eleven_bit_on = false;  /* (set again before the next DBV write) */
		delay_for_interval(120, NSEC_PER_MSEC);
	}
	if (restore_timing || inherited) {
		const uint32_t te_on[] = { 0xc0390002, 0xffff0035 };

		error = send_packets_locked(te_on, 2, false);
		if (error == 0 && restore_timing) {
			error = switch_timing_locked(active_timing);
		}
		if (error != 0) {
			if (dsi_failed || inherited) {
				return error;
			}
			say("munch-panel: timing restore failed (%d), attempting display-on\n", error);
		}
		restore_timing = false;
	}
	if (autorefresh_disabled) {
		wr(intf + TEAR_AUTOREFRESH_CONFIG, sleep_autorefresh);
		__builtin_arm_dsb(15);
		autorefresh_disabled = false;
		delay_for_interval(panel_hz == 60 ? 17 : panel_hz == 90 ? 12 : 9, NSEC_PER_MSEC);
	}
	error = send_short_locked(0x29);
	if (error == 0) {
		restore_scanout_locked();
		power_state = PANEL_AWAKE;
		panel_dark_set(false);
		if (census_call != NULL) {
			thread_call_cancel(census_call);
		}
		if (wifi_ps_call != NULL) {
			thread_call_enter1(wifi_ps_call, NULL);
		}
		if (brightness_ramp) {
			clock_interval_to_deadline(120, NSEC_PER_MSEC, &panel_dim_ready_at);
			brightness_resume = true;
			brightness_retries = 0;
		} else if (brightness >= 1) {
			(void)apply_brightness_locked((uint32_t)brightness);
		}
	}
	return error;
}

/* MiniIOMobileFramebuffer calls this for fb_sleep power changes. */
extern void hakios_cpufreq_screen(bool off) __attribute__((weak));
extern bool hakios_screen_restore_ddr(void) __attribute__((weak));
extern void hakios_screen_ddr_off(void) __attribute__((weak));

int hakios_munch_panel_power_coordinated(bool on, bool *awake);

static int
panel_power(bool on, bool *awake)
{
	int error = 0;

	lck_mtx_lock(&panel_lock);
	if (!usable) {
		error = ENXIO;
	} else if (on && power_state != PANEL_AWAKE) {
		if (hakios_screen_restore_ddr != NULL && !hakios_screen_restore_ddr()) {
				error = EIO;
		} else {
			uint64_t started = mach_absolute_time(), ns;

			error = wake_locked(false);
			if (census_call != NULL) {
				absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
				say("munch-panel: disp_census: wake took %llu ms (status %d)\n", ns / NSEC_PER_MSEC, error);
			}
			if (error != 0) {
				restore_scanout_locked();
			}
		}
	} else if (!on && power_state != PANEL_ASLEEP) {
		error = sleep_locked();
	}
	if (error == 0 && on && brightness_call != NULL) {
		thread_call_enter(brightness_call);
	}
	if (error == 0) {
		if (awake == NULL && hakios_cpufreq_screen != NULL) {
			hakios_cpufreq_screen(!on);
		} else if (awake != NULL && !on && hakios_screen_ddr_off != NULL) {
			hakios_screen_ddr_off();
		}
	}
	if (awake != NULL && (usable || power_state != PANEL_AWAKE)) {
		*awake = power_state == PANEL_AWAKE;
	}
	say("munch-panel: %s: %s (%u transfers sent, %u deferred)\n", on ? "awake" : "asleep", error == 0 ? "done" :
	    error == ENXIO ? "DSI unavailable" : "FAILED", sent, waits_long);
	lck_mtx_unlock(&panel_lock);
	return error;
}

int
hakios_munch_panel_power(bool on)
{
	return panel_power(on, NULL);
}

int
hakios_munch_panel_power_coordinated(bool on, bool *awake)
{
	return panel_power(on, awake);
}

static int
brightness_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int value, error;

	lck_mtx_lock(&panel_lock);
	value = brightness;
	lck_mtx_unlock(&panel_lock);
	error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	return value < 0 ? EINVAL : hakios_munch_panel_brightness((uint32_t)value);
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, panel_brightness, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    brightness_sysctl, "I", "the POCO F4 panel's level, 1 to 2047; -1: not set yet (panel=2)");

static void
panel_thread(__unused void *parameter, __unused wait_result_t result)
{
	static const uint32_t steps[] = { 300, 1500, 600, 2047 };

	bool ready;

	delay_for_interval(40, NSEC_PER_SEC);
	lck_mtx_lock(&panel_lock);
	ready = intf != 0 || look();
	usable = ready && level >= 2 && panel_dcs != 0 && !dsi_failed;
	ready = usable;
	lck_mtx_unlock(&panel_lock);
	if (ready && brightness_ramp) {
		thread_call_enter(brightness_call);
	} else if (ready) {
		for (unsigned i = 0; level >= 3 && i < sizeof(steps) / sizeof(steps[0]); i++) {
			int error = hakios_munch_panel_brightness(steps[i]);

			say("munch-panel: brightness %u: %s (status %#x, interrupts %#x; %u sent, %u without a moment)\n", steps[i],
			    error == 0 ? "done" : "FAILED", rd(dsi + DSI_STATUS), rd(dsi + DSI_INT_CTRL), sent, waits_long);
			if (error != 0) {
				break;
			}
			delay_for_interval(4, NSEC_PER_SEC);
		}
		/*
		 * The boot chain leaves the panel at a level of its own, and 2047 is glaring (7 November): a level that reads well
		 * indoors, until something sets another.
		 */
		if (start_level >= 1 && start_level <= BRIGHTNESS_MAX) {
			int error = hakios_munch_panel_brightness(start_level);

			say("munch-panel: the panel at %u of %u (panel_level): %s\n", start_level, BRIGHTNESS_MAX, error == 0 ? "done" : "FAILED");
		}
		if (brightness_call != NULL) {
			thread_call_enter(brightness_call);
		}
	} else {
		__atomic_store_n(&brightness_unavailable, true, __ATOMIC_RELAXED);
	}
	thread_terminate(current_thread());
}

__startup_func
static void
panel_init(void)
{
	thread_t thread;
	uint32_t backlight = 0;

	if (!hakios_soc_is("sm8250")) {
		return;
	}
	PE_parse_boot_argn("panel_pause", &panel_pause, sizeof(panel_pause));
	PE_parse_boot_argn("panel_hz", &panel_hz, sizeof(panel_hz));
	PE_parse_boot_argn("panel_dcs", &panel_dcs, sizeof(panel_dcs));
	PE_parse_boot_argn("panel", &level, sizeof(level));
	PE_parse_boot_argn("panel_hs", &hs, sizeof(hs));
	PE_parse_boot_argn("panel_11bit", &panel_11bit, sizeof(panel_11bit));
	PE_parse_boot_argn("fb_backlight", &backlight, sizeof(backlight));
	if (backlight != 0) {
		start_level = 300;
	}
	PE_parse_boot_argn("panel_level", &start_level, sizeof(start_level));
	if (level == 0 || (level >= 2 && panel_dcs == 0)) {
		return;
	}
	if (level >= 2) {
		brightness_call = thread_call_allocate_with_options(brightness_worker, NULL, THREAD_CALL_PRIORITY_KERNEL,
		    THREAD_CALL_OPTIONS_ONCE);
	}
	brightness_ramp = backlight != 0 && brightness_call != NULL;
	if (brightness_ramp) {
		start_level = MIN(MAX(start_level, 1u), (uint32_t)BRIGHTNESS_MAX);
		if (!panel_11bit) {
			start_level = 1 + (start_level - 1) * (BRIGHTNESS_PANEL_MAX - 1) / (BRIGHTNESS_MAX - 1);
		}
	}
	if (kernel_thread_start(panel_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else if (brightness_ramp) {
		__atomic_store_n(&brightness_unavailable, true, __ATOMIC_RELAXED);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, panel_init);
