/*
 * Alternate transport integration: printlndarling/hakios-thyme f5561db.
 * Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/xnu/files/bsd/dev/alioth_mdm.c), APSL 2.0.
 * Ported from xiongnemo/hakios-alioth acdb175 (devices/redmi-k40/overlays/xnu/files/bsd/dev/alioth_mdm.c), APSL 2.0.
 *
 * The adapted MHI code is licensed under the Apple Public Source License 2.0 (LICENSE.APSL).
 *
 * hakios.munch_x55.c: the POCO F4's Snapdragon X55 after its boot loader: MHI up through its SBL, and Sahara served on
 * its channels 2 and 3 with the rest of its firmware (munch_modem=6, from hakios.munch_modem.c's modem thread).
 *
 * CREDIT. The MHI host below (from "THE MHI HOST" to "END OF THE MHI HOST") is the OnePlus 8 Pro port's, taken as it is:
 * hackios-op8pro, https://github.com/dekefake/hackios-op8pro, xnu/files/bsd/sys/hk_mhi.h and xnu/files/bsd/dev/hk_mhi.c
 * (Apple Public Source License 2.0, as this repository), only put in one file. The Sahara server and the MHI
 * configuration for the X55 follow that port's xnu/files/bsd/dev/instantnoodle_modem.c (sahara_run(), sahara_packet(),
 * sahara_read_data(), the device tree's channels and event rings), which drives the same X55 on the same SoC (SM8250).
 * The glue to this phone -- its BAR, its SMMU context through hakios.wifi.c's radio space, the image files of
 * /fw/sdx55m -- is this port's.
 *
 * JopangJovan/hackios-xnu-kernel-umi 924a0a0 (MIT): native CommCenter
 * publication after DMS ONLINE and withdrawal at mission teardown.
 * munch_commcenter=1  Publish the 20F66 native CommCenter bridge on the RAM SIM profile.
 * munch_modem_ipv6=1  Select an IPv6 PDN on IP_HW0 when modem data is enabled.
 * munch_modem_sms=1  Enable WMS for the Messages bridge on the RAM SIM/data profile.
 * munch_modem_voice=1  Enable CS and IMS call control for CallKit on the RAM SMS profile.
 * munch_modem_voice_audio=1  Add the ADSP satellite and loudspeaker path to call control.
 *
 * printlndarling/hakios-thyme (MIT device layer): per-subscription NAS clients
 * and explicit subscription binding after a WDS mux bind (a630d83).
 * Its qcrild capture also identifies the DSD instance and wire binding.
 * Thyme NAS Serving System notes identify the roaming indicator (0x10).
 * Thyme e5506d1 measures each bound NAS client. OnePlus 8 Pro's
 * instantnoodle_modem.c also probes NAS Get Signal Strength (0x20).
 * The Munch standby NAS observation supplies the coarse RSSI fallback.
 * JopangJovan/hackios-xnu-kernel-umi: QMAPv5, packet service gating and a
 * run-long bearer controlled through a separate data request (APSL 2.0).
 * JopangJovan/hackios-xnu-kernel-umi (APSL 2.0): paired EFS snapshots from the
 * RAM system image and an in-place MHI handoff. dekefake/hackios-op8pro
 * (APSL 2.0): service the periodic EFS exchange and discard writes.
 * Sahara continuation follows the image-transfer loops of both ports.
 * DMS Get Software Version follows dekefake/hackios-op8pro's SDX55 notes.
 */
#include <sys/hakios.idle.h>
#include <sys/hakios.munch_commcenter.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <net/if.h>
#include <net/kpi_interface.h>
#include <net/if_var_private.h>
#include <machine/machine_routines.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <stdarg.h>

#include <sys/hakios.munch_modem_clients.h>

extern void hakios_munch_modem_progress(const char *format, ...) __printflike(1, 2);
extern void hakios_munch_modem_watch_stage(const char *stage);
extern void hakios_munch_modem_heartbeat(uint64_t events);
extern bool hakios_munch_modem_bar_live(vm_offset_t mapping, uint32_t offset);
extern void hakios_munch_modem_bhi_fingerprint(const char *label, const uint8_t *image, size_t size);
extern void hakios_munch_modem_bhi_before(void);
extern void hakios_munch_modem_bhi_after(uint64_t address, vm_offset_t va, uint64_t physical, size_t size, bool diagnostics);
extern void hakios_munch_modem_boot_status(const char *step, bool ok);
extern int hakios_munch_modem_inputs(void);
extern int hakios_munch_modem_sample_inputs(void);
extern bool hakios_munch_modem_irq_ready(void);
extern void hakios_munch_modem_irq_stop(void);
extern uint32_t hakios_munch_modem_irq_count(void);
extern bool hakios_munch_modem_irq_wait(uint32_t seen, uint32_t wait_ms);
static bool manifest_enabled;
static bool sahara_dump_enabled;
static bool x55_done_cycle_enabled;
static bool x55_mission_wait_enabled;
static bool x55_mission_cycle_enabled;
static bool x55_mission_l0;
static uint32_t x55_sahara_echo_mode;
static bool x55_sim_profile;
/* munch_modem_sim=2: the bridge only, as alioth runs its SDX55M -- the X55 starts as with munch_modem_sim=1 (manifest,
 * read-only EFS, mission), but stock CommCenter owns DMS, UIM, NAS, data, SMS and voice through the impl2 QMUX bridge;
 * the kernel opens none of its own X55 clients. */
static bool x55_bb_only;
#ifndef HAKIOS_MODEM
static bool x55_cellular_running, x55_stop_requested;
#endif
extern uint64_t kvtophys(vm_offset_t va);
extern kern_return_t thread_terminate(thread_t thread);

extern bool hakios_munch_modem_map(vm_offset_t va, uint64_t size, uint64_t align, uint64_t *address);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern void loader_log_line(const char *line);

/* ================================ THE MHI HOST (hackios-op8pro: hk_mhi.h) ================================ */
/*
 * (A kernel-side copy of wifi/lx/src/mhi_host.h of the Wi-Fi work, names renamed hk_mhi_*, for the OnePlus 8 Pro's modem (bsd/dev/instantnoodle_modem.c): the
 * Wi-Fi's host and this one are separate objects. Differences: more channels, and config.no_bhie, for a device whose secondary boot loader (SBL) does not
 * take a whole image through BHIe but runs the Sahara protocol on a channel pair of its own.)
 *
 * An MHI host: what speaks Qualcomm's "Modem Host Interface" to a PCIe device -- here the
 * QCA6390 -- over its first memory window: its boot (the secondary boot loader through BHI, the
 * whole image through BHIe), its states (READY, M0, the low-power M1/M2, the suspended M3), its
 * command ring, its event rings and the transfer rings of the channels it is asked to carry.
 *
 * Written from the MHI register and ring layouts as OpenBSD's qwx(4) (ISC licence, Stefan
 * Sperling) and Linux's MHI host describe them; no code of Linux's MHI host (GPL) is used. It
 * knows nothing of any kernel: everything it needs of one -- registers, memory the device can
 * reach, time, a lock -- comes through struct hk_mhi_ops, so that it runs the same on the phone
 * (wifi/lx/src/lx_mhi.c gives it Linux's MHI interface for ath11k) and in a test on any computer
 * against a device simulated in software (tools/mhi-test).
 */


#define HK_MHI_CHANNELS	32
#define HK_MHI_EVENT_RINGS	17

/* execution environments (BHI_EXECENV, EE events) and states (MHISTATUS, state change events) */
enum { HK_MHI_EE_PBL, HK_MHI_EE_SBL, HK_MHI_EE_AMSS, HK_MHI_EE_RDDM, HK_MHI_EE_WFW, HK_MHI_EE_PTHRU,
	HK_MHI_EE_EDL, HK_MHI_EE_FP };
enum { HK_MHI_STATE_RESET, HK_MHI_STATE_READY, HK_MHI_STATE_M0, HK_MHI_STATE_M1, HK_MHI_STATE_M2,
	HK_MHI_STATE_M3, HK_MHI_STATE_M3_FAST, HK_MHI_STATE_BHI, HK_MHI_STATE_SYS_ERR = 0xff };

/* What the host tells whoever runs it (status()). */
enum hk_mhi_status { HK_MHI_MISSION, HK_MHI_SYS_ERROR, HK_MHI_RDDM };

struct hk_mhi_ops {
	uint32_t (*read)(void *context, uint32_t offset);		/* of the window */
	void	(*write)(void *context, uint32_t offset, uint32_t value);
	/* zeroed memory the device can reach, at *address for it; aligned to `align` (a power of two) */
	void	*(*dma_alloc)(void *context, size_t size, size_t align, uint64_t *address);
	void	(*dma_free)(void *context, void *memory, size_t size);
	uint64_t (*nanoseconds)(void *context);			/* never goes back */
	/* the host's lock: held by it while it changes its state, given up while it waits */
	void	(*lock)(void *context);
	void	(*unlock)(void *context);
	void	(*pause)(void *context, unsigned microseconds);		/* called without the lock */
	void	(*random)(void *context, void *bytes, size_t length);
	void	(*say)(void *context, const char *line);
	/* without the lock: */
	void	(*status)(void *context, enum hk_mhi_status what);
	void	(*receive)(void *context, unsigned channel, const void *data, size_t length);
};

struct hk_mhi_channel_config {
	uint32_t number;		/* the device's channel number */
	uint32_t elements;		/* of its transfer ring */
	uint32_t event_ring;		/* which of the event rings its completions go to */
	bool inbound;			/* from the device (buffers are posted for it) */
	uint32_t ee_mask;		/* the execution environments it runs in (bit per EE): started when the device enters one */
	uint32_t burst;			/* BRSTMODE of its context (0: the host's default, 2 disabled), 3 for a hardware channel (device tree doorbell-mode 3) */
};

struct hk_mhi_event_config {
	uint32_t elements;
	uint32_t vector;		/* the MSI vector the device raises for it */
	uint32_t moderation_ms;
	bool control;			/* state changes and command completions come here */
	bool offload;			/* another client's ring (satellite, IPA): its context is left empty and nothing is allocated or rung */
};

struct hk_mhi_config {
	uint32_t max_channels;		/* of the channel context array */
	uint32_t timeout_ms;
	uint32_t buffer_length;		/* of an inbound channel's buffers */
	unsigned channel_count, event_count;
	struct hk_mhi_channel_config channels[HK_MHI_CHANNELS];
	struct hk_mhi_event_config events[HK_MHI_EVENT_RINGS];
	const uint8_t *image;		/* the device's firmware, its secondary boot loader in front */
	size_t image_length;
	size_t sbl_length;		/* what BHI loads of it */
	size_t segment_length;		/* BHIe's pieces of it */
	uint64_t iova_start, iova_stop;	/* what the device may reach */
	unsigned hw_event_rings;		/* MHICFG's NHWER: how many of the last event rings are the hardware's */
	bool no_bhie;			/* no BHIe: the SBL's own channels are the end of the boot (the Sahara channels of an SDX55) */
};

struct hk_mhi_ring {
	uint8_t *base;
	uint64_t address;		/* the device's */
	uint32_t elements;
	uint32_t rp, wp;		/* as the host has them: element indices */
};

struct hk_mhi_channel {
	const struct hk_mhi_channel_config *config;
	struct hk_mhi_ring ring;
	uint8_t *buffers;		/* a buffer of buffer_length (inbound) or the largest send (outbound) per element */
	uint64_t buffers_address;
	uint32_t buffer_length;
	uint32_t command_status;	/* the last command's completion code; 0: none yet */
	bool running;
	bool busy;			/* its completions are being handed on */
};

struct hk_mhi {
	const struct hk_mhi_ops *ops;
	void *context;
	struct hk_mhi_config config;

	bool allocated, powered, mission, failed;
	bool mission_told;		/* the device's own event says its mission has begun (the register says it earlier) */
	bool amss_event;
	unsigned rung_again;		/* doorbells rung again for a command not completed */
	volatile uint32_t ee, state;	/* as the device last said */
	volatile uint32_t sfr_status;	/* the completion code of the last MHI_CMD_SFR_CFG; 0: none yet */
	uint32_t bhi, bhie, channel_doorbells, event_doorbells;
	unsigned wakes;			/* votes for the device to stay out of M1/M2 */
	unsigned bandwidth_requests;
	uint32_t bhi_last_status;
	unsigned bhi_status_changes;
	uint64_t bhi_started;
	uint64_t serviced;		/* events handled, all rings */

	uint8_t *channel_contexts, *event_contexts, *command_context;
	uint64_t channel_contexts_address, event_contexts_address, command_context_address;
	struct hk_mhi_ring events[HK_MHI_EVENT_RINGS];
	bool event_busy[HK_MHI_EVENT_RINGS];
	bool event_again[HK_MHI_EVENT_RINGS];
	struct hk_mhi_ring commands;
	struct hk_mhi_channel channels[HK_MHI_CHANNELS];

	uint8_t *image;			/* the firmware where the device reads it, and BHIe's table of its pieces */
	uint64_t image_address;
	size_t image_size;
	uint8_t *vectors;
	uint64_t vectors_address;
	size_t vectors_size;
};

/* Memory for everything, once (it is kept for the next power-up). 0, or an errno. */
int	hk_mhi_init(struct hk_mhi *host, const struct hk_mhi_ops *ops, void *context, const struct hk_mhi_config *config);
/* The device booted into its mission (the channels for it started): 0, or an errno. */
/* With no_bhie: the device is in its mission (EE AMSS) after its SBL: the channels for it started. 0, or an errno. */
int	hk_mhi_start_mission(struct hk_mhi *host);
/* A buffer for the device's failure reason string (MHI_CMD_SFR_CFG). 0, or an errno. */
int	hk_mhi_sfr_config(struct hk_mhi *host, uint64_t address, uint32_t length);
int	hk_mhi_sat_context(struct hk_mhi *host, bool event, uint32_t id, uint64_t base, uint64_t size);
int	hk_mhi_sat_command(struct hk_mhi *host, uint32_t number, bool start);
void	hk_mhi_channel_state(struct hk_mhi *host, uint32_t number, uint32_t *context_state, uint64_t *context_rp, uint64_t *context_wp, uint32_t *host_rp, uint32_t *host_wp, uint32_t *elements);
/* The device reset (MHICTRL.RESET), the channels stopped. */
void	hk_mhi_power_down(struct hk_mhi *host);
/* An interrupt: vector v of the host's (its BHI vector is 0); or nothing came, and everything is looked at (-1). */
void	hk_mhi_interrupt(struct hk_mhi *host, int vector);
/* A datagram on an outbound channel; waits for room up to the timeout. 0, or an errno. */
int	hk_mhi_send(struct hk_mhi *host, unsigned channel, const void *data, size_t length);
/* The device kept out of its low-power states while a vote stands; get waits for it to be in M0 (0, or ETIMEDOUT). */
int	hk_mhi_wake_get(struct hk_mhi *host);
void	hk_mhi_wake_put(struct hk_mhi *host);
/* M3 and back. 0, or an errno. */
int	hk_mhi_suspend(struct hk_mhi *host);
int	hk_mhi_resume(struct hk_mhi *host);
/* Ask the device for its crash dump mode (RDDM). 0, or an errno. */
int	hk_mhi_force_rddm(struct hk_mhi *host);

/* the registers (offsets in the window), for the host and its tests */
#define MHI_REG_MHIVER		0x08
#define MHI_REG_MHICFG		0x10
#define MHI_REG_CHDBOFF		0x18
#define MHI_REG_ERDBOFF		0x20
#define MHI_REG_BHIOFF		0x28
#define MHI_REG_BHIEOFF		0x2c
#define MHI_REG_MHICTRL		0x38
#define MHI_REG_MHISTATUS	0x48
#define MHI_REG_CCABAP		0x58
#define MHI_REG_ECABAP		0x60
#define MHI_REG_CRCBAP		0x68
#define MHI_REG_CRDB		0x70
#define MHI_REG_CTRLBASE	0x80
#define MHI_REG_CTRLLIMIT	0x88
#define MHI_REG_DATABASE	0x98
#define MHI_REG_DATALIMIT	0xa0
#define MHI_REG_SOC_RESET	0xb0
#define MHI_CTRL_RESET		(1u << 1)
#define MHI_STATUS_READY	(1u << 0)
#define MHI_STATUS_SYSERR	(1u << 2)
/* BHI's, from BHIOFF; BHIe's, from BHIEOFF */
#define MHI_BHI_IMGADDR_LOW	0x08
#define MHI_BHI_IMGADDR_HIGH	0x0c
#define MHI_BHI_IMGSIZE		0x10
#define MHI_BHI_IMGTXDB		0x18
#define MHI_BHI_INTVEC		0x20
#define MHI_BHI_EXECENV		0x28
#define MHI_BHI_STATUS		0x2c
#define MHI_BHI_ERRCODE		0x30
#define MHI_BHI_ERRDBG1		0x34
#define MHI_BHI_ERRDBG2		0x38
#define MHI_BHI_ERRDBG3		0x3c
#define MHI_BHIE_TXVECADDR_LOW	0x2c
#define MHI_BHIE_TXVECADDR_HIGH	0x30
#define MHI_BHIE_TXVECSIZE	0x34
#define MHI_BHIE_TXVECDB	0x3c
#define MHI_BHIE_TXVECSTATUS	0x44
#define MHI_BHIE_RXVECADDR_LOW	0x60
#define MHI_BHIE_RXVECSTATUS	0x78
#define MHI_WAKE_DOORBELL	127	/* the channel doorbell that holds the device awake */
/* ring elements: 16 bytes, an address and two words */
#define MHI_ELEMENT		16
#define MHI_TYPE_TRANSFER	0x02
#define MHI_TYPE_RESET_CHAN	0x10
#define MHI_TYPE_STOP_CHAN	0x11
#define MHI_TYPE_START_CHAN	0x12
#define MHI_TYPE_STATE_CHANGE	0x20
#define MHI_TYPE_CMD_DONE	0x21
#define MHI_TYPE_TX		0x22
#define MHI_TYPE_EE		0x40
#define MHI_TYPE_BANDWIDTH	0x50
#define MHI_CODE_SUCCESS	0x1
#define MHI_CODE_EOT		0x2
#define MHI_CODE_OVERFLOW	0x3
#define MHI_CODE_EOB		0x4
#define MHI_CODE_DB_MODE	0x6
#define MHI_TRE_IEOB		(1u << 8)
#define MHI_TRE_IEOT		(1u << 9)
/* the contexts: 44 bytes each, as the device reads them (little endian, packed) */
#define MHI_CONTEXT		44


/* ================================ (hackios-op8pro: hk_mhi.c) ================================ */
/*
 * (A kernel-side copy of wifi/lx/src/mhi_host.c, renamed hk_mhi_*; see hk_mhi.h for what differs: no_bhie, and a power-up that stops in SBL then.)
 *
 * The MHI host (mhi_host.h): a device's boot over BHI and BHIe, its states, its rings.
 *
 * The device is told where four kinds of things are in the host's memory, which it reads and writes
 * by itself: a context per channel, per event ring and for the command ring (44 bytes each: a
 * ring's base, length, read and write pointers, and what kind of ring it is), and the rings, of
 * 16-byte elements. On a transfer or command ring the host writes elements and moves the write
 * pointer, the device reads and moves the read pointer; on an event ring it is the other way
 * round. After moving a pointer the side that moved it rings the other's doorbell (a register of
 * the window, 64 bits wide, the new pointer in it); the device's doorbell for the host is an MSI.
 *
 * A boot from the primary boot loader (EE PBL), as Linux's host does it with "fbc_download":
 *   1. BHI: the first sbl_length bytes of the image are pointed to, and a transaction number
 *      written; BHI_STATUS says when they are taken;
 *   2. the secondary boot loader runs, and says READY: the host writes where its contexts are
 *      (the MMIO setup), gives the event rings their elements and asks for M0;
 *   3. in EE SBL, BHIe: a table of the whole image's pieces, and another transaction number;
 *   4. the image runs (EE AMSS, "mission mode"): the channels whose environments that is are
 *      started with a command each, and the inbound ones given buffers.
 * Waiting is done by looking -- the registers, the event rings -- every 200 us, whether or not
 * interrupts come; with them, a waiter is done sooner.
 *
 * The device may go to M1 by itself when it has nothing to do; the host then sends it to M2
 * unless somebody wants it awake (hk_mhi_wake_get(): the wake doorbell held). Doorbells other
 * than that one are rung only in M0 (the QCA6390: "mhi,m2-no-db-access" in Android's tree).
 */

#define PAUSE_US	200
#define CHANNEL_STATE_ENABLED	1
#define BURST_DISABLED		2u
#define EVENT_RING_VALID	1

static void
say(struct hk_mhi *h, const char *format, ...)
{
	char line[240];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	h->ops->say(h->context, line);
}

static uint32_t
rd(struct hk_mhi *h, uint32_t offset)
{
	return (h->ops->read(h->context, offset));
}

static void
wr(struct hk_mhi *h, uint32_t offset, uint32_t value)
{
	h->ops->write(h->context, offset, value);
}

/* a 64-bit doorbell: high word first, the low word rings it */
/*
 * Order against the device: it is no observer of this processor's inner domain, so a "dmb ish"
 * (a C fence) does not order the rings' memory against a doorbell, nor the device's writes
 * against our reads of them (Linux: wmb() and rmb(), dsb).
 */
static inline void
device_fence(void)
{
#if defined(__aarch64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static void
doorbell(struct hk_mhi *h, uint32_t offset, uint64_t value)
{
	device_fence();				/* (what the pointer covers is in memory first) */
	wr(h, offset + 4, (uint32_t)(value >> 32));
	wr(h, offset, (uint32_t)value);
}

static uint64_t
now_ms(struct hk_mhi *h)
{
	return (h->ops->nanoseconds(h->context) / 1000000u);
}

/* ---- contexts: little-endian words at fixed offsets ------------------------------------------------ */

static void
put32(uint8_t *at, uint32_t value)
{
	memcpy(at, &value, 4);
}

static void
put64(uint8_t *at, uint64_t value)
{
	memcpy(at, &value, 8);
}

/* (what the device writes: two loads of 32 bits, low first; its pointers stay below 4 GB here) */
static uint64_t
get64(const uint8_t *at)
{
	uint32_t low = *(const volatile uint32_t *)at, high = *(const volatile uint32_t *)(at + 4);

	return ((uint64_t)high << 32 | low);
}

static struct hk_mhi_channel *waiting_channel;
#define CTX_CFG		0
#define CTX_TYPE	4
#define CTX_INDEX	8
#define CTX_RBASE	12
#define CTX_RLEN	20
#define CTX_RP		28
#define CTX_WP		36

static uint8_t *
channel_context(struct hk_mhi *h, uint32_t number)
{
	return (h->channel_contexts + (size_t)number * MHI_CONTEXT);
}

static uint8_t *
event_context(struct hk_mhi *h, unsigned ring)
{
	return (h->event_contexts + (size_t)ring * MHI_CONTEXT);
}

/* ---- rings ---------------------------------------------------------------------------------------- */

static uint8_t *
element(struct hk_mhi_ring *r, uint32_t index)
{
	return (r->base + (size_t)index * MHI_ELEMENT);
}

static uint64_t
element_address(struct hk_mhi_ring *r, uint32_t index)
{
	return (r->address + (uint64_t)index * MHI_ELEMENT);
}

static uint32_t
next(struct hk_mhi_ring *r, uint32_t index)
{
	return (index + 1 == r->elements ? 0 : index + 1);
}

/* the element the device's pointer names; ~0u if it names none of the ring's */
static uint32_t
index_of(struct hk_mhi_ring *r, uint64_t address)
{
	if (address < r->address || address >= r->address + (uint64_t)r->elements * MHI_ELEMENT ||
	    (address - r->address) % MHI_ELEMENT != 0) {
		return (~0u);
	}
	return ((uint32_t)((address - r->address) / MHI_ELEMENT));
}

static void
write_element(uint8_t *e, uint64_t pointer, uint32_t word0, uint32_t word1)
{
	put64(e, pointer);
	put32(e + 8, word0);
	put32(e + 12, word1);
}

static bool
ring_alloc(struct hk_mhi *h, struct hk_mhi_ring *r, uint32_t elements)
{
	size_t size = (size_t)elements * MHI_ELEMENT;

	/* a ring is aligned to its size, rounded up to a power of two (the device's address arithmetic) */
	size_t align = MHI_ELEMENT;

	while (align < size) {
		align <<= 1;
	}
	r->base = h->ops->dma_alloc(h->context, size, align, &r->address);
	r->elements = elements;
	r->rp = r->wp = 0;
	return (r->base != NULL);
}

/* ---- memory, once --------------------------------------------------------------------------------- */

int
hk_mhi_init(struct hk_mhi *h, const struct hk_mhi_ops *ops, void *context, const struct hk_mhi_config *config)
{
	size_t vectors;

	if (h->allocated) {
		return (0);
	}
	memset(h, 0, sizeof(*h));
	h->ops = ops;
	h->context = context;
	h->config = *config;
	if (config->channel_count > HK_MHI_CHANNELS || config->event_count == 0 || config->event_count > HK_MHI_EVENT_RINGS ||
	    config->image == NULL || config->image_length == 0 || config->segment_length == 0 || config->max_channels == 0) {
		say(h, "mhi: the controller's description is not one this host takes");
		return (EINVAL);
	}
	for (unsigned c = 0; c < config->channel_count; c++) {
		if (config->channels[c].number >= config->max_channels || config->channels[c].event_ring >= config->event_count ||
		    config->channels[c].elements < 2) {
			say(h, "mhi: channel %u is not one this host takes", config->channels[c].number);
			return (EINVAL);
		}
	}
	h->channel_contexts = ops->dma_alloc(context, (size_t)config->max_channels * MHI_CONTEXT, 64, &h->channel_contexts_address);
	h->event_contexts = ops->dma_alloc(context, (size_t)config->event_count * MHI_CONTEXT, 64, &h->event_contexts_address);
	h->command_context = ops->dma_alloc(context, MHI_CONTEXT, 64, &h->command_context_address);
	if (h->channel_contexts == NULL || h->event_contexts == NULL || h->command_context == NULL ||
	    !ring_alloc(h, &h->commands, 32)) {
		return (ENOMEM);
	}
	for (unsigned e = 0; e < config->event_count; e++) {
		if (config->events[e].offload) {
			continue;
		}
		if (!ring_alloc(h, &h->events[e], config->events[e].elements)) {
			return (ENOMEM);
		}
	}
	for (unsigned c = 0; c < config->channel_count; c++) {
		struct hk_mhi_channel *ch = &h->channels[c];

		ch->config = &h->config.channels[c];
		ch->buffer_length = config->buffer_length;
		if (!ring_alloc(h, &ch->ring, ch->config->elements)) {
			return (ENOMEM);
		}
		ch->buffers = ops->dma_alloc(context, (size_t)ch->buffer_length * ch->config->elements, 64, &ch->buffers_address);
		if (ch->buffers == NULL) {
			return (ENOMEM);
		}
	}
	/* the image where the device reads it, and the table of its pieces: BHIe takes the whole image */
	h->image_size = config->image_length;
	h->image = ops->dma_alloc(context, h->image_size, 4096, &h->image_address);
	vectors = (config->image_length + config->segment_length - 1) / config->segment_length;
	h->vectors_size = vectors * 16;
	h->vectors = ops->dma_alloc(context, h->vectors_size, 4096, &h->vectors_address);
	if (h->image == NULL || h->vectors == NULL) {
		return (ENOMEM);
	}
	memcpy(h->image, config->image, config->image_length);
	for (size_t v = 0; v < vectors; v++) {
		size_t at = v * config->segment_length, length = config->image_length - at;

		put64(h->vectors + 16 * v, h->image_address + at);
		put64(h->vectors + 16 * v + 8, length < config->segment_length ? length : config->segment_length);
	}
	h->allocated = true;
	say(h, "mhi: %u channel and %u event ring(s) set up; the image (%zu bytes, %zu pieces) is where the device reads it",
	    config->channel_count, config->event_count, config->image_length, vectors);
	return (0);
}

/* ---- the device's state -------------------------------------------------------------------------- */

static uint32_t
device_state(struct hk_mhi *h)
{
	return (rd(h, MHI_REG_MHISTATUS) >> 8 & 0xff);
}

static uint32_t
device_ee(struct hk_mhi *h)
{
	return (h->bhi != 0 && h->bhi != UINT32_MAX ? rd(h, h->bhi + MHI_BHI_EXECENV) : UINT32_MAX);
}

static void
set_state(struct hk_mhi *h, uint32_t state)
{
	uint32_t control = rd(h, MHI_REG_MHICTRL);

	wr(h, MHI_REG_MHICTRL, (control & ~(0xffu << 8)) | state << 8);
}

static bool
in_mission(uint32_t ee)
{
	return (ee == HK_MHI_EE_AMSS || ee == HK_MHI_EE_WFW || ee == HK_MHI_EE_FP);
}

static void
ring_doorbells(struct hk_mhi *h)
{
	for (unsigned e = 0; e < h->config.event_count; e++) {
		if (h->config.events[e].offload) {
			continue;
		}
		doorbell(h, h->event_doorbells + 8 * e, get64(event_context(h, e) + CTX_WP));
	}
	for (unsigned c = 0; c < h->config.channel_count; c++) {
		struct hk_mhi_channel *ch = &h->channels[c];

		if (ch->running) {
			doorbell(h, h->channel_doorbells + 8 * ch->config->number, element_address(&ch->ring, ch->ring.wp));
		}
	}
}

/* ---- events ---------------------------------------------------------------------------------------- */

static struct hk_mhi_channel *
channel_numbered(struct hk_mhi *h, uint32_t number)
{
	for (unsigned c = 0; c < h->config.channel_count; c++) {
		if (h->channels[c].config->number == number) {
			return (&h->channels[c]);
		}
	}
	return (NULL);
}

static void
state_changed(struct hk_mhi *h, uint32_t state)
{
	h->state = state;
	switch (state) {
	case HK_MHI_STATE_M0:
		if (h->mission) {
			ring_doorbells(h);		/* (what was put on a ring meanwhile) */
		}
		break;
	case HK_MHI_STATE_M1:
		/* the device is idle: to M2, unless somebody holds it awake (then it comes back to M0 by itself) */
		if (h->wakes == 0) {
			set_state(h, HK_MHI_STATE_M2);
			h->state = HK_MHI_STATE_M2;
		}
		break;
	case HK_MHI_STATE_SYS_ERR:
		h->failed = true;
		break;
	default:
		break;
	}
}

/*
 * One event ring: everything the device has put there since the last look, handled, and the
 * elements given back. Datagrams are handed on without the lock (an ops->receive() that is under
 * way leaves the ring to its caller, who looks again).
 */
static bool
service_ring(struct hk_mhi *h, unsigned e, unsigned budget)
{
	struct hk_mhi_ring *r = &h->events[e];
	uint8_t *ctx = event_context(h, e);
	bool told_mission = false, told_error = false, told_rddm = false;
	unsigned processed = 0;

	if (h->event_busy[e]) {
		h->event_again[e] = true;
		return false;
	}
	h->event_busy[e] = true;
	do {
		uint32_t until;

		h->event_again[e] = false;
		until = index_of(r, get64(ctx + CTX_RP));
		if (until == ~0u) {
			break;
		}
		device_fence();				/* (the elements are read after the pointer to them) */
		while (r->rp != until && (budget == 0 || processed < budget)) {
			uint8_t *ev = element(r, r->rp);
			uint64_t pointer;
			uint32_t word0, word1, type, code, length, number;
			struct hk_mhi_channel *ch;
			bool complete = true;

			memcpy(&pointer, ev, 8);
			memcpy(&word0, ev + 8, 4);
			memcpy(&word1, ev + 12, 4);
			type = word1 >> 16 & 0xff;
			code = word0 >> 24;
			length = word0 & 0xffff;
			number = word1 >> 24;
			switch (type) {
			case MHI_TYPE_STATE_CHANGE:
				state_changed(h, code);
				told_error |= code == HK_MHI_STATE_SYS_ERR;
				break;
			case MHI_TYPE_EE:
				h->ee = code;
				if (in_mission(code) && !h->mission) {
					h->mission = told_mission = true;
				}
				h->mission_told |= in_mission(code);
				h->amss_event = code == HK_MHI_EE_AMSS;
				told_rddm |= code == HK_MHI_EE_RDDM;
				break;
			case MHI_TYPE_CMD_DONE: {
				uint32_t at = index_of(&h->commands, pointer), command;

				if (at == ~0u) {
					say(h, "mhi: a command's completion for no command of ours (%#llx)", (unsigned long long)pointer);
					break;
				}
				memcpy(&command, element(&h->commands, at) + 12, 4);
				if ((command >> 16 & 0xff) == 73) {
					h->sfr_status = code;           /* (the subsystem failure reason buffer's configuration, MHI_CMD_SFR_CFG) */
				} else if ((ch = channel_numbered(h, command >> 24)) != NULL) {
					ch->command_status = code;
				} else if (waiting_channel != NULL && waiting_channel->config->number == command >> 24) {
					waiting_channel->command_status = code;         /* (a channel of the DSP's: hk_mhi_sat_command()) */
				}
				h->commands.rp = next(&h->commands, at);
				break;
			}
			case MHI_TYPE_TX: {
				uint32_t at;

				if ((ch = channel_numbered(h, number)) == NULL || !ch->running) {
					say(h, "mhi: a transfer's completion on channel %u, which is not ours or not running", number);
					break;
				}
				if (code == MHI_CODE_DB_MODE) {
					doorbell(h, h->channel_doorbells + 8 * number, element_address(&ch->ring, ch->ring.wp));
					break;
				}
				if (code != MHI_CODE_EOT && code != MHI_CODE_EOB && code != MHI_CODE_OVERFLOW) {
					say(h, "mhi: channel %u: completion code %#x", number, code);
					break;
				}
				if ((at = index_of(&ch->ring, pointer)) == ~0u) {
					say(h, "mhi: channel %u: a completion for no element of its ring", number);
					break;
				}
				/* every element up to and with the one named is done; the last holds `length` bytes */
				while (ch->ring.rp != next(&ch->ring, at) && (budget == 0 || processed < budget)) {
					uint32_t done = ch->ring.rp;
					uint32_t got = done == at ? length : ch->buffer_length;
					uint64_t where;
					uint8_t *buffer;

					ch->ring.rp = next(&ch->ring, done);
					if (!ch->config->inbound) {
						continue;
					}
					processed++;
					/* (which buffer: the element says; buffers move round the ring as they are given back) */
					memcpy(&where, element(&ch->ring, done), 8);
					if (where < ch->buffers_address || where - ch->buffers_address >=
					    (uint64_t)ch->buffer_length * ch->config->elements ||
					    (where - ch->buffers_address) % ch->buffer_length != 0) {
						say(h, "mhi: channel %u: an element names no buffer of ours", number);
						continue;
					}
					buffer = ch->buffers + (where - ch->buffers_address);
					if (got > ch->buffer_length || (code == MHI_CODE_OVERFLOW && done == at)) {
						say(h, "mhi: channel %u: more came than a buffer holds: dropped", number);
					} else if (h->ops->receive != NULL) {
						h->ops->unlock(h->context);
						h->ops->receive(h->context, number, buffer, got);
						h->ops->lock(h->context);
					}
					if (sahara_dump_enabled && h->config.no_bhie && number == 3) {
						bzero(buffer, ch->buffer_length);
					}
					/* the buffer back on the ring */
					write_element(element(&ch->ring, ch->ring.wp), where, ch->buffer_length,
					    MHI_TRE_IEOT | MHI_TYPE_TRANSFER << 16);
					ch->ring.wp = next(&ch->ring, ch->ring.wp);
				}
				if (ch->config->inbound) {
					complete = ch->ring.rp == next(&ch->ring, at);
					put64(channel_context(h, number) + CTX_WP, element_address(&ch->ring, ch->ring.wp));
					if (h->state == HK_MHI_STATE_M0) {
						doorbell(h, h->channel_doorbells + 8 * number, element_address(&ch->ring, ch->ring.wp));
					}
				}
				break;
			}
			case MHI_TYPE_BANDWIDTH:
				h->bandwidth_requests++;	/* Count link speed requests without changing speed. */
				break;
			default:
				say(h, "mhi: event ring %u: an event of type %#x", e, type);
				break;
			}
			/* Leave a partially drained completion in place for the next poll. */
			if (!complete) {
				break;
			}
			h->serviced++;
			processed++;
			r->rp = next(r, r->rp);
			r->wp = next(r, r->wp);
		}
		put64(ctx + CTX_WP, element_address(r, r->wp));
		if (h->state == HK_MHI_STATE_M0 || !h->mission) {
			doorbell(h, h->event_doorbells + 8 * e, element_address(r, r->wp));
		}
	} while (h->event_again[e] && (budget == 0 || processed < budget));
	h->event_busy[e] = false;

	if (told_mission || told_error || told_rddm) {
		h->ops->unlock(h->context);
		if (told_mission) {
			h->ops->status(h->context, HK_MHI_MISSION);
		}
		if (told_error) {
			h->ops->status(h->context, HK_MHI_SYS_ERROR);
		}
		if (told_rddm) {
			h->ops->status(h->context, HK_MHI_RDDM);
		}
		h->ops->lock(h->context);
	}
	return budget != 0 && processed >= budget;
}

/*
 * The BHI vector: what the device's state and environment are now, from its registers (which
 * say what the events say, and are looked at in case an event or its interrupt went missing).
 */
static void
service_bhi(struct hk_mhi *h)
{
	uint32_t ee = device_ee(h), state = device_state(h);
	bool error = false, rddm = false, told_mission = false;

	if (ee == ~0u) {
		return;				/* (no BHI yet, or the link is down: everything reads all ones) */
	}
	if (ee == HK_MHI_EE_RDDM && h->ee != HK_MHI_EE_RDDM) {
		h->ee = ee;
		rddm = h->powered;
	} else if (h->powered && !h->mission) {
		h->ee = ee;
		if (in_mission(ee) && h->channel_doorbells != 0) {
			h->mission = told_mission = true;
		}
	}
	if (h->powered && h->channel_doorbells != 0 && state != h->state &&
	    (state <= HK_MHI_STATE_M3 || state == HK_MHI_STATE_SYS_ERR)) {
		error = state == HK_MHI_STATE_SYS_ERR;
		state_changed(h, state);
	}
	if (error || rddm || told_mission) {
		h->ops->unlock(h->context);
		h->ops->status(h->context, told_mission ? HK_MHI_MISSION : rddm ? HK_MHI_RDDM : HK_MHI_SYS_ERROR);
		h->ops->lock(h->context);
	}
}

static bool
service_all(struct hk_mhi *h, unsigned budget)
{
	bool saturated = false;

	service_bhi(h);
	if (h->channel_doorbells != 0) {		/* (the rings are the device's to write once the MMIO is set up) */
		for (unsigned e = 0; e < h->config.event_count; e++) {
			if (!h->config.events[e].offload) {
				saturated |= service_ring(h, e, budget);
			}
		}
	}
	return saturated;
}

void
hk_mhi_interrupt(struct hk_mhi *h, int vector)
{
	if (!h->allocated) {
		return;
	}
	h->ops->lock(h->context);
	if (vector < 0) {
		service_all(h, 0);
	} else if (vector == 0) {
		service_bhi(h);
	} else {
		for (unsigned e = 0; e < h->config.event_count && h->channel_doorbells != 0; e++) {
			if (!h->config.events[e].offload && h->config.events[e].vector == (uint32_t)vector) {
				service_ring(h, e, 0);
			}
		}
	}
	h->ops->unlock(h->context);
}

/*
 * Until `done(h)` or the timeout: looking at everything every PAUSE_US, the lock given up in
 * between. Called and returns with the lock held. 0, or ETIMEDOUT.
 */
static int
wait_for(struct hk_mhi *h, bool (*done)(struct hk_mhi *), uint32_t ms)
{
	uint64_t until = now_ms(h) + ms;

	for (;;) {
		service_all(h, 0);
		if (done(h)) {
			return (0);
		}
		if (now_ms(h) > until) {
			return (ETIMEDOUT);
		}
		h->ops->unlock(h->context);
		h->ops->pause(h->context, PAUSE_US);
		h->ops->lock(h->context);
	}
}

/* ---- commands ------------------------------------------------------------------------------------- */

static bool waiting_command_done(struct hk_mhi *h);
static struct hk_mhi_channel *waiting_channel;

static bool
waiting_command_done(struct hk_mhi *h)
{
	return (waiting_channel->command_status != 0 || h->failed);
}

/*
 * A command's completion waited for; the doorbells (the command ring's, the event rings') rung
 * again every 100 ms meanwhile, as one rung while the device was still on its way can be lost --
 * ringing one again with the same pointer asks nothing new.
 */
static int
command_wait(struct hk_mhi *h)
{
	uint64_t until = now_ms(h) + h->config.timeout_ms, rung = now_ms(h);

	for (;;) {
		service_all(h, 0);
		if (waiting_command_done(h)) {
			return (0);
		}
		if (now_ms(h) > until) {
			return (ETIMEDOUT);
		}
		if (now_ms(h) - rung >= 100) {
			rung = now_ms(h);
			h->rung_again++;
			for (unsigned e = 0; e < h->config.event_count; e++) {
				if (!h->config.events[e].offload) {
					doorbell(h, h->event_doorbells + 8 * e, element_address(&h->events[e], h->events[e].wp));
				}
			}
			doorbell(h, MHI_REG_CRDB, element_address(&h->commands, h->commands.wp));
		}
		h->ops->unlock(h->context);
		h->ops->pause(h->context, PAUSE_US);
		h->ops->lock(h->context);
	}
}

static int
command(struct hk_mhi *h, struct hk_mhi_channel *ch, uint32_t type)
{
	uint32_t at = h->commands.wp;
	int error;

	if (next(&h->commands, at) == h->commands.rp) {
		return (EBUSY);
	}
	write_element(element(&h->commands, at), 0, 0, ch->config->number << 24 | type << 16);
	h->commands.wp = next(&h->commands, at);
	put64(h->command_context + CTX_WP, element_address(&h->commands, h->commands.wp));
	ch->command_status = 0;
	doorbell(h, MHI_REG_CRDB, element_address(&h->commands, h->commands.wp));
	waiting_channel = ch;
	error = command_wait(h);
	if (error == 0 && ch->command_status != MHI_CODE_SUCCESS) {
		say(h, "mhi: channel %u: command %#x completed with %#x", ch->config->number, type, ch->command_status);
		error = EIO;
	}
	return (error);
}

/*
 * For channels another processor drives (the audio DSP's, "offload" in the device tree; instantnoodle_modem.c's satellite): their context entries say only where that one keeps the real
 * context ("generic", type 0xA: Android's mhi_satellite.c, mhi_device_configure()), and the channel is started or reset by a command as any other. Not on a channel of this host's.
 */
int
hk_mhi_sat_context(struct hk_mhi *h, bool event, uint32_t id, uint64_t base, uint64_t size)
{
	uint8_t *ctx;

	if (!h->allocated || id >= (event ? h->config.event_count : h->config.max_channels)) {
		return (EINVAL);
	}
	ctx = event ? event_context(h, id) : channel_context(h, id);
	put32(ctx + 0, 0);
	put32(ctx + 4, 0xa);
	put32(ctx + 8, 0);
	put64(ctx + 12, base);
	put64(ctx + 20, size);
	put64(ctx + 28, 0);
	put64(ctx + 36, 0);
	return (0);
}

int
hk_mhi_sat_command(struct hk_mhi *h, uint32_t number, bool start)
{
	static struct hk_mhi_channel_config config;
	static struct hk_mhi_channel channel;
	int error;

	if (!h->allocated || !h->powered) {
		return (ENXIO);
	}
	h->ops->lock(h->context);
	config.number = number;
	channel.config = &config;
	error = command(h, &channel, start ? MHI_TYPE_START_CHAN : MHI_TYPE_RESET_CHAN);
	h->ops->unlock(h->context);
	return (error);
}

/* ---- channels ------------------------------------------------------------------------------------- */

static int
channel_start(struct hk_mhi *h, struct hk_mhi_channel *ch)
{
	uint8_t *ctx = channel_context(h, ch->config->number);
	uint32_t cfg;
	int error;

	ch->ring.rp = ch->ring.wp = 0;
	memcpy(&cfg, ctx + CTX_CFG, 4);
	put32(ctx + CTX_CFG, (cfg & ~0xffffu) | (ch->config->burst != 0 ? ch->config->burst : BURST_DISABLED) << 8 | CHANNEL_STATE_ENABLED);
	put32(ctx + CTX_TYPE, ch->config->inbound ? 2 : 1);
	put32(ctx + CTX_INDEX, ch->config->event_ring);
	put64(ctx + CTX_RBASE, ch->ring.address);
	put64(ctx + CTX_RLEN, (uint64_t)ch->ring.elements * MHI_ELEMENT);
	put64(ctx + CTX_RP, ch->ring.address);
	put64(ctx + CTX_WP, ch->ring.address);
	if ((error = command(h, ch, MHI_TYPE_START_CHAN)) != 0) {
		say(h, "mhi: channel %u does not start (%d)", ch->config->number, error);
		return (error);
	}
	ch->running = true;
	if (ch->config->inbound) {
		/* all elements but one get a buffer (a full ring is one whose write pointer is one short of its read pointer) */
		for (uint32_t i = 0; i + 1 < ch->ring.elements; i++) {
			write_element(element(&ch->ring, i), ch->buffers_address + (uint64_t)i * ch->buffer_length, ch->buffer_length,
			    MHI_TRE_IEOT | MHI_TYPE_TRANSFER << 16);
		}
		ch->ring.wp = ch->ring.elements - 1;
		put64(ctx + CTX_WP, element_address(&ch->ring, ch->ring.wp));
		doorbell(h, h->channel_doorbells + 8 * ch->config->number, element_address(&ch->ring, ch->ring.wp));
	}
	return (0);
}

/* ---- power ---------------------------------------------------------------------------------------- */

static bool
reset_done(struct hk_mhi *h)
{
	return (!(rd(h, MHI_REG_MHICTRL) & MHI_CTRL_RESET));
}

static bool
ready(struct hk_mhi *h)
{
	return (!(rd(h, MHI_REG_MHICTRL) & MHI_CTRL_RESET) && (rd(h, MHI_REG_MHISTATUS) & MHI_STATUS_READY));
}

static bool
bhi_done(struct hk_mhi *h)
{
	uint32_t status = rd(h, h->bhi + MHI_BHI_STATUS);

	if (manifest_enabled) {
		if (status != h->bhi_last_status && h->bhi_status_changes++ < 16) {
			say(h, "mhi: BHI status %#x after %llu ms, MHISTATUS %#x", status,
			    (unsigned long long)(now_ms(h) - h->bhi_started), rd(h, MHI_REG_MHISTATUS));
		}
		h->bhi_last_status = status;
		return ((status != UINT32_MAX && status >> 30 >= 2) || h->failed);
	}
	return (status >> 30 != 0 || h->failed);
}

static bool
bhie_done(struct hk_mhi *h)
{
	return ((rd(h, h->bhie + MHI_BHIE_TXVECSTATUS) >> 30) >= 2 || h->failed);
}

static bool
in_sbl(struct hk_mhi *h)
{
	return (h->ee == HK_MHI_EE_SBL || in_mission(h->ee) || h->failed);
}

static bool
mission(struct hk_mhi *h)
{
	return (h->mission || h->failed);
}

static bool
awake(struct hk_mhi *h)
{
	return (h->state == HK_MHI_STATE_M0 || h->failed);
}

static bool
mission_told(struct hk_mhi *h)
{
	return (h->mission_told || h->failed);
}

/* M0 as the device's register has it: h->state can still be the M0 of its boot loader's */
static bool
device_awake(struct hk_mhi *h)
{
	return (device_state(h) == HK_MHI_STATE_M0 || h->failed);
}

static uint32_t
transaction(struct hk_mhi *h)
{
	uint32_t number = 0;

	while (number == 0) {
		h->ops->random(h->context, &number, sizeof(number));
		number &= 0x3fffffff;
	}
	return (number);
}

/* Republish the register bases without changing live ring indices. */
static void
publish_mhi_contexts(struct hk_mhi *h)
{
	device_fence();

	wr(h, MHI_REG_CCABAP + 4, (uint32_t)(h->channel_contexts_address >> 32));
	wr(h, MHI_REG_CCABAP, (uint32_t)h->channel_contexts_address);
	wr(h, MHI_REG_ECABAP + 4, (uint32_t)(h->event_contexts_address >> 32));
	wr(h, MHI_REG_ECABAP, (uint32_t)h->event_contexts_address);
	wr(h, MHI_REG_CRCBAP + 4, (uint32_t)(h->command_context_address >> 32));
	wr(h, MHI_REG_CRCBAP, (uint32_t)h->command_context_address);
	wr(h, MHI_REG_CTRLBASE + 4, (uint32_t)(h->config.iova_start >> 32));
	wr(h, MHI_REG_CTRLBASE, (uint32_t)h->config.iova_start);
	wr(h, MHI_REG_CTRLLIMIT + 4, (uint32_t)(h->config.iova_stop >> 32));
	wr(h, MHI_REG_CTRLLIMIT, (uint32_t)h->config.iova_stop);
	wr(h, MHI_REG_DATABASE + 4, (uint32_t)(h->config.iova_start >> 32));
	wr(h, MHI_REG_DATABASE, (uint32_t)h->config.iova_start);
	wr(h, MHI_REG_DATALIMIT + 4, (uint32_t)(h->config.iova_stop >> 32));
	wr(h, MHI_REG_DATALIMIT, (uint32_t)h->config.iova_stop);
	uint32_t cfg = rd(h, MHI_REG_MHICFG);
	wr(h, MHI_REG_MHICFG, (cfg & 0x0000ffffu) | h->config.event_count << 16 | h->config.hw_event_rings << 24);	/* event rings, the last hw_event_rings of them the hardware's (NER, NHWER) */
}

/* The device's contexts and doorbells, given the device in READY. */
static void
setup_mmio(struct hk_mhi *h)
{
	h->channel_doorbells = rd(h, MHI_REG_CHDBOFF);
	h->event_doorbells = rd(h, MHI_REG_ERDBOFF);
	/* the contexts as at the beginning: no channel enabled, the event rings full of room, the command ring empty */
	memset(h->channel_contexts, 0, (size_t)h->config.max_channels * MHI_CONTEXT);
	for (unsigned c = 0; c < h->config.channel_count; c++) {
		uint8_t *ctx = channel_context(h, h->channels[c].config->number);

		put32(ctx + CTX_CFG, (h->channels[c].config->burst != 0 ? h->channels[c].config->burst : BURST_DISABLED) << 8);
		put32(ctx + CTX_TYPE, h->channels[c].config->inbound ? 2 : 1);
		put32(ctx + CTX_INDEX, h->channels[c].config->event_ring);
		h->channels[c].running = false;
	}
	for (unsigned e = 0; e < h->config.event_count; e++) {
		struct hk_mhi_ring *r = &h->events[e];
		uint8_t *ctx = event_context(h, e);

		if (h->config.events[e].offload) {
			memset(ctx, 0, MHI_CONTEXT);                    /* (another client's ring: left empty) */
			continue;
		}
		put32(ctx + CTX_CFG, h->config.events[e].moderation_ms << 16);
		put32(ctx + CTX_TYPE, EVENT_RING_VALID);
		put32(ctx + CTX_INDEX, h->config.events[e].vector);
		put64(ctx + CTX_RBASE, r->address);
		put64(ctx + CTX_RLEN, (uint64_t)r->elements * MHI_ELEMENT);
		put64(ctx + CTX_RP, r->address);
		r->rp = 0;
		r->wp = r->elements - 1;
		put64(ctx + CTX_WP, element_address(r, r->wp));
		h->event_busy[e] = h->event_again[e] = false;
	}
	memset(h->command_context, 0, MHI_CONTEXT);
	h->commands.rp = h->commands.wp = 0;
	put64(h->command_context + CTX_RBASE, h->commands.address);
	put64(h->command_context + CTX_RLEN, (uint64_t)h->commands.elements * MHI_ELEMENT);
	put64(h->command_context + CTX_RP, h->commands.address);
	put64(h->command_context + CTX_WP, h->commands.address);
	publish_mhi_contexts(h);
}

/* MHICTRL.RESET, and until the device has cleared it. 0, or ETIMEDOUT. */
static int
device_reset(struct hk_mhi *h)
{
	wr(h, MHI_REG_MHICTRL, MHI_CTRL_RESET);
	return (wait_for(h, reset_done, h->config.timeout_ms));
}

/* Resume the SBL/AMSS host interface after the RC cycle. Reuse mapped
 * contexts in active states, and publish fresh rings only in READY. */
static int
hk_mhi_after_done(struct hk_mhi *h)
{
	int error = EIO;
	bool wake_held = false;

	h->ops->lock(h->context);
	uint32_t status = rd(h, MHI_REG_MHISTATUS);
	uint32_t state = (status >> 8) & 0xff;
	uint32_t ee = device_ee(h);

	if ((ee != HK_MHI_EE_SBL && ee != HK_MHI_EE_AMSS) ||
	    (status & MHI_STATUS_SYSERR) || state < HK_MHI_STATE_READY || state > HK_MHI_STATE_M3) {
		goto out;
	}
	h->state = state;
	h->ee = ee;
	h->mission = h->mission_told = h->amss_event = h->failed = false;
	h->channel_doorbells = rd(h, MHI_REG_CHDBOFF);
	h->event_doorbells = rd(h, MHI_REG_ERDBOFF);
	if (!h->channel_doorbells || h->channel_doorbells == UINT32_MAX ||
	    !h->event_doorbells || h->event_doorbells == UINT32_MAX) {
		goto out;
	}
	if (state == HK_MHI_STATE_READY) {
		if (!ready(h)) {
			goto out;
		}
		setup_mmio(h);
		for (unsigned e = 0; e < h->config.event_count; e++) {
			if (!h->config.events[e].offload) {
				doorbell(h, h->event_doorbells + 8 * e, element_address(&h->events[e], h->events[e].wp));
			}
		}
	} else if (rd(h, MHI_REG_CCABAP) != (uint32_t)h->channel_contexts_address ||
	    rd(h, MHI_REG_ECABAP) != (uint32_t)h->event_contexts_address ||
	    rd(h, MHI_REG_CRCBAP) != (uint32_t)h->command_context_address ||
	    rd(h, MHI_REG_CTRLBASE) != (uint32_t)h->config.iova_start) {
		publish_mhi_contexts(h);
	}
	if (state != HK_MHI_STATE_READY) {
		if (h->wakes++ == 0) {
			doorbell(h, h->channel_doorbells + 8 * MHI_WAKE_DOORBELL, 1);
		}
		wake_held = true;
	}
	if (state == HK_MHI_STATE_M3 || state == HK_MHI_STATE_READY) {
		set_state(h, HK_MHI_STATE_M0);
	}
	if (wait_for(h, device_awake, h->config.timeout_ms) != 0 || h->failed) {
		goto out;
	}
	hakios_munch_modem_progress("DONE cycle: MHI M0, EE %u", device_ee(h));
	if (wait_for(h, mission, h->config.timeout_ms) == 0 && !h->failed && device_ee(h) == HK_MHI_EE_AMSS) {
		error = 0;
	}
out:
	if (wake_held && --h->wakes == 0) {
		doorbell(h, h->channel_doorbells + 8 * MHI_WAKE_DOORBELL, 0);
	}
	h->ops->unlock(h->context);
	return error;
}

static int
hk_mhi_power_up(struct hk_mhi *h, bool mission_only)
{
	uint32_t ee, status;
	uint64_t began = now_ms(h);
	size_t bhi_size;
	bool loaded;
	int error = 0;

	if (!h->allocated) {
		return (ENXIO);
	}
	h->ops->lock(h->context);
	h->powered = true;
	h->mission = h->failed = h->mission_told = h->amss_event = false;
	h->wakes = 0;
	h->channel_doorbells = h->event_doorbells = 0;
	h->bhi = rd(h, MHI_REG_BHIOFF);
	h->bhie = rd(h, MHI_REG_BHIEOFF);
	if (h->bhi == 0xffffffffu || h->bhi == 0 || (h->bhie == 0 && !h->config.no_bhie)) {
		say(h, "mhi: the device has no BHI (BHIOFF %#x, BHIEOFF %#x): it does not answer", h->bhi, h->bhie);
		error = ENODEV;
		goto out;
	}
	if (!mission_only && h->bhie != 0 && h->bhie != UINT32_MAX) {
		for (uint32_t at = MHI_BHIE_RXVECADDR_LOW; at < MHI_BHIE_RXVECSTATUS; at += 4) {
			wr(h, h->bhie + at, 0);		/* no crash dump is asked for */
		}
	}
	wr(h, h->bhi + MHI_BHI_INTVEC, 0);
	ee = device_ee(h);
	status = rd(h, MHI_REG_MHISTATUS);
	h->ee = ee;
	h->state = status >> 8 & 0xff;
	say(h, "mhi: power-up: EE %u, state %#x (MHISTATUS %#x)", ee, h->state, status);
	if (mission_only) {
		if (!h->config.no_bhie || ee != HK_MHI_EE_AMSS || status == UINT32_MAX) {
			error = ENODEV;
			goto out;
		}
		/* Reset the MHI interface before reusing its mapped contexts. */
		if (device_reset(h) != 0 || device_ee(h) != HK_MHI_EE_AMSS) {
			error = EIO;
			goto out;
		}
		goto ready_step;
	}
	if (h->state == HK_MHI_STATE_SYS_ERR || (status & MHI_STATUS_SYSERR)) {
		if (device_reset(h) != 0) {
			say(h, "mhi: the device stays in its error state");
			error = EIO;
			goto out;
		}
		h->state = device_state(h);
		h->failed = false;
	}
	if (ee != HK_MHI_EE_PBL && ee != HK_MHI_EE_PTHRU && ee != HK_MHI_EE_EDL && !(h->config.no_bhie && ee == HK_MHI_EE_AMSS)) {
		say(h, "mhi: the device is in EE %u, not in its primary boot loader: it is not booted", ee);
		error = EIO;
		goto out;
	}
	if (ee == HK_MHI_EE_AMSS) {
		/* (no_bhie: the device is already in its mission, after its SBL: a second power-up, from MHI's reset; no boot loader to send) */
		say(h, "mhi: power-up in EE AMSS: MHICTRL %#x, MHISTATUS %#x", rd(h, MHI_REG_MHICTRL), rd(h, MHI_REG_MHISTATUS));
		goto ready_step;
	}

	/* 1. the secondary boot loader, through BHI */
	bhi_size = MIN(h->config.sbl_length, h->image_size);
	if (manifest_enabled) {
		hakios_munch_modem_bhi_fingerprint("BHI DMA image", h->image, bhi_size);
		hakios_munch_modem_bhi_before();
	}
	wr(h, h->bhi + MHI_BHI_STATUS, 0);
	wr(h, h->bhi + MHI_BHI_IMGADDR_HIGH, (uint32_t)(h->image_address >> 32));
	wr(h, h->bhi + MHI_BHI_IMGADDR_LOW, (uint32_t)h->image_address);
	wr(h, h->bhi + MHI_BHI_IMGSIZE, (uint32_t)bhi_size);
	device_fence();
	hakios_munch_modem_progress("BHI transfer begin, %zu bytes", bhi_size);
	wr(h, h->bhi + MHI_BHI_IMGTXDB, transaction(h));
	if (manifest_enabled) {
		h->bhi_started = now_ms(h);
		h->bhi_last_status = rd(h, h->bhi + MHI_BHI_STATUS);
		h->bhi_status_changes = 0;
		say(h, "mhi: BHI rung at %#llx for %zu bytes, initial status %#x",
		    (unsigned long long)h->image_address, bhi_size, h->bhi_last_status);
	}
	loaded = wait_for(h, bhi_done, h->config.timeout_ms) == 0 && (rd(h, h->bhi + MHI_BHI_STATUS) >> 30) == 2;
	hakios_munch_modem_progress("BHI transfer end, %s", loaded ? "accepted" : "failed");
	hakios_munch_modem_bhi_after(h->image_address, (vm_offset_t)h->image, 0, h->image_size, manifest_enabled);
	if (!loaded) {
		say(h, "mhi: BHI: the boot loader was not taken (BHI_STATUS %#x, error %#x, EE %u)", rd(h, h->bhi + MHI_BHI_STATUS),
		    rd(h, h->bhi + MHI_BHI_ERRCODE), device_ee(h));
		if (manifest_enabled) {
			say(h, "mhi: BHI debug registers %#x %#x %#x, MHISTATUS %#x, MHICTRL %#x, MHIVER %#x",
			    rd(h, h->bhi + MHI_BHI_ERRDBG1), rd(h, h->bhi + MHI_BHI_ERRDBG2), rd(h, h->bhi + MHI_BHI_ERRDBG3),
			    rd(h, MHI_REG_MHISTATUS), rd(h, MHI_REG_MHICTRL), rd(h, MHI_REG_MHIVER));
		}
		error = EIO;
		goto out;
	}
	say(h, "mhi: BHI: the boot loader (%zu bytes) is taken, %llu ms in", bhi_size,
	    (unsigned long long)(now_ms(h) - began));

ready_step:
	/* 2. READY: the MMIO set up, the event rings given their room, M0 */
	if (wait_for(h, ready, h->config.timeout_ms) != 0) {
		say(h, "mhi: the device does not say READY (MHICTRL %#x, MHISTATUS %#x)", rd(h, MHI_REG_MHICTRL),
		    rd(h, MHI_REG_MHISTATUS));
		error = ETIMEDOUT;
		goto out;
	}
	setup_mmio(h);
	for (unsigned e = 0; e < h->config.event_count; e++) {
		if (!h->config.events[e].offload) {
			doorbell(h, h->event_doorbells + 8 * e, element_address(&h->events[e], h->events[e].wp));
		}
	}
	set_state(h, HK_MHI_STATE_M0);
	if (mission_only) {
		if (wait_for(h, mission, h->config.timeout_ms) != 0 ||
		    wait_for(h, awake, h->config.timeout_ms) != 0 ||
		    wait_for(h, device_awake, h->config.timeout_ms) != 0 ||
		    h->failed || device_ee(h) != HK_MHI_EE_AMSS) {
			error = EIO;
		}
		goto out;
	}

	/* 3. in SBL: the whole image, through BHIe */
	if (wait_for(h, in_sbl, h->config.timeout_ms) != 0 || h->failed) {
		say(h, "mhi: the device does not come to its secondary boot loader (EE %u, state %#x)", h->ee, h->state);
		error = h->failed ? EIO : ETIMEDOUT;
		goto out;
	}
	if (h->config.no_bhie) {
		/* the SBL's own channels are the end of the boot: started once the device is in M0 */
		if (wait_for(h, awake, h->config.timeout_ms) != 0 || wait_for(h, device_awake, h->config.timeout_ms) != 0 || h->failed) {
			say(h, "mhi: the device is not in M0 (state %#x)", h->state);
			error = EIO;
			goto out;
		}
		for (unsigned c = 0; c < h->config.channel_count && error == 0; c++) {
			if (h->channels[c].config->ee_mask & 1u << h->ee) {
				error = channel_start(h, &h->channels[c]);
			}
		}
		if (error == 0) {
			say(h, "mhi: the device is in EE %u, its channels for it are started: %llu ms", h->ee, (unsigned long long)(now_ms(h) - began));
		}
		goto out;
	}
	if (!in_mission(h->ee)) {
		uint32_t number = transaction(h);

		wr(h, h->bhie + MHI_BHIE_TXVECADDR_HIGH, (uint32_t)(h->vectors_address >> 32));
		wr(h, h->bhie + MHI_BHIE_TXVECADDR_LOW, (uint32_t)h->vectors_address);
		wr(h, h->bhie + MHI_BHIE_TXVECSIZE, (uint32_t)h->vectors_size);
		device_fence();
		wr(h, h->bhie + MHI_BHIE_TXVECDB, (rd(h, h->bhie + MHI_BHIE_TXVECDB) & ~0x3fffffffu) | number);
		if (wait_for(h, bhie_done, h->config.timeout_ms) != 0 || (rd(h, h->bhie + MHI_BHIE_TXVECSTATUS) >> 30) != 2) {
			say(h, "mhi: BHIe: the image was not taken (TXVECSTATUS %#x)", rd(h, h->bhie + MHI_BHIE_TXVECSTATUS));
			error = EIO;
			goto out;
		}
		say(h, "mhi: BHIe: the image (%zu bytes) is taken, %llu ms in", h->image_size, (unsigned long long)(now_ms(h) - began));
	}

	/* 4. the mission: the channels for it */
	if (wait_for(h, mission, h->config.timeout_ms) != 0 || h->failed) {
		say(h, "mhi: the image does not come to its mission (EE %u, state %#x)", h->ee, h->state);
		error = h->failed ? EIO : ETIMEDOUT;
		goto out;
	}
	/*
	 * The register's EE turns to the mission before the image's MHI takes commands: a channel's
	 * start sent then was lost (no completion, ever). Linux waits for the device's event of the
	 * EE, and for M0, before it starts a channel; so here.
	 */
	if (wait_for(h, mission_told, 1000) != 0) {
		say(h, "mhi: no event of the device's for its mission in 1 s: its channels are started all the same");
	}
	if (wait_for(h, awake, h->config.timeout_ms) != 0 || wait_for(h, device_awake, h->config.timeout_ms) != 0 ||
	    h->failed) {
		say(h, "mhi: the device is not in M0 (state %#x)", h->state);
		error = EIO;
		goto out;
	}
	for (unsigned c = 0; c < h->config.channel_count && error == 0; c++) {
		if (h->channels[c].config->ee_mask & 1u << h->ee) {
			error = channel_start(h, &h->channels[c]);
		}
	}
	if (error == 0) {
		say(h, "mhi: the device runs its image (EE %u), its channels are started: %llu ms (doorbells rung again: %u)",
		    h->ee, (unsigned long long)(now_ms(h) - began), h->rung_again);
	}
out:
	if (error != 0) {
		h->powered = false;
	}
	h->ops->unlock(h->context);
	return (error);
}

/*
 * A debugging look at a channel: the device's pointers in its context, the host's own.
 */
void
hk_mhi_channel_state(struct hk_mhi *h, uint32_t number, uint32_t *context_state, uint64_t *context_rp, uint64_t *context_wp, uint32_t *host_rp, uint32_t *host_wp, uint32_t *elements)
{
	struct hk_mhi_channel *ch = channel_numbered(h, number);
	uint8_t *ctx = channel_context(h, number);
	uint32_t word0;

	memcpy(&word0, ctx, 4);
	*context_state = word0 & 0xff;
	*context_rp = get64(ctx + CTX_RP);
	*context_wp = get64(ctx + CTX_WP);
	*host_rp = ch != NULL ? ch->ring.rp : ~0u;
	*host_wp = ch != NULL ? ch->ring.wp : ~0u;
	*elements = ch != NULL ? ch->ring.elements : 0;
}

/*
 * MHI_CMD_SFR_CFG (Android's mhi_init_sfr, sent as the mission begins): a buffer of ours where the device writes its subsystem failure reason when it crashes.
 * Command element: the buffer's address, the length less one, type 73. 0, or an errno.
 */
int
hk_mhi_sfr_config(struct hk_mhi *h, uint64_t address, uint32_t length)
{
	uint32_t at;
	uint64_t until;
	int error = 0;

	if (!h->allocated || !h->powered) {
		return (ENXIO);
	}
	h->ops->lock(h->context);
	at = h->commands.wp;
	if (next(&h->commands, at) == h->commands.rp) {
		h->ops->unlock(h->context);
		return (EBUSY);
	}
	write_element(element(&h->commands, at), address, length - 1, 73u << 16);
	h->commands.wp = next(&h->commands, at);
	put64(h->command_context + CTX_WP, element_address(&h->commands, h->commands.wp));
	h->sfr_status = 0;
	doorbell(h, MHI_REG_CRDB, element_address(&h->commands, h->commands.wp));
	for (until = now_ms(h) + h->config.timeout_ms; h->sfr_status == 0 && !h->failed;) {
		service_all(h, 0);
		if (h->sfr_status != 0 || now_ms(h) > until) {
			break;
		}
		h->ops->unlock(h->context);
		h->ops->pause(h->context, PAUSE_US);
		h->ops->lock(h->context);
	}
	if (h->sfr_status != MHI_CODE_SUCCESS) {
		say(h, "mhi: the failure reason buffer's command: completion code %#x", h->sfr_status);
		error = h->sfr_status == 0 ? ETIMEDOUT : EIO;
	}
	h->ops->unlock(h->context);
	return (error);
}

/*
 * For a host with no_bhie: the device has come out of its SBL into its mission (EE AMSS: the Sahara conversation is over); its channels for that environment are started.
 * 0, or an errno.
 */
int
hk_mhi_start_mission(struct hk_mhi *h)
{
	int error = 0;

	if (!h->allocated || !h->powered) {
		return (ENXIO);
	}
	h->ops->lock(h->context);
	if (wait_for(h, mission, h->config.timeout_ms) != 0 || h->failed) {
		say(h, "mhi: the device does not come to its mission (EE %u, state %#x)", h->ee, h->state);
		error = h->failed ? EIO : ETIMEDOUT;
		goto out;
	}
	if (wait_for(h, mission_told, 1000) != 0) {
		say(h, "mhi: no event of the device's for its mission in 1 s: its channels are started all the same");
	}
	if (wait_for(h, awake, h->config.timeout_ms) != 0 || wait_for(h, device_awake, h->config.timeout_ms) != 0 || h->failed) {
		say(h, "mhi: the device is not in M0 (state %#x)", h->state);
		error = EIO;
		goto out;
	}
	for (unsigned c = 0; c < h->config.channel_count && error == 0; c++) {
		if ((h->channels[c].config->ee_mask & 1u << h->ee) && !h->channels[c].running) {
			error = channel_start(h, &h->channels[c]);
		}
	}
	if (error == 0) {
		say(h, "mhi: the device runs its image (EE %u), its channels for it are started", h->ee);
	}
out:
	h->ops->unlock(h->context);
	return (error);
}

void
hk_mhi_power_down(struct hk_mhi *h)
{
	if (!h->allocated) {
		return;
	}
	h->ops->lock(h->context);
	if (h->powered && rd(h, MHI_REG_MHICTRL) != 0xffffffffu && device_reset(h) != 0) {
		say(h, "mhi: power-down: the device does not finish its reset (MHICTRL %#x)", rd(h, MHI_REG_MHICTRL));
	}
	for (unsigned c = 0; c < h->config.channel_count; c++) {
		h->channels[c].running = false;
	}
	h->powered = h->mission = h->mission_told = h->amss_event = false;
	h->channel_doorbells = h->event_doorbells = 0;
	h->wakes = 0;
	h->ops->unlock(h->context);
}

/* ---- sending -------------------------------------------------------------------------------------- */

static int
mhi_send(struct hk_mhi *h, unsigned number, const void *data, size_t length, bool nowait)
{
	struct hk_mhi_channel *ch;
	uint64_t until;
	uint32_t at;
	int error;

	h->ops->lock(h->context);
	ch = channel_numbered(h, number);
	if (ch == NULL || ch->config->inbound || !ch->running || h->failed) {
		h->ops->unlock(h->context);
		return (ENOTCONN);
	}
	if (length == 0 || length > ch->buffer_length) {
		h->ops->unlock(h->context);
		return (EMSGSIZE);
	}
	if (nowait && (h->state != HK_MHI_STATE_M0 || next(&ch->ring, ch->ring.wp) == ch->ring.rp)) {
		h->ops->unlock(h->context);
		return EAGAIN;
	}
	for (until = now_ms(h) + h->config.timeout_ms; next(&ch->ring, ch->ring.wp) == ch->ring.rp;) {
		service_all(h, 0);
		if (now_ms(h) > until || !ch->running) {
			h->ops->unlock(h->context);
			return (ETIMEDOUT);
		}
		h->ops->unlock(h->context);
		h->ops->pause(h->context, PAUSE_US);
		h->ops->lock(h->context);
	}
	at = ch->ring.wp;
	memcpy(ch->buffers + (size_t)at * ch->buffer_length, data, length);
	write_element(element(&ch->ring, at), ch->buffers_address + (uint64_t)at * ch->buffer_length, (uint32_t)length,
	    MHI_TRE_IEOT | MHI_TYPE_TRANSFER << 16);
	ch->ring.wp = next(&ch->ring, at);
	put64(channel_context(h, number) + CTX_WP, element_address(&ch->ring, ch->ring.wp));
	if (nowait) {
		doorbell(h, h->channel_doorbells + 8 * number, element_address(&ch->ring, ch->ring.wp));
		h->ops->unlock(h->context);
		return 0;
	}
	h->ops->unlock(h->context);
	/* (rung in M0 only: the device is woken for it, and left to sleep again) */
	if ((error = hk_mhi_wake_get(h)) == 0) {
		h->ops->lock(h->context);
		doorbell(h, h->channel_doorbells + 8 * number, element_address(&ch->ring, ch->ring.wp));
		h->ops->unlock(h->context);
	}
	hk_mhi_wake_put(h);
	return (error);
}

int
hk_mhi_send(struct hk_mhi *h, unsigned number, const void *data, size_t length)
{
	return mhi_send(h, number, data, length, false);
}

/* ---- wake votes, suspend ---------------------------------------------------------------------------- */

/* Caller holds the MHI lock. */
static bool
mhi_wake_vote(struct hk_mhi *h)
{
	if (!h->powered || h->channel_doorbells == 0) {
		return false;
	}
	if (h->wakes++ == 0) {
		doorbell(h, h->channel_doorbells + 8 * MHI_WAKE_DOORBELL, 1);
	}
	return true;
}

int
hk_mhi_wake_get(struct hk_mhi *h)
{
	int error = 0;

	h->ops->lock(h->context);
	if (mhi_wake_vote(h) && h->state != HK_MHI_STATE_M0 && h->state != HK_MHI_STATE_M3) {
		error = wait_for(h, awake, h->config.timeout_ms);
	}
	h->ops->unlock(h->context);
	return (error);
}

void
hk_mhi_wake_put(struct hk_mhi *h)
{
	h->ops->lock(h->context);
	if (h->powered && h->channel_doorbells != 0 && h->wakes != 0 && --h->wakes == 0) {
		doorbell(h, h->channel_doorbells + 8 * MHI_WAKE_DOORBELL, 0);
	}
	h->ops->unlock(h->context);
}

static bool
suspended(struct hk_mhi *h)
{
	return (h->state == HK_MHI_STATE_M3 || h->failed);
}

int
hk_mhi_suspend(struct hk_mhi *h)
{
	int error;

	if ((error = hk_mhi_wake_get(h)) != 0) {
		hk_mhi_wake_put(h);
		return (error);
	}
	h->ops->lock(h->context);
	set_state(h, HK_MHI_STATE_M3);
	error = wait_for(h, suspended, h->config.timeout_ms);
	if (error == 0 && h->failed) {
		error = EIO;
	}
	h->ops->unlock(h->context);
	hk_mhi_wake_put(h);
	return (error);
}

static bool
suspendable(struct hk_mhi *h)
{
	uint32_t state = device_state(h);

	return h->failed || state == HK_MHI_STATE_M0 || state == HK_MHI_STATE_M1;
}

/* Use one temporary wake vote to exit M2, and release it as M3 is requested. */
static int
hk_mhi_suspend_nowake(struct hk_mhi *h)
{
	uint32_t linux_order = 0;

	/*
	 * munch_modem_m3_linux=0  1: Linux's order (a temporary wake vote, M3 asked, the wake doorbell dropped after).
	 * Default 0: run115's order, the only one the X55 has taken (M3 in 4 ms): the wake doorbell to 0 first, then
	 * M3. Run116 (Linux's order): M3 not taken in 2 s.
	 */
	PE_parse_boot_argn("munch_modem_m3_linux", &linux_order, sizeof(linux_order));
	if (!linux_order) {
		int error;

		h->ops->lock(h->context);
		if (h->powered && h->channel_doorbells != 0 && h->wakes != 0) {
			h->wakes = 0;
			doorbell(h, h->channel_doorbells + 8 * MHI_WAKE_DOORBELL, 0);
		}
		/*
		 * munch_modem_m3_retry_ms=200  The M3 request written again every this many ms within the wait (run115 took
		 * the first request in 4 ms; run117, the same code and timing, never took one in 2 s).
		 */
		uint32_t retry_ms = 200, total = h->config.timeout_ms, asked = 0;

		PE_parse_boot_argn("munch_modem_m3_retry_ms", &retry_ms, sizeof(retry_ms));
		if (retry_ms == 0 || retry_ms > total) {
			retry_ms = total;
		}
		error = ETIMEDOUT;
		for (uint32_t spent = 0; spent < total && error == ETIMEDOUT; spent += retry_ms) {
			set_state(h, HK_MHI_STATE_M3);
			asked++;
			error = wait_for(h, suspended, MIN(retry_ms, total - spent));
		}
		if (error == 0 && h->failed) {
			error = EIO;
		}
		uint32_t mhistatus = rd(h, MHI_REG_MHISTATUS);

		h->ops->unlock(h->context);
		hakios_munch_modem_progress("mission M3 asked %u time(s), MHISTATUS %#x", asked, mhistatus);
		return (error);
	}
	h->ops->lock(h->context);
	if (h->wakes != 0) {
		h->ops->unlock(h->context);
		return EBUSY;
	}
	if (h->failed || !mhi_wake_vote(h)) {
		h->ops->unlock(h->context);
		return EIO;
	}
	int error = wait_for(h, suspendable, h->config.timeout_ms);

	if (error == 0 && h->failed) {
		error = EIO;
	}
	if (error != 0 || h->wakes != 1) {
		h->ops->unlock(h->context);
		hk_mhi_wake_put(h);
		return error != 0 ? error : EBUSY;
	}
	set_state(h, HK_MHI_STATE_M3);
	h->wakes--;
	doorbell(h, h->channel_doorbells + 8 * MHI_WAKE_DOORBELL, 0);
	error = wait_for(h, suspended, h->config.timeout_ms);
	if (error == 0 && h->failed) {
		error = EIO;
	}
	h->ops->unlock(h->context);
	return (error);
}

int
hk_mhi_resume(struct hk_mhi *h)
{
	int error;

	h->ops->lock(h->context);
	if (!h->powered) {
		h->ops->unlock(h->context);
		return (ENXIO);
	}
	set_state(h, HK_MHI_STATE_M0);
	error = wait_for(h, awake, h->config.timeout_ms);
	if (error == 0 && h->failed) {
		error = EIO;
	}
	h->ops->unlock(h->context);
	return (error);
}

static bool
in_rddm(struct hk_mhi *h)
{
	return (device_ee(h) == HK_MHI_EE_RDDM);
}

int
hk_mhi_force_rddm(struct hk_mhi *h)
{
	int error;

	h->ops->lock(h->context);
	wr(h, MHI_REG_SOC_RESET, 1);
	error = wait_for(h, in_rddm, h->config.timeout_ms);
	h->ops->unlock(h->context);
	return (error);
}

/* ================================ END OF THE MHI HOST ================================ */

/* ================================ THE GLUE TO THE POCO F4 (this port's) ================================ */

static vm_offset_t x55_bar;             /* the X55's BAR 0 (its MHI registers), mapped by hakios.munch_modem.c */
static bool x55_up;
#ifndef HAKIOS_MODEM
static uint32_t x55_data_enabled;
#endif
static struct hk_mhi x55_mhi;
static LCK_GRP_DECLARE(x55_lck_grp, "munch-x55");
static LCK_MTX_DECLARE(x55_mutex, &x55_lck_grp);

/* Keep recent complete modem lines in RAM, following xiongnemo/hakios-alioth. */
#define X55_LOG_LINES 384
static struct {
	uint32_t sequence;
	char line[300];
} x55_log[X55_LOG_LINES];
static uint32_t x55_log_count;

void hakios_munch_modem_log(const char *line);
void hakios_munch_x55_replay(void);
static int x55_say(const char *format, ...) __printflike(1, 2);

void
hakios_munch_modem_log(const char *line)
{
	uint32_t seq = __atomic_load_n(&x55_log_count, __ATOMIC_RELAXED) + 1;
	unsigned slot = (seq - 1) % X55_LOG_LINES;

	/* The modem thread writes these records. Loader return stops other cores before replay. */
	__atomic_store_n(&x55_log[slot].sequence, 0, __ATOMIC_SEQ_CST);
	strlcpy(x55_log[slot].line, line, sizeof(x55_log[slot].line));
	__atomic_store_n(&x55_log[slot].sequence, seq, __ATOMIC_RELEASE);
	__atomic_store_n(&x55_log_count, seq, __ATOMIC_RELEASE);
	loader_log_line(line);
}

static int
x55_say(const char *format, ...)
{
	char line[300];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	hakios_munch_modem_log(line);
	if (ml_get_interrupts_enabled()) {
		printf("%s", line);
	}
	return (int)strlen(line);
}

void
hakios_munch_x55_replay(void)
{
	uint32_t count = __atomic_load_n(&x55_log_count, __ATOMIC_ACQUIRE);
	uint32_t start = count > X55_LOG_LINES ? count - X55_LOG_LINES : 0;

	if (count != 0) {
		loader_log_line("\n--- recent X55 modem messages ---\n");
	}
	for (uint32_t i = start; i < count; i++) {
		unsigned slot = i % X55_LOG_LINES;

		if (__atomic_load_n(&x55_log[slot].sequence, __ATOMIC_ACQUIRE) == i + 1) {
			loader_log_line(x55_log[slot].line);
		}
	}
}

static uint32_t
x55_op_read(void *context, uint32_t offset)
{
	(void)context;
	return x55_up && hakios_munch_modem_bar_live(x55_bar, offset) ? *(volatile uint32_t *)(x55_bar + offset) : 0xffffffffu;
}

static void
x55_op_write(void *context, uint32_t offset, uint32_t value)
{
	(void)context;
	if (x55_up && hakios_munch_modem_bar_live(x55_bar, offset)) {
		*(volatile uint32_t *)(x55_bar + offset) = value;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

/* Three contexts, one command ring, two image allocations, plus the event
 * rings and a ring and buffers for each channel. */
static struct {
	vm_offset_t va;
	size_t size;
} x55_boot_dma[7 + HK_MHI_EVENT_RINGS + 2 * HK_MHI_CHANNELS]; /* Includes the mission's SFR buffer. */
static unsigned x55_boot_dma_count;

/* Called by the modem thread after modem_down() stops DMA and restores the SMMU. */
void hakios_munch_x55_boot_dma_release(void);

void
hakios_munch_x55_boot_dma_release(void)
{
	while (x55_boot_dma_count != 0) {
		unsigned i = --x55_boot_dma_count;

		kmem_free(kernel_map, x55_boot_dma[i].va, x55_boot_dma[i].size);
	}
}

/*
 * Memory the X55 reaches: kernel memory (the processors' cached view, as the OnePlus 8 Pro's port has it: PCIe 2 is
 * dma-coherent), shown to it page by page through the modem's own SMMU context, write-back cacheable, at addresses that
 * follow each other and start on `align`.
 */
static void *
x55_op_alloc(void *context, size_t size, size_t align, uint64_t *address)
{
	vm_offset_t va = 0;

	(void)context;
	size = (size + 4095) & ~(size_t)4095;
	if (x55_boot_dma_count == sizeof(x55_boot_dma) / sizeof(x55_boot_dma[0]) ||
	    kmem_alloc(kernel_map, &va, size, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		x55_say("munch-x55: no %lu KB of memory\n", (unsigned long)(size >> 10));
		return NULL;
	}
	/* A failed SMMU sync can leave a mapping until teardown. */
	x55_boot_dma[x55_boot_dma_count].va = va;
	x55_boot_dma[x55_boot_dma_count++].size = size;
	for (vm_offset_t line = va; line < va + size; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	if (!hakios_munch_modem_map(va, size, align, address)) {
		x55_say("munch-x55: %lu KB could not be shown to the X55 in one window\n", (unsigned long)(size >> 10));
		return NULL;
	}
	return (void *)va;
}

static void
x55_op_free(void *context, void *memory, size_t size)
{
	(void)context;
	(void)memory;
	(void)size;             /* The modem thread releases the entire attempt's DMA after teardown. */
}

static uint64_t
x55_op_nanoseconds(void *context)
{
	uint64_t ns;

	(void)context;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

static void
x55_op_lock(void *context)
{
	(void)context;
	lck_mtx_lock(&x55_mutex);
}

static void
x55_op_unlock(void *context)
{
	(void)context;
	lck_mtx_unlock(&x55_mutex);
}

/* Always let the scheduler run other work on the boot CPU. XNU's
 * delay_for_interval can spin when the interval is below CPU idle latency. */
static void
x55_poll_pause(unsigned ms)
{
	static int event;

	hakios_munch_modem_sample_inputs();
	assert_wait_timeout((event_t)&event, THREAD_UNINT, ms, NSEC_PER_MSEC);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
x55_op_pause(void *context, unsigned microseconds)
{
	(void)context;
	hakios_munch_modem_sample_inputs();
	delay_for_interval(microseconds, NSEC_PER_USEC);
}

static void
x55_op_random(void *context, void *bytes, size_t length)
{
	uint64_t x = mach_absolute_time() * 6364136223846793005ull + 1442695040888963407ull;

	(void)context;
	for (size_t i = 0; i < length; i++) {
		x = x * 6364136223846793005ull + 1442695040888963407ull;
		((uint8_t *)bytes)[i] = (uint8_t)(x >> 56);
	}
}

static void
x55_op_say(void *context, const char *line)
{
	(void)context;
	x55_say("munch-x55: %s\n", line);
}

static void
x55_op_status(void *context, enum hk_mhi_status what)
{
	(void)context;
	x55_say("munch-x55: mhi: the X55 reports %s\n", what == HK_MHI_MISSION ? "ITS MISSION" : what == HK_MHI_SYS_ERROR ? "A SYSTEM ERROR" :
	    "a crash dump (RDDM)");
}

/* what the X55 sends on the Sahara channel (3): queued by the host's event service, read by the server's loop */
#define SAHARA_QUEUE            16
#define SAHARA_PACKET_MAX       0x2000
static struct {
	uint8_t data[SAHARA_QUEUE][SAHARA_PACKET_MAX];
	uint32_t length[SAHARA_QUEUE], channel[SAHARA_QUEUE];
	volatile uint32_t head, tail;
	uint32_t dropped;
} sahara_in;

static void
x55_op_receive(void *context, unsigned channel, const void *data, size_t length)
{
	uint32_t at = sahara_in.head % SAHARA_QUEUE;

	(void)context;
	if (sahara_in.head - sahara_in.tail >= SAHARA_QUEUE) {
		uint32_t dropped = __atomic_add_fetch(&sahara_in.dropped, 1, __ATOMIC_RELAXED);

		if (dropped == 1 || dropped % 256 == 0) {
			x55_say("munch-x55: mhi: %u receive packets dropped, last on channel %u\n", dropped, channel);
		}
		return;
	}
	if (length > SAHARA_PACKET_MAX) {
		length = SAHARA_PACKET_MAX;
	}
	memcpy(sahara_in.data[at], data, length);
	sahara_in.length[at] = (uint32_t)length;
	sahara_in.channel[at] = channel;
	__asm__ volatile ("dmb ish" ::: "memory");
	sahara_in.head++;
}

static const struct hk_mhi_ops x55_ops = {
	.read = x55_op_read, .write = x55_op_write, .dma_alloc = x55_op_alloc, .dma_free = x55_op_free,
	.nanoseconds = x55_op_nanoseconds, .lock = x55_op_lock, .unlock = x55_op_unlock, .pause = x55_op_pause,
	.random = x55_op_random, .say = x55_op_say, .status = x55_op_status, .receive = x55_op_receive,
};

/* ---- Sahara (as hackios-op8pro's instantnoodle_modem.c serves it) ---------------------------------------------------- */

enum { SAHARA_HELLO = 1, SAHARA_HELLO_RESP, SAHARA_READ_DATA, SAHARA_END_IMAGE_TX, SAHARA_DONE, SAHARA_DONE_RESP, SAHARA_RESET,
	SAHARA_RESET_RESP, SAHARA_MEM_DEBUG, SAHARA_MEM_READ, SAHARA_CMD_READY, SAHARA_CMD_SWITCH_MODE, SAHARA_CMD_EXEC,
	SAHARA_CMD_EXEC_RESP, SAHARA_CMD_EXEC_DATA, SAHARA_64BIT_MEM_DEBUG, SAHARA_64BIT_MEM_READ, SAHARA_READ_DATA64 };
enum { SAHARA_IMAGE_PENDING, SAHARA_IMAGE_COMPLETE, SAHARA_MEMORY_DEBUG, SAHARA_COMMAND };

#define X55_BHI_MAX 0x200000
#define X55_MANIFEST_MAX 4096
#define X55_SAHARA_REQUEST_MAX (256u << 20)
#define X55_SAHARA_PROGRESS (8u << 20)
#define X55_SAHARA_QUIET_SECS 10u
#define X55_SAHARA_QUIET_NS (X55_SAHARA_QUIET_SECS * NSEC_PER_SEC)
/* e404 esoc-mdm.h: MDM2AP_STATUS_TIMEOUT_MS after ESOC_IMG_XFER_DONE. */
#define X55_POST_SAHARA_NS (120u * NSEC_PER_SEC)
#define X55_SAHARA_DDR_IMAGE 34u
#define X55_SAHARA_APPS_IMAGE 6u
#define X55_EMPTY_EFS_SIZE (8u << 20)
#define SAHARA_MAP_MAX 32

static char bhi_name[40];
static struct { uint32_t id; char name[sizeof(bhi_name)]; } images[SAHARA_MAP_MAX];
static unsigned image_count;
static struct {
	uint32_t id;
	const char *name;
	const uint8_t *data;
	uint64_t size;
} efs_images[] = {
	{ 16, "mdm1m9kefs1.bin", NULL, 0 },
	{ 17, "mdm1m9kefs2.bin", NULL, 0 },
	{ 20, "mdm1m9kefs3.bin", NULL, 0 },
};

bool hakios_munch_x55_sim_init(void);

bool
hakios_munch_x55_sim_init(void)
{
	uint32_t enabled = 0;
	char flash_root[32];

	/* munch_modem_sim=1  Run SIM and signal on the X55 for the RAM boot session (2: the bridge only, stock CommCenter alone). */
	PE_parse_boot_argn("munch_modem_sim", &enabled, sizeof(enabled));
	x55_sim_profile = enabled == 1 || enabled == 2;
	x55_bb_only = enabled == 2;
	if (x55_sim_profile && PE_parse_boot_arg_str("root_apfs", flash_root, sizeof(flash_root))) {
		x55_sim_profile = x55_bb_only = false;
		x55_say("munch-x55: SIM profile requires a RAM system image\n");
	}
	return x55_sim_profile;
}

static bool
efs_id(uint32_t id)
{
	return id == 16 || id == 17 || id == 20;
}

/* Keep names within the RAM image's firmware directory, using firmware suffixes. */
static bool
firmware_name(const char *name, unsigned length)
{
	if (length < 5 || length >= sizeof(bhi_name) ||
	    (memcmp(name + length - 4, ".mbn", 4) && memcmp(name + length - 4, ".elf", 4))) {
		return false;
	}
	for (unsigned i = 0; i < length - 4; i++) {
		char c = name[i];

		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (i > 0 && c == '_'))) {
			return false;
		}
	}
	return true;
}

/* A single modem thread submits reads. The callout owns its request and
 * results, even if the submitter leaves on timeout. No caller's stack
 * or EFS table is accessible from a late completion. */
static LCK_GRP_DECLARE(x55_image_lck_grp, "x55_image");
static LCK_MTX_DECLARE(x55_image_lock, &x55_image_lck_grp);
static thread_call_t x55_image_call;
static struct {
	char dir[16], name[160];
	const uint8_t *data;
	uint64_t size;
	int disk;
	bool pending;
} x55_image_request;

static void
x55_image_worker(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	char dir[sizeof(x55_image_request.dir)], name[sizeof(x55_image_request.name)];
	uint64_t size = 0;
	int disk = -1;
	const uint8_t *data;

	lck_mtx_lock(&x55_image_lock);
	strlcpy(dir, x55_image_request.dir, sizeof(dir));
	strlcpy(name, x55_image_request.name, sizeof(name));
	lck_mtx_unlock(&x55_image_lock);
	data = hakios_image_file(dir, name, &size, &disk);

	lck_mtx_lock(&x55_image_lock);
	x55_image_request.data = data;
	x55_image_request.size = size;
	x55_image_request.disk = disk;
	x55_image_request.pending = false;
	wakeup(&x55_image_request);
	lck_mtx_unlock(&x55_image_lock);
}

void hakios_munch_x55_image_init(void);
const uint8_t *hakios_munch_x55_image_read(const char *dir, const char *name, uint64_t *size, int *disk, unsigned timeout_ms, bool *timed_out);

void
hakios_munch_x55_image_init(void)
{
	x55_image_call = thread_call_allocate_with_options(x55_image_worker, NULL, THREAD_CALL_PRIORITY_KERNEL,
	    THREAD_CALL_OPTIONS_ONCE);
}

const uint8_t *
hakios_munch_x55_image_read(const char *dir, const char *name, uint64_t *size, int *disk, unsigned timeout_ms, bool *timed_out)
{
	const uint8_t *data = NULL;
	uint64_t deadline;
	bool expired = false;

	*size = 0;
	if (disk != NULL) {
		*disk = -1;
	}
	if (timed_out != NULL) {
		*timed_out = false;
	}
	if (x55_image_call == NULL || strlen(dir) >= sizeof(x55_image_request.dir) ||
	    strlen(name) >= sizeof(x55_image_request.name)) {
		return NULL;
	}
	clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &deadline);
	lck_mtx_lock(&x55_image_lock);
	if (x55_image_request.pending) {
		lck_mtx_unlock(&x55_image_lock);
		if (timed_out != NULL) {
			*timed_out = true;
		}
		return NULL;
	}
	strlcpy(x55_image_request.dir, dir, sizeof(x55_image_request.dir));
	strlcpy(x55_image_request.name, name, sizeof(x55_image_request.name));
	x55_image_request.pending = true;
	thread_call_enter(x55_image_call);
	while (x55_image_request.pending) {
		if (lck_mtx_sleep_deadline(&x55_image_lock, LCK_SLEEP_DEFAULT, (event_t)&x55_image_request,
		    THREAD_UNINT, deadline) == THREAD_TIMED_OUT) {
			expired = true;
			break;
		}
	}
	if (!expired) {
		data = x55_image_request.data;
		*size = x55_image_request.size;
		if (disk != NULL) {
			*disk = x55_image_request.disk;
		}
	}
	lck_mtx_unlock(&x55_image_lock);
	if (timed_out != NULL) {
		*timed_out = expired;
	}
	if (expired) {
		hakios_munch_modem_progress("RAM image worker timed out after %u ms", timeout_ms);
	}
	return data;
}

static const uint8_t *
boot_image_read(const char *name, uint64_t *size, int *disk, bool *timed_out)
{
	uint64_t started = mach_absolute_time(), ns;
	const uint8_t *data;

	*size = 0;
	hakios_munch_modem_progress("firmware read begin: %s", name);
	data = hakios_munch_x55_image_read("fw/sdx55m", name, size, disk, 5000, timed_out);
	absolutetime_to_nanoseconds(mach_absolute_time() - started, &ns);
	hakios_munch_modem_progress("firmware read end: %s, %llu bytes, %llu ms, %s",
	    name, *size, ns / NSEC_PER_MSEC, data != NULL ? "ready" : "unavailable");
	return data;
}

/* fw/sdx55m/sahara.txt: "bhi FILE", "ID FILE", "ID zero" for empty EFS, and '#' comments. */
static bool
config_load(void)
{
	uint64_t size = 0;
	const char *text = (const char *)boot_image_read("sahara.txt", &size, NULL, NULL), *end;
	unsigned line = 0;

	image_count = 0;
	bhi_name[0] = 0;
	if (text == NULL || size == 0 || size > X55_MANIFEST_MAX) {
		x55_say("munch-x55: 4: missing or invalid fw/sdx55m/sahara.txt in the system image\n");
		return false;
	}
	end = text + size;
	for (const char *p = text; p < end;) {
		const char *line_end = p, *q, *name;
		char word[11];
		unsigned n = 0, length = 0;
		uint32_t id = 0;

		line++;
		while (line_end < end && *line_end != '\n') {
			line_end++;
		}
		for (q = p; q < line_end && (*q == ' ' || *q == '\t' || *q == '\r'); q++) {
		}
		while (q < line_end && *q != ' ' && *q != '\t' && *q != '#' && *q != '\r' && n < sizeof(word) - 1) {
			word[n++] = *q++;
		}
		word[n] = 0;
		if (q < line_end && *q != ' ' && *q != '\t' && *q != '#' && *q != '\r') {
			goto invalid;
		}
		while (q < line_end && (*q == ' ' || *q == '\t')) {
			q++;
		}
		for (name = q; q < line_end && *q != ' ' && *q != '\t' && *q != '#' && *q != '\r'; q++) {
			length++;
		}
		while (q < line_end && (*q == ' ' || *q == '\t' || *q == '\r')) {
			q++;
		}
		p = line_end < end ? line_end + 1 : end;
		if (q < line_end && *q != '#') {
			goto invalid;
		}
		if (n == 0 && length == 0) {
			continue;
		}
		if (n == 3 && memcmp(word, "bhi", 3) == 0) {
			if (bhi_name[0] || !firmware_name(name, length)) {
				goto invalid;
			}
			memcpy(bhi_name, name, length);
			bhi_name[length] = 0;
			continue;
		}
		for (unsigned i = 0; i < n; i++) {
			uint32_t digit = (uint32_t)(word[i] - '0');

			if (digit > 9 || id > (UINT32_MAX - digit) / 10) {
				goto invalid;
			}
			id = id * 10 + digit;
		}
		if (id == 0 || image_count == SAHARA_MAP_MAX ||
		    (efs_id(id) ? (length != 4 || memcmp(name, "zero", 4)) : !firmware_name(name, length))) {
			goto invalid;
		}
		for (unsigned i = 0; i < image_count; i++) {
			if (images[i].id == id) {
				goto invalid;
			}
		}
		images[image_count].id = id;
		memcpy(images[image_count].name, name, length);
		images[image_count++].name[length] = 0;
	}
	if (!bhi_name[0] || image_count == 0) {
		x55_say("munch-x55: 4: sahara.txt needs a BHI image and at least one Sahara ID\n");
		return false;
	}
	x55_say("munch-x55: 4: sahara.txt: the SBL is %s, %u images by ID\n", bhi_name, image_count);
	return true;

invalid:
	x55_say("munch-x55: 4: invalid sahara.txt line %u\n", line);
	return false;
}

static const uint8_t *
image_named(const char *name, uint64_t *size)
{
	/* The image cache owns this buffer for the lifetime of the RAM image. */
	return boot_image_read(name, size, NULL, NULL);
}

static const uint8_t *
mdm_image(uint32_t id, const char **name, uint64_t *size)
{
	for (unsigned i = 0; i < image_count; i++) {
		if (images[i].id == id) {
			const uint8_t *data;

			*name = images[i].name;
			if (efs_id(id)) {
				*size = X55_EMPTY_EFS_SIZE;
				for (unsigned e = 0; e < sizeof(efs_images) / sizeof(efs_images[0]); e++) {
					if (efs_images[e].id == id && efs_images[e].data != NULL) {
						*name = efs_images[e].name;
						*size = efs_images[e].size;
						return efs_images[e].data;
					}
				}
				return NULL;
			}
			data = image_named(*name, size);
			if (data == NULL) {
				x55_say("munch-x55: 5: missing firmware for Sahara ID %u\n", id);
			}
			return data;
		}
	}
	x55_say("munch-x55: 5: Sahara ID %u is missing from sahara.txt\n", id);
	return NULL;
}

static bool
efs_images_ready(void)
{
	for (unsigned i = 0; i < sizeof(efs_images) / sizeof(efs_images[0]); i++) {
		int disk = -1;
		bool timed_out;

		efs_images[i].data = boot_image_read(efs_images[i].name, &efs_images[i].size, &disk, &timed_out);
		if (timed_out) {
			x55_say("munch-x55: Sahara EFS preflight timed out at image %u\n", efs_images[i].id);
			return false;
		}
		if (efs_images[i].data != NULL &&
		    (disk != 0 || efs_images[i].size < 512 || efs_images[i].size > X55_EMPTY_EFS_SIZE)) {
			x55_say("munch-x55: Sahara EFS id %u invalid RAM system image entry\n", efs_images[i].id);
			return false;
		}
	}
	if ((efs_images[0].data == NULL) != (efs_images[1].data == NULL) ||
	    (efs_images[0].data == NULL && efs_images[2].data != NULL)) {
		x55_say("munch-x55: Sahara EFS snapshot set is incomplete\n");
		return false;
	}
	for (unsigned i = 0; i < sizeof(efs_images) / sizeof(efs_images[0]); i++) {
		x55_say("munch-x55: Sahara EFS id %u source %s\n", efs_images[i].id,
		    efs_images[i].data != NULL ? "private RAM image" : "synthetic zeroes");
	}
	return true;
}

/* Both transports use the same validated manifest and read-only RAM image. */
const uint8_t *hakios_munch_x55_manifest_image(uint32_t id, const char **name, uint64_t *size);
bool hakios_munch_x55_efs_ready(void);

const uint8_t *
hakios_munch_x55_manifest_image(uint32_t id, const char **name, uint64_t *size)
{
	*name = NULL;
	*size = 0;
	return mdm_image(id, name, size);
}

bool
hakios_munch_x55_efs_ready(void)
{
	return efs_images_ready();
}

/* Preflight the optional manifest and SBL before modem reset or PCIe setup. */
bool hakios_munch_x55_images_ready(bool manifest, const uint8_t **sbl, uint64_t *sbl_size);

bool
hakios_munch_x55_images_ready(bool manifest, const uint8_t **sbl, uint64_t *sbl_size)
{
	const char *name = "sbl1.mbn";

	manifest_enabled = manifest;
	if (manifest_enabled) {
		if (!config_load()) {
			return false;
		}
		if (x55_sim_profile && !efs_images_ready()) {
			return false;
		}
		name = bhi_name;
	}
	*sbl = image_named(name, sbl_size);
	if (*sbl == NULL || *sbl_size < 4 || *sbl_size > X55_BHI_MAX) {
		x55_say("munch-x55: 4: missing or invalid BHI image in fw/sdx55m\n");
		return false;
	}
	if (manifest_enabled && !hakios_munch_alt_modem()) {
		hakios_munch_modem_bhi_fingerprint(name, *sbl, *sbl_size);
	}
	return true;
}

/* image ids -> files of /fw/sdx55m (the OnePlus 8 Pro port's table, learnt on its X55; the ids are Qualcomm's) */
static struct { uint32_t id; char file[32]; } sahara_files[SAHARA_MAP_MAX] = {
	{ 21, "sbl1.mbn" }, { 25, "tz.mbn" }, { 23, "aop.mbn" }, { 8, "qdsp6sw.mbn" }, { 34, "mdmddr.mbn" }, { 36, "multi_image_qti.mbn" },
	{ 37, "multi_image.mbn" }, { 38, "xbl_cfg.elf" }, { 41, "devcfg.mbn" }, { 33, "hyp.mbn" }, { 16, "zero" }, { 17, "zero" },
	{ 20, "zero" }, { 40, "apdp.mbn" }, { 42, "sec.elf" }, { 29, "acdb.mbn" }, { 6, "apps.mbn" },
};
#define SAHARA_LEGACY_IMAGES 17
static unsigned sahara_mapped = SAHARA_LEGACY_IMAGES;
static const char *const sahara_candidates[] = { "apdp.mbn", "sec.elf", "acdb.mbn", "apps.mbn" };

static struct {
	uint32_t served_images;
	uint64_t bytes, deadline, complete_at;
	bool done, finished, images_complete, final_image, restart, awaiting_done, next_image, ddr_grace;
	bool mission_pending, mission_ready, mission_wait_failed, wake_held;
	bool cycle_pending;
	uint32_t unknown, active_id, mode;
	unsigned read_commands;
	unsigned rx_control[SAHARA_READ_DATA64 + 1], tx_control[SAHARA_READ_DATA64 + 1];
	const char *failure;
	const char *active_name;
	const uint8_t *active_data;
	uint64_t active_size;
} sahara;

static int
sahara_send(const void *data, size_t length)
{
	return hk_mhi_send(&x55_mhi, 2, data, length);
}

static void
sahara_word_packet(uint32_t cmd, const uint32_t *words, uint32_t count)
{
	uint32_t packet[16] = { 0 };

	packet[0] = cmd;
	packet[1] = 8 + 4 * count;
	for (uint32_t i = 0; i < count && i < 14; i++) {
		packet[2 + i] = words[i];
	}
	unsigned seen = ++sahara.tx_control[cmd <= SAHARA_READ_DATA64 ? cmd : 0];

	if (seen <= 32 || seen % 128 == 0) {
		hakios_munch_modem_progress("Sahara TX command %u, %u bytes", cmd, packet[1]);
	}
	if (sahara_send(packet, 8 + 4 * count) != 0) {
		x55_say("munch-x55: sahara: sending command %u failed\n", cmd);
		sahara.done = true;
	}
}

/* Keep the existing Munch lookup and candidate order for the default boot path. */
static const char *
legacy_image_name(uint32_t id)
{
	const char *file = NULL;

	for (unsigned i = 0; i < sahara_mapped; i++) {
		if (sahara_files[i].id == id) {
			file = sahara_files[i].file;
		}
	}
	for (unsigned c = 0; file == NULL && c < sizeof(sahara_candidates) / sizeof(sahara_candidates[0]) && sahara_mapped < SAHARA_MAP_MAX; c++) {
		bool taken = false;

		for (unsigned i = 0; i < sahara_mapped; i++) {
			taken = taken || strcmp(sahara_files[i].file, sahara_candidates[c]) == 0;
		}
		if (!taken) {
			sahara_files[sahara_mapped].id = id;
			strlcpy(sahara_files[sahara_mapped].file, sahara_candidates[c], sizeof(sahara_files[0].file));
			file = sahara_files[sahara_mapped++].file;
			x55_say("munch-x55: sahara: image %u is not in the table: GUESSED %s\n", id, file);
		}
	}
	return file;
}

static void
sahara_read_data(uint32_t id, uint64_t offset, uint64_t length)
{
	const bool efs = efs_id(id);
	const char *file = NULL;
	const uint8_t *image = NULL;
	uint64_t size = 0;
	uint64_t sent = 0, pause_at = x55_op_nanoseconds(NULL) + 8 * NSEC_PER_MSEC;
	static uint8_t chunk[0x2000];
	static unsigned logged;

	if (sahara.active_name != NULL && id == sahara.active_id) {
		file = sahara.active_name;
		image = sahara.active_data;
		size = sahara.active_size;
	} else if (manifest_enabled && sahara.active_name != NULL) {
		x55_say("munch-x55: sahara: image %u requested before image %u ended\n", id, sahara.active_id);
		goto failed;
	} else if (manifest_enabled) {
		image = mdm_image(id, &file, &size);
	} else {
		file = legacy_image_name(id);
		if (efs) {
			size = X55_EMPTY_EFS_SIZE;
		} else if (file != NULL) {
			image = image_named(file, &size);
		}
	}
	if (file == NULL) {
		x55_say("munch-x55: sahara: unknown image %u (offset %llu, length %llu)\n", id, offset, length);
		sahara.unknown = id;
		goto failed;
	}
	if (image == NULL && !efs) {
		x55_say("munch-x55: sahara: no firmware for image %u in fw/sdx55m\n", id);
		goto failed;
	}
	if (length > X55_SAHARA_REQUEST_MAX || length > UINT64_MAX - offset ||
	    (manifest_enabled && (length == 0 || offset >= size || length > size - offset))) {
		x55_say("munch-x55: sahara: invalid read for image %u (offset %llu, length %llu)\n", id, offset, length);
		goto failed;
	}
	sahara.active_id = id;
	sahara.active_name = file;
	sahara.active_data = image;
	sahara.active_size = size;
	if (logged++ < 60 || length >= 0x100000) {
		x55_say("munch-x55: sahara: image %u = %s (%llu bytes): %llu bytes from %llu\n", id, file, size, length, offset);
	}
	while (length > 0) {
		uint64_t take = length < sizeof(chunk) ? length : sizeof(chunk);
		uint64_t have = offset >= size ? 0 : (size - offset < take ? size - offset : take);
		uint64_t now = x55_op_nanoseconds(NULL);

		if (now >= sahara.deadline) {
			hakios_munch_modem_progress("Sahara deadline expired during image transfer");
			sahara.failure = "Sahara overall deadline";
			sahara.done = true;
			return;
		}
		if (now >= pause_at) {
			x55_poll_pause(1);
			pause_at = x55_op_nanoseconds(NULL) + 8 * NSEC_PER_MSEC;
			continue;
		}
		memset(chunk, 0, (size_t)take);
		if (image != NULL && have > 0) {
			memcpy(chunk, image + offset, (size_t)have);
		}
		if (sahara_send(chunk, (size_t)take) != 0) {
			x55_say("munch-x55: sahara: sending %llu bytes of %s failed\n", take, file);
			sahara.done = true;
			return;
		}
		offset += take;
		length -= take;
		sahara.bytes += take;
		sent += take;
		if (manifest_enabled && length > 0 && sent % X55_SAHARA_PROGRESS < take) {
			x55_say("munch-x55: sahara: image %u, %llu bytes sent in this request, %llu left\n", id, sent, length);
		}
	}
	return;

failed:
	if (manifest_enabled) {
		sahara_word_packet(SAHARA_RESET, NULL, 0);
	}
	sahara.done = true;
}

/* The table layout is shared with mission EFS. Boot reads use the framing in
 * op8pro tools/sahara_dump.py, including the 24-byte MEMORY_READ_64. */
#define SAHARA_DUMP_ENTRIES 128u
#define SAHARA_DUMP_CHUNK 4096u
#define SAHARA_DUMP_REGION_MAX (64u << 10)
#define SAHARA_DUMP_BUDGET (1u << 20) /* Includes table reads and aliases within DDRCS0. */
#define SAHARA_DUMP_DIAGNOSTIC_RANK 3u
#define SAHARA_DUMP_TIME_NS (12u * NSEC_PER_SEC)
#define SAHARA_DUMP_RESET_NS (500u * NSEC_PER_MSEC)
/* e404 smem.c legacy global heap and microdump_collector.c's MSS0 item. */
#define X55_SMEM_HEADER 208u
#define X55_SMEM_TOC_ENTRY 16u
#define X55_SMEM_TOC_END (X55_SMEM_HEADER + 512u * X55_SMEM_TOC_ENTRY)
#define X55_SMEM_MSS0 421u
#define X55_SMEM_REASON_MAX 512u
/* Modem-side SDX55 smem_mem extent in Qualcomm's qcom-sdx55.dtsi.
 * Use it only when an announced DDRCS0 fully contains the extent. */
#define X55_SMEM_SDX55_BASE 0x8fe40000u
#define X55_SMEM_SDX55_SIZE 0x000c0000u
/* Version 12 global partition directory and allocation metadata. */
#define X55_SMEM_PTABLE_SIZE 4096u
#define X55_SMEM_PTABLE_HEADER 32u
#define X55_SMEM_PTABLE_ENTRY 48u
#define X55_SMEM_PART_HEADER 32u
#define X55_SMEM_ALLOC_HEADER 16u
#define X55_SMEM_MAX_ALLOC_HEADERS 128u
#define X55_SMEM_GLOBAL_HOSTS 0xfffefffeu

enum sahara_dump_phase {
	DUMP_IDLE, DUMP_ANNOUNCE, DUMP_TABLE, DUMP_REGION,
	DUMP_SMEM_HEADER, DUMP_SMEM_TOC, DUMP_SMEM_PTABLE, DUMP_SMEM_PART,
	DUMP_SMEM_ALLOC, DUMP_SMEM_REASON, DUMP_RESET
};
enum sahara_dump_kind {
	DUMP_LEGACY, DUMP_RST_STAT, DUMP_PMIC_PON, DUMP_PMON_HIS, DUMP_FSM_STS,
	DUMP_FSM_CTRL, DUMP_PBUS_LOG, DUMP_SCRIPT, DUMP_DDR, DUMP_SMEM
};
static const struct {
	const char *name;
	uint32_t max_size;
} sahara_diagnostics[] = {
	[DUMP_RST_STAT] = { "RST_STAT", 4 },
	[DUMP_PMIC_PON] = { "PMIC_PON", 8 },
	[DUMP_PMON_HIS] = { "PMON_HIS", 0xcc },
	[DUMP_FSM_STS] = { "FSM_STS", 4 },
	[DUMP_FSM_CTRL] = { "FSM_CTRL", 4 },
	[DUMP_PBUS_LOG] = { "PBUS_LOG", 0x400 },
	[DUMP_SCRIPT] = { "load.cmm", 4096 },
	[DUMP_DDR] = { "DDRCS0", 0 },
	[DUMP_SMEM] = { "SMEM", 0 },
};
struct sahara_dump_region {
	uint64_t base;
	uint32_t size;
	unsigned rank;
	enum sahara_dump_kind kind;
};
static struct {
	enum sahara_dump_phase phase;
	enum sahara_dump_kind kind;
	bool wide, ddr_ambiguous, smem_ambiguous, smem_cached, smem_tried, alternate;
	bool got_rst_stat, got_pon_poff;
	uint32_t rst_stat;
	uint8_t pon_poff;
	uint64_t deadline, base;
	uint64_t ddr_base, ddr_size, smem_base, smem_size, smem_part;
	uint32_t size, offset, pending, entries, stride, regions, requested, smem_used;
	uint32_t smem_part_size, smem_uncached_end, smem_cached_end, smem_cacheline, smem_headers;
	uint8_t scratch[SAHARA_DUMP_ENTRIES * 64];
	struct sahara_dump_region selected[SAHARA_DUMP_ENTRIES];
	char line[192], reason[192];
	unsigned line_length, rank, reason_rank;
} sahara_dump;

static const char *
sahara_dump_find(const char *text, const char *word)
{
	size_t length = strlen(word);

	for (; *text != '\0'; text++) {
		if (strncasecmp(text, word, length) == 0) {
			return text;
		}
	}
	return NULL;
}

static bool
sahara_dump_private(const char *text)
{
	static const char *const fields[] = {
		"imei", "imsi", "iccid", "msisdn", "phone", "dial", "sms", "pdu", "apn",
		"password", "passwd", "user=", "username", "credential", "subscriber", "access point",
		"ssid", "message body", "text message", "@"
	};

	for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		if (sahara_dump_find(text, fields[i])) {
			return true;
		}
	}
	return false;
}

static bool
sahara_dump_digit(char c)
{
	return c >= '0' && c <= '9';
}

static bool
sahara_dump_identifier(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || sahara_dump_digit(c);
}

static void
sahara_dump_mask(char *text)
{
	/* Cover long digit runs, punctuated numbers and dotted addresses. */
	for (char *p = text; *p != '\0';) {
		if (!sahara_dump_digit(*p)) {
			p++;
			continue;
		}
		char *start = p, *end = p;
		unsigned digits = 0, dots = 0;

		while (*p != '\0' && (sahara_dump_digit(*p) || strchr(" .:+()-/", *p) != NULL)) {
			if (sahara_dump_digit(*p)) {
				digits++;
				end = p + 1;
			} else {
				dots += *p == '.';
			}
			p++;
		}
		if (digits >= 6 || dots >= 3) {
			memset(start, '*', (size_t)(end - start));
		}
	}
}

static const char *
sahara_dump_source(const char *line, const char **end)
{
	const char *suffix = sahara_dump_find(line, ".c:");
	if (suffix == NULL) {
		suffix = sahara_dump_find(line, ".cpp:");
	}
	if (suffix == NULL) {
		return NULL;
	}
	const char *source = suffix, *digits = strchr(suffix, ':') + 1;
	while (source > line && sahara_dump_identifier(source[-1])) {
		source--;
	}
	for (*end = digits; sahara_dump_digit(**end); (*end)++) {
	}
	return source != suffix && suffix - source <= 48 && *end != digits ? source : NULL;
}

static void
sahara_dump_line(void)
{
	static const char *const classes[] = {
		"SFR Init: wdog or kernel error suspected.", "modem watchdog", "watchdog", "wdog",
		"assert", "panic", "exception", "fatal", "timeout", "err_", "failed", "error", "crash", "abort"
	};
	char *line = sahara_dump.line;
	uint32_t length = sahara_dump.line_length;

	if (length >= 8 && length < sizeof(sahara_dump.line)) {
		line[length] = '\0';
		if (sahara_dump_private(line)) {
			goto clear;
		}
		const char *kind = sahara_dump_find(line, "ssr:") ? "SSR" : NULL;
		for (unsigned i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) {
			if (sahara_dump_find(line, classes[i])) {
				kind = classes[i];
				break;
			}
		}
		const char *end = NULL, *source = sahara_dump.alternate ? NULL : sahara_dump_source(line, &end);
		unsigned rank = sahara_dump.rank + (source != NULL ? 4 : 0) + (kind != NULL ? 1 : 0);

		/* Only render the source location and a fixed failure class. A
		 * free-form tail may contain traffic or credentials without labels. */
		if (rank > sahara_dump.reason_rank && (source != NULL || kind != NULL)) {
			bzero(sahara_dump.reason, sizeof(sahara_dump.reason));
			if (source != NULL && end - source < 80) {
				snprintf(sahara_dump.reason, sizeof(sahara_dump.reason), "%.*s%s%s", (int)(end - source), source,
				    kind != NULL ? " " : "", kind != NULL ? kind : "");
			} else {
				snprintf(sahara_dump.reason, sizeof(sahara_dump.reason), "%s", kind != NULL ? kind : "source location redacted");
			}
			sahara_dump_mask(sahara_dump.reason);
			sahara_dump.reason_rank = rank;
		}
	}
clear:
	if (length != 0) {
		bzero(line, sizeof(sahara_dump.line));
	}
	sahara_dump.line_length = 0;
}

static uint32_t
sahara_dump_le32(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool
sahara_dump_contains(uint64_t base, uint64_t size, uint64_t address, uint64_t length)
{
	return address >= base && length <= size && address - base <= size - length;
}

static void
sahara_dump_smem_hint(uint64_t address, uint64_t size)
{
	if ((address & 3) != 0) {
		return;
	}
	if ((address != 0 && sahara_dump.smem_base != 0 && sahara_dump.smem_base != address) ||
	    (size != 0 && sahara_dump.smem_size != 0 && sahara_dump.smem_size != size)) {
		sahara_dump.smem_ambiguous = true;
		return;
	}
	if (address != 0) {
		sahara_dump.smem_base = address;
	}
	if (size != 0) {
		sahara_dump.smem_size = size;
	}
}

static const char *
sahara_dump_skip_space(const char *p)
{
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	return p;
}

/* Interpret only an explicit SMEM label or a load of an SMEM image. Never
 * execute PRACTICE commands or treat a DDRCS0 load address as an SMEM hint. */
static void
sahara_dump_script_hint(const char *line)
{
	static const char *const labels[] = { "smem_base", "smem_start", "smem_addr", "smem", "smem_size" };
	const char *p = sahara_dump_skip_space(line);
	bool binary = strncasecmp(p, "data.load.binary ", 17) == 0 || strncasecmp(p, "d.load.binary ", 14) == 0;
	bool extent = false;

	if (binary) {
		p = sahara_dump_skip_space(strchr(p, ' '));
		if (*p == '"') {
			p++;
		}
		if (strncasecmp(p, "smem.bin", 8) != 0) {
			return;
		}
		p += 8;
		if (*p == '"') {
			p++;
		}
		if (*p != ' ' && *p != '\t') {
			return;
		}
	} else {
		if (*p == ';') {
			p = sahara_dump_skip_space(p + 1);
		}
		if (*p == '&') {
			p++;
		}
		unsigned i;
		for (i = 0; i < sizeof(labels) / sizeof(labels[0]); i++) {
			size_t size = strlen(labels[i]);
			if (strncasecmp(p, labels[i], size) == 0 && !sahara_dump_identifier(p[size])) {
				extent = strcmp(labels[i], "smem_size") == 0;
				p += size;
				break;
			}
		}
		if (i == sizeof(labels) / sizeof(labels[0])) {
			return;
		}
		p = sahara_dump_skip_space(p);
		if (*p == '=' || *p == ':') {
			p++;
		}
	}
	p = sahara_dump_skip_space(p);
	if ((p[0] == 'A' || p[0] == 'a') && p[1] == ':') {
		p += 2;
	}
	bool prefix = strncasecmp(p, "0x", 2) == 0;
	if (prefix) {
		p += 2;
	}
	uint64_t address = 0;
	unsigned digits = 0;
	for (; ; p++) {
		unsigned lower = (unsigned char)*p | 0x20u;
		unsigned nibble = sahara_dump_digit(*p) ? (unsigned)(*p - '0') :
		    (lower >= 'a' && lower <= 'f' ? lower - 'a' + 10u : 16u);
		if (nibble >= 16) {
			break;
		}
		if (++digits > 16) {
			return;
		}
		address = (address << 4) | nibble;
	}
	if ((prefix ? digits != 0 : digits >= 8) && (*p == '\0' || *p == ' ' || *p == '\t' || *p == ';')) {
		sahara_dump_smem_hint(extent ? 0 : address, extent ? address : 0);
	}
}

static bool
sahara_dump_power_text(const char *line)
{
	static const char *const words[] = { "pbus", "reset", "watchdog", "ps_hold", "kpdpwr", "pmic", "pon", "fault" };

	for (unsigned i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
		if (sahara_dump_find(line, words[i]) != NULL) {
			return true;
		}
	}
	return false;
}

static bool
sahara_dump_public_word(const char *word, size_t length, bool script)
{
	static const char *const diagnostic[] = {
		"ssr", "mss", "mss0", "modem", "sdx55", "amss", "wdog", "watchdog", "bark", "bite", "fatal", "exception",
		"assert", "assertion", "failed", "failure", "error", "timeout", "abort", "panic", "crash", "restart", "reset",
		"warm", "cold", "soft", "hard", "start", "boot", "after", "before", "during", "pbus", "pon", "poff", "pmic",
		"ps_hold", "kpdpwr", "kpdpwr_n", "resin", "resin_n", "fault", "uvlo", "ovlo", "power", "stage"
	};
	static const char *const trace32[] = {
		"a", "p", "data", "d", "load", "binary", "bin", "elf", "add", "noclear", "nocode", "nosymbol", "verify", "system",
		"cpu", "cortexa7", "cortexa53", "up", "down", "mode", "attach", "do", "enddo", "return", "area", "create", "select",
		"print", "mmu", "format", "scan", "on", "off", "global", "local", "private", "map", "dump", "smem", "smem_base",
		"smem_start", "smem_addr", "smem_size", "ddrcs0", "ocimem", "coderam", "dataram", "msgram", "shrm_mem", "dcc_sram",
		"dcc_cfg", "pmic_pon", "pmon_his", "pbus_log", "rst_stat", "fsm_sts", "fsm_ctrl", "ipa_gsi", "ipa_iu", "ipa_sram",
		"ipa_mbox", "ipa_hram", "ipa_seq", "load_cmm"
	};
	const char *const *words = script ? trace32 : diagnostic;
	size_t count = script ? sizeof(trace32) / sizeof(trace32[0]) : sizeof(diagnostic) / sizeof(diagnostic[0]);

	for (size_t i = 0; i < count; i++) {
		if (strlen(words[i]) == length && strncasecmp(word, words[i], length) == 0) {
			return true;
		}
	}
	if (script && length == 7 && strncasecmp(word, "msgram", 6) == 0 && word[6] >= '0' && word[6] <= '7') {
		return true;
	}
	for (size_t i = 0; i < length; i++) {
		if (!sahara_dump_digit(word[i])) {
			return false;
		}
	}
	return true;
}

/* Both firmware text and script comments can contain unrelated data. Keep
 * diagnostic vocabulary and source locations or Trace32 syntax and operands. */
static void
sahara_dump_public_text(char *line, bool script)
{
	const char *end = NULL, *source = script || sahara_dump.alternate ? NULL : sahara_dump_source(line, &end);

	for (char *p = line; *p != '\0';) {
		if (p == source) {
			p += end - source;
		} else if (sahara_dump_identifier(*p)) {
			char *word = p++;
			while (sahara_dump_identifier(*p)) {
				p++;
			}
			if (script && p - word > 2 && strncasecmp(word, "0x", 2) == 0) {
				memset(word + 2, '*', (size_t)(p - word - 2));
			} else if (!sahara_dump_public_word(word, (size_t)(p - word), script)) {
				memset(word, '*', (size_t)(p - word));
			}
		} else {
			p++;
		}
	}
	sahara_dump_mask(line);
	if (sahara_dump.alternate) {
		for (char *p = line; *p != '\0'; p++) {
			if (sahara_dump_digit(*p)) {
				*p = '*';
			}
		}
	}
}

static void
sahara_dump_text(enum sahara_dump_kind kind, const uint8_t *data, uint32_t size)
{
	char *line = sahara_dump.line;
	unsigned used = 0, lines = 0, limit = kind == DUMP_SCRIPT ? 80 : 16;

	for (uint32_t i = 0; i <= size; i++) {
		unsigned c = i == size ? 0 : data[i];
		if ((c >= ' ' && c <= '~') || c == '\t') {
			if (used < sizeof(sahara_dump.line)) {
				line[used++] = c == '\t' ? ' ' : (char)c;
			}
			continue;
		}
		if (used != 0 && used < sizeof(sahara_dump.line)) {
			line[used] = '\0';
			if (!sahara_dump_private(line)) {
				if (kind == DUMP_SCRIPT) {
					sahara_dump_script_hint(line);
				}
				if (sahara_dump.alternate && kind == DUMP_PBUS_LOG) {
					sahara_dump.line_length = used;
					sahara_dump_line();
				}
				if (!sahara_dump.alternate && lines < limit &&
				    (kind == DUMP_SCRIPT || sahara_dump_power_text(line))) {
					sahara_dump_public_text(line, kind == DUMP_SCRIPT);
					x55_say("munch-x55: sahara: %s: %s\n", sahara_diagnostics[kind].name, line);
					lines++;
				}
			}
		}
		used = 0;
	}
	bzero(line, sizeof(sahara_dump.line));
}

static void
sahara_dump_pon(const char *field, uint8_t bits, const char *const names[8])
{
	for (unsigned i = 0; i < 8; i++) {
		if ((bits & (1u << i)) != 0) {
			x55_say("munch-x55: sahara: %s bit %u: %s\n", field, i, names[i]);
		}
	}
}

static const char *const sahara_pon_poff_names[8] = {
	"software reset", "PS_HOLD", "PMIC_WD (watchdog, stage unknown)", "GP1", "GP2",
	"KPDPWR_AND_RESIN", "RESIN_N", "KPDPWR_N"
};

static void
sahara_dump_registers(enum sahara_dump_kind kind, const uint8_t *data, uint32_t size)
{
	/* Register bit labels from e404 qpnp-power-on.c. The SDX55 boot dump's
	 * packing is undocumented here, so the decoded views are conditional. */
	static const char *const power_on[8] = {
		"hard reset", "SMPL", "RTC", "DC", "USB", "PON1", "CBL", "KPDPWR"
	};
	for (uint32_t offset = 0; !sahara_dump.alternate && offset < size; offset += 16) {
		static const char hex[] = "0123456789abcdef";
		char text[16 * 3];
		uint32_t n = size - offset < 16 ? size - offset : 16;

		for (uint32_t i = 0; i < n; i++) {
			uint8_t byte = data[offset + i];
			text[3 * i] = hex[byte >> 4];
			text[3 * i + 1] = hex[byte & 15];
			text[3 * i + 2] = ' ';
		}
		text[3 * n - 1] = '\0';
		x55_say("munch-x55: sahara: %s: %s\n", sahara_diagnostics[kind].name, text);
	}
	if (kind == DUMP_PMIC_PON && size == 8) {
		sahara_dump_pon("PMIC_PON if C0-C7, PON", data[0], power_on);
		x55_say("munch-x55: sahara: PMIC_PON if C0-C7: %s\n", data[2] ? "warm reset" : "no warm reset bit");
		if (data[7] & 0x80) {
			sahara_dump.pon_poff = data[5];
			sahara_dump.got_pon_poff = true;
			sahara_dump_pon("PMIC_PON if C0-C7, POFF", data[5], sahara_pon_poff_names);
		} else if (data[7] & 0x60) {
			x55_say("munch-x55: sahara: PMIC_PON if C0-C7: %s sequence (detail registers absent)\n",
			    data[7] & 0x40 ? "fault" : "stage-3 reset");
		}
	} else if (kind == DUMP_RST_STAT && size == 4) {
		sahara_dump.rst_stat = sahara_dump_le32(data);
		sahara_dump.got_rst_stat = true;
	}
}

static void
sahara_dump_finish(bool reset)
{
	bool alternate = sahara_dump.alternate;

	if (sahara_dump.reason_rank != 0) {
		x55_say("munch-x55: sahara: crash reason: %s\n", sahara_dump.reason);
	} else {
		x55_say("munch-x55: sahara: crash reason unavailable\n");
	}
	bzero(&sahara_dump, sizeof(sahara_dump));
	if (alternate) {
		sahara_dump.phase = DUMP_RESET;
		return;
	}
	sahara.failure = "Sahara boot memory debug";
	if (!reset) {
		sahara.done = true;
		return;
	}
	sahara_dump.phase = DUMP_RESET;
	sahara_dump.deadline = x55_op_nanoseconds(NULL) + SAHARA_DUMP_RESET_NS;
	sahara_word_packet(SAHARA_RESET, NULL, 0);
}

static void
sahara_dump_read(void)
{
	uint64_t address = sahara_dump.base + sahara_dump.offset;
	uint32_t left = sahara_dump.size - sahara_dump.offset;
	uint32_t count = left < SAHARA_DUMP_CHUNK ? left : SAHARA_DUMP_CHUNK;
	uint32_t words[4] = { (uint32_t)address, count };

	if (count > SAHARA_DUMP_BUDGET - sahara_dump.requested) {
		x55_say("munch-x55: sahara: memory debug read budget reached\n");
		sahara_dump_finish(true);
		return;
	}
	sahara_dump.requested += count;
	sahara_dump.pending = count;
	if (sahara_dump.alternate) {
		return;
	}
	if (sahara_dump.wide) {
		words[1] = (uint32_t)(address >> 32);
		words[2] = count;
		sahara_word_packet(SAHARA_64BIT_MEM_READ, words, 4);
	} else {
		sahara_word_packet(SAHARA_MEM_READ, words, 2);
	}
}

static bool
sahara_dump_span(uint64_t base, uint64_t length)
{
	uint64_t limit = sahara_dump.wide ? UINT64_MAX : UINT32_MAX;

	return base <= limit && length != 0 && length - 1 <= limit - base;
}

static unsigned
sahara_dump_rank(const char *name)
{
	if (sahara_dump_find(name, "sfr") || sahara_dump_find(name, "reason")) {
		return 2;
	}
	return sahara_dump_find(name, "smem") || sahara_dump_find(name, "err") ||
	       sahara_dump_find(name, "log") ? 1 : 0;
}

static void
sahara_dump_request(enum sahara_dump_phase phase, uint64_t base, uint32_t size)
{
	sahara_dump.phase = phase;
	sahara_dump.base = base;
	sahara_dump.size = size;
	sahara_dump.offset = 0;
	sahara_dump_read();
}

static enum sahara_dump_kind
sahara_dump_kind(const char *name)
{
	for (unsigned i = DUMP_RST_STAT; i <= DUMP_SMEM; i++) {
		const char *label = sahara_diagnostics[i].name;
		size_t length = strlen(label);
		if (strncasecmp(name, label, length) == 0 &&
		    (name[length] == '\0' || (i != DUMP_SCRIPT && strcasecmp(name + length, ".bin") == 0))) {
			return (enum sahara_dump_kind)i;
		}
	}
	return DUMP_LEGACY;
}

static void
sahara_dump_table(void)
{
	unsigned selected_kinds = 0;

	for (unsigned i = 0; i < sahara_dump.entries; i++) {
		const uint8_t *entry = sahara_dump.scratch + i * sahara_dump.stride;
		unsigned width = sahara_dump.wide ? 8 : 4;
		uint64_t base = 0, length = 0;
		char name[21] = { 0 }, description[21] = { 0 };

		memcpy(&base, entry + width, width);
		memcpy(&length, entry + 2 * width, width);
		memcpy(description, entry + 3 * width, 20);
		memcpy(name, entry + 3 * width + 20, 20);
		enum sahara_dump_kind kind = sahara_dump_kind(name);
		unsigned rank = kind == DUMP_LEGACY ? MAX(sahara_dump_rank(name), sahara_dump_rank(description)) :
		    SAHARA_DUMP_DIAGNOSTIC_RANK;

		bool safe_name = !sahara_dump_private(name);
		for (unsigned j = 0; name[j] != '\0'; j++) {
			safe_name &= sahara_dump_identifier(name[j]) || name[j] == '.' || name[j] == '-';
		}
		sahara_dump_mask(name);
		if (!sahara_dump.alternate) {
			x55_say("munch-x55: sahara: memory region %u %s at %#llx length %#llx\n", i + 1,
			    !safe_name ? "[redacted]" : name[0] != '\0' ? name : "[unnamed]", base, length);
		} else if (kind == DUMP_LEGACY) {
			safe_name = safe_name && !sahara_dump_private(description) &&
			    !sahara_dump_find(name, "efs") && !sahara_dump_find(description, "efs");
		}
		bzero(name, sizeof(name));
		bzero(description, sizeof(description));
		if (!safe_name || !sahara_dump_span(base, length)) {
			continue;
		}
		if (kind == DUMP_DDR) {
			if (sahara_dump.ddr_size != 0 && (sahara_dump.ddr_base != base || sahara_dump.ddr_size != length)) {
				sahara_dump.ddr_ambiguous = true;
			} else {
				sahara_dump.ddr_base = base;
				sahara_dump.ddr_size = length;
			}
		} else if (kind == DUMP_SMEM) {
			sahara_dump_smem_hint(base, length);
		} else if (kind == DUMP_LEGACY ? rank != 0 && length <= SAHARA_DUMP_REGION_MAX :
		    length <= sahara_diagnostics[kind].max_size && (selected_kinds & (1u << kind)) == 0) {
			selected_kinds |= 1u << kind;
			sahara_dump.selected[sahara_dump.regions++] = (struct sahara_dump_region){ base, (uint32_t)length, rank, kind };
		}
	}
	bzero(sahara_dump.scratch, sizeof(sahara_dump.scratch));
	for (unsigned i = 0; i < sahara_dump.regions; i++) {
		struct sahara_dump_region *region = &sahara_dump.selected[i];
		uint64_t a = region->base, b = sahara_dump.ddr_base;
		if (region->kind == DUMP_LEGACY && (sahara_dump.ddr_ambiguous || (sahara_dump.ddr_size != 0 &&
		    (a < b ? b - a < region->size : a - b < sahara_dump.ddr_size)))) {
			region->rank = 0;
		}
	}
}

static void
sahara_dump_smem_read(enum sahara_dump_phase phase, uint64_t base, uint32_t size)
{
	bzero(sahara_dump.scratch, sahara_dump.size);
	sahara_dump_request(phase, base, size);
}

/* Walk the partition's allocation headers. Skip the payload of every item
 * except MSS0, and bound the number of small reads even within a valid table. */
static bool
sahara_dump_smem_alloc(uint32_t next)
{
	uint32_t cacheline = sahara_dump.smem_cacheline;
	uint32_t cached_header = cacheline > X55_SMEM_ALLOC_HEADER ? cacheline : X55_SMEM_ALLOC_HEADER;

	if (!sahara_dump.smem_cached && next == sahara_dump.smem_uncached_end) {
		sahara_dump.smem_cached = true;
		next = cacheline != 0 ? sahara_dump.smem_part_size - cached_header : 0;
	}
	if (++sahara_dump.smem_headers > X55_SMEM_MAX_ALLOC_HEADERS || (sahara_dump.smem_cached ?
	    next <= sahara_dump.smem_cached_end :
	    !sahara_dump_contains(0, sahara_dump.smem_uncached_end, next, X55_SMEM_ALLOC_HEADER))) {
		return false;
	}
	sahara_dump_smem_read(DUMP_SMEM_ALLOC, sahara_dump.smem_part + next, X55_SMEM_ALLOC_HEADER);
	return true;
}

static void sahara_dump_next(void);

static void
sahara_dump_smem(void)
{
	const uint8_t *p = sahara_dump.scratch;
	uint64_t base = sahara_dump.smem_base;
	const char *failure = NULL;

	switch (sahara_dump.phase) {
	case DUMP_SMEM_HEADER: {
		uint32_t version = sahara_dump_le32(p + 92) >> 16;
		uint32_t used = sahara_dump_le32(p + 196), remaining = sahara_dump_le32(p + 200);

		if (sahara_dump_le32(p + 192) != 1 || sahara_dump_le32(p + 204) != 0) {
			failure = "invalid SMEM heap header";
			break;
		}
		if (version == 12) {
			uint64_t size = sahara_dump.smem_size;
			if (size < 2 * X55_SMEM_PTABLE_SIZE || (size % X55_SMEM_PTABLE_SIZE) != 0 ||
			    !sahara_dump_contains(sahara_dump.ddr_base, sahara_dump.ddr_size, base, size)) {
				failure = "SMEM version 12 needs a valid explicit extent";
				break;
			}
			sahara_dump_smem_read(DUMP_SMEM_PTABLE, base + (size - X55_SMEM_PTABLE_SIZE), X55_SMEM_PTABLE_SIZE);
			return;
		}
		if (version != 11) {
			failure = "unsupported SMEM heap version";
			break;
		}
		if (used < X55_SMEM_TOC_END ||
		    !sahara_dump_contains(sahara_dump.ddr_base, sahara_dump.ddr_size, base, (uint64_t)used + remaining) ||
		    (sahara_dump.smem_size != 0 && (uint64_t)used + remaining > sahara_dump.smem_size)) {
			failure = "invalid SMEM heap header";
			break;
		}
		sahara_dump.smem_used = used;
		sahara_dump_smem_read(DUMP_SMEM_TOC, base + X55_SMEM_HEADER + X55_SMEM_MSS0 * X55_SMEM_TOC_ENTRY,
		    X55_SMEM_TOC_ENTRY);
		return;
	}
	case DUMP_SMEM_TOC: {
		uint32_t offset = sahara_dump_le32(p + 4), size = sahara_dump_le32(p + 8);
		uint32_t aux = sahara_dump_le32(p + 12) & ~3u;

		if (sahara_dump_le32(p) != 1 || (aux != 0 && aux != base) || offset < X55_SMEM_TOC_END ||
		    (offset & 7) != 0 || (size & 7) != 0 || size == 0 || size > X55_SMEM_REASON_MAX ||
		    !sahara_dump_contains(0, sahara_dump.smem_used, offset, size)) {
			failure = "missing or invalid SMEM SSR item";
			break;
		}
		sahara_dump_smem_read(DUMP_SMEM_REASON, base + offset, size);
		return;
	}
	case DUMP_SMEM_PTABLE: {
		uint32_t count = sahara_dump_le32(p + 8);
		const uint8_t *global = NULL;
		if (memcmp(p, "$TOC", 4) == 0 && sahara_dump_le32(p + 4) == 1 &&
		    count <= (X55_SMEM_PTABLE_SIZE - X55_SMEM_PTABLE_HEADER) / X55_SMEM_PTABLE_ENTRY) {
			for (uint32_t i = 0; i < count; i++) {
				const uint8_t *entry = p + X55_SMEM_PTABLE_HEADER + i * X55_SMEM_PTABLE_ENTRY;
				if (sahara_dump_le32(entry + 12) == X55_SMEM_GLOBAL_HOSTS) {
					if (global != NULL) {
						global = NULL;
						break;
					}
					global = entry;
				}
			}
		}
		failure = "missing or invalid SMEM global partition entry";
		if (global == NULL) {
			break;
		}
		uint32_t offset = sahara_dump_le32(global), size = sahara_dump_le32(global + 4);
		uint32_t cacheline = sahara_dump_le32(global + 16);
		if (offset < X55_SMEM_HEADER || size < X55_SMEM_PART_HEADER ||
		    !sahara_dump_contains(0, sahara_dump.smem_size - X55_SMEM_PTABLE_SIZE, offset, size) ||
		    (cacheline != 0 && ((cacheline & (cacheline - 1)) != 0 || cacheline > size))) {
			break;
		}
		sahara_dump.smem_part = base + offset;
		sahara_dump.smem_part_size = size;
		sahara_dump.smem_cacheline = cacheline;
		sahara_dump_smem_read(DUMP_SMEM_PART, base + offset, X55_SMEM_PART_HEADER);
		return;
	}
	case DUMP_SMEM_PART:
		sahara_dump.smem_uncached_end = sahara_dump_le32(p + 12);
		sahara_dump.smem_cached_end = sahara_dump_le32(p + 16);
		if (memcmp(p, "$PRT", 4) != 0 || sahara_dump_le32(p + 4) != X55_SMEM_GLOBAL_HOSTS ||
		    sahara_dump_le32(p + 8) != sahara_dump.smem_part_size ||
		    sahara_dump.smem_uncached_end < X55_SMEM_PART_HEADER ||
		    sahara_dump.smem_uncached_end > sahara_dump.smem_cached_end ||
		    sahara_dump.smem_cached_end > sahara_dump.smem_part_size) {
			failure = "invalid SMEM global partition header";
			break;
		}
		if (!sahara_dump_smem_alloc(X55_SMEM_PART_HEADER)) {
			failure = "SMEM global partition has no readable allocations";
			break;
		}
		return;
	case DUMP_SMEM_ALLOC: {
		uint32_t id = sahara_dump_le32(p), size = sahara_dump_le32(p + 4), padding = sahara_dump_le32(p + 8);
		uint32_t pos = (uint32_t)(sahara_dump.base - sahara_dump.smem_part);
		uint32_t offset, next;
		failure = "invalid SMEM allocation header";

		if ((id & 0xffff) != 0xa5a5 || size <= (padding & 0xffff)) {
			break;
		}
		if (sahara_dump.smem_cached) {
			uint32_t alignment = MAX(sahara_dump.smem_cacheline, X55_SMEM_ALLOC_HEADER);
			if (size > pos - sahara_dump.smem_cached_end) {
				break;
			}
			offset = pos - size;
			next = offset >= alignment ? offset - alignment : 0;
		} else {
			offset = pos + X55_SMEM_ALLOC_HEADER;
			if (!sahara_dump_contains(0, sahara_dump.smem_uncached_end, offset, (uint64_t)(padding >> 16) + size)) {
				break;
			}
			offset += padding >> 16;
			next = offset + size;
		}
		if ((id >> 16) == X55_SMEM_MSS0) {
			uint32_t reason_length = size - (padding & 0xffff);
			if (reason_length > X55_SMEM_REASON_MAX) {
				failure = "SMEM SSR item exceeds reason limit";
				break;
			}
			sahara_dump_smem_read(DUMP_SMEM_REASON, sahara_dump.smem_part + offset, reason_length);
		} else if (!sahara_dump_smem_alloc(next)) {
			failure = "SMEM SSR item missing within allocation header limit";
			break;
		}
		return;
	}
	case DUMP_SMEM_REASON: {
		unsigned used = 0;
		while (used < sahara_dump.size && p[used] >= ' ' && p[used] <= '~') {
			used++;
		}
		if (used == 0 || used == sahara_dump.size || (p[used] != '\0' && p[used] != '\n' && p[used] != '\r')) {
			failure = "SMEM SSR item has no bounded printable reason";
			break;
		}
		/* Check the complete line, then keep only the diagnostic fields
		 * accepted by the dump formatter. The SMEM tail is free-form. */
		sahara_dump.scratch[used] = '\0';
		x55_say("munch-x55: sahara: SMEM MSS0 reason read\n");
		if (sahara_dump_private((const char *)p)) {
			break;
		}
		sahara_dump.line_length = MIN(used, sizeof(sahara_dump.line) - 1);
		memcpy(sahara_dump.line, p, sahara_dump.line_length);
		sahara_dump.rank = 255;
		sahara_dump_line();
		break;
	}
	default:
		break;
	}
	if (failure != NULL) {
		x55_say("munch-x55: sahara: %s\n", failure);
		bzero(sahara_dump.scratch, sahara_dump.size);
		sahara_dump_next();
		return;
	}
	sahara_dump_finish(true);
}

static void
sahara_dump_next(void)
{
	struct sahara_dump_region *region = NULL;
	for (unsigned i = 0; i < sahara_dump.regions; i++) {
		struct sahara_dump_region *candidate = &sahara_dump.selected[i];
		if (candidate->rank != 0 && (region == NULL || candidate->rank > region->rank)) {
			region = candidate;
		}
	}
	if (!sahara_dump.smem_tried && (region == NULL || region->rank < SAHARA_DUMP_DIAGNOSTIC_RANK)) {
		sahara_dump.smem_tried = true;
		if (sahara_dump.got_rst_stat) {
			if (sahara_dump.got_pon_poff && sahara_dump.rst_stat != 0 && sahara_dump.rst_stat == sahara_dump.pon_poff) {
				sahara_dump_pon("RST_STAT matches candidate PMIC_PON POFF", sahara_dump.pon_poff, sahara_pon_poff_names);
			} else {
				x55_say("munch-x55: sahara: RST_STAT encoding unverified\n");
			}
		}
		if (sahara_dump.alternate && !sahara_dump.smem_ambiguous && !sahara_dump.ddr_ambiguous &&
		    sahara_dump.smem_base == 0 &&
		    (sahara_dump.smem_size == 0 || sahara_dump.smem_size == X55_SMEM_SDX55_SIZE) &&
		    sahara_dump_contains(sahara_dump.ddr_base, sahara_dump.ddr_size,
		    X55_SMEM_SDX55_BASE, X55_SMEM_SDX55_SIZE)) {
			sahara_dump_smem_hint(X55_SMEM_SDX55_BASE, X55_SMEM_SDX55_SIZE);
			x55_say("munch-x55: sahara: probing the SDX55 SMEM extent in DDRCS0\n");
		}
		if (sahara_dump.ddr_size != 0 && !sahara_dump.ddr_ambiguous && !sahara_dump.smem_ambiguous &&
		    sahara_dump.smem_base != 0 && (sahara_dump.smem_size == 0 || sahara_dump.smem_size >= X55_SMEM_HEADER) &&
		    sahara_dump_contains(sahara_dump.ddr_base, sahara_dump.ddr_size, sahara_dump.smem_base, X55_SMEM_HEADER)) {
			x55_say("munch-x55: sahara: reading SMEM header and MSS0 item %u metadata\n", X55_SMEM_MSS0);
			sahara_dump_request(DUMP_SMEM_HEADER, sahara_dump.smem_base, X55_SMEM_HEADER);
			return;
		}
		if (sahara_dump.ddr_size != 0) {
			x55_say("munch-x55: sahara: no unambiguous SMEM address in DDRCS0\n");
		}
	}
	if (region == NULL) {
		sahara_dump_finish(true);
		return;
	}

	sahara_dump.rank = region->rank;
	sahara_dump.kind = region->kind;
	region->rank = 0;
	sahara_dump_request(DUMP_REGION, region->base, region->size);
}

static void
sahara_dump_data(const uint8_t *p, uint32_t length)
{
	if (length > sahara_dump.pending) {
		x55_say("munch-x55: sahara: invalid memory read length\n");
		sahara_dump_finish(true);
		return;
	}
	if (sahara_dump.phase != DUMP_REGION || sahara_dump.kind != DUMP_LEGACY) {
		memcpy(sahara_dump.scratch + sahara_dump.offset, p, length);
	} else {
		for (uint32_t i = 0; i < length; i++) {
			if (p[i] < ' ' || p[i] > '~') {
				sahara_dump_line();
			} else if (sahara_dump.line_length < sizeof(sahara_dump.line)) {
				sahara_dump.line[sahara_dump.line_length++] = (char)p[i];
			}
		}
	}
	sahara_dump.offset += length;
	sahara_dump.pending -= length;
	if (sahara_dump.pending != 0) {
		return;
	}
	if (sahara_dump.offset < sahara_dump.size) {
		sahara_dump_read();
		return;
	}
	if (sahara_dump.phase == DUMP_TABLE) {
		sahara_dump_table();
	} else if (sahara_dump.phase != DUMP_REGION) {
		sahara_dump_smem();
		return;
	} else if (sahara_dump.kind == DUMP_LEGACY) {
		sahara_dump_line();
	} else {
		if (sahara_dump.kind == DUMP_SCRIPT || sahara_dump.kind == DUMP_PBUS_LOG) {
			sahara_dump_text(sahara_dump.kind, sahara_dump.scratch, sahara_dump.size);
		} else {
			sahara_dump_registers(sahara_dump.kind, sahara_dump.scratch, sahara_dump.size);
		}
		bzero(sahara_dump.scratch, sahara_dump.size);
	}
	sahara_dump_next();
}

static bool
sahara_dump_announce(const uint8_t *p, uint32_t length)
{
	if (length < 8) {
		return false;
	}
	uint32_t command = sahara_dump_le32(p);
	bool wide = command == SAHARA_64BIT_MEM_DEBUG;
	if ((!wide && command != SAHARA_MEM_DEBUG) || length != (wide ? 24u : 16u) ||
	    sahara_dump_le32(p + 4) != length) {
		return false;
	}
	uint64_t address = sahara_dump_le32(p + 8), size;
	if (wide) {
		address |= (uint64_t)sahara_dump_le32(p + 12) << 32;
		size = sahara_dump_le32(p + 16) | (uint64_t)sahara_dump_le32(p + 20) << 32;
	} else {
		size = sahara_dump_le32(p + 12);
	}
	sahara_dump.wide = wide;
	sahara_dump.stride = wide ? 64 : 52;
	if (size > SAHARA_DUMP_ENTRIES * sahara_dump.stride || size % sahara_dump.stride != 0 ||
	    !sahara_dump_span(address, size)) {
		return false;
	}
	sahara_dump.entries = (uint32_t)size / sahara_dump.stride;
	sahara_dump_request(DUMP_TABLE, address, (uint32_t)size);
	return true;
}

int hakios_munch_x55_sahara_dump(const uint8_t *, uint32_t,
    int (*read_memory)(bool, uint64_t, uint32_t, const uint8_t **));

/*
 * Both transports are selected exclusively at boot. The alternate host
 * drives the same diagnostic parser synchronously on its own MHI channels.
 * Its reader owns the wire, the deadline and the RX buffer.
 */
int
hakios_munch_x55_sahara_dump(const uint8_t *packet, uint32_t length,
    int (*read_memory)(bool, uint64_t, uint32_t, const uint8_t **))
{
	int error = 0;

	if (sahara_dump.phase != DUMP_IDLE) {
		return EBUSY;
	}
	sahara_dump.alternate = true;
	if (!sahara_dump_announce(packet, length)) {
		error = EPROTO;
	}
	while (error == 0 && sahara_dump.pending != 0) {
		const uint8_t *data;
		uint32_t count = sahara_dump.pending;

		error = read_memory(sahara_dump.wide, sahara_dump.base + sahara_dump.offset, count, &data);
		if (error == 0) {
			sahara_dump_data(data, count);
		}
	}
	if (sahara_dump.alternate) {
		sahara_dump_finish(false);
	}
	bzero(&sahara_dump, sizeof(sahara_dump));
	return error;
}

static void
sahara_packet(const uint8_t *p, uint32_t length)
{
	const uint32_t *w = (const uint32_t *)p;

	/* Some transports deliver an empty completion after a raw read. */
	if (sahara_dump.phase != DUMP_IDLE && length == 0) {
		return;
	}
	if (sahara_dump.phase >= DUMP_TABLE && sahara_dump.phase <= DUMP_SMEM_REASON) {
		sahara_dump_data(p, length);
		return;
	}
	if (sahara_dump.phase == DUMP_RESET) {
		if (length == 8 && w[0] == SAHARA_RESET_RESP && w[1] == length) {
			x55_say("munch-x55: sahara: memory debug RESET acknowledged\n");
			sahara.done = true;
		}
		return;
	}
	if (sahara_dump.phase == DUMP_ANNOUNCE && (length < 8 ||
	    (w[0] != SAHARA_MEM_DEBUG && w[0] != SAHARA_64BIT_MEM_DEBUG))) {
		sahara_dump_finish(true);
		return;
	}
	if (length < 8) {
		return;
	}
	/* Log each control command during normal boots and sample repeated traffic. */
	bool trace_control = true;
	if (w[0] != SAHARA_READ_DATA && w[0] != SAHARA_READ_DATA64) {
		unsigned seen = ++sahara.rx_control[w[0] <= SAHARA_READ_DATA64 ? w[0] : 0];

		trace_control = seen <= 32 || seen % 128 == 0;
		if (trace_control) {
			hakios_munch_modem_progress("Sahara RX command %u, %u bytes", w[0], length);
		}
	} else if (++sahara.read_commands <= 64 || sahara.read_commands % 128 == 0) {
		hakios_munch_modem_progress("Sahara RX command %u, %u bytes, read #%u", w[0], length, sahara.read_commands);
	}
	bool continuing = w[0] == SAHARA_HELLO && sahara.next_image;

	if (w[0] != SAHARA_DONE_RESP) {
		sahara.final_image = false;
	}
	if (manifest_enabled && w[1] != length) {
		goto invalid;
	}
	switch (w[0]) {
	case SAHARA_HELLO: {
		if (length < 24 || ((continuing || manifest_enabled) && length != 48) ||
		    w[2] < 1 || w[3] > 2 || w[3] > w[2] || w[5] > SAHARA_COMMAND) {
			goto invalid;
		}
		/* The run91 host selected image transfer for continuation HELLOs.
		 * Keep memory debug available even after an image transfer. */
		sahara.mode = continuing && x55_sahara_echo_mode == 0 &&
		    (w[5] == SAHARA_COMMAND || w[5] == SAHARA_IMAGE_COMPLETE) ?
		    SAHARA_IMAGE_PENDING : w[5];
		sahara.next_image = false;
		uint32_t reply[10] = { w[2] < 2 ? w[2] : 2, 1, 0, sahara.mode };

		if (sahara_dump_enabled && sahara.mode == SAHARA_MEMORY_DEBUG) {
			sahara_dump.phase = DUMP_ANNOUNCE;
			sahara_dump.deadline = x55_op_nanoseconds(NULL) + SAHARA_DUMP_TIME_NS;
		}
		if (continuing) {
			hakios_munch_modem_progress("Sahara continuation HELLO: header %u, version %u/%u, mode %u",
			    w[1], w[2], w[3], w[5]);
		}
		if (trace_control) {
			x55_say("munch-x55: sahara: HELLO: version %u (compatible from %u), command packets up to %u bytes, mode %u\n",
			    w[2], w[3], w[4], w[5]);
		}
		hakios_munch_modem_progress("Sahara HELLO_RESP mode %u", sahara.mode);
		sahara_word_packet(SAHARA_HELLO_RESP, reply, 10);
		break;
	}
	case SAHARA_READ_DATA:
		if (sahara.mode > SAHARA_IMAGE_COMPLETE || length < 20 || (manifest_enabled && length != 20)) {
			goto invalid;
		}
		sahara.next_image = false;
		sahara_read_data(w[2], w[3], w[4]);
		break;
	case SAHARA_READ_DATA64:
		if (sahara.mode > SAHARA_IMAGE_COMPLETE || length < 32 ||
		    (manifest_enabled && (length != 32 || w[3] != 0))) {
			goto invalid;
		}
		sahara.next_image = false;
		sahara_read_data(w[2], (uint64_t)w[5] << 32 | w[4], (uint64_t)w[7] << 32 | w[6]);
		break;
	case SAHARA_END_IMAGE_TX: {
		if (sahara.mode > SAHARA_IMAGE_COMPLETE || length < 16 || (manifest_enabled && (length != 16 ||
		    (sahara.active_name != NULL && w[2] != sahara.active_id)))) {
			goto invalid;
		}
		bool final_image = w[2] == X55_SAHARA_APPS_IMAGE &&
		    sahara.active_name != NULL && sahara.active_id == w[2];

		if (trace_control || w[3] != 0) {
			x55_say("munch-x55: sahara: image %u ends with status %u\n", w[2], w[3]);
		}
		sahara.active_id = 0;
		sahara.active_name = NULL;
		sahara.active_data = NULL;
		sahara.active_size = 0;
		sahara.next_image = false;
		if (w[3] == 0) {
			sahara.served_images++;
			sahara.awaiting_done = true;
			/* Both Munch and op8pro finish the observed image list with apps. */
			if (final_image) {
				sahara.final_image = true;
				sahara.complete_at = x55_op_nanoseconds(NULL);
			}
			sahara_word_packet(SAHARA_DONE, NULL, 0);
			if (manifest_enabled && w[2] == X55_SAHARA_DDR_IMAGE && !sahara.ddr_grace) {
				uint64_t until = x55_op_nanoseconds(NULL) + X55_SAHARA_QUIET_NS;

				/* DDR training can start near the overall deadline. Give
				 * this image one full quiet window, even on a short boot. */
				sahara.ddr_grace = true;
				if (sahara.deadline < until) {
					sahara.deadline = until;
				}
			}
		} else if (!manifest_enabled) {
			sahara.done = true;
		}
		break;
	}
	case SAHARA_DONE_RESP:
		if (sahara.mode > SAHARA_IMAGE_COMPLETE || length < 12 || (manifest_enabled && length != 12)) {
			goto invalid;
		}
		if (trace_control || w[2] != 0) {
			x55_say("munch-x55: sahara: DONE answered: image transfer status %u (0: more images, 1: complete)\n", w[2]);
		}
		if (sahara.awaiting_done && w[2] <= 1 && x55_mission_wait_enabled &&
		    (w[2] == 1 || sahara.final_image)) {
			sahara.mission_pending = true;
			sahara.complete_at = x55_op_nanoseconds(NULL);
			hakios_munch_modem_progress("Sahara final DONE status %u: EE %u, MHISTATUS %#x, MDM2AP pins %d",
			    w[2], device_ee(&x55_mhi), x55_op_read(NULL, MHI_REG_MHISTATUS),
			    hakios_munch_modem_sample_inputs());
		}
		if (w[2] == 0 && sahara.awaiting_done) {
			sahara.next_image = true;
			sahara.final_image = false;
		} else if (manifest_enabled ? w[2] == 1 : w[2] != 0) {
			sahara.images_complete = true;
			sahara.complete_at = x55_op_nanoseconds(NULL);
			sahara.cycle_pending = x55_done_cycle_enabled && sahara.awaiting_done &&
			    w[2] == 1 && length == 12 && w[1] == length;
			if (sahara.cycle_pending) {
				hakios_munch_modem_progress("Sahara DONE complete, immediate PCIe cycle");
			}
		}
		sahara.awaiting_done = false;
		break;
	case SAHARA_RESET_RESP:
		break;
	case SAHARA_CMD_READY: {
		const uint32_t mode = SAHARA_IMAGE_PENDING;

		if (length != 8 || sahara.mode != SAHARA_COMMAND) {
			goto invalid;
		}
		if (trace_control) {
			x55_say("munch-x55: sahara: command ready, requesting image transfer\n");
		}
		sahara_word_packet(SAHARA_CMD_SWITCH_MODE, &mode, 1);
		sahara.mode = mode;
		sahara.next_image = true;
		break;
	}
	case SAHARA_MEM_DEBUG:
	case SAHARA_64BIT_MEM_DEBUG: {
		if (length != (w[0] == SAHARA_MEM_DEBUG ? 16u : 24u)) {
			goto invalid;
		}
		if (sahara_dump.phase == DUMP_ANNOUNCE) {
			if (!sahara_dump_announce(p, length)) {
				goto invalid;
			}
			break;
		}
		/* The boot channels carry crash dumps. EFS memory debug runs
		 * separately on mission channels 10/11 in efs_packet(). */
		x55_say("munch-x55: sahara: boot memory debug offered, requesting reset\n");
		sahara_word_packet(SAHARA_RESET, NULL, 0);
		sahara.failure = "Sahara boot memory debug";
		sahara.done = true;
		break;
	}
	default:
		if (trace_control) {
			x55_say("munch-x55: sahara: UNEXPECTED command %u, %u bytes\n", w[0], length);
		}
		if (manifest_enabled) {
			goto invalid;
		}
		break;
	}
	return;

invalid:
	if (sahara_dump.phase == DUMP_ANNOUNCE) {
		x55_say("munch-x55: sahara: invalid memory debug table announcement\n");
		sahara_dump_finish(true);
		return;
	}
	sahara.next_image = false;
	sahara.final_image = false;
	sahara.failure = "Sahara invalid command";
	x55_say("munch-x55: sahara: invalid command %u (%u bytes) in mode %u\n", w[0], length, sahara.mode);
	if (manifest_enabled) {
		sahara_word_packet(SAHARA_RESET, NULL, 0);
	}
	sahara.done = true;
}

static const char *
x55_boot_fault(bool *restartable)
{
	*restartable = true;
	if (x55_op_read(NULL, 0) == UINT32_MAX) {
		return "PCIe link lost (BAR reads all ones)";
	}
	uint32_t status = x55_op_read(NULL, MHI_REG_MHISTATUS);
	uint32_t ee = device_ee(&x55_mhi);

	if (status == UINT32_MAX || (ee == UINT32_MAX && x55_mhi.bhi != 0)) {
		return "PCIe link lost (BAR reads all ones)";
	}
	if (ee == HK_MHI_EE_RDDM || x55_mhi.ee == HK_MHI_EE_RDDM) {
		*restartable = false;
		return "MHI RDDM";
	}
	if (x55_mhi.failed || (status & MHI_STATUS_SYSERR) || ((status >> 8) & 0xff) == HK_MHI_STATE_SYS_ERR) {
		return "MHI SYS_ERROR";
	}
	*restartable = false;
	return NULL;
}

static bool
sahara_expected_restart(const char *failure, bool restartable, uint64_t restart_ns)
{
	uint64_t elapsed = x55_op_nanoseconds(NULL) - sahara.complete_at;

	if (!restartable || sahara.done || restart_ns == 0 || elapsed > restart_ns ||
	    !(sahara.images_complete || sahara.final_image || sahara.mission_pending || sahara.finished)) {
		return false;
	}
	hakios_munch_modem_progress("%s: expected post-Sahara restart after %llu ms, EE %u, MHISTATUS %#x, BAR %#x",
	    failure, elapsed / NSEC_PER_MSEC, device_ee(&x55_mhi),
	    x55_op_read(NULL, MHI_REG_MHISTATUS), x55_op_read(NULL, 0));
	sahara.restart = true;
	return true;
}

/* dekefake/hackios-op8pro: service MHI on the boot contexts until AMSS. */
#define X55_MISSION_WAIT_NS (10u * NSEC_PER_SEC)

static void
x55_mission_vote(void)
{
	if (!sahara.wake_held) {
		x55_mhi.ops->lock(x55_mhi.context);
		sahara.wake_held = mhi_wake_vote(&x55_mhi);
		x55_mhi.ops->unlock(x55_mhi.context);
	}
}

static void
x55_mission_unvote(void)
{
	if (sahara.wake_held && x55_op_read(NULL, 0) != UINT32_MAX) {
		hk_mhi_wake_put(&x55_mhi);
	}
	sahara.wake_held = false;
}

static const char *
sahara_boot_packets(unsigned seconds, unsigned restart_seconds, bool second_boot)
{
	const char *failure = NULL;
	bool restartable;
	uint64_t restart_ns = (uint64_t)restart_seconds * NSEC_PER_SEC;
	uint64_t last_packet, errfatal_until = 0, next_report = 0;

	last_packet = x55_op_nanoseconds(NULL);
	sahara.deadline = last_packet + (uint64_t)seconds * NSEC_PER_SEC;
	while (!sahara.done && !sahara.finished &&
	    (sahara_dump.phase != DUMP_IDLE || sahara.mission_pending || x55_op_nanoseconds(NULL) < sahara.deadline)) {
		failure = x55_boot_fault(&restartable);
		if (failure == NULL) {
			hk_mhi_interrupt(&x55_mhi, -1);
			failure = x55_boot_fault(&restartable);
		}
		/* A queued DONE_RESP may have arrived just before the link fell. */
		while (sahara_in.tail != sahara_in.head && !sahara.done && (!sahara.images_complete || sahara_dump_enabled)) {
			uint32_t at = sahara_in.tail % SAHARA_QUEUE;
			uint8_t *data = sahara_in.data[at];
			uint32_t command = 0, mode = 0;

			__asm__ volatile ("dmb ish" ::: "memory");
			uint32_t length = sahara_in.length[at];
			if (length >= sizeof(command)) {
				memcpy(&command, data, sizeof(command));
			}
			if (command == SAHARA_HELLO && length == 48) {
				memcpy(&mode, data + 20, sizeof(mode));
			}
			/* After DONE, keep accepting a new crash session on the live SBL link. */
			bool dump_active = sahara_dump.phase != DUMP_IDLE;

			if (sahara_in.channel[at] == 3 &&
			    (failure == NULL || (!dump_active && command == SAHARA_DONE_RESP)) &&
			    (!sahara.images_complete || dump_active || mode == SAHARA_MEMORY_DEBUG)) {
				sahara_packet(data, length);
				last_packet = x55_op_nanoseconds(NULL);
			}
			if (sahara_dump_enabled) {
				bzero(data, length);
			}
			sahara_in.tail++;
			if (sahara.cycle_pending) {
				return NULL;
			}
		}
		if (failure != NULL) {
			break;
		}
		if (sahara_dump.phase != DUMP_IDLE) {
			if (!sahara.done && x55_op_nanoseconds(NULL) >= sahara_dump.deadline) {
				if (sahara_dump.phase == DUMP_RESET) {
					x55_say("munch-x55: sahara: memory debug RESET response timed out\n");
					sahara.done = true;
				} else {
					x55_say("munch-x55: sahara: memory debug read timed out\n");
					sahara_dump_finish(true);
				}
			}
			if (!sahara.done) {
				x55_poll_pause(1);
			}
			continue;
		}
		int pins = hakios_munch_modem_sample_inputs();

		if (sahara.mission_pending && !sahara.done) {
			uint64_t now = x55_op_nanoseconds(NULL);
			uint32_t ee = device_ee(&x55_mhi), status = x55_op_read(NULL, MHI_REG_MHISTATUS);

			if (ee == HK_MHI_EE_PBL) {
				failure = "PBL returned while waiting for mission";
				restartable = true;
				break;
			}
			x55_mission_vote();
			if (now >= next_report) {
				hakios_munch_modem_progress("mission wait +%llu ms: EE %u, MHISTATUS %#x, MDM2AP STATUS %d, ERRFATAL %d, events %llu",
				    (now - sahara.complete_at) / NSEC_PER_MSEC, ee, status, pins < 0 ? -1 : pins >> 1,
				    pins < 0 ? -1 : pins & 1, x55_mhi.serviced);
				next_report = now + 100u * NSEC_PER_MSEC;
			}
			if ((pins < 0 || (pins & 1) == 0) &&
			    (x55_mhi.amss_event || (ee == HK_MHI_EE_AMSS && pins == 2))) {
				hakios_munch_modem_progress("mission ready: AMSS event %u, EE %u, MHISTATUS %#x, MDM2AP STATUS %d, ERRFATAL %d",
				    x55_mhi.amss_event, ee, status, pins < 0 ? -1 : pins >> 1, pins < 0 ? -1 : pins & 1);
				sahara.finished = sahara.mission_ready = true;
				break;
			}
			if (now - sahara.complete_at >= X55_MISSION_WAIT_NS) {
				hakios_munch_modem_progress("mission wait timed out after 10000 ms; entering Sahara recovery");
				sahara.mission_wait_failed = true;
				sahara.restart = !second_boot && restart_ns != 0;
				x55_mission_unvote();
				return sahara.restart ? NULL : "Sahara DONE without mission";
			}
			x55_poll_pause(1);
			continue;
		}
		if (second_boot && pins >= 0 && (pins & 1) && errfatal_until == 0) {
			if (!sahara_dump_enabled) {
				return "MDM2AP ERRFATAL during second Sahara";
			}
			hakios_munch_modem_progress("MDM2AP ERRFATAL, waiting for Sahara crash data");
			errfatal_until = x55_op_nanoseconds(NULL) + 5u * NSEC_PER_SEC;
			sahara.deadline = MAX(sahara.deadline, errfatal_until + NSEC_PER_MSEC);
		}
		if (errfatal_until != 0) {
			if (x55_op_nanoseconds(NULL) >= errfatal_until) {
				return "MDM2AP ERRFATAL without Sahara memory debug";
			}
			x55_poll_pause(1);
			continue;
		}
		uint64_t complete_wait = second_boot && sahara.images_complete ? X55_POST_SAHARA_NS : restart_ns;

		if (sahara.images_complete || sahara.final_image) {
			sahara.deadline = MAX(sahara.deadline, sahara.complete_at + complete_wait);
		}
		/*
		 * 3 December, run91: after its last image (6, apps.mbn) the X55 went to its mission (EE 2, MDM2AP status 1)
		 * without a DONE response "complete", and this loop waited out its 5 s and put the modem down. A mission after
		 * served images is the end of the boot images.
		 */
		if (!sahara.done && sahara.served_images > 0 && x55_mhi.ee == HK_MHI_EE_AMSS &&
		    device_ee(&x55_mhi) == HK_MHI_EE_AMSS && (!x55_mission_wait_enabled || x55_mhi.amss_event || pins == 2)) {
			if (!sahara.images_complete) {
				x55_say("munch-x55: sahara: the X55 is in its mission after %u images: boot images complete\n",
				    sahara.served_images);
				if (!sahara.final_image) {
					sahara.complete_at = x55_op_nanoseconds(NULL);
				}
			}
			sahara.finished = true;
			if (x55_mission_wait_enabled) {
				x55_mission_vote();
				sahara.mission_ready = true;
				hakios_munch_modem_progress("mission ready: AMSS event %u, EE %u, MHISTATUS %#x, MDM2AP STATUS %d, ERRFATAL %d",
				    x55_mhi.amss_event, device_ee(&x55_mhi), x55_op_read(NULL, MHI_REG_MHISTATUS),
				    pins < 0 ? -1 : pins >> 1, pins < 0 ? -1 : pins & 1);
			}
			break;
		}
		if ((manifest_enabled || sahara.images_complete) && !sahara.done &&
		    x55_op_nanoseconds(NULL) - last_packet >= (sahara.images_complete || sahara.final_image ?
		    MAX(X55_SAHARA_QUIET_NS, complete_wait) : X55_SAHARA_QUIET_NS)) {
			x55_say("munch-x55: sahara: boot packet wait expired\n");
			sahara.failure = "Sahara quiet timeout";
			break;
		}
		x55_poll_pause(1);
	}
	if (failure == NULL) {
		failure = x55_boot_fault(&restartable);
	}
	if (!sahara.finished) {
		x55_mission_unvote();
	}
	if (sahara_dump.phase != DUMP_IDLE) {
		sahara.mission_wait_failed = sahara.mission_pending;
		if (sahara_dump.phase != DUMP_RESET) {
			sahara_dump_finish(false);
		}
		bzero(&sahara_dump, sizeof(sahara_dump));
		/* A reset can drop the link before the acknowledgement arrives. */
		return sahara.failure;
	}
	if (failure != NULL) {
		bool restart = sahara_expected_restart(failure, restartable, restart_ns);

		sahara.mission_wait_failed = sahara.mission_pending;

		sahara.finished = false;
		return restart ? NULL : failure;
	}
	if (sahara.finished) {
		return NULL;
	}
	sahara.mission_wait_failed = sahara.mission_pending;
	if (sahara.images_complete) {
		return "Sahara DONE complete without mission";
	}
	return sahara.failure != NULL ? sahara.failure : "Sahara ended without mission";
}

static void
x55_done_m3(void)
{
	struct hk_mhi *h = &x55_mhi;
	uint32_t state = device_state(h);

	if (state == HK_MHI_STATE_M0 || state == HK_MHI_STATE_M1) {
		h->ops->lock(h->context);
		set_state(h, HK_MHI_STATE_M3);
		h->ops->unlock(h->context);
		for (unsigned ms = 0; ms < 20; ms++) {
			state = device_state(h);
			if (state == HK_MHI_STATE_M3 || x55_op_read(NULL, MHI_REG_MHISTATUS) == UINT32_MAX) {
				break;
			}
			x55_poll_pause(1);
		}
	}
	hakios_munch_modem_progress("DONE cycle: MHI state %#x before PCIe suspend", state);
}

static bool
x55_done_handoff(vm_offset_t (*done_cycle)(void))
{
	sahara.cycle_pending = false;
	hakios_munch_modem_watch_stage("Sahara DONE PCIe cycle");
	hakios_munch_modem_progress("DONE cycle: begin %llu ms after DONE",
	    (x55_op_nanoseconds(NULL) - sahara.complete_at) / NSEC_PER_MSEC);
	x55_done_m3();
	x55_up = false;
	x55_bar = done_cycle();
	if (x55_bar == 0) {
		return false;
	}
	x55_up = true;
	x55_mhi.bhi = x55_op_read(NULL, MHI_REG_BHIOFF);
	hakios_munch_modem_progress("DONE cycle: returned EE %u, MHISTATUS %#x",
	    device_ee(&x55_mhi), x55_op_read(NULL, MHI_REG_MHISTATUS));
	if (hk_mhi_after_done(&x55_mhi) != 0) {
		return false;
	}
	hakios_munch_modem_progress("DONE cycle: AMSS ready for mission channels");
	return true;
}

static bool
x55_post_sahara_relink(vm_offset_t (*cycle)(bool))
{
	x55_mission_unvote();
	x55_up = false;
	hk_mhi_power_down(&x55_mhi); /* Retire software state with BAR access disabled. */
	hakios_munch_modem_watch_stage("post-Sahara PCIe relink");
	x55_bar = cycle != NULL ? cycle(true) : 0;
	if (x55_bar == 0) {
		return false;
	}
	x55_up = true;
	x55_mhi.bhi = x55_op_read(NULL, MHI_REG_BHIOFF);
	x55_mhi.ee = device_ee(&x55_mhi);
	x55_mhi.failed = false;
	return true;
}

static const char *
x55_post_sahara(vm_offset_t (*cycle)(bool), vm_offset_t (*done_cycle)(void), unsigned seconds, unsigned restart_seconds)
{
	bool immediate = sahara.cycle_pending;

	if (immediate && x55_done_handoff(done_cycle)) {
		return NULL;
	}
	if ((!immediate || !x55_up || device_ee(&x55_mhi) == UINT32_MAX) && !x55_post_sahara_relink(cycle)) {
		return "post-Sahara PCIe relink failed";
	}
	if (sahara.mission_wait_failed && x55_mhi.ee != HK_MHI_EE_PBL && x55_mhi.ee != HK_MHI_EE_AMSS) {
		return "post-Sahara relink returned without AMSS or PBL";
	}
	if (x55_mhi.ee == HK_MHI_EE_PBL) {
		int pins = hakios_munch_modem_sample_inputs();

		if (!sahara_dump_enabled && pins >= 0 && (pins & 1)) {
			return "MDM2AP ERRFATAL before second BHI";
		}
		/* PBL publishes BHI before READY. Reuse the mapped SBL and rings,
		 * and let the new SBL choose the image list, including DDR if asked. */
		hakios_munch_modem_watch_stage("post-Sahara second BHI");
		hakios_munch_modem_progress("post-Sahara PBL: second BHI, MHISTATUS %#x", x55_op_read(NULL, MHI_REG_MHISTATUS));
		memset(&sahara, 0, sizeof(sahara));
		sahara_in.head = sahara_in.tail = sahara_in.dropped = 0;
		if (hk_mhi_power_up(&x55_mhi, false) != 0) {
			return "post-Sahara second BHI/MHI power-up failed";
		}
		sahara.complete_at = x55_op_nanoseconds(NULL);
		if (device_ee(&x55_mhi) != HK_MHI_EE_AMSS) {
			hakios_munch_modem_watch_stage("post-Sahara second Sahara");
			hakios_munch_modem_progress("post-Sahara second Sahara command wait");
			const char *failure = sahara_boot_packets(seconds, restart_seconds, true);

			hakios_munch_modem_progress("post-Sahara second Sahara end: DONE complete %u, images %u, restart %u",
			    sahara.images_complete, sahara.served_images, sahara.restart);
			if (failure != NULL) {
				return failure;
			}
			if (sahara.mission_ready || (sahara.cycle_pending && x55_done_handoff(done_cycle))) {
				return NULL;
			}
			if ((sahara.restart || !x55_up) && !x55_post_sahara_relink(cycle)) {
				return "post-Sahara second PCIe relink failed";
			}
		}
	}
	hakios_munch_modem_watch_stage("post-Sahara AMSS and status wait");
	hakios_munch_modem_progress("post-Sahara wait for EE AMSS and MDM2AP STATUS high (120 s from image completion)");
	for (;;) {
		bool restartable;
		int pins = hakios_munch_modem_sample_inputs();
		const char *failure = x55_boot_fault(&restartable);
		uint32_t ee = device_ee(&x55_mhi);

		if (pins >= 0 && (pins & 1)) {
			return "MDM2AP ERRFATAL waiting for AMSS";
		}
		if (failure != NULL) {
			/* AMSS can appear before STATUS rises. If the second boot
			 * restarts in that interval, allow its one relink here. */
			if (!sahara.restart &&
			    sahara_expected_restart(failure, restartable, (uint64_t)restart_seconds * NSEC_PER_SEC)) {
				if (!x55_post_sahara_relink(cycle)) {
					return "post-Sahara second PCIe relink failed";
				}
				continue;
			}
			return failure;
		}
		if (ee == HK_MHI_EE_PBL) {
			return "PBL returned again after second Sahara";
		}
		if (ee == HK_MHI_EE_AMSS && pins == 2) {
			break;
		}
		if (x55_op_nanoseconds(NULL) - sahara.complete_at >= X55_POST_SAHARA_NS) {
			hakios_munch_modem_progress("post-Sahara run-state timeout: EE %u, MHISTATUS %#x, MDM2AP pins %d",
			    ee, x55_op_read(NULL, MHI_REG_MHISTATUS), pins);
			return "post-Sahara AMSS/MDM2AP status timeout";
		}
		if (x55_mhi.powered) {
			hk_mhi_interrupt(&x55_mhi, -1);
		}
		x55_poll_pause(10);
	}
	hakios_munch_modem_watch_stage("MHI mission power-up");
	hakios_munch_modem_progress("post-Sahara run state: EE AMSS, MDM2AP STATUS high, ERRFATAL low");
	hakios_munch_modem_progress("MHI mission power-up: EE %u, MHISTATUS %#x, BAR %#x",
	    device_ee(&x55_mhi), x55_op_read(NULL, MHI_REG_MHISTATUS), x55_op_read(NULL, 0));
	int error = hk_mhi_power_up(&x55_mhi, true);

	hakios_munch_modem_progress("MHI mission power-up result %d: EE %u, MHISTATUS %#x, BAR %#x",
	    error, device_ee(&x55_mhi), x55_op_read(NULL, MHI_REG_MHISTATUS), x55_op_read(NULL, 0));
	return error != 0 ? "MHI mission power-up failed" : NULL;
}

/*
 * The X55, in its boot ROM (EE PBL), with its MSI on and our SMMU context for its stream (hakios.munch_modem.c has done
 * both): MHI brought up through BHI and its SBL, the Sahara channels started, and the images served until it has them all,
 * fails, or `seconds` pass; then `watch` seconds of what it does. The MHI configuration is the device tree's (qcom,mhi@0),
 * as the OnePlus 8 Pro's port has it; only the Sahara pair is started.
 */
const char *hakios_munch_x55_sahara(vm_offset_t bar, const uint8_t *sbl, uint64_t size, unsigned seconds, unsigned watch,
    unsigned level, vm_offset_t (*cycle)(bool), vm_offset_t (*done_cycle)(void), bool *boot_complete);
static bool x55_mission(void);

static bool
x55_mission_m0(struct hk_mhi *h)
{
	return h->failed || (device_state(h) == HK_MHI_STATE_M0 && device_ee(h) == HK_MHI_EE_AMSS);
}

static int
x55_mission_handoff(vm_offset_t (*cycle)(bool))
{
	struct hk_mhi *h = &x55_mhi;
	int error;

	if (x55_mission_cycle_enabled) {
		uint32_t settle_ms = 0;

		/* munch_modem_m3_ms=0  Delay M3 by this many milliseconds after AMSS (default 0). */
		PE_parse_boot_argn("munch_modem_m3_ms", &settle_ms, sizeof(settle_ms));
		for (uint32_t ms = 0; ms < settle_ms; ms++) {
			bool restartable;

			if (x55_boot_fault(&restartable) != NULL) {
				return EIO;
			}
			hk_mhi_interrupt(h, -1);
			x55_poll_pause(1);
		}
		/*
		 * munch_modem_m3_nowake=1  Release wake when requesting M3. 0 keeps the run114 wake-held request
		 * (dekefake/hackios-op8pro).
		 */
		uint32_t m3_nowake = 1;

		PE_parse_boot_argn("munch_modem_m3_nowake", &m3_nowake, sizeof(m3_nowake));
		uint32_t m3_wait = m3_nowake ? 2000 : 300, m3_strict = m3_nowake != 0;
		uint32_t saved_timeout = h->config.timeout_ms;

		/* munch_modem_m3_wait_ms=2000  Wait for the M3 transition. */
		PE_parse_boot_argn("munch_modem_m3_wait_ms", &m3_wait, sizeof(m3_wait));
		/* munch_modem_m3_strict=1  Require M3 before PCIe suspend (default 0 with wake held). */
		PE_parse_boot_argn("munch_modem_m3_strict", &m3_strict, sizeof(m3_strict));
		h->config.timeout_ms = m3_wait;
		if (m3_nowake) {
			x55_mission_unvote();
			for (unsigned elapsed = 0;; elapsed += 100) {
				error = hk_mhi_suspend_nowake(h);
				if (error != EBUSY || elapsed + 100 >= m3_wait) {
					break;
				}
				x55_poll_pause(100);
			}
		} else {
			error = hk_mhi_suspend(h);
		}
		h->config.timeout_ms = saved_timeout;
		if (error == 0 && device_state(h) != HK_MHI_STATE_M3) {
			error = EIO;
		}
		hakios_munch_modem_progress("mission M3 result %d, MHISTATUS %#x%s", error, x55_op_read(NULL, MHI_REG_MHISTATUS),
		    error != 0 && !m3_strict ? ": cycling the link all the same" : "");
		x55_mission_unvote();
		if (error != 0 && m3_strict) {
			return error;
		}
		x55_up = false;
		x55_bar = cycle(false);
		if (x55_bar == 0) {
			return ENXIO;
		}
		x55_up = true;
		uint32_t bhi = x55_op_read(NULL, MHI_REG_BHIOFF);

		if (bhi != h->bhi || device_ee(h) != HK_MHI_EE_AMSS) {
			hakios_munch_modem_progress("mission PCIe resume lost AMSS or its BHI register layout");
			return EIO;
		}
		/* Restore register bases if lost. Keep the ring memory and indices. */
		h->ops->lock(h->context);
		if (rd(h, MHI_REG_CCABAP) != (uint32_t)h->channel_contexts_address ||
		    rd(h, MHI_REG_ECABAP) != (uint32_t)h->event_contexts_address ||
		    rd(h, MHI_REG_CRCBAP) != (uint32_t)h->command_context_address) {
			publish_mhi_contexts(h);
		}
		h->ops->unlock(h->context);
		x55_mission_vote();
		if (m3_nowake) {
			h->config.timeout_ms = 2000; /* RC2's MHI controller timeout. */
		}
		error = hk_mhi_resume(h);
		h->config.timeout_ms = saved_timeout;
		if (m3_nowake) {
			x55_mission_unvote();
		}
	} else {
		x55_mission_vote();
		h->ops->lock(h->context);
		error = wait_for(h, x55_mission_m0, h->config.timeout_ms);
		h->ops->unlock(h->context);
	}
	if (error == 0 && (h->failed || device_state(h) != HK_MHI_STATE_M0 || device_ee(h) != HK_MHI_EE_AMSS)) {
		error = EIO;
	}
	hakios_munch_modem_progress("mission M0 result %d, EE %u, MHISTATUS %#x",
	    error, device_ee(h), x55_op_read(NULL, MHI_REG_MHISTATUS));
	return error;
}

const char *
hakios_munch_x55_sahara(vm_offset_t bar, const uint8_t *sbl, uint64_t size, unsigned seconds, unsigned watch,
    unsigned level, vm_offset_t (*cycle)(bool), vm_offset_t (*done_cycle)(void), bool *boot_complete)
{
	static const struct { uint32_t elements, vector, intmod; bool offload; } rings[17] = {
		{ 32, 1, 0, false }, { 256, 2, 0, false }, { 256, 3, 0, false }, { 256, 4, 0, false }, { 512, 0, 5, true }, { 512, 0, 5, true },
		{ 64, 0, 0, false }, { 1024, 5, 5, false }, { 2048, 6, 5, false }, { 0, 0, 0, true }, { 1024, 7, 5, false }, { 0, 0, 0, true },
		{ 0, 0, 0, true }, { 0, 0, 0, true }, { 0, 0, 0, true }, { 1024, 8, 1, false }, { 1024, 9, 0, false },
	};
	static struct hk_mhi_config cfg;
	uint64_t until;
	const char *failure = NULL;
	uint32_t restart_seconds = 10;
	uint32_t dump = 0;
	uint32_t live_handoff = 0, mission_cycle = 0, early_cycle = 0;
	bool restartable;

	/* munch_modem_restart_secs=10  Accept a post-Sahara restart within this many seconds. Zero disables detection. */
	PE_parse_boot_argn("munch_modem_restart_secs", &restart_seconds, sizeof(restart_seconds));
	/* munch_modem_crash_reason=1  Read bounded Sahara reset diagnostics and the masked modem SMEM crash reason. */
	PE_parse_boot_argn("munch_modem_crash_reason", &dump, sizeof(dump));
	sahara_dump_enabled = dump == 1;
	/* munch_modem_done_cycle=1  Opt in to the immediate Sahara DONE cycle (default 0). */
	PE_parse_boot_argn("munch_modem_done_cycle", &early_cycle, sizeof(early_cycle));
	x55_done_cycle_enabled = level == 7 && early_cycle == 1 && done_cycle != NULL;
	/* munch_modem_mission_cycle=0  1 cycles PCIe (M3, D3hot, PME_Turn_Off/L23, PERST) after AMSS at level 7; default 0 keeps the AMSS link in L0 (run135: the X55 often never answers PME_Turn_Off, then never relinks). */
	x55_mission_l0 = false;
	if (!PE_parse_boot_argn("munch_modem_mission_cycle", &mission_cycle, sizeof(mission_cycle))) {
		/* munch_modem_live_handoff=1  Keep the live AMSS link with the legacy SIM profile L0 vote. */
		PE_parse_boot_argn("munch_modem_live_handoff", &live_handoff, sizeof(live_handoff));
		/* munch_modem_cycle=0  Legacy alias for the mission PCIe cycle setting. */
		if (!PE_parse_boot_argn("munch_modem_cycle", &mission_cycle, sizeof(mission_cycle)) && live_handoff == 1) {
			mission_cycle = 0;
			x55_mission_l0 = true;
		}
	}
	/* munch_modem_sahara_echo_mode=1  Echo modes 1 and 3 on continuation HELLO (default 0 selects image transfer). */
	x55_sahara_echo_mode = 0;
	PE_parse_boot_argn("munch_modem_sahara_echo_mode", &x55_sahara_echo_mode, sizeof(x55_sahara_echo_mode));
	x55_mission_wait_enabled = level >= 7;
	x55_mission_cycle_enabled = x55_mission_wait_enabled && mission_cycle != 0 && cycle != NULL;

	x55_bar = bar;
	x55_up = true;
	memset(&cfg, 0, sizeof(cfg));
	memset(&x55_mhi, 0, sizeof(x55_mhi));
	memset(&sahara, 0, sizeof(sahara));
	sahara_mapped = SAHARA_LEGACY_IMAGES;
	sahara_in.head = sahara_in.tail = sahara_in.dropped = 0;
	cfg.max_channels = 300;
	cfg.timeout_ms = 3000;
	cfg.buffer_length = 0x2000;
	cfg.channel_count = 0;
	cfg.channels[cfg.channel_count++] = (struct hk_mhi_channel_config){ .number = 2, .elements = 32, .event_ring = 1, .inbound = false, .ee_mask = 1u << 1 };
	cfg.channels[cfg.channel_count++] = (struct hk_mhi_channel_config){ .number = 3, .elements = 32, .event_ring = 1, .inbound = true, .ee_mask = 1u << 1 };
	if (level >= 7) {
#ifndef HAKIOS_MODEM
		/* dekefake/hackios-op8pro befec8d: the host owns IP_HW0. Munch's DTS puts it on rings 7/8. */
		PE_parse_boot_argn("munch_modem_data", &x55_data_enabled, sizeof(x55_data_enabled));
		if (x55_data_enabled == 1 && x55_sim_profile) {
			cfg.channels[cfg.channel_count++] = (struct hk_mhi_channel_config){
				.number = 100, .elements = 64, .event_ring = 7, .ee_mask = 1u << 2, .burst = 3 };
			cfg.channels[cfg.channel_count++] = (struct hk_mhi_channel_config){
				.number = 101, .elements = 64, .event_ring = 8, .inbound = true, .ee_mask = 1u << 2, .burst = 3 };
		}
#endif
		/* Keep Munch's existing MHI routing. IPCR is decimal 20/21. */
		cfg.channels[cfg.channel_count++] = (struct hk_mhi_channel_config){ .number = 20, .elements = 64, .event_ring = 2, .inbound = false, .ee_mask = 1u << 2 };
		cfg.channels[cfg.channel_count++] = (struct hk_mhi_channel_config){ .number = 21, .elements = 64, .event_ring = 2, .inbound = true, .ee_mask = 1u << 2 };
		/* EFS (10/11): the X55's remotefs Sahara, its memory debug every so often (Android's ks); without it it restarts */
		cfg.channels[cfg.channel_count++] = (struct hk_mhi_channel_config){ .number = 10, .elements = 16, .event_ring = 1, .inbound = false, .ee_mask = 1u << 2 };
		cfg.channels[cfg.channel_count++] = (struct hk_mhi_channel_config){ .number = 11, .elements = 16, .event_ring = 1, .inbound = true, .ee_mask = 1u << 2 };
		if (!x55_sim_profile) {
			cfg.channels[cfg.channel_count++] = (struct hk_mhi_channel_config){ .number = 32, .elements = 16, .event_ring = 3, .inbound = false, .ee_mask = 1u << 2 };
			cfg.channels[cfg.channel_count++] = (struct hk_mhi_channel_config){ .number = 33, .elements = 16, .event_ring = 3, .inbound = true, .ee_mask = 1u << 2 };
		}
	}
	cfg.event_count = 17;
	cfg.hw_event_rings = 10;                        /* rings 7..16 are "mhi,hw-ev" */
	for (unsigned e = 0; e < 17; e++) {
		cfg.events[e] = (struct hk_mhi_event_config){ .elements = rings[e].elements, .vector = rings[e].vector,
			                                      .moderation_ms = rings[e].intmod, .control = e == 0, .offload = rings[e].offload };
	}
	cfg.image = sbl;
	cfg.image_length = size;
	cfg.sbl_length = size;
	cfg.segment_length = size;
	cfg.iova_start = 0x20000000ull;
	cfg.iova_stop = cfg.iova_start + (64ull << 20) - 1;     /* The modem SMMU window. */
	cfg.no_bhie = true;
	x55_say("munch-x55: MHI up through the X55's boot ROM and SBL, and Sahara on its channels 2 and 3 (munch_modem=6; "
	    "the MHI host and Sahara of hackios-op8pro)\n");
	hakios_munch_modem_progress("MHI initialize and power up");
	if (hk_mhi_init(&x55_mhi, &x55_ops, NULL, &cfg) != 0 ||
	    (failure = x55_boot_fault(&restartable)) != NULL || hk_mhi_power_up(&x55_mhi, false) != 0) {
		if (failure == NULL) {
			failure = x55_boot_fault(&restartable);
		}
		x55_say("munch-x55: mhi: the X55 did not come up through its SBL (EE %u, state %#x, MHISTATUS %#x)\n", x55_mhi.ee,
		    x55_mhi.state, x55_op_read(NULL, MHI_REG_MHISTATUS));
		if (manifest_enabled) {
			hakios_munch_modem_boot_status("4: MHI", false);
		}
		goto down;
	}
	if (manifest_enabled) {
		hakios_munch_modem_boot_status("4: MHI", true);
	}
	hakios_munch_modem_watch_stage("Sahara");
	hakios_munch_modem_progress("Sahara command wait");
	failure = sahara_boot_packets(seconds, restart_seconds, false);
	*boot_complete = sahara.images_complete || sahara.finished || sahara.restart;
	x55_say("munch-x55: sahara: %s: %u images, %llu KB served%s\n", *boot_complete ? "ALL IMAGES TAKEN" : "stopped",
	    sahara.served_images, sahara.bytes >> 10, sahara.unknown ? " (an unknown image was asked for)" : "");
	if (manifest_enabled) {
		x55_say("munch-x55: 5: Sahara ended in EE %u with %llu events and %u link requests\n",
		    x55_mhi.ee, x55_mhi.serviced, x55_mhi.bandwidth_requests);
		hakios_munch_modem_boot_status("5: Sahara", *boot_complete);
	}
	hakios_munch_modem_progress("Sahara end: complete %u, images %u", *boot_complete, sahara.served_images);
	if (sahara.finished && x55_mission_wait_enabled) {
		if (x55_mission_handoff(cycle) == 0 && x55_mission()) {
			goto down;
		}
		const char *fault = x55_boot_fault(&restartable);

		if (!sahara_expected_restart(fault, restartable, (uint64_t)restart_seconds * NSEC_PER_SEC)) {
			failure = fault != NULL ? fault : "MHI mission handoff or service failed";
			goto down;
		}
	}
	if (sahara.restart || sahara.cycle_pending) {
		bool retry_boot = sahara.mission_wait_failed;

		failure = x55_post_sahara(cycle, done_cycle, seconds, restart_seconds);
		if (failure != NULL) {
			if (retry_boot || sahara.mission_wait_failed) {
				*boot_complete = false;
			}
			goto down;
		}
		sahara.finished = true;
		if (x55_mission_wait_enabled) {
			if ((sahara.mission_ready && x55_mission_handoff(cycle) != 0) || !x55_mission()) {
				failure = "MHI mission handoff or service failed";
			}
			goto down;
		}
	}
	if (sahara.mission_wait_failed && failure != NULL) {
		*boot_complete = false;
	}
	if (sahara.finished) {
		uint32_t last_ee = ~0u, last_status = ~0u;
		bool link = true;

		for (until = x55_op_nanoseconds(NULL) + (uint64_t)watch * NSEC_PER_SEC; x55_op_nanoseconds(NULL) < until;) {
			if (x55_op_read(NULL, 0) == 0xffffffffu) {
				if (link) {
					x55_say("munch-x55: after: THE LINK WENT DOWN (BAR 0 reads all ones)\n");
				}
				link = false;
			} else {
				uint32_t ee = x55_op_read(NULL, x55_mhi.bhi + MHI_BHI_EXECENV), status = x55_op_read(NULL, MHI_REG_MHISTATUS);

				if (!link || ee != last_ee || status != last_status) {
					x55_say("munch-x55: after: EE %u%s, MHISTATUS %#x\n", ee, ee == HK_MHI_EE_AMSS ? " (MISSION MODE)" : "", status);
				}
				link = true;
				last_ee = ee;
				last_status = status;
				hk_mhi_interrupt(&x55_mhi, -1);
			}
			x55_poll_pause(20);
		}
	}
down:
	x55_mission_unvote();
	if (failure != NULL && *boot_complete) {
		x55_up = false;
	}
	hk_mhi_power_down(&x55_mhi);
	x55_up = false;
	if (sahara_dump_enabled) {
		bzero(&sahara_in, sizeof(sahara_in));
	}
	return failure != NULL ? failure : sahara.finished ? NULL : "BHI/MHI power-up failed";
}

/* ================================ THE MISSION: QRTR, DMS and NAS (munch_modem=7) ================================ */

/*
 * After Sahara the X55 enters AMSS. The SIM profile holds the Munch PCIe2 link
 * in L0 and transitions MHI through M3/M0 in place. The older link-cycle
 * diagnostic still goes through D3hot. Mission IPCR is decimal 20/21 and
 * remotefs Sahara is 10/11. The SIM profile requests DMS online and publishes
 * UIM and NAS status to the CoreTelephony replacement and SpringBoard.
 */
#ifndef HAKIOS_MODEM            /* (hakios.mpss.c, the SM7325's modem, has these when it is built; never on this phone) */
#include <sys/kauth.h>
#include <sys/codesign.h>
#include <sys/ubc.h>
#include <sys/hakios.munch_data.h>
#include <sys/hakios.munch_qmap.h>
#include <sys/hakios.gnss.h>
#include <sys/hakios.ipa.h>
#include <sys/hakios.sms.h>
#include <sys/hakios.voice.h>
#include <sys/hakios.munch_call.h>
#include <sys/hakios.audio.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <IOKit/IOBSD.h>
#include <sys/sysctl.h>
#include "hakios.nas.c"

static int cellular_up, cellular_registered, cellular_bars, cellular_dbm, cellular_radio;
static char cellular_operator[40];
SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_up, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_up, 0, "the modem runs and its NAS answers");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_registered, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_registered, 0, "registered with a network");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_bars, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_bars, 0, "signal, 0 to 4 bars");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_dbm, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_dbm, 0, "signal, dBm; 0: none read");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_radio, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_radio, 0, "QMI NAS radio interface");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_operator, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_operator, 0, "the serving network");

/* ---- QRTR on MHI (the router of hakios.mpss.c, its datagrams on the X55's channels instead of GLINK) ---- */

#define X55_QRTR_MAX            8192
#define QRTR_US                 1u
#define QRTR_CONTROL            0xfffffffeu
#define QRTR_FIRST_PORT         0x4000u
enum { QRTR_DATA = 1, QRTR_HELLO = 2, QRTR_BYE = 3, QRTR_NEW_SERVER = 4, QRTR_DEL_SERVER = 5, QRTR_DEL_CLIENT = 6, QRTR_RESUME_TX = 7,
       QRTR_NEW_LOOKUP = 10, QRTR_DEL_LOOKUP = 11 };

struct qrtr_header {
	uint32_t version, type, from_node, from_port, confirm, size, to_node, to_port;
};

struct hakios_qrtr_port {
	uint32_t number;
	hakios_qrtr_receive_t receive;
	hakios_qrtr_server_t server;
	void *context;
	struct {
		uint32_t service, instance;
		bool asked, fresh;
	} lookups[4];
};

static struct hakios_qrtr_port qrtr_ports[14];
static struct {
	uint32_t service, instance, node, port;
	bool there;
} qrtr_servers[64];
static uint32_t qrtr_next_port = QRTR_FIRST_PORT, qrtr_peer, qrtr_in, qrtr_out, qrtr_hellos, qrtr_server_count;
static unsigned qrtr_ul = 20;           /* the channel datagrams leave on: the one the X55's last came on, less one */
static bool qrtr_v2 = true;             /* the X55's header version, learnt from what it sends */
/* munch_modem_qrtr_rehello=1  Reply to each X55 node again after its QRTR BYE. */
static uint32_t qrtr_rehello;
static bool qrtr_hello_sent[4];         /* X55 app and modem nodes 2 and 3 */

unsigned
munch_call_qrtr_mode(void)
{
	/*
	 * voice_qrtr_fwd=0  Forward services and QRTR datagrams between X55 and ADSP.
	 */
	static unsigned cached;
	unsigned value = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
	if (value) return value - 1;
	uint32_t full = 0;
	/*
	 * voice_servreg_fwd=0  Forward only QRTR service registry (64) between X55 and ADSP.
	 */
	uint32_t registry = 0;
	PE_parse_boot_argn("voice_qrtr_fwd", &full, sizeof(full));
	PE_parse_boot_argn("voice_servreg_fwd", &registry, sizeof(registry));
	char root[32];
	uint32_t saved = 0;
	PE_parse_boot_argn("var_store", &saved, sizeof(saved));
	unsigned mode = full ? 2 : registry ? 1 : 0;
	if (mode && (saved || PE_parse_boot_arg_str("root_apfs", root, sizeof(root)) ||
	    PE_parse_boot_arg_str("var_hfs", root, sizeof(root)))) mode = 0;
	__atomic_store_n(&cached, mode + 1, __ATOMIC_RELEASE);
	return mode;
}


static bool
munch_call_codec_enabled(void)
{
	/*
	 * voice_codec_diag=0  Subscribe to numeric QMI VOICE speech codec diagnostics.
	 */
	uint32_t enabled = 0;
	PE_parse_boot_argn("voice_codec_diag", &enabled, sizeof(enabled));
	char root[32];
	uint32_t saved = 0;
	PE_parse_boot_argn("var_store", &saved, sizeof(saved));
	return enabled == 1 && !saved && !PE_parse_boot_arg_str("root_apfs", root, sizeof(root)) &&
	    !PE_parse_boot_arg_str("var_hfs", root, sizeof(root));
}


#include "munch_call_qrtr.inc"
#include "munch_call_registry.inc"
#include "munch_call_codec.inc"

static int
qrtr_out_packet(uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port, const void *data, uint32_t length)
{
	static uint8_t packet[32 + X55_QRTR_MAX];
	uint32_t padded = (length + 3) & ~3u, total;
	int error;

	if (length == 0 || length > X55_QRTR_MAX) {
		return EMSGSIZE;
	}
	memset(packet, 0, 32 + padded);
	if (qrtr_v2) {
		uint16_t fp = from_port == QRTR_CONTROL ? 0xfffe : (uint16_t)from_port, tp = to_port == QRTR_CONTROL ? 0xfffe : (uint16_t)to_port;

		packet[0] = 3;
		packet[1] = (uint8_t)type;
		memcpy(packet + 4, &length, 4);
		packet[8] = (uint8_t)QRTR_US;
		packet[10] = (uint8_t)fp;
		packet[11] = (uint8_t)(fp >> 8);
		packet[12] = (uint8_t)to_node;
		packet[13] = (uint8_t)(to_node >> 8);
		packet[14] = (uint8_t)tp;
		packet[15] = (uint8_t)(tp >> 8);
		memcpy(packet + 16, data, length);
		total = 16 + padded;
	} else {
		struct qrtr_header *h = (struct qrtr_header *)packet;

		h->version = 1;
		h->type = type;
		h->from_node = QRTR_US;
		h->from_port = from_port;
		h->size = length;
		h->to_node = to_node;
		h->to_port = to_port;
		memcpy(packet + sizeof(*h), data, length);
		total = (uint32_t)sizeof(*h) + padded;
	}
	error = hk_mhi_send(&x55_mhi, qrtr_ul, packet, total);
	qrtr_out += error == 0;
	return error;
}

static void
qrtr_tell(uint32_t service, uint32_t instance, uint32_t node, uint32_t port, bool arrived)
{
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); p++) {
		for (unsigned l = 0; l < 4; l++) {
			struct hakios_qrtr_port *q = &qrtr_ports[p];

			if (q->number != 0 && q->lookups[l].asked && !q->lookups[l].fresh && q->lookups[l].service == service &&
			    (q->lookups[l].instance == 0 || q->lookups[l].instance == instance) && q->server != NULL) {
				q->server(q->context, arrived, service, instance & 0xff, instance >> 8, node, port);
			}
		}
	}
}

static void
qrtr_fresh(void)
{
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); p++) {
		for (unsigned l = 0; l < 4; l++) {
			struct hakios_qrtr_port *q = &qrtr_ports[p];

			if (q->number == 0 || !q->lookups[l].fresh) {
				continue;
			}
			q->lookups[l].fresh = false;
			for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]) && q->server != NULL; i++) {
				if (qrtr_servers[i].there && qrtr_servers[i].service == q->lookups[l].service &&
				    (q->lookups[l].instance == 0 || qrtr_servers[i].instance == q->lookups[l].instance)) {
					q->server(q->context, true, qrtr_servers[i].service, qrtr_servers[i].instance & 0xff,
					    qrtr_servers[i].instance >> 8, qrtr_servers[i].node, qrtr_servers[i].port);
				}
			}
		}
	}
}

static uint32_t tftp_port_number;      /* our TFTP server's port; 0: none */

/* the TFTP service told to a node: instances 0..4 of version 1 and 0..5 of version 0, as the OnePlus 8 Pro port tells them */
static void
x55_announce_tftp(uint32_t node)
{
	if (tftp_port_number == 0) {
		return;
	}
	for (uint32_t instance = 0; instance < 11; instance++) {
		uint32_t serv[5] = { QRTR_NEW_SERVER, 4096, instance < 5 ? 1u | instance << 8 : instance - 5, QRTR_US, tftp_port_number };

		(void)qrtr_out_packet(QRTR_NEW_SERVER, QRTR_CONTROL, node, QRTR_CONTROL, serv, sizeof(serv));
	}
}

static void
qrtr_control(const struct qrtr_header *header, const uint32_t *w)
{
	uint32_t node = header->from_node;
	bool track = qrtr_rehello != 0 && (node == 2 || node == 3);

	switch (w[0]) {
	case QRTR_HELLO: {
		/* Per router session, following oosexgang/hakios-xnu-kernel a4102663. */
		bool first = qrtr_hellos++ == 0;

		if (track ? !qrtr_hello_sent[node] : first) {
			uint32_t hello[5] = { QRTR_HELLO };
			int e = qrtr_out_packet(QRTR_HELLO, QRTR_CONTROL, node, QRTR_CONTROL, hello, sizeof(hello));

			if (track) {
				qrtr_hello_sent[node] = e == 0;
			}
			x55_say("munch-x55: qrtr: HELLO FROM NODE %u (version %u headers, channel %u); ours: %s\n", header->from_node,
			    qrtr_v2 ? 2 : 1, qrtr_ul + 1, e == 0 ? "sent" : "NOT SENT");
		}
		/* (to the X55's both nodes, its application processor's 2 and its MPSS's 3, as the OnePlus 8 Pro port found it must) */
		x55_announce_tftp(2);
		x55_announce_tftp(3);
		if (munch_call_qrtr_mode()) {
			const uint32_t reg[5] = { QRTR_NEW_SERVER, 64, 257, QRTR_US, 0x3002 };
			(void)qrtr_out_packet(QRTR_NEW_SERVER, QRTR_CONTROL, node, QRTR_CONTROL, reg, sizeof(reg));
		}
		break;
	}
	case QRTR_NEW_SERVER: {
		int found = -1;

		if (w[1] == 0 && w[2] == 0 && w[3] == 0 && w[4] == 0) {
			break;                  /* (the empty one that ends an answer to a lookup) */
		}
		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			if (qrtr_servers[i].there && qrtr_servers[i].node == w[3] && qrtr_servers[i].port == w[4]) {
				found = (int)i;
				break;
			}
			if (!qrtr_servers[i].there && found < 0) {
				found = (int)i;
			}
		}
		if (found >= 0) {
			qrtr_server_count += !qrtr_servers[found].there;
			qrtr_servers[found].there = true;
			qrtr_servers[found].service = w[1];
			qrtr_servers[found].instance = w[2];
			qrtr_servers[found].node = w[3];
			qrtr_servers[found].port = w[4];
		}
		x55_say("munch-x55: qrtr: service %u (%#x), version %u, instance %u at node %u port %u\n", w[1], w[1], w[2] & 0xff, w[2] >> 8,
		    w[3], w[4]);
		qrtr_tell(w[1], w[2], w[3], w[4], true);
		break;
	}
	case QRTR_DEL_SERVER:
	case QRTR_BYE:
		if (w[0] == QRTR_BYE && track) {
			qrtr_hello_sent[node] = false;
		}
		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			bool gone = qrtr_servers[i].there && (w[0] == QRTR_BYE ? qrtr_servers[i].node == header->from_node :
			    qrtr_servers[i].node == w[3] && qrtr_servers[i].port == w[4]);

			if (gone) {
				qrtr_servers[i].there = false;
				qrtr_tell(qrtr_servers[i].service, qrtr_servers[i].instance, qrtr_servers[i].node, qrtr_servers[i].port, false);
			}
		}
		break;
	case QRTR_NEW_LOOKUP: {
		uint32_t end[5] = { QRTR_NEW_SERVER };          /* nothing of ours to offer: the empty answer */
		static unsigned told;

		if (told++ < 32) {
			x55_say("munch-x55: qrtr: the X55 looks for service %u (%#x), instance %u%s\n", w[1], w[1], w[2],
			    w[1] == 0 || w[1] == 4096 ? ": TFTP is ours" : ": none here");
		}
		if (w[1] == 0 || w[1] == 4096) {
			x55_announce_tftp(header->from_node);
		}

		(void)qrtr_out_packet(QRTR_NEW_SERVER, QRTR_CONTROL, header->from_node, QRTR_CONTROL, end, sizeof(end));
		break;
	}
	default:
		break;
	}
}

static int
x55_voice_forward(const void *packet, unsigned bytes)
{
	return hk_mhi_send(&x55_mhi, qrtr_ul, packet, bytes);
}

static int
x55_voice_codec_send(uint32_t local, uint32_t node, uint32_t port, const void *body, unsigned size)
{
	return qrtr_out_packet(port == QRTR_CONTROL ? QRTR_DEL_CLIENT : QRTR_DATA, local, node, port, body, size);
}

static void
qrtr_input(unsigned dl, const uint8_t *data, uint32_t length)
{
	struct qrtr_header h;
	uint32_t at;

	if (length >= sizeof(h) && data[0] == 1) {
		memcpy(&h, data, sizeof(h));
		at = sizeof(h);
	} else if (length >= 16 && data[0] == 3) {
		memset(&h, 0, sizeof(h));
		h.type = data[1];
		h.confirm = data[2] & 1;
		memcpy(&h.size, data + 4, 4);
		h.from_node = (uint32_t)(data[8] | data[9] << 8);
		h.from_port = (uint32_t)(data[10] | data[11] << 8);
		h.to_node = (uint32_t)(data[12] | data[13] << 8);
		h.to_port = (uint32_t)(data[14] | data[15] << 8);
		h.from_port = h.from_port == 0xfffe ? QRTR_CONTROL : h.from_port;
		h.to_port = h.to_port == 0xfffe ? QRTR_CONTROL : h.to_port;
		at = 16 + data[3];
	} else {
		if (qrtr_in < 8) {
			x55_say("munch-x55: qrtr: %u bytes on channel %u that are no datagram (they begin %#x)\n", length, dl, length ? data[0] : 0);
		}
		return;
	}
	/* Checked framing from oosexgang/hakios-xnu-kernel d742f940 and 6db21ee4. */
	if (h.size == 0 || at > length || h.size > length - at) {
		return;
	}
	qrtr_v2 = data[0] == 3;
	qrtr_ul = dl - 1;
	qrtr_in++;
	if (qrtr_peer == 0) {
		qrtr_peer = h.from_node;
	}
	if (munch_call_qrtr_input(false, data, length) || h.type == QRTR_RESUME_TX) {
		return;
	}
	if (h.confirm) {
		uint32_t resume[5] = { QRTR_RESUME_TX, h.to_node, h.to_port };

		(void)qrtr_out_packet(QRTR_RESUME_TX, h.to_port, h.from_node, h.from_port, resume, sizeof(resume));
	}
	if (h.to_port == QRTR_CONTROL || h.type != QRTR_DATA) {
		uint32_t w[5] = { 0 };

		if (h.size < sizeof(w[0])) {
			return;
		}
		memcpy(w, data + at, h.size < sizeof(w) ? h.size : sizeof(w));
		if (((w[0] == QRTR_NEW_SERVER || w[0] == QRTR_DEL_SERVER) && h.size < sizeof(w)) ||
		    (w[0] == QRTR_NEW_LOOKUP && h.size < 3 * sizeof(w[0]))) {
			return;
		}
		qrtr_control(&h, w);
		return;
	}
	if (munch_call_codec_input(h.to_port, h.from_node, h.from_port, data + at, h.size)) return;
	if (munch_call_qrtr_mode() && h.to_port == 0x3002) {
		uint8_t reply[512];
		unsigned bytes = munch_call_registry(data + at, h.size, reply, sizeof(reply));
		if (bytes) (void)qrtr_out_packet(QRTR_DATA, 0x3002, h.from_node, h.from_port, reply, bytes);
		return;
	}
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); p++) {
		if (qrtr_ports[p].number != 0 && qrtr_ports[p].number == h.to_port && qrtr_ports[p].receive != NULL) {
			qrtr_ports[p].receive(qrtr_ports[p].context, h.from_node, h.from_port, data + at, h.size);
			return;
		}
	}
}

static struct hakios_qrtr_port *
x55_qrtr_open(hakios_qrtr_receive_t receive, hakios_qrtr_server_t server, void *context)
{
	for (unsigned p = 0; p < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); p++) {
		if (qrtr_ports[p].number == 0) {
			memset(&qrtr_ports[p], 0, sizeof(qrtr_ports[p]));
			qrtr_ports[p].number = qrtr_next_port++;
			qrtr_ports[p].receive = receive;
			qrtr_ports[p].server = server;
			qrtr_ports[p].context = context;
			return &qrtr_ports[p];
		}
	}
	return NULL;
}

static int
x55_qrtr_send(struct hakios_qrtr_port *port, uint32_t node, uint32_t to, const void *data, size_t length)
{
	if (port == NULL || port->number == 0 || length > X55_QRTR_MAX) {
		return EINVAL;
	}
	if (hakios_munch_alt_modem()) {
		return munch_alt_transport_send(port->number, node, to, data, (uint32_t)length);
	}
	return qrtr_out_packet(QRTR_DATA, port->number, node, to, data, (uint32_t)length);
}

static int
x55_qrtr_lookup(struct hakios_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance)
{
	for (unsigned l = 0; port != NULL && l < 4; l++) {
		if (!port->lookups[l].asked) {
			port->lookups[l].service = service;
			port->lookups[l].instance = instance != 0 ? (version & 0xff) | instance << 8 : 0;
			port->lookups[l].asked = port->lookups[l].fresh = true;
			return 0;
		}
	}
	return ENOSPC;
}

static void
x55_qrtr_close(struct hakios_qrtr_port *port)
{
	if (port != NULL) {
		port->number = 0;
	}
}

static const struct hakios_qrtr_ops x55_qrtr_ops = { .open = x55_qrtr_open, .send = x55_qrtr_send, .lookup = x55_qrtr_lookup,
	                                             .close = x55_qrtr_close };

/* ---- DMS: get the mode, then set it if needed, as in xiongnemo/hakios-alioth. ---- */

#define DMS_GET_REVISION        0x23
#define DMS_GET_IDS             0x25
#define DMS_GET_OPERATING_MODE  0x2d
#define DMS_SET_OPERATING_MODE  0x2e
#define DMS_GET_SOFTWARE_VERSION 0x51

static struct hakios_qrtr_port *dms_port;
static uint32_t dms_node, dms_port_number;
static int dms_mode = -1, dms_target = 1;
static uint16_t dms_transaction, dms_waiting;
static uint64_t dms_deadline, dms_again;
static bool dms_set_due, dms_online_prep, dms_online_sent;
static int x55_commcenter_online;
static bool x55_online_ready(void);

/*
 * Airplane mode, as SpringBoard reports it (inject_sb.c: SBAirplaneModeController) or init at an airplane=1 boot:
 * -1 not reported, 0 off, 1 on. While it is on, an ONLINE target becomes LOW POWER (DMS mode 1, not kept across a modem
 * reset; never the NV-backed persistent low power) and readers see no service; off again, ONLINE returns.
 * With CommCenter's native clients (impl2, dms_native) the target is -1, but the transport has already put the radio
 * ONLINE and CommCenter's own mode requests do not reach it (run 155): airplane mode drives it from here too, and
 * after the ONLINE that ends it the target goes back to -1 (dms_airplane_restore). The two never disagree: both
 * follow the same airplane switch. A -1 target from munch_modem_online=0 is left alone.
 */
static int x55_airplane = -1;
static bool dms_airplane_held, dms_airplane_restore, dms_native;

static bool
x55_airplane_writer(proc_t p)
{
	char path[128];
	int length = sizeof(path);
	vnode_t vp;

	if (kauth_cred_issuser(kauth_cred_get())) return true;
	if (proc_ppid(p) != 1 || (vp = proc_getexecutablevnode(p)) == NULLVP) return false;
	if (vn_getpath(vp, path, &length) != 0) path[0] = 0;
	vnode_put(vp);
	return strcmp(path, "/System/Library/CoreServices/SpringBoard.app/SpringBoard") == 0;
}

static int
x55_airplane_sysctl(struct sysctl_oid *oid, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = __atomic_load_n(&x55_airplane, __ATOMIC_ACQUIRE), error;

	error = sysctl_handle_int(oid, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) return error;
	if (!x55_airplane_writer(req->p)) return EPERM;
	if (value != 0 && value != 1) return EINVAL;
	__atomic_store_n(&x55_airplane, value, __ATOMIC_RELEASE);
	return 0;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_airplane, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, x55_airplane_sysctl, "I", "airplane mode: -1 not reported, 0 off, 1 on (the X55 in LOW POWER)");

/* DMS replies consumed by the telephony daemon. */
#define DMS_IMEI_DIGITS 15
static LCK_MTX_DECLARE(dms_identity_lock, &x55_lck_grp);
/* The identity is private to the signed daemon. */
static char dms_imei[DMS_IMEI_DIGITS];
static bool dms_identity_requested, dms_imei_ready;
static unsigned dms_identity_attempts;
static uint64_t dms_identity_again;
static char dms_revision[MUNCH_MODEM_REVISION_MAX + 1];
static bool dms_software_requested;
static unsigned dms_revision_attempts;
static uint64_t dms_revision_again;

static bool
dms_identity_allowed(struct proc *p)
{
	if (kauth_cred_issuser(kauth_cred_get()) &&
	    IOCurrentTaskHasEntitlement("com.hakios.modem.identity-read")) return true;
	if (!__atomic_load_n(&x55_commcenter_online, __ATOMIC_ACQUIRE) ||
	    hakios_munch_alt_modem() || !csproc_get_platform_binary(p)) return false;
	const char *identity = cs_identity_get(p);
	char name[32];
	proc_selfname(name, sizeof(name));
	/* The 20F66 CommCenter job runs as _wireless. Require its stock
	 * signing identity and AppleBaseband entitlement together. */
	return identity && strcmp(identity, "com.apple.coretelephony") == 0 &&
	    strcmp(name, "CommCenter") == 0 &&
	    IOCurrentTaskHasEntitlement("com.apple.driver.AppleBasebandPCI.user-access");
}

static int
munch_imei_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char imei[DMS_IMEI_DIGITS];
	int error = ENOENT;

	if (req->newptr != USER_ADDR_NULL || !dms_identity_allowed(req->p)) {
		return EPERM;
	}
	lck_mtx_lock(&dms_identity_lock);
	if (dms_imei_ready) {
		memcpy(imei, dms_imei, sizeof(imei));
		error = 0;
	}
	lck_mtx_unlock(&dms_identity_lock);
	if (error == 0) {
		error = SYSCTL_OUT(req, imei, sizeof(imei));
		bzero(imei, sizeof(imei));
	}
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_imei, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    NULL, 0, munch_imei_sysctl, "S,munch_imei", "private modem identity for the telephony daemon");

static int
munch_modem_revision_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	char revision[sizeof(dms_revision)];

	lck_mtx_lock(&dms_identity_lock);
	memcpy(revision, dms_revision, sizeof(revision));
	lck_mtx_unlock(&dms_identity_lock);
	return revision[0] ? SYSCTL_OUT(req, revision, strlen(revision) + 1) : ENOENT;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_modem_revision, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, munch_modem_revision_sysctl, "A", "X55 DMS software version or fallback revision");

static void
dms_reset_revision(void)
{
	dms_software_requested = false;
	dms_revision_attempts = 0;
	dms_revision_again = 0;
	lck_mtx_lock(&dms_identity_lock);
	dms_revision[0] = '\0';
	lck_mtx_unlock(&dms_identity_lock);
}

static void
dms_keep_revision(uint16_t message, const uint8_t *revision, size_t length)
{
	if (length && revision[length - 1] == 0) length--;
	if (!length || length > MUNCH_MODEM_REVISION_MAX) return;
	for (size_t i = 0; i < length; i++) {
		if (revision[i] < ' ' || revision[i] > '~') return;
	}
	lck_mtx_lock(&dms_identity_lock);
	memcpy(dms_revision, revision, length);
	dms_revision[length] = '\0';
	lck_mtx_unlock(&dms_identity_lock);
	x55_say("munch-x55: dms: firmware available from %#x (%zu bytes)\n", message, length);
}

static void
dms_keep_imei(const uint8_t *digits)
{
	unsigned sum = 0;

	for (unsigned i = 0; i < DMS_IMEI_DIGITS; i++) {
		unsigned digit = digits[i] - '0';

		if (digit > 9) {
			return;
		}
		digit *= i % 2 + 1;
		sum += digit > 9 ? digit - 9 : digit;
	}
	if (sum % 10 != 0) {
		return;
	}
	lck_mtx_lock(&dms_identity_lock);
	memcpy(dms_imei, digits, sizeof(dms_imei));
	dms_imei_ready = true;
	lck_mtx_unlock(&dms_identity_lock);
}

static void
dms_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data, *imei = NULL, *revision = NULL;
	uint16_t message, bytes, revision_length = 0;
	uint32_t result = ~0u, error = ~0u;
	int mode = -1;

	(void)context;
	if (length < 7 || m[0] != 2 || node != dms_node || port != dms_port_number || dms_waiting == 0 ||
	    (uint16_t)(m[1] | m[2] << 8) != dms_transaction) {
		return;
	}
	message = (uint16_t)(m[3] | m[4] << 8);
	bytes = (uint16_t)(m[5] | m[6] << 8);
	if (message != dms_waiting || bytes != length - 7) {
		return;
	}
	length = 7u + bytes;
	for (size_t at = 7; at < length;) {
		if (length - at < 3) {
			return;
		}
		uint16_t size = (uint16_t)(m[at + 1] | m[at + 2] << 8);

		if (at + 3 + size > length) {
			return;
		}
		if (m[at] == 2 && size == 4) {
			if (result != ~0u) return;
			result = (uint32_t)(m[at + 3] | m[at + 4] << 8);
			error = (uint32_t)(m[at + 5] | m[at + 6] << 8);
		} else if (m[at] == 1 && size == 1 && message == DMS_GET_OPERATING_MODE) {
			mode = m[at + 3];
		} else if ((message == DMS_GET_SOFTWARE_VERSION || message == DMS_GET_REVISION) && m[at] == 1) {
			if (revision != NULL) return;
			revision = m + at + 3;
			revision_length = size;
		} else if (message == DMS_GET_IDS && m[at] == 0x11 && size == DMS_IMEI_DIGITS) {
			if (imei != NULL) return;
			imei = m + at + 3;
		}
		at += 3 + size;
	}
	if (result > 1 || (result == 0) != (error == 0)) return;
	dms_waiting = 0;
	if (message == DMS_GET_OPERATING_MODE) {
		bool became_online = dms_mode != 0 && result == 0 && mode == 0;

		if (dms_mode == 0 && (result != 0 || mode != 0)) dms_reset_revision();
		dms_mode = result == 0 ? mode : -1;
		dms_set_due = dms_target >= 0 && dms_mode != dms_target;
		x55_say("munch-x55: dms: GET 0x2d: result %u, error %u%s, mode %d\n", result, error,
		    result == 1 && error == 74 ? " (information unavailable)" : "", dms_mode);
		if (became_online && !hakios_munch_alt_modem()) {
			hakios_munch_modem_progress("DMS ONLINE: EE %u, MHISTATUS %#x, BAR %#x",
			    device_ee(&x55_mhi), x55_op_read(NULL, MHI_REG_MHISTATUS), x55_op_read(NULL, 0));
		}
	} else if (message == DMS_GET_IDS) {
		if (dms_identity_requested && result == 0 && error == 0 && imei != NULL) {
			dms_keep_imei(imei);
		}
		x55_say("munch-x55: dms: equipment identity %s (result %u, error %u)\n",
		    dms_imei_ready ? "available" : "unavailable", result, error);
	} else if (message == DMS_GET_SOFTWARE_VERSION || message == DMS_GET_REVISION) {
		if (dms_mode == 0 && result == 0 && error == 0 && revision != NULL) {
			dms_keep_revision(message, revision, revision_length);
		}
		if (!dms_revision[0]) {
			x55_say("munch-x55: dms: firmware unavailable from %#x (result %u, error %u)\n",
			    message, result, error);
		}
	} else {
		x55_say("munch-x55: dms: SET 0x2e mode %d: result %u, error %u\n", dms_target, result, error);
		if (dms_target == 0 && result == 0 && dms_airplane_restore && !dms_airplane_held) {
			dms_airplane_restore = false;
			dms_target = -1; /* back to CommCenter's (impl2) after the ONLINE that ended airplane mode */
		}
		if (dms_target == 0) {
			if (result == 0) {
				dms_again = 0; /* Confirm ONLINE before starting NAS registration. */
			} else if (x55_sim_profile) {
				dms_again = x55_op_nanoseconds(NULL) + 2 * NSEC_PER_SEC;
			}
		}
	}
}

static void
dms_leave(void)
{
	dms_port_number = 0;
	dms_mode = -1;
	dms_waiting = 0;
	dms_again = 0;
	dms_set_due = false;
	dms_identity_attempts = 0;
	dms_identity_again = 0;
	dms_reset_revision();
	lck_mtx_lock(&dms_identity_lock);
	bzero(dms_imei, sizeof(dms_imei));
	dms_imei_ready = false;
	lck_mtx_unlock(&dms_identity_lock);
}

static void
dms_server(void *context, bool arrived, uint32_t service, uint32_t version, uint32_t instance, uint32_t node, uint32_t port)
{
	(void)context;
	(void)service;
	(void)version;
	(void)instance;
	if (arrived && dms_port_number == 0) {
		dms_node = node;
		dms_port_number = port;
	} else if (!arrived && node == dms_node && port == dms_port_number) {
		dms_leave();
	}
}

static void
dms_request(uint16_t message, const uint8_t *tlv, uint16_t tlv_length, uint64_t now)
{
	uint8_t frame[16] = { 0 };
	int error;

	if (dms_port == NULL || dms_port_number == 0 || tlv_length > 9) {
		return;
	}
	dms_transaction++;
	frame[0] = 0;                           /* a request */
	frame[1] = (uint8_t)dms_transaction;
	frame[2] = (uint8_t)(dms_transaction >> 8);
	frame[3] = (uint8_t)message;
	frame[4] = (uint8_t)(message >> 8);
	frame[5] = (uint8_t)tlv_length;
	frame[6] = (uint8_t)(tlv_length >> 8);
	if (tlv_length != 0) {
		memcpy(frame + 7, tlv, tlv_length);
	}
	error = x55_qrtr_send(dms_port, dms_node, dms_port_number, frame, 7u + tlv_length);
	if (error == 0) {
		dms_waiting = message;
		dms_deadline = now + 2 * NSEC_PER_SEC;
	} else {
		x55_say("munch-x55: dms: sending %#x failed: %d\n", message, error);
	}
}

static void
dms_tick(uint64_t now)
{
	int airplane = __atomic_load_n(&x55_airplane, __ATOMIC_ACQUIRE);

	if (airplane == 1 && (dms_target == 0 || (dms_target == -1 && dms_native))) {
		dms_airplane_restore = dms_airplane_restore || dms_target == -1;
		dms_airplane_held = true;
		dms_target = 1;
		dms_set_due = dms_mode != 1;
		cellular_registered = 0;
		cellular_bars = 0;
		cellular_dbm = 0;
		cellular_operator[0] = 0;
		x55_say("munch-x55: dms: airplane mode on: LOW POWER (mode now %d)\n", dms_mode);
	} else if (airplane != 1 && dms_airplane_held) {
		dms_airplane_held = false;
		if (dms_target == 1) {
			dms_target = 0;
			dms_online_sent = false;
			dms_set_due = dms_mode != 0;
			x55_say("munch-x55: dms: airplane mode off: ONLINE (mode now %d)\n", dms_mode);
		}
	}
	if (dms_port_number == 0 || (dms_waiting != 0 && now < dms_deadline)) {
		return;
	}
	if (dms_waiting != 0) {
		x55_say("munch-x55: dms: no reply to %#x in 2 s\n", dms_waiting);
		if (dms_waiting == DMS_GET_OPERATING_MODE && dms_target == 0) {
			if (dms_mode == 0) dms_reset_revision();
			dms_mode = -1;
		}
		dms_set_due = dms_waiting == DMS_GET_OPERATING_MODE && dms_target >= 0;
		dms_waiting = 0;
	}
	/* dekefake/hackios-op8pro 37f3812: request RF only after an answered DMS GET. */
	if (dms_set_due && dms_target == 0 && dms_mode < 0) {
		dms_set_due = false;
		x55_say("munch-x55: dms: ONLINE deferred until GET succeeds\n");
	}
	if (dms_set_due && dms_target == 0 && dms_online_prep) {
		if (dms_online_sent && !x55_sim_profile) {
			dms_set_due = false;
		} else if (!x55_online_ready()) {
			return;
		} else {
			dms_online_sent = true;
		}
	}
	if (dms_set_due) {
		uint8_t mode[4] = { 0x01, 0x01, 0x00, (uint8_t)dms_target };

		dms_set_due = false;
		x55_say("munch-x55: dms: asking for operating mode %d\n", dms_target);
		dms_request(DMS_SET_OPERATING_MODE, mode, sizeof(mode), now);
	} else if (now >= dms_again && (hakios_munch_alt_modem() || dms_mode < 0 || (dms_target >= 0 && dms_mode != dms_target))) {
		dms_again = now + 20 * NSEC_PER_SEC;
		dms_request(DMS_GET_OPERATING_MODE, NULL, 0, now);
	} else if (x55_sim_profile && dms_mode == 0 && !dms_software_requested) {
		dms_software_requested = true;
		dms_request(DMS_GET_SOFTWARE_VERSION, NULL, 0, now);
	} else if (x55_sim_profile && dms_mode == 0 && !dms_revision[0] &&
	    dms_revision_attempts < 3 && now >= dms_revision_again) {
		dms_revision_attempts++;
		dms_revision_again = now + 5 * NSEC_PER_SEC;
		dms_request(DMS_GET_REVISION, NULL, 0, now);
	} else if (dms_identity_requested && !dms_imei_ready && dms_identity_attempts < 5 && now >= dms_identity_again &&
	    (!x55_sim_profile || dms_mode == 0)) {
		dms_identity_attempts++;
		dms_identity_again = now + 5 * NSEC_PER_SEC;
		dms_request(DMS_GET_IDS, NULL, 0, now);
	}
}


/* QMI LOC startup and reporting adapted from xiongnemo/hakios-alioth. */
/* Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/xnu/files/bsd/dev/alioth_mdm.c), APSL 2.0. */
#define LOC_GET_SUPPORTED_MSGS  0x1e
#define LOC_INFORM_REVISION     0x20
#define LOC_REG_EVENTS          0x21
#define LOC_START               0x22
#define LOC_STOP                0x23
#define LOC_POSITION_REPORT     0x24
#define LOC_SV_INFO             0x25
#define LOC_ENGINE_STATE        0x2b
#define LOC_INJECT_PREDICTED    0x35
#define LOC_INJECT_UTC_TIME     0x38
#define LOC_INJECT_POSITION     0x39
#define LOC_SET_ENGINE_LOCK     0x3a
#define LOC_SET_OPERATION_MODE  0x4a
#define LOC_INJECT_XTRA_DATA    0xa7
#define XTRA_PART_MAX           1024u

static struct {
	struct hakios_qrtr_port *client;
	uint32_t node, port;
	uint16_t txn, pending;
	unsigned step, attempts;
	uint64_t deadline, next;
	bool restart;
} loc;

static LCK_MTX_DECLARE(gnss_lock, &x55_lck_grp);
static struct munch_gnss gnss = { .version = MUNCH_GNSS_VERSION, .size = sizeof(gnss), .opmode = UINT32_MAX };
static struct munch_gnss_seed gnss_seed;
static bool seed_allowed, seed_pending;

/* The feed publishes whole inputs under gnss_lock. Only the mission thread sends LOC requests. */
static struct {
	uint32_t state, size;
	uint8_t *data;
	uint32_t part_size, parts, sent, ok, refused, first_error;
	uint16_t msg, forced_msg;
	bool enabled;
	uint64_t began_ms;
} xtra;
static struct {
	bool asked, known;
	uint16_t bytes;
	uint8_t mask[64];
} loc_msgs;
static struct munch_gnss_time gnss_time;
static bool time_allowed, time_pending, calendar_sent, network_time_sent;
static uint64_t gnss_time_at;
static uint32_t times_given;

static bool
gnss_entitled(void)
{
	return kauth_cred_issuser(kauth_cred_get()) && IOCurrentTaskHasEntitlement("com.hakios.modem.gnss-feed");
}

static int
gnss_read(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct munch_gnss snapshot;

	if (req->newptr != USER_ADDR_NULL || !gnss_entitled()) {
		return EPERM;
	}
	lck_mtx_lock(&gnss_lock);
	snapshot = gnss;
	lck_mtx_unlock(&gnss_lock);
	return SYSCTL_OUT(req, &snapshot, sizeof(snapshot));
}

static int
gnss_seed_write(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct munch_gnss_seed seed;
	int error;

	if (req->newptr == USER_ADDR_NULL || !gnss_entitled()) {
		return EPERM;
	}
	if (req->newlen != sizeof(seed)) {
		return EINVAL;
	}
	error = SYSCTL_IN(req, &seed, sizeof(seed));
	if (error != 0) {
		return error;
	}
	/* Check that the bit patterns are finite and in range without kernel floating point. */
	if ((seed.latitude_bits & INT64_MAX) > 0x4056800000000000ull ||
	    (seed.longitude_bits & INT64_MAX) > 0x4066800000000000ull ||
	    seed.accuracy_bits == 0 || seed.accuracy_bits > 0x459c4000u || seed.reserved != 0) {
		return EINVAL;
	}
	lck_mtx_lock(&gnss_lock);
	if (!seed_allowed || gnss.state != GNSS_RUNNING || gnss.fixes != 0) {
		error = EBUSY;
	} else {
		gnss_seed = seed;
		seed_pending = true;
	}
	lck_mtx_unlock(&gnss_lock);
	return error;
}

static int
gnss_xtra_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	uint32_t state;
	size_t n = req->newlen;
	uint8_t *data;
	int error;

	if (!gnss_entitled()) {
		return EPERM;
	}
	lck_mtx_lock(&gnss_lock);
	state = xtra.state;
	lck_mtx_unlock(&gnss_lock);
	if (req->oldptr != USER_ADDR_NULL || req->newptr == USER_ADDR_NULL) {
		error = SYSCTL_OUT(req, &state, sizeof(state));
		if (error != 0 || req->newptr == USER_ADDR_NULL) {
			return error;
		}
	}
	if (state != GNSS_XTRA_WAITING) {
		return state == GNSS_XTRA_OFF ? ENOTSUP : EBUSY;
	}
	if (n < 64 || n > GNSS_XTRA_MAX) {
		return EINVAL;
	}
	data = kalloc_data(n, Z_WAITOK);
	if (data == NULL) {
		return ENOMEM;
	}
	error = SYSCTL_IN(req, data, n);
	if (error == 0) {
		lck_mtx_lock(&gnss_lock);
		if (xtra.state == GNSS_XTRA_WAITING && gnss.state != GNSS_ENDED) {
			xtra.data = data;
			xtra.size = (uint32_t)n;
			xtra.state = GNSS_XTRA_UPLOADING;
			data = NULL;
		} else {
			error = EBUSY;
		}
		lck_mtx_unlock(&gnss_lock);
	}
	if (data != NULL) {
		kfree_data(data, n);
	}
	return error;
}

static int
gnss_time_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct munch_gnss_time t;
	uint32_t given;
	int error;

	if (!gnss_entitled()) {
		return EPERM;
	}
	if (req->newptr == USER_ADDR_NULL) {
		lck_mtx_lock(&gnss_lock);
		if (!time_allowed) {
			lck_mtx_unlock(&gnss_lock);
			return ENOTSUP;
		}
		given = times_given;
		lck_mtx_unlock(&gnss_lock);
		return SYSCTL_OUT(req, &given, sizeof(given));
	}
	if (req->newlen != sizeof(t)) {
		return EINVAL;
	}
	error = SYSCTL_IN(req, &t, sizeof(t));
	if (error != 0) {
		return error;
	}
	if (t.reserved != 0 || t.utc_ms < GNSS_TIME_MIN_MS || t.utc_ms >= GNSS_TIME_MAX_MS ||
	    t.uncertainty_ms < 1 || t.uncertainty_ms > 3000) {
		return EINVAL;
	}
	lck_mtx_lock(&gnss_lock);
	if (!time_allowed) {
		error = ENOTSUP;
	} else if (gnss.state == GNSS_ENDED || time_pending) {
		error = EBUSY;
	} else {
		gnss_time = t;
		gnss_time_at = x55_op_nanoseconds(NULL) / NSEC_PER_MSEC;
		time_pending = true;
	}
	lck_mtx_unlock(&gnss_lock);
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, gnss, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    NULL, 0, gnss_read, "S,munch_gnss", "X55 GNSS fix and satellite snapshot");
SYSCTL_PROC(_kern_hakios, OID_AUTO, gnss_seed, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    NULL, 0, gnss_seed_write, "S,munch_gnss_seed", "private GNSS seed for the X55");
SYSCTL_PROC(_kern_hakios, OID_AUTO, gnss_xtra, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    NULL, 0, gnss_xtra_sysctl, "I", "X55 GNSS predicted orbits and upload state");
SYSCTL_PROC(_kern_hakios, OID_AUTO, gnss_time, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    NULL, 0, gnss_time_sysctl, "I", "X55 GNSS UTC injection and acknowledgment count");

static void
xtra_finish(uint32_t state)
{
	uint8_t *data;
	uint32_t size;

	lck_mtx_lock(&gnss_lock);
	if (xtra.state == GNSS_XTRA_UPLOADING) {
		xtra.state = state;
	}
	data = xtra.data;
	size = xtra.size;
	xtra.data = NULL;
	xtra.size = 0;
	lck_mtx_unlock(&gnss_lock);
	if (data != NULL) {
		kfree_data(data, size);
	}
}

static void
gnss_set_state(uint32_t state)
{
	lck_mtx_lock(&gnss_lock);
	if (state == GNSS_WAITING || state == GNSS_ENDED) {
		gnss = (struct munch_gnss){ .version = MUNCH_GNSS_VERSION, .size = sizeof(gnss) };
		seed_pending = false;
		bzero(&gnss_seed, sizeof(gnss_seed));
	}
	gnss.state = state;
	gnss.opmode = (uint32_t)dms_mode;
	if (state == GNSS_ENDED) {
		time_allowed = time_pending = false;
		bzero(&gnss_time, sizeof(gnss_time));
		if (xtra.state == GNSS_XTRA_WAITING) {
			xtra.state = GNSS_XTRA_FAILED;
		}
	}
	lck_mtx_unlock(&gnss_lock);
	if (state == GNSS_ENDED) {
		xtra_finish(GNSS_XTRA_FAILED);
	}
}

static uint16_t
loc_le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t
loc_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static unsigned
loc_tlv(uint8_t *p, uint8_t type, uint64_t value, unsigned length)
{
	p[0] = type;
	p[1] = (uint8_t)length;
	p[2] = 0;
	for (unsigned i = 0; i < length; i++) {
		p[3 + i] = (uint8_t)(value >> (8 * i));
	}
	return 3 + length;
}

static void
loc_send(uint16_t message, const uint8_t *tlvs, unsigned bytes, uint64_t now)
{
	uint8_t qmi[7 + 64 + XTRA_PART_MAX];

	if (bytes > sizeof(qmi) - 7) {
		return;
	}

	loc.txn++;
	qmi[0] = 0;
	qmi[1] = (uint8_t)loc.txn;
	qmi[2] = (uint8_t)(loc.txn >> 8);
	qmi[3] = (uint8_t)message;
	qmi[4] = (uint8_t)(message >> 8);
	qmi[5] = (uint8_t)bytes;
	qmi[6] = (uint8_t)(bytes >> 8);
	if (bytes != 0) {
		memcpy(qmi + 7, tlvs, bytes);
	}
	int error = x55_qrtr_send(loc.client, loc.node, loc.port, qmi, 7 + bytes);

	loc.deadline = now + 2 * NSEC_PER_SEC;
	loc.pending = message;
	if (error != 0) {
		x55_say("munch-x55: loc: send %#x failed: %d\n", message, error);
		if (message == LOC_INJECT_PREDICTED || message == LOC_INJECT_XTRA_DATA) {
			xtra_finish(GNSS_XTRA_FAILED);
			loc.pending = 0;
		}
	}
}

/* GET_SUPPORTED_MSGS supplies bit n of byte n / 8 for each LOC message n. */
static bool
loc_supports(uint16_t message)
{
	return loc_msgs.known && message / 8 < loc_msgs.bytes && (loc_msgs.mask[message / 8] >> (message % 8) & 1);
}

/* Total size, part count, one-based part number, counted data, then format 0 (XTRA). */
static void
xtra_send_part(uint64_t now)
{
	uint8_t t[64 + XTRA_PART_MAX];
	uint32_t at = xtra.sent * xtra.part_size, n = MIN(xtra.size - at, xtra.part_size);
	unsigned k;

	k = loc_tlv(t, 0x01, xtra.size, 4);
	k += loc_tlv(t + k, 0x02, xtra.parts, 2);
	k += loc_tlv(t + k, 0x03, xtra.sent + 1, 2);
	t[k] = 0x04;
	t[k + 1] = (uint8_t)(n + 2);
	t[k + 2] = (uint8_t)((n + 2) >> 8);
	t[k + 3] = (uint8_t)n;
	t[k + 4] = (uint8_t)(n >> 8);
	memcpy(t + k + 5, xtra.data + at, n);
	k += 5 + n;
	k += loc_tlv(t + k, 0x10, 0, 4);
	xtra.sent++;
	loc_send(xtra.msg, t, k, now);
}

static void
xtra_response(uint32_t status, uint64_t now)
{
	if (status == 0) {
		xtra.ok++;
	} else if (xtra.sent == 1 && xtra.msg == LOC_INJECT_XTRA_DATA && xtra.forced_msg == 0 &&
	    (status & 0xffff) == 94 && (!loc_msgs.known || loc_supports(LOC_INJECT_PREDICTED))) {
		xtra.msg = LOC_INJECT_PREDICTED;
		xtra.sent = 0;
		x55_say("munch-x55: loc: XTRA message 0xa7 unsupported, trying 0x35\n");
		return;
	} else if (xtra.refused++ == 0) {
		xtra.first_error = status & 0xffff;
	}
	if (xtra.sent == xtra.parts) {
		x55_say("munch-x55: loc: XTRA %s: %u parts in %llu ms, %u accepted, %u refused (first error %u)\n",
		    xtra.refused ? "incomplete" : "acknowledged", xtra.parts, now / NSEC_PER_MSEC - xtra.began_ms,
		    xtra.ok, xtra.refused, xtra.first_error);
		xtra_finish(xtra.refused ? GNSS_XTRA_FAILED : GNSS_XTRA_GIVEN);
	}
}

static bool
loc_assist_time(uint64_t now)
{
	struct munch_gnss_time t = {0};
	uint64_t at, now_ms = now / NSEC_PER_MSEC;
	uint8_t tlvs[24];
	unsigned n;

	lck_mtx_lock(&gnss_lock);
	if (time_pending) {
		t = gnss_time;
		time_pending = false;
		bzero(&gnss_time, sizeof(gnss_time));
	}
	at = gnss_time_at;
	lck_mtx_unlock(&gnss_lock);

	network_time_sent = t.utc_ms != 0;
	if (network_time_sent) {
		t.utc_ms += now_ms > at ? now_ms - at : 0;
	} else if (!calendar_sent) {
		clock_sec_t secs;
		clock_usec_t usecs;

		clock_get_calendar_microtime(&secs, &usecs);
		if (secs < GNSS_TIME_MIN_MS / 1000 || secs >= GNSS_TIME_MAX_MS / 1000) {
			return false;
		}
		t.utc_ms = (uint64_t)secs * 1000 + usecs / 1000;
		t.uncertainty_ms = 3000;
		calendar_sent = true;
	} else {
		return false;
	}
	n = loc_tlv(tlvs, 0x01, t.utc_ms, 8);
	n += loc_tlv(tlvs + n, 0x02, t.uncertainty_ms, 4);
	x55_say("munch-x55: loc: injecting %s UTC, +-%u ms\n", network_time_sent ? "network" : "calendar",
	    t.uncertainty_ms);
	loc_send(LOC_INJECT_UTC_TIME, tlvs, n, now);
	return true;
}

static void
loc_assist_xtra(uint64_t now)
{
	uint32_t state;

	lck_mtx_lock(&gnss_lock);
	state = xtra.state;
	lck_mtx_unlock(&gnss_lock);
	if (!loc_msgs.asked && (state == GNSS_XTRA_WAITING || state == GNSS_XTRA_UPLOADING)) {
		loc_msgs.asked = true;
		loc_send(LOC_GET_SUPPORTED_MSGS, NULL, 0, now);
		return;
	}
	if (state != GNSS_XTRA_UPLOADING) {
		return;
	}
	if (xtra.parts == 0) {
		xtra.parts = (xtra.size + xtra.part_size - 1) / xtra.part_size;
		xtra.began_ms = now / NSEC_PER_MSEC;
		xtra.msg = xtra.forced_msg;
		if (xtra.msg == 0) {
			xtra.msg = !loc_msgs.known || loc_supports(LOC_INJECT_XTRA_DATA) ?
			    LOC_INJECT_XTRA_DATA : LOC_INJECT_PREDICTED;
		}
		x55_say("munch-x55: loc: XTRA: %u bytes in %u parts of %u, message %#x\n",
		    xtra.size, xtra.parts, xtra.part_size, xtra.msg);
	}
	xtra_send_part(now);
}

static void
loc_position(const uint8_t *tlv, const uint8_t *end, uint32_t status, uint64_t now)
{
	uint32_t valid = 0;
	bool latitude = false, longitude = false;
	const uint8_t *used = NULL;
	unsigned used_count = 0;

	/* loc_receive has checked all TLV bounds. Hold the lock for the complete report. */
	lck_mtx_lock(&gnss_lock);
	while (tlv != end) {
		uint16_t n = loc_le16(tlv + 1);
		const uint8_t *v = tlv + 3;

		switch (tlv[0]) {
		case 0x10: if (n == 8) { memcpy(&gnss.latitude_bits, v, 8); latitude = true; } break;
		case 0x11: if (n == 8) { memcpy(&gnss.longitude_bits, v, 8); longitude = true; } break;
		case 0x12: if (n == 4) { gnss.accuracy_bits = loc_le32(v); valid |= GNSS_V_ACCURACY; } break;
		case 0x18: if (n == 4) { gnss.speed_bits = loc_le32(v); valid |= GNSS_V_SPEED; } break;
		case 0x1a: if (n == 4) { gnss.altitude_ellipsoid_bits = loc_le32(v); valid |= GNSS_V_ALTITUDE_ELL; } break;
		case 0x1b: if (n == 4) { gnss.altitude_msl_bits = loc_le32(v); valid |= GNSS_V_ALTITUDE_MSL; } break;
		case 0x1c: if (n == 4) { gnss.vertical_bits = loc_le32(v); valid |= GNSS_V_VERTICAL; } break;
		case 0x20: if (n == 4) { gnss.heading_bits = loc_le32(v); valid |= GNSS_V_HEADING; } break;
		case 0x25: if (n == 8) { memcpy(&gnss.utc_ms, v, 8); valid |= GNSS_V_UTC; } break;
		case 0x2c:
			if (n >= 1 && v[0] <= (n - 1) / 2) {
				used = v + 1;
				used_count = v[0];
			}
			break;
		default:
			break;
		}
		tlv = v + n;
	}
	gnss.valid = valid | (latitude && longitude ? GNSS_V_POSITION : 0);
	gnss.session_status = status;
	gnss.updated_ms = now / NSEC_PER_MSEC;
	gnss.reports++;
	if (status == 0 && (gnss.valid & (GNSS_V_POSITION | GNSS_V_ACCURACY)) == (GNSS_V_POSITION | GNSS_V_ACCURACY)) {
		gnss.fixes++;
	}
	for (unsigned i = 0; i < gnss.sat_count; i++) {
		gnss.sat[i].used = 0;
		for (unsigned j = 0; j < used_count; j++) {
			if (loc_le16(used + 2 * j) == gnss.sat[i].prn) {
				gnss.sat[i].used = 1;
				break;
			}
		}
	}
	lck_mtx_unlock(&gnss_lock);
	if (status == 3) {
		loc.restart = true;
		loc.next = now + 5 * NSEC_PER_SEC;
	}
	if (gnss.reports <= 3 || gnss.reports % 30 == 0 || (status == 0 && gnss.fixes == 1)) {
		x55_say("munch-x55: loc: position status %u, reports %u, fixes %u\n", status, gnss.reports, gnss.fixes);
	}
}

static void
loc_satellites(const uint8_t *data, unsigned count)
{
	lck_mtx_lock(&gnss_lock);
	gnss.sat_count = count > GNSS_SATS ? GNSS_SATS : count;
	for (unsigned i = 0; i < gnss.sat_count; i++) {
		const uint8_t *v = data + 28 * i;

		gnss.sat[i] = (struct munch_gnss_sat){
			.system = loc_le32(v + 4), .prn = loc_le16(v + 8), .status = (uint8_t)loc_le32(v + 11),
			.elevation_bits = loc_le32(v + 16), .azimuth_bits = loc_le32(v + 20), .snr_bits = loc_le32(v + 24),
		};
	}
	gnss.sv_reports++;
	lck_mtx_unlock(&gnss_lock);
	if (gnss.sv_reports <= 3 || gnss.sv_reports % 30 == 0) {
		x55_say("munch-x55: loc: %u satellites, report %u\n", gnss.sat_count, gnss.sv_reports);
	}
}

static void
loc_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *qmi = data, *end, *sv = NULL, *mask = NULL;
	uint16_t message, payload, mask_bytes = 0;
	uint32_t status = UINT32_MAX;
	unsigned satellites = 0;
	uint8_t session_id = 1;
	uint64_t now;

	if (length < 7 || node != loc.node || port != loc.port || (qmi[0] != 2 && qmi[0] != 4)) {
		return;
	}
	message = loc_le16(qmi + 3);
	payload = loc_le16(qmi + 5);
	if (payload != length - 7 || (qmi[0] == 2 && (message != loc.pending || loc_le16(qmi + 1) != loc.txn))) {
		return;
	}
	end = qmi + length;
	for (const uint8_t *tlv = qmi + 7; tlv != end;) {
		if (end - tlv < 3) {
			return;
		}
		uint16_t n = loc_le16(tlv + 1);
		const uint8_t *v = tlv + 3;

		if (n > end - v) {
			return;
		}
		if (qmi[0] == 2 && tlv[0] == 2 && n == 4) {
			status = (uint32_t)loc_le16(v) << 16 | loc_le16(v + 2);
		} else if (qmi[0] == 2 && message == LOC_GET_SUPPORTED_MSGS && tlv[0] == 0x10 && n >= 2 &&
		    loc_le16(v) <= n - 2) {
			mask = v + 2;
			mask_bytes = MIN(loc_le16(v), sizeof(loc_msgs.mask));
		} else if (qmi[0] == 4 && tlv[0] == 1 && n == 4) {
			status = loc_le32(v);
		} else if (message == LOC_POSITION_REPORT && tlv[0] == 2 && n == 1) {
			session_id = v[0];
		} else if (message == LOC_SV_INFO && tlv[0] == 0x10 && n >= 1 && v[0] <= (n - 1) / 28) {
			sv = v + 1;
			satellites = v[0];
		}
		tlv = v + n;
	}
	now = x55_op_nanoseconds(NULL);
	if (qmi[0] == 2) {
		loc.pending = 0;
		if (message == LOC_INJECT_PREDICTED || message == LOC_INJECT_XTRA_DATA) {
			xtra_response(status, now);
			return;
		}
		x55_say("munch-x55: loc: %#x reply result %u, error %u\n", message, status >> 16, status & 0xffff);
		if (message == LOC_GET_SUPPORTED_MSGS && status == 0 && mask != NULL) {
			memcpy(loc_msgs.mask, mask, mask_bytes);
			loc_msgs.bytes = mask_bytes;
			loc_msgs.known = true;
			x55_say("munch-x55: loc: supports XTRA 0xa7=%u, 0x35=%u, UTC 0x38=%u\n",
			    loc_supports(LOC_INJECT_XTRA_DATA), loc_supports(LOC_INJECT_PREDICTED), loc_supports(LOC_INJECT_UTC_TIME));
		} else if (message == LOC_INJECT_UTC_TIME && status == 0 && network_time_sent) {
			calendar_sent = true;
			lck_mtx_lock(&gnss_lock);
			times_given++;
			lck_mtx_unlock(&gnss_lock);
		} else if (message == LOC_START) {
			loc.restart = status != 0;
			loc.next = now + 5 * NSEC_PER_SEC;
			if (status == 0) {
				gnss_set_state(GNSS_RUNNING);
			}
		}
		return;
	}
	if (gnss.state != GNSS_RUNNING && loc.pending != LOC_START) {
		return;
	}
	if (message == LOC_POSITION_REPORT && status != UINT32_MAX && session_id == 1) {
		loc_position(qmi + 7, end, status, now);
	} else if (message == LOC_SV_INFO && sv != NULL) {
		loc_satellites(sv, satellites);
	} else if (message == LOC_ENGINE_STATE && status != UINT32_MAX) {
		lck_mtx_lock(&gnss_lock);
		gnss.engine_state = status;
		lck_mtx_unlock(&gnss_lock);
		x55_say("munch-x55: loc: engine state %u\n", status);
	} else if (message == LOC_INJECT_POSITION && status != UINT32_MAX) {
		x55_say("munch-x55: loc: seed status %u\n", status);
	} else if (message == LOC_INJECT_UTC_TIME && status != UINT32_MAX) {
		x55_say("munch-x55: loc: UTC status %u\n", status);
	} else if (message == xtra.msg && status != 0 && status != UINT32_MAX) {
		lck_mtx_lock(&gnss_lock);
		bool pending = xtra.state == GNSS_XTRA_UPLOADING;
		if (xtra.state == GNSS_XTRA_GIVEN) {
			xtra.state = GNSS_XTRA_FAILED;
		}
		lck_mtx_unlock(&gnss_lock);
		if (pending) {
			xtra_finish(GNSS_XTRA_FAILED);
			if (loc.pending == message) {
				loc.pending = 0;
			}
		}
		x55_say("munch-x55: loc: XTRA indication refused (status %u)\n", status);
	}
}

static void
loc_server(__unused void *context, bool arrived, __unused uint32_t service, __unused uint32_t version,
    __unused uint32_t instance, uint32_t node, uint32_t port)
{
	if (arrived && loc.port == 0) {
		loc.node = node;
		loc.port = port;
		loc.step = loc.attempts = 0;
		loc.next = 0;
		loc.restart = false;
		bzero(&loc_msgs, sizeof(loc_msgs));
		calendar_sent = false;
		gnss_set_state(GNSS_STARTING);
	} else if (!arrived && node == loc.node && port == loc.port) {
		loc.port = 0;
		loc.pending = 0;
		gnss_set_state(GNSS_WAITING);
		xtra_finish(GNSS_XTRA_FAILED);
	}
}

static void
loc_tick(uint64_t now)
{
	static const struct { uint16_t message; uint8_t width; uint32_t value; } setup[] = {
		{ LOC_INFORM_REVISION, 4, 2 },
		{ LOC_REG_EVENTS, 8, 0x183 },
		{ LOC_SET_OPERATION_MODE, 4, 4 },   /* standalone */
		{ LOC_SET_ENGINE_LOCK, 4, 1 },       /* unlocked */
	};
	uint8_t tlvs[64];
	unsigned n;
	struct munch_gnss_seed seed;

	if (loc.port == 0 || (loc.pending != 0 && now < loc.deadline)) {
		return;
	}
	if (loc.pending != 0) {
		x55_say("munch-x55: loc: no reply to %#x\n", loc.pending);
		if (loc.pending == LOC_START) {
			loc.restart = true;
			loc.next = now + 5 * NSEC_PER_SEC;
		} else if (loc.pending == LOC_INJECT_PREDICTED || loc.pending == LOC_INJECT_XTRA_DATA) {
			xtra_finish(GNSS_XTRA_FAILED);
		}
		loc.pending = 0;
	}
	if (loc.step < sizeof(setup) / sizeof(setup[0])) {
		if (loc.step == 0 && (dms_port_number == 0 || dms_transaction == 0 || dms_set_due ||
		    (dms_waiting != 0 && dms_waiting != DMS_GET_IDS && dms_waiting != DMS_GET_REVISION))) {
			return;
		}
		unsigned i = loc.step++;
		n = loc_tlv(tlvs, 1, setup[i].value, setup[i].width);
		loc_send(setup[i].message, tlvs, n, now);
		return;
	}
	if (loc.attempts == 0 || (loc.restart && now >= loc.next)) {
		loc.restart = false;
		loc.attempts++;
		n = loc_tlv(tlvs, 0x01, 1, 1);             /* session ID */
		n += loc_tlv(tlvs + n, 0x10, 1, 4);        /* periodic */
		n += loc_tlv(tlvs + n, 0x11, 3, 4);        /* high accuracy */
		n += loc_tlv(tlvs + n, 0x12, 1, 4);        /* interim reports */
		n += loc_tlv(tlvs + n, 0x13, 1000, 4);     /* interval in ms */
		loc_send(LOC_START, tlvs, n, now);
		return;
	}
	if (gnss.state == GNSS_RUNNING && time_allowed && loc_assist_time(now)) {
		return;
	}
	lck_mtx_lock(&gnss_lock);
	bool send_seed = seed_pending && gnss.fixes == 0 && gnss.state == GNSS_RUNNING;
	seed = gnss_seed;
	seed_pending = false;
	bzero(&gnss_seed, sizeof(gnss_seed));
	gnss.opmode = (uint32_t)dms_mode;
	lck_mtx_unlock(&gnss_lock);
	if (send_seed) {
		n = loc_tlv(tlvs, 0x10, seed.latitude_bits, 8);
		n += loc_tlv(tlvs + n, 0x11, seed.longitude_bits, 8);
		n += loc_tlv(tlvs + n, 0x12, seed.accuracy_bits, 4);
		n += loc_tlv(tlvs + n, 0x13, 68, 1);       /* horizontal confidence */
		n += loc_tlv(tlvs + n, 0x14, 2, 4);        /* low reliability */
		n += loc_tlv(tlvs + n, 0x1b, seed.utc_ms, 8);
		n += loc_tlv(tlvs + n, 0x1d, 3, 4);        /* Wi-Fi source */
		loc_send(LOC_INJECT_POSITION, tlvs, n, now);
	} else if (xtra.enabled && gnss.state == GNSS_RUNNING) {
		loc_assist_xtra(now);
	}
}

/*
 * ---- TFTP: the X55's files of configuration (service 4096) ----
 * Taken from hakios.mpss.c (the SM7325 modem's tqftpserv), on the router above: the X55 with the phone's own EFS reads its
 * carrier configurations (modem_pr/mcfg) and more through it, and without the service stays "not ready" and restarts
 * (19 November, about 70 s after its mission). The files are the phone's firmware partition's image/ (fw-modem/image,
 * pulled read only from /vendor/firmware_mnt/image) in the system image's /fw/image. What the X55 writes is kept in memory
 * for the run, never on the phone. The OnePlus 8 Pro port (hackios-op8pro, modem_tftp=1) serves the same.
 */
static uint32_t tftp_requests, tftp_served, tftp_refused, tftp_reads_complete;
static struct hakios_qrtr_port *tftp_port;     /* our TFTP server's port (opened in x55_mission()) */

/*
 * The X55 asks for the same firmware files repeatedly. The image reader owns the data
 * returned by hakios_image_file(), and transfers borrow it through this cache.
 */
static struct {
	char name[160];
	const uint8_t *data;
	uint64_t size;
} tftp_cache[24];

static const uint8_t *
root_file(const char *name, uint64_t *size)
{
	unsigned free_slot = 24;

	for (unsigned i = 0; i < 24; i++) {
		if (tftp_cache[i].data != NULL && strcmp(tftp_cache[i].name, name) == 0) {
			*size = tftp_cache[i].size;
			return tftp_cache[i].data;
		}
		if (tftp_cache[i].data == NULL && free_slot == 24) {
			free_slot = i;
		}
	}
	if (free_slot == 24) {
		return NULL;
	}
	tftp_cache[free_slot].data = hakios_munch_x55_image_read("fw", name,
	    &tftp_cache[free_slot].size, NULL, 2000, NULL);
	if (tftp_cache[free_slot].data == NULL) {
		return NULL;
	}
	strlcpy(tftp_cache[free_slot].name, name, sizeof(tftp_cache[free_slot].name));
	*size = tftp_cache[free_slot].size;
	return tftp_cache[free_slot].data;
}

/*
 * Besides its file systems, the modem reads files of its firmware partition -- the carrier
 * configurations (mcfg), shared objects -- through TFTP carried in QRTR datagrams, from a
 * service numbered 4096 that Linux's tqftpserv and Android's provide; until it has them it
 * stays offline ("device not ready" to every request to go online). Here the partition's
 * directory image/ is in the system image under /fw/image (userland/build.sh: fw-modem/image,
 * pulled from the phone's /vendor/firmware_mnt/image), and served read-only: a read request
 * names a file as /readonly/firmware/image/..., its options (RFC 2347: blksize, tsize, timeoutms;
 * Qualcomm's wsize, a window of blocks sent without waiting, rsize, how much of the file, and
 * seek, from where) are answered in an OACK, and the blocks go from a port of ours opened for the
 * transfer, as TFTP wants. Writes are retained in RAM for the mission.
 * munch_modem_tftp_harden=1  Reclaim stalled TFTP slots under load.
 */
#define TQFTP_SERVICE           4096
#define TQFTP_INSTANCE          1               /* version 1, instance 0 */
#define TFTP_RRQ                1
#define TFTP_WRQ                2
#define TFTP_DATA               3
#define TFTP_ACK                4
#define TFTP_ERROR              5
#define TFTP_OACK               6
#define TFTP_ENOENT             1
#define TFTP_EACCESS            2
#define TFTP_EBADOP             4
#define TFTP_END_OF_TRANSFER    9
#define TFTP_MAX_BLOCK          8000            /* a datagram of ours holds 8192; the modem's intents 0x4400 */
#define TFTP_MAX_WINDOW         4
#define TFTP_IDLE_NS            (10ull * NSEC_PER_SEC)
static uint32_t tftp_harden;

struct tftp_transfer {
	struct hakios_qrtr_port *port;
	uint32_t node, peer;
	const uint8_t *data;                    /* a firmware file or a snapshot of a retained write */
	uint64_t size;
	uint32_t blksize, wsize, rsize, seek;
	uint64_t active_at;
	uint32_t sent, last;                    /* last is set after sending the final short or empty block */
	bool writing;
	uint32_t written_size, expected;
};
static struct tftp_transfer tftp_transfers[4];

/* Limit the size of an acknowledged write. Its payload is discarded. */
#define TFTP_WRITE_MAX          (8u << 20)

static void
tftp_error(struct hakios_qrtr_port *from, uint32_t node, uint32_t port, uint16_t code, const char *text)
{
	uint8_t packet[64];
	size_t n = strlen(text) + 1;

	if (n > sizeof(packet) - 4) {
		n = sizeof(packet) - 4;
	}
	packet[0] = 0;
	packet[1] = TFTP_ERROR;
	packet[2] = (uint8_t)(code >> 8);
	packet[3] = (uint8_t)code;
	memcpy(packet + 4, text, n);
	packet[4 + n - 1] = 0;
	x55_qrtr_send(from, node, port, packet, 4 + n);
}

static void
tftp_transfer_end(struct tftp_transfer *t)
{
	if (tftp_requests <= 40) {
		x55_say("munch-x55: tftp: end of %s transfer (%llu bytes, %u blocks sent)\n", t->writing ? "write" : "read",
		    t->size, t->sent);
	}
	/* Close the port before releasing its transfer buffers (oosexgang/hakios-xnu-kernel a83116bb). */
	x55_qrtr_close(t->port);
	t->port = NULL;
	t->data = NULL;
}

static uint64_t
tftp_read_length(const struct tftp_transfer *t)
{
	uint64_t size = t->seek < t->size ? t->size - t->seek : 0;

	return t->rsize != 0 && t->rsize < size ? t->rsize : size;
}

/* Blocks `from` + 1 onward, a window of them: TFTP's blocks are numbered from 1. */
static void
tftp_send_window(struct tftp_transfer *t, uint32_t from)
{
	uint8_t *packet;

	{
		/* (one buffer for every window, as the OnePlus 8 Pro port has it: no allocation on this path) */
		static uint8_t window_buffer[TFTP_MAX_BLOCK + 4];

		packet = window_buffer;
	}
	for (uint32_t w = 0; w < t->wsize; w++) {
		uint32_t block = from + 1 + w;
		uint64_t pos = (uint64_t)(block - 1) * t->blksize;
		uint64_t size = tftp_read_length(t);
		uint64_t offset = (uint64_t)t->seek + pos;
		uint32_t n;

		if (pos > size) {
			break;
		}
		/* An exact block boundary needs a final empty DATA packet. */
		n = size - pos < t->blksize ? (uint32_t)(size - pos) : t->blksize;
		packet[0] = 0;
		packet[1] = TFTP_DATA;
		packet[2] = (uint8_t)(block >> 8);
		packet[3] = (uint8_t)block;
		if (n != 0) {
			memcpy(packet + 4, t->data + offset, n);
		}
		{
			static unsigned said;
			int e = x55_qrtr_send(t->port, t->node, t->peer, packet, 4 + n);

			if (said++ < 12 || e != 0) {
				x55_say("munch-x55: tftp: > block %u, %u bytes from %llu: %d\n", block, n, offset, e);
			}
			if (e != 0) {
				break;
			}
		}
		if (block > t->sent) {
			t->sent = block;
		}
		if (n < t->blksize) {
			/* Remember the final DATA sent, including an empty block (oosexgang/hakios-xnu-kernel 7bec1696). */
			t->last = block;
			break;
		}
	}
	(void)packet;
}

/* What the modem says to a transfer's port: acknowledgements, or an error that ends it. From the link's thread. */
static void
tftp_transfer_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	struct tftp_transfer *t = context;
	const uint8_t *m = data;
	uint16_t opcode, block;

	if (t->port == NULL || node != t->node || port != t->peer || length < 4) {
		return;
	}
	opcode = (uint16_t)(m[0] << 8 | m[1]);
	block = (uint16_t)(m[2] << 8 | m[3]);
	{
		static unsigned said;

		if (said++ < 12 || opcode == TFTP_ERROR) {
			x55_say("munch-x55: tftp: < opcode %u, block %u, %zu bytes\n", opcode, block, length);
		}
	}
	if (t->writing && opcode == TFTP_DATA) {
		size_t n = length - 4;
		uint8_t ack[4] = { 0, TFTP_ACK, (uint8_t)(block >> 8), (uint8_t)block };

		if (t->expected > 1 && block == (uint16_t)(t->expected - 1)) {
			/* Re-ACK a retransmission without counting it twice. */
			(void)x55_qrtr_send(t->port, node, port, ack, sizeof(ack));
			return;
		}
		if (block != (uint16_t)t->expected || n > t->blksize) {
			tftp_error(t->port, node, port, TFTP_EBADOP, "unexpected DATA block");
			tftp_transfer_end(t);
			return;
		}
		if (n > TFTP_WRITE_MAX - t->written_size) {
			tftp_error(t->port, node, port, 3, "too much");
			tftp_transfer_end(t);
			return;
		}
		t->written_size += (uint32_t)n;
		t->active_at = x55_op_nanoseconds(NULL);
		t->expected++;
		if (block % t->wsize == 0 || n < t->blksize) {
			(void)x55_qrtr_send(t->port, node, port, ack, sizeof(ack));
		}
		if (n < t->blksize) {
			x55_say("munch-x55: tftp: write complete: %u bytes discarded\n", t->written_size);
			tftp_served++;
			tftp_transfer_end(t);
		}
		return;
	}
	if (opcode == TFTP_ERROR) {
		if (block != TFTP_END_OF_TRANSFER) {
			x55_say("munch-x55: tftp: the modem ends the transfer with error %u\n", block);
		}
		tftp_transfer_end(t);
		return;
	}
	if (t->writing || opcode != TFTP_ACK) {
		tftp_error(t->port, node, port, TFTP_EBADOP, t->writing ? "expected DATA" : "expected ACK");
		tftp_transfer_end(t);
		return;
	}
	if (block > t->sent) {
		return;
	}
	t->active_at = x55_op_nanoseconds(NULL);
	if (t->last != 0 && block == t->last) {
		tftp_reads_complete++;
		tftp_served++;
		tftp_transfer_end(t);
		return;
	}
	tftp_send_window(t, block);
}

static const char *
tftp_file_of(const char *path)
{
	static const char *const prefixes[] = { "/readonly/firmware/image/", "/readonly/vendor/firmware_mnt/image/",
		"/readonly/vendor/firmware/", "/readonly/firmware/" };

	for (unsigned i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
		size_t n = strlen(prefixes[i]);

		if (strncmp(path, prefixes[i], n) == 0 && strnstr(path + n, "..", strlen(path + n)) == NULL) {
			return path + n;
		}
	}
	return NULL;
}

/* A request to our TFTP port: a read starts a transfer on a port of its own; anything else is refused. From the link's thread. */
static void
tftp_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data, *end = m + length;
	const char *name, *mode, *p;
	struct tftp_transfer *t = NULL;
	uint32_t blksize = 512, wsize = 1, rsize = 0, seek = 0;
	bool tsize = false, options = false;
	char fwname[160];
	uint64_t size = 0;
	const uint8_t *file;
	uint8_t oack[160];
	unsigned at;

	bool writing;

	if (length < 4) {
		return;
	}
	tftp_requests++;
	writing = (m[0] << 8 | m[1]) == TFTP_WRQ;
	if ((m[0] << 8 | m[1]) != TFTP_RRQ && !writing) {
		x55_say("munch-x55: tftp: the modem's request %u: not a read nor a write, refused\n", m[0] << 8 | m[1]);
		tftp_error(tftp_port, node, port, TFTP_EBADOP, "not a read nor a write");
		tftp_refused++;
		return;
	}
	name = (const char *)m + 2;
	p = name;
	while (p < (const char *)end && *p != 0) {
		p++;
	}
	if (p >= (const char *)end) {
		return;
	}
	mode = p + 1;
	p = mode;
	while (p < (const char *)end && *p != 0) {
		p++;
	}
	if (p >= (const char *)end) {
		return;
	}
	p++;
	/* Policy and slot reclamation adapted from oosexgang/hakios-xnu-kernel 7bec1696. */
	bool readwrite = strncmp(name, "/readwrite/", 11) == 0 && name[11] != '\0' &&
	    strnstr(name + 11, "..", strlen(name + 11)) == NULL;
	if (writing && !readwrite) {
		tftp_error(tftp_port, node, port, TFTP_EACCESS, "write path refused");
		tftp_refused++;
		return;
	}
	/* the options: name, value, name, value..., each ended by a zero */
	while (p < (const char *)end) {
		const char *option = p, *value;

		while (p < (const char *)end && *p != 0) {
			p++;
		}
		if (p >= (const char *)end) {
			break;
		}
		value = ++p;
		while (p < (const char *)end && *p != 0) {
			p++;
		}
		if (p >= (const char *)end) {
			break;
		}
		p++;
		options = true;
		if (strcmp(option, "blksize") == 0) {
			blksize = (uint32_t)strtoul(value, NULL, 10);
		} else if (strcmp(option, "wsize") == 0) {
			wsize = (uint32_t)strtoul(value, NULL, 10);
		} else if (strcmp(option, "rsize") == 0) {
			rsize = (uint32_t)strtoul(value, NULL, 10);
		} else if (strcmp(option, "seek") == 0) {
			seek = (uint32_t)strtoul(value, NULL, 10);
		} else if (strcmp(option, "tsize") == 0) {
			tsize = true;
		}
	}
	if (blksize < 8) {
		blksize = 8;
	}
	{
		/*
		 * As the OnePlus 8 Pro port serves its X55 (modem_blk=1024, and a window of one block): with blocks of 7680 and a
		 * window of 4 the kernel went down at the first data block (19 November). munch_modem_tftp_blk and _window for others.
		 */
		uint32_t most = 1024, window = 1;

		PE_parse_boot_argn("munch_modem_tftp_blk", &most, sizeof(most));
		PE_parse_boot_argn("munch_modem_tftp_window", &window, sizeof(window));
		most = most < 8 ? 8 : most > TFTP_MAX_BLOCK ? TFTP_MAX_BLOCK : most;
		window = window < 1 ? 1 : window > TFTP_MAX_WINDOW ? TFTP_MAX_WINDOW : window;
		blksize = blksize > most ? most : blksize;
		wsize = wsize > window ? window : wsize;
		wsize = wsize < 1 ? 1 : wsize;
	}
	for (unsigned i = 0; i < sizeof(tftp_transfers) / sizeof(tftp_transfers[0]) && t == NULL; i++) {
		if (tftp_transfers[i].port == NULL) {
			t = &tftp_transfers[i];
		}
	}
	if (t == NULL && tftp_harden != 0) {
		uint64_t now = x55_op_nanoseconds(NULL);

		for (unsigned i = 0; i < sizeof(tftp_transfers) / sizeof(tftp_transfers[0]); i++) {
			if (now - tftp_transfers[i].active_at >= TFTP_IDLE_NS) {
				x55_say("munch-x55: tftp: reclaiming an idle transfer\n");
				t = &tftp_transfers[i];
				tftp_transfer_end(t);
				break;
			}
		}
	}
	if (t == NULL) {
		x55_say("munch-x55: tftp: no free transfer for %s\n", writing ? "write" : "read");
		tftp_error(tftp_port, node, port, TFTP_ENOENT, "busy");
		tftp_refused++;
		return;
	}
	if (writing) {
		bzero(t, sizeof(*t));
		t->port = x55_qrtr_open(tftp_transfer_receive, NULL, t);
		if (t->port == NULL) {
			tftp_transfer_end(t);
			tftp_error(tftp_port, node, port, TFTP_ENOENT, "no port");
			return;
		}
		t->node = node;
		t->peer = port;
		t->active_at = x55_op_nanoseconds(NULL);
		t->writing = true;
		t->expected = 1;
		t->blksize = blksize;
		t->wsize = wsize;
		x55_say("munch-x55: tftp: accepting write for discard, block size %u, window %u\n", blksize, wsize);
		if (!options) {
			uint8_t ack[4] = { 0, TFTP_ACK, 0, 0 };

			x55_qrtr_send(t->port, node, port, ack, sizeof(ack));
			return;
		}
		size = 0;
		goto oack;
	}
	bzero(t, sizeof(*t));
	file = NULL;
	const char *path = tftp_file_of(name);

	if (path != NULL && snprintf(fwname, sizeof(fwname), "image/%s", path) < (int)sizeof(fwname)) {
		file = root_file(fwname, &size);
	}
	if (file == NULL) {
		x55_say("munch-x55: tftp: read refused, file unavailable\n");
		tftp_error(tftp_port, node, port, TFTP_ENOENT, "file not found");
		tftp_refused++;
		return;
	}
	t->data = file;
	t->size = size;
	t->port = x55_qrtr_open(tftp_transfer_receive, NULL, t);
	if (t->port == NULL) {
		tftp_transfer_end(t);
		tftp_error(tftp_port, node, port, TFTP_ENOENT, "no port");
		return;
	}
	t->active_at = x55_op_nanoseconds(NULL);
	t->node = node;
	t->peer = port;
	t->blksize = blksize;
	t->wsize = wsize;
	t->rsize = rsize;
	t->seek = seek;
	if (tftp_requests <= 40) {
		x55_say("munch-x55: tftp: read %llu bytes; blocks of %u, window %u, %u requested, offset %u\n", size, blksize,
	        wsize, rsize, seek);
	}
	if (!options) {
		tftp_send_window(t, 0);
		return;
	}
oack:
	/* OACK: the options as taken, as tqftpserv answers them */
	oack[0] = 0;
	oack[1] = TFTP_OACK;
	at = 2;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "blksize") + 1;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%u", blksize) + 1;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "timeoutms") + 1;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "1000") + 1;
	if (tsize && !t->writing) {
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "tsize") + 1;
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%llu", size) + 1;
	}
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "wsize") + 1;
	at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%u", wsize) + 1;
	if (rsize != 0) {
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "rsize") + 1;
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%u", rsize) + 1;
	}
	if (seek != 0) {
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "seek") + 1;
		at += (unsigned)snprintf((char *)oack + at, sizeof(oack) - at, "%u", seek) + 1;
	}
	x55_say("munch-x55: tftp: > OACK: %d\n", x55_qrtr_send(t->port, node, port, oack, at));
}



/*
 * ---- the X55's EFS channels (10/11): its remotefs talks Sahara to the host ----
 * As the OnePlus 8 Pro port answers it (hackios-op8pro, instantnoodle_modem.c: efs_packet(); Android's ks -m): HELLO
 * answered, and a memory debug carried through -- its table read, its regions read 4 KB at a time and THROWN AWAY (nothing is
 * kept nor written to the phone), then RESET. Unanswered, the X55 fails ("ssr:AP:remotefs_sahara.c") and restarts.
 */
static struct {
	uint32_t state, want, got, chunk, entry, entries, table_length;
	bool is64;
	uint8_t table[1024];
	uint64_t base[16], length[16], done, bytes;
	unsigned logged;
} efs;
enum { EFS_IDLE, EFS_TABLE, EFS_REGION, EFS_RESET };

static void
efs_send(const void *data, size_t length)
{
	if (hk_mhi_send(&x55_mhi, 10, data, length) != 0) {
		x55_say("munch-x55: efs: sending %zu bytes failed\n", length);
	}
}

static void
efs_read(uint64_t address, uint64_t length)
{
	uint32_t w[8] = { 0 };

	if (efs.is64) {
		w[0] = SAHARA_64BIT_MEM_READ; w[1] = 0x20; w[2] = (uint32_t)address; w[3] = (uint32_t)(address >> 32);
		w[4] = (uint32_t)length; w[5] = (uint32_t)(length >> 32);
		efs_send(w, 0x20);
	} else {
		w[0] = SAHARA_MEM_READ; w[1] = 0x10; w[2] = (uint32_t)address; w[3] = (uint32_t)length;
		efs_send(w, 0x10);
	}
}

static void
efs_next(void)
{
	while (efs.entry < efs.entries) {
		uint64_t left = efs.length[efs.entry] - efs.done;

		if (left == 0) {
			efs.entry++;
			efs.done = 0;
			continue;
		}
		efs.chunk = left > 0x1000 ? 0x1000 : (uint32_t)left;
		efs.want = efs.chunk;
		efs.got = 0;
		efs.state = EFS_REGION;
		efs_read(efs.base[efs.entry] + efs.done, efs.chunk);
		return;
	}
	{
		uint32_t reset[2] = { SAHARA_RESET, 8 };

		x55_say("munch-x55: efs: memory debug done: %u regions, %llu KB read and thrown away\n", efs.entries, efs.bytes >> 10);
		efs.state = EFS_RESET;
		efs_send(reset, 8);
	}
}

static void
efs_packet(const uint8_t *p, uint32_t length)
{
	const uint32_t *w = (const uint32_t *)p;

	if (efs.state == EFS_TABLE || efs.state == EFS_REGION) {
		if (length == 0 || length > efs.want - efs.got) {
			x55_say("munch-x55: efs: invalid memory read length\n");
			efs.state = EFS_IDLE;
			return;
		}

		if (efs.state == EFS_TABLE) {
			memcpy(efs.table + efs.got, p, length);
		} else {
			efs.bytes += length;
		}
		efs.got += length;
		if (efs.got < efs.want) {
			return;
		}
		if (efs.state == EFS_TABLE) {
			uint32_t entry_size = efs.is64 ? 64 : 52;

			efs.entries = efs.table_length / entry_size;
			for (uint32_t i = 0; i < efs.entries; i++) {
				const uint8_t *e = efs.table + i * entry_size;

				if (efs.is64) {
					memcpy(&efs.base[i], e + 8, 8);
					memcpy(&efs.length[i], e + 16, 8);
				} else {
					uint32_t b, l;

					memcpy(&b, e + 4, 4);
					memcpy(&l, e + 8, 4);
					efs.base[i] = b;
					efs.length[i] = l;
				}
				if (efs.length[i] > X55_EMPTY_EFS_SIZE ||
				    (efs.length[i] != 0 && efs.length[i] - 1 >
				    (efs.is64 ? UINT64_MAX : UINT32_MAX) - efs.base[i])) {
					x55_say("munch-x55: efs: invalid memory region\n");
					efs.state = EFS_IDLE;
					return;
				}
			}
			x55_say("munch-x55: efs: memory debug: %u regions\n", efs.entries);
			efs.entry = 0;
			efs.done = 0;
		} else {
			efs.done += efs.chunk;
		}
		efs_next();
		return;
	}
	if (length < 8 || w[1] != length) {
		return;
	}
	if (efs.logged++ < 20) {
		x55_say("munch-x55: efs: command %u, %u bytes\n", w[0], length);
	}
	switch (w[0]) {
	case SAHARA_HELLO: {
		if (length != 48) {
			break;
		}
		uint32_t reply[12] = { SAHARA_HELLO_RESP, 0x30, 2, 1, 0, w[5], 0, 0, 0, 0, 0, 0 };

		efs.state = EFS_IDLE;
		efs_send(reply, 0x30);
		break;
	}
	case SAHARA_MEM_DEBUG:
	case SAHARA_64BIT_MEM_DEBUG: {
		uint64_t address, table_length;

		if (manifest_enabled && !x55_sim_profile) {
			const uint32_t reset[2] = { SAHARA_RESET, 8 };

			efs_send(reset, sizeof(reset));
			break;
		}
		efs.is64 = w[0] == SAHARA_64BIT_MEM_DEBUG;
		if (length != (efs.is64 ? 24u : 16u)) {
			break;
		}
		address = efs.is64 ? ((uint64_t)w[3] << 32 | w[2]) : w[2];
		table_length = efs.is64 ? ((uint64_t)w[5] << 32 | w[4]) : w[3];
		uint32_t entry_size = efs.is64 ? 64 : 52;
		if (table_length == 0 || table_length > entry_size * 16u || table_length % entry_size ||
		    table_length - 1 > (efs.is64 ? UINT64_MAX : UINT32_MAX) - address) {
			x55_say("munch-x55: efs: invalid memory table extent\n");
			break;
		}
		efs.table_length = (uint32_t)table_length;
		efs.want = efs.table_length;
		efs.got = 0;
		efs.bytes = 0;
		efs.state = EFS_TABLE;
		efs_read(address, efs.table_length);
		break;
	}
	case SAHARA_RESET_RESP:
		if (efs.state == EFS_RESET && length == 8) {
			efs.state = EFS_IDLE;
			x55_say("munch-x55: efs: sync complete (RESET_RESP)\n");
		}
		break;
	default:
		break;
	}
}

/* ---- NAS: what the status bar shows ---- */

static struct hakios_nas_client x55_nas;

static void
x55_nas_changed(void *context, const struct hakios_nas_state *state)
{
	bool shown = !dms_airplane_held; /* airplane mode: no service to readers, whatever NAS still reports */

	(void)context;
	cellular_up = 1;
	cellular_registered = shown && state->registered;
	snprintf(cellular_operator, sizeof(cellular_operator), "%s", shown && state->registered ? state->operator_name : "");
	cellular_bars = shown ? state->bars : 0;
	cellular_dbm = shown && state->has_signal ? state->dbm : 0;
	cellular_radio = state->has_signal ? state->radio_interface : 0;
	x55_say("munch-x55: nas: %s (%u-%u); signal %s%d dBm (radio %u): %u BARS\n",
	    state->registered ? "registered" : "not registered", state->mcc, state->mnc,
	    state->has_signal ? "" : "none read, ", state->has_signal ? state->dbm : 0, state->radio_interface, state->bars);
}

/* UMI's UIM/GW selection and NAS refresh on Thyme's separate NAS clients. */
#include <sys/hakios.munch_sim_wire.h>

static LCK_MTX_DECLARE(x55_sim_lock, &x55_lck_grp);
static struct x55_sim_status x55_sim_status = { .version = X55_SIM_STATUS_VERSION };

struct x55_sim_endpoint {
	struct hakios_qrtr_port *client;
	uint32_t node, port, service;
	uint64_t next, expires;
	uint16_t txn, waiting;
};

static struct {
	struct x55_sim_endpoint endpoint;
	struct sdx55_cell_status cards;
	uint64_t sampled_at;
	unsigned provisioned, provision_subscription, provision_attempted;
	bool sampled;
} x55_uim;

static struct x55_sim_dsd {
	struct x55_sim_endpoint endpoint;
	uint16_t query;
} x55_sim_dsd[X55_SIM_LINES];

static uint32_t x55_secondary_gw, x55_dsd_probe;
static bool x55_one_sim = true;        /* munch_dsds off: iOS is shown SIM 1 only, as alioth without dualsim=1 */

static struct x55_sim_nas {
	struct x55_sim_endpoint endpoint;
	struct x55_sim_line state;
	struct x55_sim_rssi rssi;
	uint64_t indication_at;
	uint16_t query;
	uint32_t radios;
	uint8_t lte_domain, nr_domain;
	uint8_t roaming, lte_roaming, nr_roaming;
	bool lte_full, nr_full, auto_registration;
	/* GSM/WCDMA from NAS 0x4d: the secondary line's only subscription-scoped source */
	bool gw_full;
	uint8_t gw_radio, gw_roaming;
	char serving_plmn[7], lte_plmn[7], nr_plmn[7], named_plmn[7], gw_plmn[7];
	char serving_name[64], plmn_name[64];
} x55_sim_nas[X55_SIM_LINES];

static uint64_t x55_sim_log_at;
static uint64_t x55_sim_signal_log_at[X55_SIM_LINES][2];

static int
x55_sim_sysctl(__unused struct sysctl_oid *oid, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	struct x55_sim_status status;

	lck_mtx_lock(&x55_sim_lock);
	status = x55_sim_status;
	lck_mtx_unlock(&x55_sim_lock);
	if (dms_airplane_held) {
		/* Airplane mode: the cards stay, no line has service. */
		for (unsigned i = 0; i < X55_SIM_LINES; i++) {
			status.line[i].registered = 0;
			status.line[i].bars = 0;
			status.line[i].operator_name[0] = 0;
			bzero(&status.line[i].lte, sizeof(status.line[i].lte));
			bzero(&status.line[i].nr, sizeof(status.line[i].nr));
		}
	}
	return SYSCTL_OUT(req, &status, sizeof(status));
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_sim_status, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, x55_sim_sysctl, "S,x55_sim_status", "X55 per-SIM state and NAS measurements");

static const char *
x55_sim_network(const struct x55_sim_nas *nas, uint8_t radio)
{
	if (radio == 12 && nas->nr_full && (nas->nr_domain == 2 || nas->nr_domain == 3) &&
	    nas->nr_plmn[0]) return nas->nr_plmn;
	if (radio == 8 && nas->lte_full && nas->lte_domain >= 1 && nas->lte_domain <= 3 &&
	    nas->lte_plmn[0]) return nas->lte_plmn;
	if (nas->state.registration != 1 || (radio && !(nas->radios & (1u << radio)))) return "";
	return nas->serving_plmn;
}

static uint8_t
x55_sim_nas_radio(const struct x55_sim_nas *nas, bool nr, bool lte)
{
	if (nr || (nas->radios & (1u << 12))) return 12;
	if (lte || (nas->radios & (1u << 8))) return 8;
	if (nas->radios & (1u << 5)) return 5;
	if (nas->radios & (1u << 4)) return 4;
	return 0;
}

static const struct x55_sim_signal *
x55_sim_radio_signal(const struct x55_sim_line *line, uint8_t radio)
{
	return radio == 12 ? &line->nr : radio == 8 ? &line->lte : NULL;
}

static void
x55_sim_publish(bool active)
{
	struct x55_sim_status status = {.version = X55_SIM_STATUS_VERSION, .active = active};
	int16_t dbm = 0;
	uint64_t now = x55_op_nanoseconds(NULL);
	bool show_sample = now >= x55_sim_log_at;

	if (active) {
		for (unsigned i = 0; i < X55_SIM_LINES; i++) {
			status.card[i] = x55_sim_slot_state(&x55_uim.cards, i);
			if (x55_uim.sampled && x55_uim.cards.slots[i].card_state == 1)
				status.present_mask |= 1u << i;
		}
	}
	/*
	 * One SIM (no munch_dsds): the X55 may still register the second card from its own settings, but iOS is shown the
	 * first card alone -- one signal, one operator -- as alioth shows without dualsim=1. A phone whose only card is
	 * in the second slot keeps it.
	 */
	unsigned hidden_slot = x55_one_sim && (status.present_mask & 1u) ? 1 : X55_SIM_LINES;
	if (hidden_slot < X55_SIM_LINES) {
		status.present_mask &= ~(1u << hidden_slot);
		status.card[hidden_slot] = X55_SIM_ABSENT;
	}
	for (unsigned i = 0; active && i < X55_SIM_LINES; i++) {
		struct x55_sim_nas *nas = &x55_sim_nas[i];
		struct x55_sim_line *line = &status.line[i];
		const struct sdx55_gw_app *app = &x55_uim.cards.gw[i];
		bool mapped = x55_uim.sampled && app->slot < X55_SIM_LINES &&
		    app->slot != x55_uim.cards.gw[1 - i].slot &&
		    app->card_state == 1 && (app->app_type == 1 || app->app_type == 2) && app->slot != hidden_slot;
		bool nr = nas->nr_full && (nas->nr_domain == 2 || nas->nr_domain == 3);
		bool lte = nas->lte_full && nas->lte_domain >= 1 && nas->lte_domain <= 3;

		*line = nas->state;
		line->slot = mapped ? app->slot + 1 : 0;
		line->registered = mapped && status.card[app->slot] == X55_SIM_READY &&
		    dms_mode == 0 && line->nas_bound && (line->registration == 1 || nr || lte);
		const char *name_source = "none";
		const char *serving_code = mapped && line->nas_bound && dms_mode == 0 ? nas->serving_plmn : "";
		if (line->registered) {
			line->radio = x55_sim_nas_radio(nas, nr, lte);
			uint8_t roaming = line->radio == 12 ? nas->nr_roaming :
			    line->radio == 8 ? nas->lte_roaming : X55_SIM_ROAM_UNKNOWN;
			const char *plmn = x55_sim_network(nas, line->radio);
			bool serving_matches = plmn[0] && strcmp(plmn, nas->serving_plmn) == 0;
			status.roaming[i] = roaming ? roaming : serving_matches ? nas->roaming : X55_SIM_ROAM_UNKNOWN;
			const struct x55_sim_signal *signal = x55_sim_radio_signal(line, line->radio);
			int16_t signal_dbm = 0;
			if (signal != NULL && (signal->valid & X55_SIM_RSRP)) {
				signal_dbm = signal->rsrp;
				line->bars = bars_for(signal_dbm);
			} else if (nas->rssi.radio && line->radio == nas->rssi.radio) {
				signal_dbm = nas->rssi.dbm;
				line->bars = x55_sim_rssi_bars(nas->rssi.dbm);
				status.coarse_mask |= 1u << i;
			}
			serving_code = plmn;
			if (plmn[0] && strcmp(plmn, nas->serving_plmn) == 0 && nas->serving_name[0]) {
				strlcpy(line->operator_name, nas->serving_name, sizeof(line->operator_name));
				name_source = "serving";
			} else if (plmn[0] && strcmp(plmn, nas->named_plmn) == 0 && nas->plmn_name[0]) {
				strlcpy(line->operator_name, nas->plmn_name, sizeof(line->operator_name));
				name_source = "PLMN-name";
			} else if (plmn[0]) {
				strlcpy(line->operator_name, plmn, sizeof(line->operator_name));
				name_source = "PLMN";
			}
			if (status.selected == 0) {
				status.selected = i + 1;
				dbm = signal_dbm;
			}
		}
		const struct x55_sim_line *previous = &x55_sim_status.line[i];
		bool coarse = (status.coarse_mask & (1u << i)) != 0;
		if (line->nas_bound && (show_sample || line->registered != previous->registered ||
		    line->registration != previous->registration || line->radio != previous->radio ||
		    line->bars != previous->bars || status.roaming[i] != x55_sim_status.roaming[i] ||
		    ((status.coarse_mask ^ x55_sim_status.coarse_mask) & (1u << i)) ||
		    strcmp(line->operator_name, previous->operator_name) != 0)) {
			const char *mnc = serving_code[0] ? serving_code + 3 : "";
			x55_say("munch-x55: NAS line %u slot %u registration %u CS %u PS %u RAT %u bars %u (%s) "
			    "PLMN %.3s%s%.3s operator \"%.40s\" source %s roam %u; "
			    "LTE mask %#x RSRP %d RSRQ %d SINR (0.1 dB) %d; NR mask %#x RSRP %d RSRQ %d SINR (0.1 dB) %d\n",
			    i + 1, line->slot, line->registration, line->cs_attach, line->ps_attach, line->radio, line->bars,
			    coarse ? "coarse NAS 0x20 RSSI" : line->bars ? "RSRP" : "unavailable",
			    serving_code[0] ? serving_code : "---", *mnc ? "-" : "", mnc,
			    line->operator_name[0] ? line->operator_name : "unavailable", name_source, status.roaming[i],
			    line->lte.valid, line->lte.rsrp, line->lte.rsrq, line->lte.sinr_tenth,
			    line->nr.valid, line->nr.rsrp, line->nr.rsrq, line->nr.sinr_tenth);
			if (show_sample && mapped) {
				x55_say("munch-x55: NAS subscription %u PLMN candidates 0x24 %.3s/%.3s 0x4d LTE %.3s/%.3s NR %.3s/%.3s\n",
				    i + 1, nas->serving_plmn, nas->serving_plmn[0] ? nas->serving_plmn + 3 : "",
				    nas->lte_plmn, nas->lte_plmn[0] ? nas->lte_plmn + 3 : "",
				    nas->nr_plmn, nas->nr_plmn[0] ? nas->nr_plmn + 3 : "");
			}
		}
	}
	if (show_sample) x55_sim_log_at = now + 20 * NSEC_PER_SEC;

	lck_mtx_lock(&x55_sim_lock);
	x55_sim_status = status;
	const struct x55_sim_line *selected = status.selected ? &status.line[status.selected - 1] : NULL;
	cellular_up = active && dms_mode == 0;
	cellular_registered = selected != NULL;
	cellular_bars = selected != NULL ? selected->bars : 0;
	cellular_dbm = dbm;
	cellular_radio = selected != NULL ? selected->radio : 0;
	strlcpy(cellular_operator, selected != NULL ? selected->operator_name : "", sizeof(cellular_operator));
	lck_mtx_unlock(&x55_sim_lock);
}

static bool
x55_uim_reply(const uint8_t *body, size_t length)
{
	const uint8_t *card = NULL;
	unsigned bytes = 0;

	for (size_t at = 0; at < length;) {
		unsigned n = sdx55_cell_le16(body + at + 1);
		if (body[at] == 0x10) {
			if (card != NULL) return false;
			card = body + at + 3;
			bytes = n;
		}
		at += n + 3; /* sdx55_cell_body already validated the complete TLV list. */
	}
	struct sdx55_cell_status cards;
	if (card == NULL || x55_sim_decode_cards(card, bytes, &cards) != 0) return false;

	for (unsigned i = 0; i < X55_SIM_LINES; i++) {
		enum x55_sim_card state = x55_sim_slot_state(&cards, i);
		if (!x55_uim.sampled || state != x55_sim_slot_state(&x55_uim.cards, i)) {
			static const char *const states[] = {"unknown", "absent", "initializing", "ready", "PIN required",
			    "PUK required", "card error"};
			x55_say("munch-x55: UIM slot %u %s\n", i + 1, states[state]);
		}
		const struct sdx55_gw_app *old = &x55_uim.cards.gw[i], *new = &cards.gw[i];
		struct x55_sim_nas *nas = &x55_sim_nas[i];
		if (!x55_uim.sampled || old->slot != new->slot || old->app_type != new->app_type ||
		    old->app_index != new->app_index || old->app_state != new->app_state || old->card_state != new->card_state) {
			x55_say("munch-x55: UIM subscription %u GW slot %u state %u\n",
			    i + 1, new->slot < X55_SIM_LINES ? new->slot + 1u : 0, new->app_state);
			/* Discard measurements and any reply for a previous UIM app. */
			struct x55_sim_endpoint endpoint = nas->endpoint;
			*nas = (struct x55_sim_nas){.endpoint = endpoint};
			nas->endpoint.waiting = 0;
			nas->endpoint.next = 0;
			nas->state.registration = UINT8_MAX;
		}
	}
	if (cards.present_cards == 0 || (x55_uim.sampled && cards.present_cards < x55_uim.cards.present_cards)) {
		x55_uim.provisioned = 0;
		x55_uim.provision_attempted = 0;
	}
	x55_uim.cards = cards;
	x55_uim.sampled = true;
	x55_uim.sampled_at = x55_op_nanoseconds(NULL);
	return true;
}

/* Diagnostics for the two lines: the home network of each SIM (NAS 0x25) and the
 * serving-system TLVs (0x24), every 60 s a line. MCC and MNC name a carrier only. */
static uint64_t x55_sim_dump_at[X55_SIM_LINES][3];

static void
x55_sim_nas_dump(struct x55_sim_nas *nas, uint16_t message, const uint8_t *body, size_t length)
{
	unsigned line = (unsigned)(nas - x55_sim_nas);
	bool home = message == SDX55_NAS_GET_HOME_NETWORK;
	unsigned kind = home ? 1 : message == SDX55_NAS_GET_SYSTEM_INFO ? 2 : 0;
	uint64_t now = x55_op_nanoseconds(NULL);
	if (line >= X55_SIM_LINES || now < x55_sim_dump_at[line][kind]) return;
	x55_sim_dump_at[line][kind] = now + (home ? 600 : 60) * NSEC_PER_SEC;

	char text[200] = "";
	size_t used = 0;
	for (size_t at = 0; length - at >= 3 && used < sizeof(text) - 1;) {
		unsigned tag = body[at], n = sdx55_cell_le16(body + at + 1);
		const uint8_t *p = body + at + 3;
		if (n > length - at - 3) break;
		int count;
		if (kind == 2 && (tag == 0x17 || tag == 0x18 || tag == 0x19 || tag == 0x4b) && n >= 26 && p[19] == 1) {
			count = snprintf(text + used, sizeof(text) - used, " %02x:dom%u,roam%u,%.3s-%.*s", tag,
			    p[0] == 1 ? p[1] : 9, p[4] == 1 ? p[5] : 9, (const char *)p + 20,
			    p[25] >= '0' && p[25] <= '9' ? 3 : 2, (const char *)p + 23);
		} else if ((home && tag == 0x01 && n >= 5) || (kind == 0 && tag == 0x12 && n >= 5)) {
			count = snprintf(text + used, sizeof(text) - used, " %02x:%03u-%02u", tag,
			    sdx55_cell_le16(p), sdx55_cell_le16(p + 2));
		} else if (kind == 0 && tag == 0x01 && n >= 4) {
			count = snprintf(text + used, sizeof(text) - used, " 01:reg%u,cs%u,ps%u,net%u,rats",
			    p[0], p[1], p[2], p[3]);
			for (unsigned i = 5; i < n && count > 0; i++) {
				int more = snprintf(text + used + count, sizeof(text) - used - count, "%s%u",
				    i == 5 ? "" : "/", p[i]);
				if (more < 0) break;
				count += more;
			}
		} else if (n <= 2) {
			count = snprintf(text + used, sizeof(text) - used, " %02x:%u", tag, n == 0 ? 0u :
			    n == 1 ? p[0] : sdx55_cell_le16(p));
		} else {
			count = snprintf(text + used, sizeof(text) - used, " %02x/%u", tag, n);
		}
		if (count < 0 || (size_t)count >= sizeof(text) - used) break;
		used += count;
		at += n + 3;
	}
	x55_say("munch-x55: NAS line %u %s:%s\n", line + 1,
	    home ? "home network" : kind == 2 ? "system info TLVs" : "serving TLVs", text);
}

static bool
x55_sim_nas_reply(struct x55_sim_nas *nas, uint16_t message, const uint8_t *body, size_t length)
{
	if (message == SDX55_NAS_GET_SIGNAL_INFO) {
		return x55_sim_decode_signal(body, length, &nas->state.lte, &nas->state.nr) == 0;
	}
	if (message == SDX55_NAS_GET_SIGNAL_STRENGTH) {
		return x55_sim_decode_strength(body, length, &nas->state.lte, &nas->rssi) == 0;
	}
	if (message == SDX55_NAS_GET_HOME_NETWORK || message == SDX55_NAS_GET_SERVING_SYSTEM ||
	    message == SDX55_NAS_GET_SYSTEM_INFO) {
		x55_sim_nas_dump(nas, message, body, length);
		if (message == SDX55_NAS_GET_HOME_NETWORK) return true;
	}
	if (message == SDX55_NAS_GET_PLMN_NAME) {
		for (size_t at = 0; at < length;) {
			unsigned n = sdx55_cell_le16(body + at + 1);
			if (body[at] == 0x10) {
				sdx55_cell_eons(nas->plmn_name, body + at + 3, n);
				return nas->plmn_name[0] != 0;
			}
			at += n + 3;
		}
		return false;
	}

	unsigned line_index = (unsigned)(nas - x55_sim_nas);
	/* run122b: NAS 0x24 answered the secondary subscription's client with the
	 * primary's serving system, cell for cell. The secondary line takes its
	 * registration from 0x4d's per-RAT service status instead. */
	if (message == SDX55_NAS_GET_SERVING_SYSTEM && line_index > 0) return true;

	struct x55_sim_nas next = *nas;
	bool serving = message == SDX55_NAS_GET_SERVING_SYSTEM;
	char gsm_plmn[7] = "", wcdma_plmn[7] = "";
	bool gsm_full = false, wcdma_full = false;
	uint8_t gsm_roaming = X55_SIM_ROAM_UNKNOWN, wcdma_roaming = X55_SIM_ROAM_UNKNOWN;
	bool status_seen = false;
	unsigned mcc = 0, mnc = 0, pcs_mcc = 0, pcs_mnc = 0, pcs_digits = 0;
	if (serving) {
		next.serving_name[0] = 0;
		next.serving_plmn[0] = 0;
		next.radios = 0;
		next.roaming = X55_SIM_ROAM_UNKNOWN;
	} else {
		next.lte_full = next.nr_full = false;
		next.lte_domain = next.nr_domain = 0;
		next.lte_roaming = next.nr_roaming = X55_SIM_ROAM_UNKNOWN;
		bzero(next.lte_plmn, sizeof(next.lte_plmn));
		bzero(next.nr_plmn, sizeof(next.nr_plmn));
	}
	for (size_t at = 0; at < length;) {
		unsigned tag = body[at], n = sdx55_cell_le16(body + at + 1);
		const uint8_t *p = body + at + 3;
		at += n + 3;
		if (serving) {
			if (tag == 1) {
				if (status_seen || n < 5 || p[0] > 4 || p[1] > 2 || p[2] > 2 ||
				    sdx55_cell_enum_mask(p + 4, n - 4, &next.radios) != 0) return false;
				next.state.registration = p[0];
				next.state.cs_attach = p[1];
				next.state.ps_attach = p[2];
				status_seen = true;
			} else if (tag == 0x10 && n == 1 && p[0] <= 1) {
				next.roaming = p[0] ? X55_SIM_ROAM_HOME : X55_SIM_ROAM_AWAY;
			} else if (tag == 0x12 && n >= 5 && p[4] == n - 5) {
				mcc = sdx55_cell_le16(p);
				mnc = sdx55_cell_le16(p + 2);
				if (p[4] != 0 && !sdx55_cell_name(next.serving_name, 0, 0, p + 5, p[4]))
					next.serving_name[0] = 0;
			} else if (tag == 0x27 && n == 5 && p[4] <= 1) {
				pcs_mcc = sdx55_cell_le16(p);
				pcs_mnc = sdx55_cell_le16(p + 2);
				pcs_digits = 2 + p[4];
			}
		} else if ((tag == 0x12 || tag == 0x13) && n == 3) {
			if (tag == 0x12) gsm_full = p[0] == 2;
			else wcdma_full = p[0] == 2;
		} else if ((tag == 0x17 || tag == 0x18) && n >= 26) {
			uint8_t roaming = p[4] == 1 && p[5] <= 1 ?
			    (p[5] ? X55_SIM_ROAM_AWAY : X55_SIM_ROAM_HOME) : X55_SIM_ROAM_UNKNOWN;
			if (tag == 0x17) {
				gsm_roaming = roaming;
				sdx55_cell_system_plmn(gsm_plmn, p);
			} else {
				wcdma_roaming = roaming;
				sdx55_cell_system_plmn(wcdma_plmn, p);
			}
		} else if ((tag == 0x14 || tag == 0x4a) && n == 3) {
			if (tag == 0x14) next.lte_full = p[0] == 2;
			else next.nr_full = p[0] == 2;
		} else if ((tag == 0x19 || tag == 0x4b) && n >= 29) {
			uint8_t domain = p[0] == 1 && !(p[6] == 1 && p[7]) ? p[1] : 0;
			uint8_t roaming = p[4] == 1 && p[5] <= 1 ?
			    (p[5] ? X55_SIM_ROAM_AWAY : X55_SIM_ROAM_HOME) : X55_SIM_ROAM_UNKNOWN;
			if (tag == 0x19) {
				next.lte_domain = domain;
				next.lte_roaming = roaming;
				sdx55_cell_system_plmn(next.lte_plmn, p);
			} else {
				next.nr_domain = domain;
				next.nr_roaming = roaming;
				sdx55_cell_system_plmn(next.nr_plmn, p);
			}
		}
	}
	if (!serving) {
		next.gw_full = (wcdma_full && wcdma_plmn[0]) || (gsm_full && gsm_plmn[0]);
		next.gw_radio = wcdma_full && wcdma_plmn[0] ? 5 : next.gw_full ? 4 : 0;
		next.gw_roaming = next.gw_radio == 5 ? wcdma_roaming : gsm_roaming;
		strlcpy(next.gw_plmn, next.gw_radio == 5 ? wcdma_plmn : next.gw_radio == 4 ? gsm_plmn : "",
		    sizeof(next.gw_plmn));
	}
	if (!serving && line_index > 0) {
		bool nr = next.nr_full && next.nr_plmn[0], lte = next.lte_full && next.lte_plmn[0];
		bool full = nr || lte || next.gw_full;
		next.state.registration = full ? 1 : 2;
		next.state.cs_attach = next.state.ps_attach = full ? 1 : 2;
		next.radios = nr ? 1u << 12 : lte ? 1u << 8 : next.gw_full ? 1u << next.gw_radio : 0;
		strlcpy(next.serving_plmn, nr ? next.nr_plmn : lte ? next.lte_plmn : next.gw_plmn,
		    sizeof(next.serving_plmn));
		next.roaming = nr ? next.nr_roaming : lte ? next.lte_roaming :
		    next.gw_full ? next.gw_roaming : X55_SIM_ROAM_UNKNOWN;
		next.serving_name[0] = 0;
	}
	if (serving && !status_seen) return false;
	if (mcc != 0) {
		sdx55_cell_plmn(next.serving_plmn, mcc, mnc,
		    mcc == pcs_mcc && mnc == pcs_mnc && pcs_digits ? pcs_digits : mnc > 99 ? 3 : 2);
	}
	*nas = next;
	return true;
}

static void
x55_sim_after(struct x55_sim_endpoint *q, struct x55_sim_nas *nas, uint16_t message, bool ok)
{
	uint64_t now = x55_op_nanoseconds(NULL);

	q->waiting = 0;
	q->next = now;
	switch (message) {
	case SDX55_UIM_GET_CARD_STATUS:
		q->next = now + 3 * NSEC_PER_SEC;
		break;
	case SDX55_UIM_PROVISION:
		if (!ok) x55_uim.provisioned = 0;
		q->next = now + NSEC_PER_SEC;
		break;
	case SDX55_NAS_BIND_SUBSCRIPTION:
		nas->state.nas_bound = ok;
		/* Once per bind: the SIM's home network, to tell the two lines apart. */
		nas->query = SDX55_NAS_GET_HOME_NETWORK;
		if (!ok) q->next = now + 5 * NSEC_PER_SEC;
		break;
	case SDX55_NAS_GET_HOME_NETWORK:
		if (!ok) x55_say("munch-x55: NAS line %u home network query refused\n",
		    (unsigned)(nas - x55_sim_nas) + 1);
		nas->query = SDX55_NAS_GET_SERVING_SYSTEM;
		break;
	case SDX55_NAS_GET_SERVING_SYSTEM:
		if (!ok) {
			nas->state.registration = UINT8_MAX;
			nas->radios = 0;
			nas->roaming = X55_SIM_ROAM_UNKNOWN;
			nas->serving_plmn[0] = nas->serving_name[0] = 0;
		}
		nas->query = SDX55_NAS_GET_SYSTEM_INFO;
		break;
	case SDX55_NAS_GET_SYSTEM_INFO:
		if (!ok) {
			nas->lte_full = nas->nr_full = false;
			nas->lte_roaming = nas->nr_roaming = X55_SIM_ROAM_UNKNOWN;
			nas->lte_plmn[0] = nas->nr_plmn[0] = 0;
		}
		nas->query = SDX55_NAS_GET_SIGNAL_INFO;
		break;
	case SDX55_NAS_GET_SIGNAL_INFO: {
		if (!ok) {
			nas->state.lte = (struct x55_sim_signal){0};
			nas->state.nr = (struct x55_sim_signal){0};
		}
		unsigned index = (unsigned)(nas - x55_sim_nas);
		const struct sdx55_gw_app *app = &x55_uim.cards.gw[index];
		bool nr = nas->nr_full && (nas->nr_domain == 2 || nas->nr_domain == 3);
		bool lte = nas->lte_full && nas->lte_domain >= 1 && nas->lte_domain <= 3;
		uint8_t radio = x55_sim_nas_radio(nas, nr, lte);
		const struct x55_sim_signal *signal = x55_sim_radio_signal(&nas->state, radio);

		nas->query = SDX55_NAS_GET_PLMN_NAME;
		if (radio && (!signal || !(signal->valid & X55_SIM_RSRP)) &&
		    x55_uim.sampled && app->slot < X55_SIM_LINES &&
		    x55_sim_slot_state(&x55_uim.cards, app->slot) == X55_SIM_READY &&
		    (nas->state.registration == 1 || nr || lte)) {
			nas->query = SDX55_NAS_GET_SIGNAL_STRENGTH;
		} else {
			nas->rssi = (struct x55_sim_rssi){0};
		}
		break;
	}
	case SDX55_NAS_GET_SIGNAL_STRENGTH:
		if (!ok) nas->rssi = (struct x55_sim_rssi){0};
		nas->query = SDX55_NAS_GET_PLMN_NAME;
		break;
	case SDX55_NAS_GET_PLMN_NAME:
	case SDX55_NAS_REGISTER_AUTO:
		nas->query = SDX55_NAS_GET_SERVING_SYSTEM;
		q->next = now + 3 * NSEC_PER_SEC;
		break;
	}
}

static void
x55_sim_signal_log(struct x55_sim_nas *nas, uint16_t message, const uint8_t *body, size_t length,
    int result, unsigned error)
{
	unsigned line = (unsigned)(nas - x55_sim_nas);
	uint64_t now = x55_op_nanoseconds(NULL);
	uint64_t *log_at = &x55_sim_signal_log_at[line][message == SDX55_NAS_GET_SIGNAL_STRENGTH];
	if (now < *log_at) return;
	*log_at = now + 20 * NSEC_PER_SEC;

	char tags[180] = "";
	size_t used = 0;
	for (size_t at = 0; length - at >= 3;) {
		unsigned n = sdx55_cell_le16(body + at + 1);
		int count = snprintf(tags + used, sizeof(tags) - used, " %02x/%u", body[at], n);
		if (count < 0 || (size_t)count >= sizeof(tags) - used) {
			strlcpy(tags + used, " ...", sizeof(tags) - used);
			break;
		}
		used += count;
		if (n > length - at - 3) break;
		at += n + 3;
	}
	x55_say("munch-x55: NAS signal line %u message %#x result %s error %u body %zu TLVs%s\n",
	    line + 1, message, result == 0 ? "success" : result == EINVAL ? "invalid" : "refused",
	    error, length, tags);
}

static void
x55_sim_dsd_finish(struct x55_sim_dsd *dsd, const char *result, unsigned error)
{
	struct x55_sim_endpoint *q = &dsd->endpoint;
	x55_say("munch-x55: DSD subscription %u message %#x result %s error %u\n",
	    (unsigned)(dsd - x55_sim_dsd) + 1, q->waiting, result, error);
	dsd->query = q->waiting == SDX55_DSD_BIND_SUBSCRIPTION && error == 0 ? SDX55_DSD_GET_SYSTEM_STATUS : 0;
	q->waiting = 0;
}

static void
x55_sim_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	struct x55_sim_endpoint *q = context;
	uint16_t message = q->waiting, error = 0;
	struct x55_sim_nas *nas = q->service == 3 ? (struct x55_sim_nas *)q : NULL;

	if (node != q->node || port != q->port) return;
	if (nas != NULL && nas->state.nas_bound && dms_mode == 0 && message == 0 &&
	    nas->query == SDX55_NAS_GET_SERVING_SYSTEM && sdx55_nas_network_indication(data, length)) {
		uint64_t now = x55_op_nanoseconds(NULL);
		if (now >= nas->indication_at) {
			nas->indication_at = now + 3 * NSEC_PER_SEC;
			q->next = now;
		}
		return;
	}
	if (message == 0) return;
	int result = sdx55_cell_body(message, q->txn, data, length, &error);
	if (q->service == SDX55_DSD_SERVICE) {
		if (result != EINVAL) {
			x55_sim_dsd_finish((struct x55_sim_dsd *)q, result == 0 ? "success" : "refused", error);
		}
		return;
	}
	const uint8_t *packet = data;
	if (nas != NULL && (message == SDX55_NAS_GET_SIGNAL_INFO || message == SDX55_NAS_GET_SIGNAL_STRENGTH) &&
	    length >= 7 && packet[0] == 2 &&
	    sdx55_cell_le16(packet + 1) == q->txn && sdx55_cell_le16(packet + 3) == message) {
		x55_sim_signal_log(nas, message, packet + 7, length - 7, result, error);
	}
	if (result == EINVAL) return;
	const uint8_t *body = packet + 7;
	bool ok = result == 0;
	if (ok && message == SDX55_UIM_GET_CARD_STATUS) {
		ok = x55_uim_reply(body, length - 7);
	} else if (ok && nas != NULL && message != SDX55_NAS_BIND_SUBSCRIPTION && message != SDX55_NAS_REGISTER_AUTO) {
		ok = x55_sim_nas_reply(nas, message, body, length - 7);
	}
	if (message == SDX55_UIM_PROVISION) {
		x55_say("munch-x55: UIM GW activation subscription %u slot %u result %s error %u\n",
		    x55_uim.provision_subscription, x55_uim.provisioned, ok ? "success" : "refused", error);
	} else if (message == SDX55_NAS_BIND_SUBSCRIPTION || message == SDX55_NAS_REGISTER_AUTO) {
		x55_say("munch-x55: SIM profile QMI service %u message %#x subscription %u result %s error %u\n",
		    q->service, message, (unsigned)(nas - x55_sim_nas) + 1,
		    ok ? "success" : "refused", error);
	}
	x55_sim_after(q, nas, message, ok);
}

static void
x55_sim_server(void *context, bool arrived, __unused uint32_t service, __unused uint32_t version,
    uint32_t instance, uint32_t node, uint32_t port)
{
	struct x55_sim_endpoint *q = context;
	/* The qcrild DSD bind and system-status exchange uses instance 1. */
	if (q->service == SDX55_DSD_SERVICE && instance != 1) return;
	if (arrived && q->port == 0) {
		q->node = node;
		q->port = port;
		q->next = 0;
		if (q->service == SDX55_DSD_SERVICE) {
			((struct x55_sim_dsd *)q)->query = SDX55_DSD_BIND_SUBSCRIPTION;
		}
	} else if (!arrived && q->node == node && q->port == port) {
		struct x55_sim_endpoint endpoint = *q;
		endpoint.port = endpoint.waiting = 0;
		if (q->service == 11) {
			bzero(&x55_uim, sizeof(x55_uim));
			x55_uim.endpoint = endpoint;
		} else if (q->service == SDX55_DSD_SERVICE) {
			*(struct x55_sim_dsd *)q = (struct x55_sim_dsd){.endpoint = endpoint};
		} else {
			struct x55_sim_nas *nas = (struct x55_sim_nas *)q;
			*nas = (struct x55_sim_nas){.endpoint = endpoint};
			nas->state.registration = UINT8_MAX;
		}
	}
}

static void
x55_sim_endpoint_open(struct x55_sim_endpoint *q, unsigned service)
{
	q->service = service;
	q->client = x55_qrtr_open(x55_sim_receive, x55_sim_server, q);
	if (q->client != NULL) {
		(void)x55_qrtr_lookup(q->client, service, 0, 0);
	}
}

static bool
x55_sim_due(struct x55_sim_endpoint *q, struct x55_sim_nas *nas, uint64_t now)
{
	if (q->port == 0) return false;
	if (q->waiting != 0 && now >= q->expires) {
		if (q->waiting == SDX55_UIM_PROVISION) {
			x55_say("munch-x55: UIM GW activation subscription %u slot %u timed out\n",
			    x55_uim.provision_subscription, x55_uim.provisioned);
		} else if (nas != NULL && q->waiting == SDX55_NAS_BIND_SUBSCRIPTION) {
			x55_say("munch-x55: NAS bind subscription %u timed out\n", (unsigned)(nas - x55_sim_nas) + 1);
		}
		x55_sim_after(q, nas, q->waiting, false);
	}
	return q->waiting == 0 && now >= q->next;
}

static bool
x55_sim_send(struct x55_sim_endpoint *q, uint16_t message, unsigned argument, uint64_t now)
{
	uint8_t request[64];
	size_t n;

	if (++q->txn == 0) ++q->txn;
	switch (message) {
	case SDX55_UIM_PROVISION: {
		unsigned slot = 0;
		const struct sdx55_uim_app *app = sdx55_uim_secondary_app(&x55_uim.cards, &slot);
		n = app && slot == argument ? sdx55_uim_activate_gw(q->txn, 2, slot, app, request, sizeof(request)) :
		    sdx55_uim_provision_request(q->txn, argument, &x55_uim.cards, request, sizeof(request));
		break;
	}
	case SDX55_DSD_BIND_SUBSCRIPTION:
		n = sdx55_dsd_bind_request(q->txn, argument, request, sizeof(request));
		break;
	case SDX55_NAS_BIND_SUBSCRIPTION:
		n = sdx55_cell_bind_request(message, q->txn, argument, request, sizeof(request));
		break;
	case SDX55_NAS_GET_SIGNAL_STRENGTH:
		n = x55_sim_strength_request(q->txn, request, sizeof(request));
		break;
	case SDX55_NAS_GET_PLMN_NAME:
		n = sdx55_cell_plmn_request(q->txn, argument, request, sizeof(request));
		break;
	case SDX55_NAS_REGISTER_AUTO: {
		const uint8_t automatic[] = {1, 1, 0, 1, 0x11, 1, 0, 0};
		n = sdx55_cell_empty_request(message, q->txn, request, sizeof(request));
		request[5] = sizeof(automatic);
		memcpy(request + n, automatic, sizeof(automatic));
		n += sizeof(automatic);
		break;
	}
	default:
		n = sdx55_cell_empty_request(message, q->txn, request, sizeof(request));
		break;
	}
	if (n == 0 || x55_qrtr_send(q->client, q->node, q->port, request, n) != 0) {
		q->next = now + NSEC_PER_SEC;
		return false;
	}
	q->waiting = message;
	q->expires = now + 3 * NSEC_PER_SEC;
	return true;
}

static void
x55_sim_open(void)
{
	uint32_t dsds = 0;

	x55_secondary_gw = 0;
	x55_dsd_probe = 1;
	/* munch_dsds=0  1: dual SIM, the one switch (as alioth's dualsim=1): CommCenter's DSDS shim and the second
	 * SIM's GW session; 2 adds CommCenter's label probes; default one SIM. */
	if (PE_parse_boot_argn("munch_dsds", &dsds, sizeof(dsds)) && (dsds == 1 || dsds == 2)) {
		x55_secondary_gw = 1;
	}
	x55_one_sim = dsds != 1 && dsds != 2;
	/* munch_modem_secondary_gw=0  The second SIM's GW session alone (munch_dsds=1 sets it); 0 with munch_dsds=1 leaves it off. */
	PE_parse_boot_argn("munch_modem_secondary_gw", &x55_secondary_gw, sizeof(x55_secondary_gw));
	/* munch_modem_dsd_probe=0  Skip DSD client bind and status probes for the two GW subscriptions. */
	PE_parse_boot_argn("munch_modem_dsd_probe", &x55_dsd_probe, sizeof(x55_dsd_probe));
	x55_sim_endpoint_open(&x55_uim.endpoint, 11);
	for (unsigned i = 0; i < X55_SIM_LINES; i++) {
		x55_sim_nas[i].state.registration = UINT8_MAX;
		x55_sim_endpoint_open(&x55_sim_nas[i].endpoint, 3);
		if (x55_dsd_probe == 1) x55_sim_endpoint_open(&x55_sim_dsd[i].endpoint, SDX55_DSD_SERVICE);
	}
	x55_sim_publish(true);
}

static void
x55_sim_tick(uint64_t now)
{
	struct x55_sim_endpoint *uim = &x55_uim.endpoint;
	if (x55_uim.sampled && now >= x55_uim.sampled_at &&
	    now - x55_uim.sampled_at >= 15 * NSEC_PER_SEC) {
		bzero(&x55_uim.cards, sizeof(x55_uim.cards));
		x55_uim.sampled = false;
		x55_say("munch-x55: UIM card status expired\n");
	}
	if (x55_sim_due(uim, NULL, now)) {
		unsigned slot = 0, subscription = 0, attempt = 0;
		if (!(hakios_munch_alt_modem() && dms_target < 0) && dms_mode == 0 && x55_uim.sampled) {
			if (!(x55_uim.provision_attempted & 1u)) {
				slot = sdx55_uim_provision_slot(&x55_uim.cards);
				subscription = slot;
				attempt = 1;
			}
			if (!slot && x55_secondary_gw == 1 && !(x55_uim.provision_attempted & 2u) &&
			    sdx55_uim_secondary_app(&x55_uim.cards, &slot)) {
				subscription = 2;
				attempt = 2;
			}
		}
		if (slot) {
			if (x55_sim_send(uim, SDX55_UIM_PROVISION, slot, now)) {
				x55_uim.provisioned = slot;
				x55_uim.provision_subscription = subscription;
				x55_uim.provision_attempted |= attempt;
			}
		} else {
			(void)x55_sim_send(uim, SDX55_UIM_GET_CARD_STATUS, 0, now);
		}
	}
	for (unsigned i = 0; dms_mode == 0 && i < X55_SIM_LINES; i++) {
		struct x55_sim_nas *nas = &x55_sim_nas[i];
		struct x55_sim_dsd *dsd = &x55_sim_dsd[i];
		struct x55_sim_endpoint *dsd_endpoint = &dsd->endpoint;
		if (dsd_endpoint->waiting && now >= dsd_endpoint->expires) {
			x55_sim_dsd_finish(dsd, "timed out", ETIMEDOUT);
		}
		if (dsd->query && !dsd_endpoint->waiting && now >= dsd_endpoint->next &&
		    x55_uim.sampled && x55_uim.cards.gw[i].slot < X55_SIM_LINES &&
		    x55_uim.cards.gw[1 - i].slot < X55_SIM_LINES &&
		    x55_uim.cards.gw[i].slot != x55_uim.cards.gw[1 - i].slot) {
			(void)x55_sim_send(dsd_endpoint, dsd->query, i + 1, now);
		}
		if (!x55_sim_due(&nas->endpoint, nas, now)) continue;
		unsigned message = nas->state.nas_bound ? nas->query : SDX55_NAS_BIND_SUBSCRIPTION;
		unsigned argument = i + 1;
		if (message == SDX55_NAS_GET_PLMN_NAME) {
			const struct sdx55_gw_app *app = &x55_uim.cards.gw[i];
			if (!nas->auto_registration && x55_uim.sampled && x55_uim.cards.present_cards == 1 &&
			    app->slot < X55_SIM_LINES &&
			    x55_uim.provisioned == app->slot + 1u && x55_sim_slot_state(&x55_uim.cards, app->slot) == X55_SIM_READY &&
			    nas->state.registration != 1 && !nas->nr_full && !nas->lte_full) {
				nas->auto_registration = x55_sim_send(&nas->endpoint, SDX55_NAS_REGISTER_AUTO, 0, now);
				continue;
			}
			bool nr = nas->nr_full && (nas->nr_domain == 2 || nas->nr_domain == 3);
			bool lte = nas->lte_full && nas->lte_domain >= 1 && nas->lte_domain <= 3;
			uint8_t radio = x55_sim_nas_radio(nas, nr, lte);
			const char *plmn = x55_sim_network(nas, radio);
			if (!plmn[0] || (strcmp(plmn, nas->serving_plmn) == 0 && nas->serving_name[0]) ||
			    (strcmp(plmn, nas->named_plmn) == 0 && nas->plmn_name[0])) {
				x55_sim_after(&nas->endpoint, nas, message, true);
				continue;
			}
			unsigned mcc = (plmn[0] - '0') * 100 + (plmn[1] - '0') * 10 + (plmn[2] - '0');
			unsigned mnc = (plmn[3] - '0') * 10 + (plmn[4] - '0');
			if (plmn[5]) mnc = mnc * 10 + (plmn[5] - '0');
			argument = mcc | (mnc << 10) | ((plmn[5] != 0) << 20);
			/* run123: line 2 on 510-10 was named after SIM 1's operator. The
			 * EONS lookup reads SIM 1's PNN/OPL whatever the subscription, so the
			 * secondary line takes the modem's static PLMN table. */
			if (i > 0) argument |= 1u << 21;
			strlcpy(nas->named_plmn, plmn, sizeof(nas->named_plmn));
			nas->plmn_name[0] = 0;
		}
		if (!x55_sim_send(&nas->endpoint, (uint16_t)message, argument, now) &&
		    message == SDX55_NAS_GET_SIGNAL_STRENGTH) {
			nas->rssi = (struct x55_sim_rssi){0};
		}
	}
	x55_sim_publish(true);
}

/*
 * dekefake/hackios-op8pro befec8d / 37f3812 (APSL 2.0): WDA/WDS over QRTR, raw IPv4 or IPv6 over
 * QMAP/IP_HW0. Only the mission thread touches MHI. Network output queues a copy,
 * so closing the queue fences the BSD interface before the PCIe link goes down.
 */
/* UMI 4b09a24: the threaded loader return gives the worker a chance to
 * close its bearers before the fallback quiesce resets PCIe2. */
void hakios_munch_x55_stop(void);

void
hakios_munch_x55_stop(void)
{
	if (hakios_munch_alt_modem()) {
		hakios_munch_pcie2_stop();
		return;
	}
	if (!__atomic_load_n(&x55_cellular_running, __ATOMIC_ACQUIRE)) {
		return;
	}
	__atomic_store_n(&x55_stop_requested, true, __ATOMIC_RELEASE);
	for (unsigned i = 0; i < 400 && __atomic_load_n(&x55_cellular_running, __ATOMIC_ACQUIRE); i++) {
		delay_for_interval(20, NSEC_PER_MSEC);
	}
}

static bool x55_tearing_down;

static bool x55_mission_failed(void);

#define X55_DATA_MUX4 1
#define X55_DATA_MUX6 2
#define X55_TX_SLOTS 16
#define X55_IP_MAX 1500
static LCK_MTX_DECLARE(x55_tx_lock, &x55_lck_grp);
static struct {
	uint8_t packet[X55_TX_SLOTS][8 + X55_IP_MAX];
	uint16_t length[X55_TX_SLOTS];
	unsigned head, tail;
	uint32_t mtu;
	uint8_t mux, family;
	bool up;
} x55_tx;

/* The mission thread owns flow-control state and every MHI operation. */
static struct {
	uint8_t ack[8][20];
	unsigned head, count;
	bool paused, failed;
} x55_flow;
static unsigned x55_data_rx, x55_data_tx;
static bool x55_data_formatted;
static int x55_data_status, x55_data_requested;
static uint8_t x55_data_subscription;

/* The mission worker retires packets. A hold during a send drops the
 * remaining IPv4 packets at the next drain. */
static unsigned x55_pdp_holds;
static bool x55_pdp_discard;

void
munch_commcenter_hold_tx(bool hold)
{
	lck_mtx_lock(&x55_tx_lock);
	if (hold) {
		x55_pdp_holds++;
		x55_pdp_discard |= x55_tx.family == 4;
	} else if (x55_pdp_holds) {
		x55_pdp_holds--;
	}
	lck_mtx_unlock(&x55_tx_lock);
}

int
munch_commcenter_report_throughput(const struct munch_pdp_throughput *rates)
{
	struct if_bandwidths output = {
		.eff_bw = rates->output_effective, .max_bw = rates->output_max,
	};
	struct if_bandwidths input = {
		.eff_bw = rates->input_effective, .max_bw = rates->input_max,
	};
	lck_mtx_lock(&x55_tx_lock);
	bool up = x55_tx.up && x55_tx.family == 4;
	lck_mtx_unlock(&x55_tx_lock);
	ifnet_t interface = NULL;
	int error = up ? ifnet_find_by_name("en1", &interface) : ENETDOWN;
	if (!error) {
		error = ifnet_set_bandwidths(interface, &output, &input);
		ifnet_release(interface);
	}
	return error;
}

static int
x55_commcenter_online_sysctl(__unused struct sysctl_oid *oid, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	int online = __atomic_load_n(&x55_commcenter_online, __ATOMIC_ACQUIRE);
	return SYSCTL_OUT(req, &online, sizeof(online));
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_commcenter_online, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, x55_commcenter_online_sysctl, "I", "Native CommCenter services published");

static int
x55_commcenter_pdp_sysctl(__unused struct sysctl_oid *oid, __unused void *arg1,
    __unused int arg2, struct sysctl_req *req)
{
	struct munch_commcenter_pdp pdp = {0};

	lck_mtx_lock(&x55_tx_lock);
	if (x55_tx.up && __atomic_load_n(&x55_commcenter_online, __ATOMIC_ACQUIRE) &&
	    __atomic_load_n(&x55_data_status, __ATOMIC_ACQUIRE) == MUNCH_DATA_ON &&
	    __atomic_load_n(&x55_data_requested, __ATOMIC_ACQUIRE)) {
		pdp.subscription = x55_data_subscription;
		pdp.family = x55_tx.family;
	}
	lck_mtx_unlock(&x55_tx_lock);
	return SYSCTL_OUT(req, &pdp, sizeof(pdp));
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_commcenter_pdp, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, x55_commcenter_pdp_sysctl, "S,munch_commcenter_pdp", "Native CommCenter bearer state");


static void
x55_data_state(enum munch_data_state state)
{
	int previous = __atomic_exchange_n(&x55_data_status, state, __ATOMIC_ACQ_REL);

	if (previous != (int)state) {
		x55_say("munch-x55: data state %d, packets TX %u RX %u\n", state, x55_data_tx, x55_data_rx);
	}
}

static int
x55_data_request(__unused struct sysctl_oid *oid, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = __atomic_load_n(&x55_data_requested, __ATOMIC_ACQUIRE);
	int error = SYSCTL_OUT(req, &value, sizeof(value));

	if (error || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (kauth_cred_getuid(kauth_cred_get()) != 0) {
		const char *identity = cs_identity_get(req->p);

		if (identity == NULL || !csproc_get_platform_binary(req->p) ||
		    (strcmp(identity, "com.apple.Preferences") != 0 && strcmp(identity, "com.apple.springboard") != 0 &&
		    strcmp(identity, "com.apple.coretelephony") != 0)) {
			return EPERM;
		}
	}
	if (req->newlen != sizeof(value)) {
		return EINVAL;
	}
	error = SYSCTL_IN(req, &value, sizeof(value));
	if (error || (value != 0 && value != 1)) {
		return error ? error : EINVAL;
	}
	if (__atomic_load_n(&x55_data_status, __ATOMIC_ACQUIRE) == MUNCH_DATA_UNAVAILABLE) {
		return ENXIO;
	}
	__atomic_store_n(&x55_data_requested, value, __ATOMIC_RELEASE);
	return 0;
}

static int
x55_data_status_sysctl(__unused struct sysctl_oid *oid, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int state = __atomic_load_n(&x55_data_status, __ATOMIC_ACQUIRE);

	return SYSCTL_OUT(req, &state, sizeof(state));
}

/* 1 once the modem path has decided that the kernel runs the data bearer itself (munch_commcenter=0),
 * 0 for stock CommCenter's own bearer or before the decision. munch_commcenter_boot.c then stops
 * waiting for munch_commcenter_online, and munch_commcenter_state.m answers stock CommCenter's
 * Cellular Data switch from munch_data_request. */
static int x55_cc_mode = -1;
static int
x55_data_owner_sysctl(__unused struct sysctl_oid *oid, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int owner = __atomic_load_n(&x55_cc_mode, __ATOMIC_ACQUIRE) == 0;

	return SYSCTL_OUT(req, &owner, sizeof(owner));
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_data_request, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, x55_data_request, "I", "Request an X55 data bearer");
SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_data_status, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, x55_data_status_sysctl, "I", "X55 data bearer state");
SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_data_owner, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, x55_data_owner_sysctl, "I", "X55 data bearer run by the kernel");

static uint8_t
x55_packet_subscription(void)
{
	/* Use the registered SIM already chosen by the SIM/signal profile. */
	uint8_t line = x55_sim_status.selected;

	if (line == 0 || dms_mode != 0) {
		return 0;
	}
	const struct x55_sim_nas *nas = &x55_sim_nas[line - 1];
	const struct x55_sim_line *status = &x55_sim_status.line[line - 1];
	bool attached = status->registration == 1 && status->ps_attach == 1;
	bool nr = nas->nr_full && (nas->nr_domain == 2 || nas->nr_domain == 3);

	return attached || nr ? line : 0;
}

static size_t
x55_ip_length(const uint8_t *ip, size_t available, uint8_t family)
{
	if (available < (family == 6 ? 40u : 20u) || (ip[0] >> 4) != family) {
		return 0;
	}
	size_t size = family == 6 ? 40u + sdx55_qmap_be16(ip + 4) : sdx55_qmap_be16(ip + 2);

	return size <= available ? size : 0;
}

static bool
x55_data_transmit(uint8_t mux, const void *packet, size_t length)
{
	const uint8_t *ip = packet;
	bool queued = false;

	/* Strip Ethernet padding before adding QMAP padding. */
	if ((mux != X55_DATA_MUX4 && mux != X55_DATA_MUX6) || length > X55_IP_MAX) {
		return false;
	}
	size_t size = x55_ip_length(ip, length, mux == X55_DATA_MUX6 ? 6 : 4);
	lck_mtx_lock(&x55_tx_lock);
	if (x55_tx.up && mux == x55_tx.mux && size != 0 && size <= x55_tx.mtu &&
	    (mux != X55_DATA_MUX4 || (!x55_pdp_holds && !x55_pdp_discard)) &&
	    x55_tx.head - x55_tx.tail < X55_TX_SLOTS) {
		unsigned at = x55_tx.head % X55_TX_SLOTS;
		size_t bytes = sdx55_qmap_encode(mux, ip, size, x55_tx.packet[at], sizeof(x55_tx.packet[at]));

		if (bytes != 0) {
			x55_tx.length[at] = (uint16_t)bytes;
			x55_tx.head++;
			queued = true;
		}
	}
	lck_mtx_unlock(&x55_tx_lock);
	return queued;
}

static void
x55_data_drain(void)
{
	for (unsigned i = 0; i < 4; i++) {
		unsigned at;

		lck_mtx_lock(&x55_tx_lock);
		if (x55_pdp_discard) {
			if (x55_tx.family == 4) x55_tx.tail = x55_tx.head;
			x55_pdp_discard = false;
		}
		if (x55_flow.paused || x55_flow.count != 0 || x55_tx.head == x55_tx.tail ||
		    (x55_tx.family == 4 && x55_pdp_holds)) {
			lck_mtx_unlock(&x55_tx_lock);
			break;
		}
		at = x55_tx.tail % X55_TX_SLOTS;
		lck_mtx_unlock(&x55_tx_lock);
		if (x55_mission_failed()) {
			break;
		}
		/* Only this thread retires entries. The producer cannot reuse this slot during send. */
		if (mhi_send(&x55_mhi, 100, x55_tx.packet[at], x55_tx.length[at], true) != 0) {
			break;
		}
		lck_mtx_lock(&x55_tx_lock);
		x55_tx.tail++;
		x55_data_tx++;
		lck_mtx_unlock(&x55_tx_lock);
	}
}

static void
x55_data_input(const uint8_t *data, size_t length)
{
	while (length != 0) {
		struct sdx55_qmap_frame frame;
		size_t used = sdx55_qmap_next(x55_tx.mux, data, length, &frame);

		if (used == 0) {
			return;
		}
		if (frame.kind == SDX55_QMAP_FLOW_ENABLE || frame.kind == SDX55_QMAP_FLOW_DISABLE) {
			if (x55_flow.count == sizeof(x55_flow.ack) / sizeof(x55_flow.ack[0])) {
				x55_flow.failed = true;
				return;
			}
			unsigned at = (x55_flow.head + x55_flow.count++) % (sizeof(x55_flow.ack) / sizeof(x55_flow.ack[0]));
			memcpy(x55_flow.ack[at], frame.ack, sizeof(frame.ack));
			x55_flow.paused = frame.kind == SDX55_QMAP_FLOW_DISABLE;
		} else if (frame.kind == (x55_tx.family == 6 ? SDX55_QMAP_IPV6 : SDX55_QMAP_IPV4) &&
		    frame.ip_length <= x55_tx.mtu) {
			hakios_cell_receive(x55_tx.mux, frame.ip, frame.ip_length);
			x55_data_rx++;
		}
		length -= used;
		data += used;
	}
}

static void
x55_data_ack(void)
{
	for (unsigned i = 0; i < 4 && x55_flow.count != 0 && !x55_mission_failed(); i++) {
		uint8_t *ack = x55_flow.ack[x55_flow.head];

		if (mhi_send(&x55_mhi, 100, ack, sizeof(x55_flow.ack[0]), true) != 0) {
			break;
		}
		x55_flow.head = (x55_flow.head + 1) % (sizeof(x55_flow.ack) / sizeof(x55_flow.ack[0]));
		x55_flow.count--;
	}
}

/* what came on the mission's channels, to the router */
static bool
x55_pump(unsigned budget)
{
	bool saturated = false;

	if (x55_mhi.allocated) {
		x55_mhi.ops->lock(x55_mhi.context);
		saturated = service_all(&x55_mhi, budget == 0 ? 8 : budget);
		x55_mhi.ops->unlock(x55_mhi.context);
	}
	while (sahara_in.tail != sahara_in.head) {
		uint32_t at = sahara_in.tail % SAHARA_QUEUE;

		__asm__ volatile ("dmb ish" ::: "memory");
		if (sahara_in.channel[at] == 21 || sahara_in.channel[at] == 33) {
			qrtr_input(sahara_in.channel[at], sahara_in.data[at], sahara_in.length[at]);
			bzero(sahara_in.data[at], sahara_in.length[at]);
		} else if (sahara_in.channel[at] == 11) {
			efs_packet(sahara_in.data[at], sahara_in.length[at]);
			bzero(sahara_in.data[at], sahara_in.length[at]);
		} else if (sahara_in.channel[at] == 101 && x55_tx.up) {
			x55_data_input(sahara_in.data[at], sahara_in.length[at]);
			bzero(sahara_in.data[at], sahara_in.length[at]);
		}
		sahara_in.tail++;
	}
	qrtr_fresh();
	return saturated;
}

/* dekefake/hackios-op8pro 37f3812 (APSL 2.0): satellite messages pair
 * the modem's MHI contexts with the rings owned by Munch's audio DSP.
 */
#define SAT_EVENT_RING 4u
#define SAT_SLOTS 8u
#define SAT_TRES 16u
#define SAT_COMMAND 0xcu
#define SAT_EVENT 0xeu

struct sat_header {
	uint16_t major, minor, id, seq, reply_seq, payload;
	uint32_t device;
	uint8_t reserved[8];
} __attribute__((packed));

struct sat_tre {
	uint64_t pointer;
	uint32_t word[2];
} __attribute__((packed));

struct sat_message {
	struct sat_header header;
	struct sat_tre tre[SAT_TRES];
} __attribute__((packed));

extern uint64_t hakios_munch_modem_bar_physical(void);
extern bool hakios_munch_modem_map_satellite(uint64_t, uint64_t, uint64_t *);
extern bool hakios_adsp_sat_ready(void) __attribute__((weak));
extern int hakios_adsp_sat_send(const void *, uint32_t) __attribute__((weak));
extern bool hakios_adsp_sat_range(uint64_t, uint64_t) __attribute__((weak));

static LCK_MTX_DECLARE(sat_lock, &x55_lck_grp);
static bool sat_accepting;
static unsigned sat_head, sat_tail;
static struct sat_message sat_input[SAT_SLOTS];
static uint16_t sat_seq;
static bool sat_hello, sat_alt;
static uint8_t sat_contexts;
static struct {
	uint64_t physical, iova, bytes;
} sat_maps[16];
static unsigned sat_map_count;

void hakios_munch_sat_input(const void *, uint32_t);

void
hakios_munch_sat_input(const void *data, uint32_t bytes)
{
	struct sat_header header;

	if (bytes < sizeof(header) || bytes > sizeof(struct sat_message)) {
		return;
	}
	memcpy(&header, data, sizeof(header));
	if (header.major != 1 || header.id != SAT_COMMAND || header.payload != bytes - sizeof(header) ||
	    header.payload == 0 || (header.payload % sizeof(struct sat_tre)) != 0) {
		return;
	}
	lck_mtx_lock(&sat_lock);
	if (sat_accepting && sat_head - sat_tail < SAT_SLOTS) {
		memcpy(&sat_input[sat_head++ % SAT_SLOTS], data, bytes);
	}
	lck_mtx_unlock(&sat_lock);
}

static int
sat_send(struct sat_message *message, uint16_t id, uint16_t reply_seq, unsigned count)
{
	if (++sat_seq == UINT16_MAX) {
		sat_seq = 0;
	}
	message->header = (struct sat_header) {
		.major = 1, .id = id, .seq = sat_seq, .reply_seq = reply_seq,
		.payload = count * sizeof(struct sat_tre),
		.device = (0x0306u << 16) | (2u << 12) | (1u << 4),
	};
	return hakios_adsp_sat_send(message, sizeof(message->header) + message->header.payload);
}

static uint64_t
sat_map(uint64_t physical, uint64_t bytes)
{
	uint64_t page = physical & ~4095ull, iova;
	uint64_t span = (bytes + (physical - page) + 4095) & ~4095ull;

	if (bytes == 0 || bytes > 1024 * 1024 || !hakios_adsp_sat_range(page, span)) {
		return 0;
	}
	for (unsigned i = 0; i < sat_map_count; i++) {
		if (page == sat_maps[i].physical && span <= sat_maps[i].bytes) {
			return sat_maps[i].iova + physical - page;
		}
	}
	if (sat_map_count == sizeof(sat_maps) / sizeof(sat_maps[0]) ||
	    !(sat_alt ? (iova = munch_call_alt_map(page, span)) != 0 :
	    hakios_munch_modem_map_satellite(page, span, &iova))) {
		return 0;
	}
	sat_maps[sat_map_count++] = (typeof(sat_maps[0])) { .physical = page, .iova = iova, .bytes = span };
	return iova + physical - page;
}

static bool
sat_has_mapping(uint64_t address, uint64_t bytes)
{
	for (unsigned i = 0; i < sat_map_count; i++) {
		if (address >= sat_maps[i].iova && address - sat_maps[i].iova < sat_maps[i].bytes &&
		    bytes != 0 && bytes <= sat_maps[i].bytes - (address - sat_maps[i].iova)) {
			return true;
		}
	}
	return false;
}

static void
sat_command(struct sat_tre *tre)
{
	uint32_t type = (tre->word[1] >> 16) & 0xff, number = tre->word[1] >> 24;
	uint64_t pointer = tre->pointer, answer = 0;
	uint32_t bytes = tre->word[0];
	bool event = (tre->word[1] & 1) != 0, ok = false;
	uint8_t channel = number == 50 ? 1 : number == 51 ? 2 : number == 70 ? 4 : number == 71 ? 8 : 0;

	switch (type) {
	case 0x65:
		answer = sat_map(pointer, bytes);
		ok = answer != 0;
		break;
	case 0x64:
		if ((event ? number == SAT_EVENT_RING : channel != 0) && sat_has_mapping(pointer, bytes)) {
			ok = (sat_alt ? munch_call_alt_context(event, number, pointer, bytes) :
			    hk_mhi_sat_context(&x55_mhi, event, number, pointer, bytes)) == 0;
			if (ok) {
				sat_contexts |= event ? 0x10 : channel;
			}
		}
		break;
	case 0x12:
	case 0x10:
		if (!event && channel != 0 && (sat_contexts & channel) && (sat_contexts & 0x10)) {
			ok = (sat_alt ? munch_call_alt_command(number, type == 0x12) :
			    hk_mhi_sat_command(&x55_mhi, number, type == 0x12)) == 0;
		}
		break;
	}
	if (!ok) {
		x55_say("munch-x55: voice satellite command %#x rejected\n", type);
	}
	tre->pointer = answer;
	tre->word[0] = (ok ? 1u : 0x11u) << 24;
	tre->word[1] = 0x21u << 16;
}

static bool
sat_poll(void)
{
	bool link = hakios_adsp_sat_ready != NULL && hakios_adsp_sat_send != NULL &&
	    hakios_adsp_sat_range != NULL && hakios_adsp_sat_ready();

	if (!link) {
		return false;
	}
	if (!sat_hello) {
		struct sat_message hello = {0};

		lck_mtx_lock(&sat_lock);
		sat_accepting = true;
		lck_mtx_unlock(&sat_lock);
		hello.tre[0] = (struct sat_tre){ hakios_munch_modem_bar_physical(), { SAT_EVENT_RING << 16 | 1u, 0x6eu << 16 } };
		hello.tre[1] = (struct sat_tre){ 0, { HK_MHI_STATE_M0 << 24, 0x20u << 16 } };
		hello.tre[2] = (struct sat_tre){ 0, { HK_MHI_EE_AMSS << 24, 0x40u << 16 } };
		sat_hello = sat_send(&hello, SAT_EVENT, UINT16_MAX, 3) == 0;
		if (sat_hello) {
			x55_say("munch-x55: voice satellite active\n");
		}
	}
	for (unsigned n = 0; sat_hello && n < SAT_SLOTS; n++) {
		struct sat_message message;

		lck_mtx_lock(&sat_lock);
		if (sat_head == sat_tail) {
			lck_mtx_unlock(&sat_lock);
			break;
		}
		message = sat_input[sat_tail++ % SAT_SLOTS];
		lck_mtx_unlock(&sat_lock);
		unsigned count = message.header.payload / sizeof(struct sat_tre);
		for (unsigned i = 0; i < count; i++) {
			sat_command(&message.tre[i]);
		}
		if (sat_send(&message, SAT_EVENT, message.header.seq, count) != 0) {
			return false;
		}
	}
	return sat_hello;
}

bool
munch_call_sat_poll(bool alternative)
{
	if (!munch_call_sat_enabled()) return false;
	sat_alt = alternative;
	return sat_poll();
}

void
munch_call_sat_reset(void)
{
	lck_mtx_lock(&sat_lock);
	sat_accepting = false;
	sat_head = sat_tail = 0;
	lck_mtx_unlock(&sat_lock);
	if (sat_hello) {
		struct sat_message gone = {0};

		gone.tre[0].word[1] = 0xffu << 16;
		(void)sat_send(&gone, SAT_COMMAND, UINT16_MAX, 1);
	}
	sat_hello = false;
	sat_map_count = sat_contexts = 0;
}

/* dekefake/hackios-op8pro 37f3812 and JopangJovan/hackios-xnu-kernel-umi
 * 127bf44 (APSL 2.0): satellite mailbox, passive MVM/CVS, CVP calibration
 * and the CVS downlink tap. Munch's AFE workers own its physical ports.
 */
#define VOICE_MVM 9u
#define VOICE_CVS 10u
#define VOICE_CVP 11u

extern bool hakios_adsp_apr(uint8_t, uint16_t, uint32_t, uint32_t, const void *, uint32_t,
    uint32_t, struct hakios_apr_answer *) __attribute__((weak));
extern bool hakios_audio_voice_mailbox(uintptr_t *, uint64_t *) __attribute__((weak));
extern void hakios_audio_voice_mailbox_put(void) __attribute__((weak));
extern bool hakios_sound_voice_format(uint32_t *, uint16_t *) __attribute__((weak));
extern bool hakios_sound_voice_hold(bool) __attribute__((weak));
extern bool hakios_mic_voice_hold(bool) __attribute__((weak));

extern bool hakios_adsp_apr_ports(uint8_t, uint16_t, uint16_t, uint32_t, uint32_t,
    const void *, uint32_t, uint32_t, struct hakios_apr_answer *) __attribute__((weak));
extern void hakios_adsp_apr_events_voice(hakios_apr_events_t) __attribute__((weak));
extern bool hakios_audio_voice_work_memory(uintptr_t *, uint64_t *) __attribute__((weak));
extern uint32_t hakios_audio_voice_play(const int16_t *, uint32_t) __attribute__((weak));
extern void hakios_audio_voice_flush(void) __attribute__((weak));

static struct {
	uint64_t adsp, modem;
	uint32_t bytes;
} __attribute__((packed)) voice_mailbox_config;
static uintptr_t voice_mailbox_memory;

static struct {
	bool running, stop, ready, wanted, mute;
	uint8_t subscription;
} voice_dsp;
static uint16_t voice_source;

static uint32_t
mca_arg(const char *name, uint32_t fallback)
{
	PE_parse_boot_argn(name, &fallback, sizeof(fallback));
	return fallback;
}

static bool
mca_ram_only(void)
{
	char root[32];
	return !mca_arg("var_store", 0) && !PE_parse_boot_arg_str("root_apfs", root, sizeof(root)) &&
	    !PE_parse_boot_arg_str("var_hfs", root, sizeof(root));
}

unsigned
munch_call_stage(void)
{
	/*
	 * voice_audio=0  X55 call audio stages: 1 mailbox, 2 passive MVM/CVS, 3 two-way audio.
	 */
	static unsigned cached;
	unsigned value = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
	if (value) return value - 1;
	uint32_t stage = 0;
	PE_parse_boot_argn("voice_audio", &stage, sizeof(stage));
	if (stage > 3 || (stage && !mca_ram_only())) stage = 0;
	__atomic_store_n(&cached, stage + 1, __ATOMIC_RELEASE);
	return stage;
}

bool
munch_call_sat_enabled(void)
{
	/*
	 * voice_sat=0  Enable the ADSP mhi_sat link and the X55 offload event ring.
	 */
	uint32_t enabled = 0;
	PE_parse_boot_argn("voice_sat", &enabled, sizeof(enabled));
	return enabled == 1 && mca_ram_only();
}

static bool
mca_route_enabled(void)
{
	/*
	 * voice_route_ios=0  Enable the receiver HAL route and InCallService Speaker toggle.
	 */
	uint32_t enabled = 0;
	PE_parse_boot_argn("voice_route_ios", &enabled, sizeof(enabled));
	return munch_call_stage() == 3 && enabled == 1;
}

struct mca_options { unsigned route, volume, below, vsid, cvp; };
static struct mca_options
mca_options_read(void)
{
	/*
	 * voice_route=0  Initial output for voice_audio=3: receiver (0) or speaker (1).
	 */
	unsigned route_arg = 0;
	PE_parse_boot_argn("voice_route", &route_arg, sizeof(route_arg));
	/*
	 * voice_volume=70  Call downlink volume from 0 through 100.
	 */
	unsigned volume = 70;
	PE_parse_boot_argn("voice_volume", &volume, sizeof(volume));
	volume = MIN(volume, 100);
	/*
	 * voice_below=240  Minimum call attenuation in eighths of a dB (96 through 768).
	 */
	unsigned below = 240;
	PE_parse_boot_argn("voice_below", &below, sizeof(below));
	below = MAX(96, MIN(768, below)) + (100 - volume) * 4;
	/*
	 * voice_vsid=0  Override the passive session ID. Zero follows the active line.
	 */
	uint32_t vsid = 0;
	PE_parse_boot_argn("voice_vsid", &vsid, sizeof(vsid));
	/*
	 * voice_cvp=2  CVP media-format API. Stage 3 requires the stereo mixer in API 2.
	 */
	uint32_t api = 2;
	PE_parse_boot_argn("voice_cvp", &api, sizeof(api));

	return (struct mca_options){ .route = route_arg, .volume = volume, .below = below, .vsid = vsid, .cvp = api };
}

#include "munch_call_control.inc"

static bool
voice_command(uint8_t service, uint16_t source, uint16_t port, uint32_t opcode, const void *data, uint32_t len, uint16_t *handle)
{
	struct hakios_apr_answer answer = {0};
	bool ok = hakios_adsp_apr_ports(service, source, port, 0, opcode, data, len, 600, &answer) &&
	    answer.opcode == 0x000110e8 && answer.length >= 8 && answer.words[0] == opcode && answer.words[1] == 0;

	if (ok && handle != NULL) {
		*handle = answer.port;
		ok = answer.port != 0;
	}
	if (!ok) {
		x55_say("munch-x55: voice APR service %u opcode %#x status %#x\n", service, opcode, answer.words[1]);
	}
	return ok;
}

static bool
voice_apr(uint8_t service, uint16_t port, uint32_t opcode, const void *data, uint32_t len, uint16_t *handle)
{
	return voice_command(service, voice_source, port, opcode, data, len, handle);
}

#include <sys/hakios.munch_sdx55_voice_pcm.h>
#include <sys/hakios.munch_sdx55_voice_cal.h>

static bool
voice_channel_info(uint16_t cvp, uint32_t parameter, uint32_t format, uint8_t channel)
{
	const struct {
		uint32_t address[2], mapping, payload_size, module, parameter;
		uint16_t bytes, reserved;
		uint32_t channels, format;
		uint8_t map[32];
	} command = { .payload_size = 52, .module = 0x1316e, .parameter = parameter,
		.bytes = 40, .channels = 1, .format = format, .map = { channel } };

	return voice_apr(VOICE_CVP, cvp, 0x1133d, &command, sizeof(command), NULL);
}

static bool
voice_media(uint16_t cvp, uint32_t parameter, uint32_t port, uint32_t rate, uint16_t format, uint8_t channel)
{
	const struct {
		uint32_t mapping;
		uint64_t address;
		uint32_t payload_size, module;
		uint16_t instance, reserved;
		uint32_t parameter, bytes, port;
		uint16_t channels, format;
		uint32_t rate;
		uint8_t map[32];
	} __attribute__((packed)) command = {
		.payload_size = 60, .module = 0x1316e, .parameter = parameter, .bytes = 44,
		.port = port, .channels = 1, .format = format, .rate = rate, .map = { channel }
	};

	return voice_apr(VOICE_CVP, cvp, 0x13245, &command, sizeof(command), NULL);
}

static bool
voice_mute(uint16_t cvs, bool mute)
{
	const uint16_t command[] = { 0, mute, 20 };

	return voice_apr(VOICE_CVS, cvs, 0x0001138b, command, sizeof(command), NULL);
}

static bool
voice_path_start(uint16_t *mvm, uint16_t *cvs, uint16_t *cvp, bool muted)
{
	static const char sessions[][20] = { "11C05000", "11DC5000" };
	uint8_t subscription = __atomic_load_n(&voice_dsp.subscription, __ATOMIC_ACQUIRE);
	const uint8_t dual = 1;
	voice_source = subscription == 2 ? 7 : 6;
	const char *session = sessions[subscription == 2];
	struct {
		uint16_t direction, tx_port;
		uint32_t tx_topology;
		uint16_t rx_port;
		uint32_t rx_topology, profile, mode;
		uint16_t ec_port;
		char name[20];
	} __attribute__((packed)) create = {
		.direction = 2, .tx_port = 0xb037, .tx_topology = 0x00010f70, .rx_port = 0x1004, .rx_topology = 0x00010f77,
		.profile = 0x0001135e, .mode = 0x00010f7c, .ec_port = 0xffff,
	};
	uint32_t rate;
	uint16_t format;

	if (!hakios_sound_voice_format(&rate, &format)) {
		return false;
	}
	for (unsigned wait = 0; !hakios_mic_voice_hold(true); wait++) {
		if (wait >= 200 || __atomic_load_n(&voice_dsp.stop, __ATOMIC_ACQUIRE) ||
		    !__atomic_load_n(&voice_dsp.wanted, __ATOMIC_ACQUIRE)) {
			return false;
		}
		delay_for_interval(20, NSEC_PER_MSEC);
	}
	struct hakios_apr_answer version = {0};
	bool modern = hakios_adsp_apr_ports(VOICE_MVM, voice_source, 0, 0, 0x11378, NULL, 0, 400, &version) &&
	    version.opcode == 0x11379 && version.length >= 3 &&
	    ((const uint8_t *)version.words)[0] == '2' && ((const uint8_t *)version.words)[1] == '.' &&
	    ((const uint8_t *)version.words)[2] >= '2' && ((const uint8_t *)version.words)[2] <= '9';
	bool media = modern && ((const uint8_t *)version.words)[2] >= '3';
	if (*cvs != 0 || !voice_apr(VOICE_MVM, 0, 0x110ff, session, sizeof(sessions[0]), mvm) ||
	    !voice_apr(VOICE_CVS, 0, 0x11140, session, sizeof(sessions[0]), cvs) ||
	    !voice_apr(VOICE_MVM, *mvm, 0x11327, &dual, sizeof(dual), NULL) ||
	    !voice_apr(VOICE_CVP, 0, modern ? 0x13169 : 0x112bf, &create, sizeof(create), cvp)) {
		return false;
	}
	if (modern) {
		const uint16_t channels[] = { 1, 1 };
		bool detailed = media && voice_channel_info(*cvp, 0x1328f, format, 3) &&
		    voice_channel_info(*cvp, 0x1328e, 2, 3) && voice_channel_info(*cvp, 0x13290, format, 3);

		if ((!detailed && !voice_apr(VOICE_CVP, *cvp, 0x13199, channels, sizeof(channels), NULL)) ||
		    (media && (!voice_media(*cvp, 0x13254, 0x1004, rate, format, 3) ||
		    !voice_media(*cvp, 0x13253, 0xb037, 48000, 2, 3))) ||
		    !voice_apr(VOICE_CVP, *cvp, 0x13198, NULL, 0, NULL) ||
		    !voice_cal_start(*mvm, *cvs, *cvp)) {
			return false;
		}
	}
	if (!voice_apr(VOICE_CVP, *cvp, 0x100c6, NULL, 0, NULL) ||
	    !voice_apr(VOICE_MVM, *mvm, 0x1123e, cvp, sizeof(*cvp), NULL) ||
	    !voice_mute(*cvs, muted) || !__atomic_load_n(&voice_dsp.wanted, __ATOMIC_ACQUIRE) ||
	    !voice_apr(VOICE_MVM, *mvm, 0x11190, NULL, 0, NULL)) {
		return false;
	}
	for (unsigned wait = 0; !hakios_sound_voice_hold(true); wait++) {
		if (wait >= 100 || __atomic_load_n(&voice_dsp.stop, __ATOMIC_ACQUIRE) ||
		    !__atomic_load_n(&voice_dsp.wanted, __ATOMIC_ACQUIRE)) {
			return false;
		}
		delay_for_interval(20, NSEC_PER_MSEC);
	}
	return true;
}

static void
voice_path_stop(uint16_t *mvm, uint16_t *cvs, uint16_t *cvp)
{
	if (*mvm != 0) {
		(void)voice_apr(VOICE_MVM, *mvm, 0x00011192, NULL, 0, NULL);
		if (*cvp != 0) {
			(void)voice_apr(VOICE_MVM, *mvm, 0x0001123f, cvp, sizeof(*cvp), NULL);
		}
	}
	voice_cal_stop(*mvm, *cvs, *cvp);
	if (*cvp != 0) {
		(void)voice_apr(VOICE_CVP, *cvp, 0x000110e1, NULL, 0, NULL);
		(void)voice_apr(VOICE_CVP, *cvp, 0x0001003c, NULL, 0, NULL);
	}
	if (*cvs != 0 && voice_apr(VOICE_CVS, *cvs, 0x0001003c, NULL, 0, NULL)) {
		*cvs = 0;
	}
	if (*mvm != 0) {
		(void)voice_apr(VOICE_MVM, *mvm, 0x0001003c, NULL, 0, NULL);
	}
	*mvm = *cvp = 0;
	(void)hakios_sound_voice_hold(false);
	(void)hakios_mic_voice_hold(false);
}

static void
voice_thread(__unused void *arg, __unused wait_result_t result)
{
	uint16_t mvm = 0, cvs = 0, cvp = 0;
	bool attempted = false, active = false, pcm_active = false, muted = true;
	struct sdx55_voice_pcm pcm = {0};

	bool mailbox_ready = voice_command(VOICE_MVM, 0x103, 0, 0x1333b, &voice_mailbox_config,
	    sizeof(voice_mailbox_config), NULL);
	x55_say("munch-x55: voice mailbox APR status %d\n", mailbox_ready ? 0 : EIO);
	if (mailbox_ready) {
		__atomic_store_n(&voice_dsp.ready, true, __ATOMIC_RELEASE);
		while (!__atomic_load_n(&voice_dsp.stop, __ATOMIC_ACQUIRE)) {
			bool wanted = __atomic_load_n(&voice_dsp.wanted, __ATOMIC_ACQUIRE);
			bool mute = __atomic_load_n(&voice_dsp.mute, __ATOMIC_ACQUIRE);

			if (wanted && !attempted) {
				attempted = true;
				muted = mute;
				active = voice_path_start(&mvm, &cvs, &cvp, muted);
				x55_say("munch-x55: voice audio setup status %d\n", active ? 0 : EIO);
				if (!active) {
					voice_path_stop(&mvm, &cvs, &cvp);
				} else {
					const uint16_t mute_rx[] = { 1, 1, 20 };
					pcm.cvs = cvs;
					hakios_adsp_apr_events_voice(sdx55_voice_pcm_event);
					pcm_active = sdx55_voice_pcm_setup(&pcm) &&
					    voice_apr(VOICE_CVP, cvp, 0x1138b, mute_rx, sizeof(mute_rx), NULL);
					x55_say("munch-x55: voice downlink path %s\n", pcm_active ? "CVS PCM" : "direct CVP");
					if (!pcm_active) sdx55_voice_pcm_close(&pcm);
				}
			} else if (active && wanted && muted != mute && voice_mute(cvs, mute)) {
				muted = mute;
			} else if (!wanted && attempted) {
				attempted = false;
				if (pcm_active) sdx55_voice_pcm_close(&pcm);
				pcm_active = false;
				pcm = (struct sdx55_voice_pcm){0};
				if (active || cvs != 0) {
					voice_path_stop(&mvm, &cvs, &cvp);
					active = false;
				}
			}
			if (pcm_active && !sdx55_voice_pcm_step(&pcm)) {
				const uint16_t unmute_rx[] = { 1, 0, 20 };
				sdx55_voice_pcm_close(&pcm);
				pcm_active = false;
				(void)voice_apr(VOICE_CVP, cvp, 0x1138b, unmute_rx, sizeof(unmute_rx), NULL);
				x55_say("munch-x55: voice PCM stopped, restoring direct CVP\n");
			}
			delay_for_interval(pcm_active ? 5 : 20, NSEC_PER_MSEC);
		}
	}
	if (pcm_active) sdx55_voice_pcm_close(&pcm);
	if (active || cvs != 0) {
		voice_path_stop(&mvm, &cvs, &cvp);
	}
	hakios_audio_voice_mailbox_put();
	__atomic_store_n(&voice_dsp.ready, false, __ATOMIC_RELEASE);
	__atomic_store_n(&voice_dsp.running, false, __ATOMIC_RELEASE);
	thread_terminate(current_thread());
}

static bool
voice_start_dsp(void)
{
	uintptr_t memory;
	uint64_t adsp, modem;
	thread_t thread;

	if (hakios_adsp_apr == NULL || hakios_adsp_apr_ports == NULL || hakios_adsp_apr_events_voice == NULL ||
	    hakios_audio_voice_work_memory == NULL || hakios_audio_voice_play == NULL || hakios_audio_voice_flush == NULL ||
	    hakios_audio_voice_mailbox == NULL || hakios_audio_voice_mailbox_put == NULL ||
	    hakios_sound_voice_format == NULL || hakios_sound_voice_hold == NULL || hakios_mic_voice_hold == NULL ||
	    !hakios_audio_voice_mailbox(&memory, &adsp)) {
		return false;
	}
	modem = voice_mailbox_config.modem;
	if (voice_mailbox_memory != memory || modem == 0) {
		if (!hakios_munch_modem_map(memory, HAKIOS_VOICE_MAILBOX_BYTES, HAKIOS_VOICE_MAILBOX_BYTES, &modem)) {
			hakios_audio_voice_mailbox_put();
			return false;
		}
		voice_mailbox_memory = memory;
	}
	for (uintptr_t line = memory; line < memory + HAKIOS_VOICE_MAILBOX_BYTES; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	voice_mailbox_config.adsp = adsp;
	voice_mailbox_config.modem = modem;
	voice_mailbox_config.bytes = HAKIOS_VOICE_MAILBOX_BYTES;
	bzero(&voice_dsp, sizeof(voice_dsp));
	voice_dsp.running = true;
	if (kernel_thread_start(voice_thread, NULL, &thread) != KERN_SUCCESS) {
		voice_dsp.running = false;
		hakios_audio_voice_mailbox_put();
		return false;
	}
	thread_deallocate(thread);
	return true;
}

/* A private, mission-thread-only QMI client. Responses must match the endpoint,
 * transaction and message, and all TLVs must fit before any state is published.
 */
static struct {
	struct hakios_qrtr_port *client;
	uint32_t node, port;
	uint16_t id, message;
	uint8_t tlv[256];
	size_t length;
	int result;
	bool done;
	bool voice_details, ims_client;
} x55_rpc;

/* dekefake/hackios-op8pro befec8d (APSL 2.0): 3GPP WMS event reports, raw read,
 * raw send and transport acknowledgement. PDUs only cross the imagent boundary.
 * JopangJovan/hackios-xnu-kernel-umi (APSL 2.0): bind WMS, lease primary
 * reception to the live consumer, and restore the original message routes.
 */
#define WMS_SERVICE 5
#define WMS_EVENT 0x01
#define WMS_RAW_SEND 0x20
#define WMS_RAW_READ 0x22
#define WMS_SET_ROUTES 0x32
#define WMS_GET_ROUTES 0x33
#define WMS_ACK 0x37
#define WMS_PRIMARY 0x45
#define WMS_TRANSPORT 0x4a
#define WMS_BIND 0x4c
#define WMS_SLOTS 8
#define WMS_ROUTE_MAX 12

struct x55_sms_entry {
	struct hakios_sms_delivery delivery;
	uint8_t transaction[4];
	bool acknowledge, ims;
	uint8_t result;
};

static LCK_MTX_DECLARE(x55_sms_lock, &x55_lck_grp);
static struct {
	struct x55_sms_entry rx[WMS_SLOTS];
	struct hakios_sms_pdu tx;
	unsigned head, tail, cookie;
	int result;
	uint64_t consumer_until;
	uint8_t subscription;
	bool enabled, ready, waiter, sending;
} x55_sms;

/* Written by the mission thread, including the receive callback it pumps. */
static struct {
	uint32_t node, port;
	uint8_t stored[WMS_SLOTS][5];
	unsigned stored_head, stored_tail;
	uint64_t retry_at;
	uint8_t subscription;
	uint8_t saved_routes[9 + 4 * WMS_ROUTE_MAX];
	uint16_t saved_length, send_id, send_bytes;
	uint64_t send_until;
	bool reporting, primary, changed_routes;
} x55_wms;

static bool
x55_sms_allowed(void)
{
	char name[32];

	proc_selfname(name, sizeof(name));
	return strcmp(name, "imagent") == 0 && IOCurrentTaskHasEntitlement("com.apple.CommCenter.Messages-send");
}

/* The native imagent bridge follows JopangJovan/hackios-xnu-kernel-umi.
 * Expose only readiness to the same entitled consumer as the PDU methods. */
static int
x55_sms_ready_sysctl(__unused struct sysctl_oid *oid, __unused void *arg1, __unused int arg2,
    struct sysctl_req *req)
{
	if (!x55_sms_allowed()) return EPERM;
	lck_mtx_lock(&x55_sms_lock);
	int subscription = x55_sms.ready ? x55_sms.subscription : 0;
	lck_mtx_unlock(&x55_sms_lock);
	return SYSCTL_OUT(req, &subscription, sizeof(subscription));
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_sms_ready, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, x55_sms_ready_sysctl, "I", "WMS subscription ready for imagent");

static int
x55_sms_submit(__unused struct sysctl_oid *oid, __unused void *arg1, int bound, struct sysctl_req *req)
{
	struct hakios_sms_submit_on submit = {0};
	struct hakios_sms_pdu *pdu = &submit.pdu;
	size_t bytes = bound ? sizeof(submit) : sizeof(*pdu);
	int error;

	if (!x55_sms_allowed()) {
		return EPERM;
	}
	if (req->newptr == USER_ADDR_NULL || req->oldptr != USER_ADDR_NULL || req->newlen != bytes) {
		return EINVAL;
	}
	error = SYSCTL_IN(req, bound ? (void *)&submit : (void *)pdu, bytes);
	if (error == 0 && (pdu->length < 3 || pdu->length > sizeof(pdu->bytes) ||
	    pdu->bytes[0] != 0 || (pdu->bytes[1] & 3) != 1 ||
	    (bound && (submit.subscription == 0 || submit.subscription > X55_SIM_LINES)))) {
		error = EINVAL;
	}
	if (error) {
		bzero(&submit, sizeof(submit));
		return error;
	}
	lck_mtx_lock(&x55_sms_lock);
	if (!x55_sms.ready || (bound && x55_sms.subscription != submit.subscription)) {
		error = ENOTCONN;
	} else if (x55_sms.waiter || x55_sms.sending || x55_sms.tx.length != 0) {
		error = EBUSY;
	} else {
		const struct timespec timeout = { .tv_sec = 33 };

		x55_sms.tx = *pdu;
		x55_sms.result = EINPROGRESS;
		x55_sms.waiter = true;
		do {
			error = msleep(&x55_sms, &x55_sms_lock, PZERO | PCATCH, "x55sms", &timeout);
		} while (error == 0 && x55_sms.result == EINPROGRESS);
		if (error == 0) {
			error = x55_sms.result;
		}
		x55_sms.waiter = false;
		/* Cancel a request the mission thread has yet to take. A submitted
		 * request is never retried automatically after an interrupted wait.
		 */
		bzero(&x55_sms.tx, sizeof(x55_sms.tx));
	}
	lck_mtx_unlock(&x55_sms_lock);
	bzero(&submit, sizeof(submit));
	return error;
}

static int
x55_sms_fetch(__unused struct sysctl_oid *oid, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct hakios_sms_delivery delivery;

	if (!x55_sms_allowed() || req->newptr != USER_ADDR_NULL) return EPERM;
	lck_mtx_lock(&x55_sms_lock);
	if (!x55_sms.enabled) {
		lck_mtx_unlock(&x55_sms_lock);
		return ENOTCONN;
	}
	x55_sms.consumer_until = x55_op_nanoseconds(NULL) + 5 * NSEC_PER_SEC;
	const struct x55_sms_entry *entry = &x55_sms.rx[x55_sms.tail % WMS_SLOTS];
	if (x55_sms.head == x55_sms.tail || entry->result != 0) {
		lck_mtx_unlock(&x55_sms_lock);
		return ENOENT;
	}
	delivery = entry->delivery;
	lck_mtx_unlock(&x55_sms_lock);
	int error = SYSCTL_OUT(req, &delivery, sizeof(delivery));
	bzero(&delivery, sizeof(delivery));
	return error;
}

static int
x55_sms_disposition(__unused struct sysctl_oid *oid, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct hakios_sms_disposition disposition;

	if (!x55_sms_allowed()) return EPERM;
	if (req->newptr == USER_ADDR_NULL || req->oldptr != USER_ADDR_NULL || req->newlen != sizeof(disposition)) return EINVAL;
	int error = SYSCTL_IN(req, &disposition, sizeof(disposition));
	if (error != 0) return error;
	if (disposition.result != HAKIOS_SMS_DELIVERED && disposition.result != HAKIOS_SMS_REJECTED) return EINVAL;
	lck_mtx_lock(&x55_sms_lock);
	struct x55_sms_entry *entry = &x55_sms.rx[x55_sms.tail % WMS_SLOTS];
	if (x55_sms.head == x55_sms.tail || entry->delivery.cookie != disposition.cookie || entry->result != 0) {
		error = ESTALE;
	} else {
		entry->result = (uint8_t)disposition.result;
	}
	lck_mtx_unlock(&x55_sms_lock);
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_sms_submit,
    CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    NULL, 0, x55_sms_submit, "S,hakios_sms_pdu", "submit one 3GPP SMS PDU from imagent");
SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_sms_submit_on,
    CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    NULL, 1, x55_sms_submit, "S,hakios_sms_submit_on", "submit one 3GPP SMS PDU on the given subscription");
SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_sms_fetch,
    CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    NULL, 0, x55_sms_fetch, "S,hakios_sms_delivery", "read one 3GPP SMS delivery in imagent");
SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_sms_disposition,
    CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    NULL, 0, x55_sms_disposition, "S,hakios_sms_disposition", "complete one 3GPP SMS delivery in imagent");

static bool
x55_sms_enqueue(const uint8_t *pdu, size_t length, bool missing_smsc, const uint8_t *transaction, bool ims)
{
	size_t total = length + missing_smsc;
	bool queued = false;

	if (length == 0 || total > HAKIOS_SMS_MAX_PDU) return false;
	lck_mtx_lock(&x55_sms_lock);
	if (transaction != NULL) {
		for (unsigned at = x55_sms.tail; at != x55_sms.head; at++) {
			const struct x55_sms_entry *entry = &x55_sms.rx[at % WMS_SLOTS];

			if (entry->acknowledge && entry->ims == ims &&
			    memcmp(entry->transaction, transaction, sizeof(entry->transaction)) == 0) {
				lck_mtx_unlock(&x55_sms_lock);
				return true;
			}
		}
	}
	if (x55_sms.consumer_until > x55_op_nanoseconds(NULL) && x55_sms.head - x55_sms.tail < WMS_SLOTS) {
		struct x55_sms_entry *slot = &x55_sms.rx[x55_sms.head++ % WMS_SLOTS];

		bzero(slot, sizeof(*slot));
		if (++x55_sms.cookie == 0) ++x55_sms.cookie;
		slot->delivery.cookie = x55_sms.cookie;
		slot->delivery.subscription = x55_wms.subscription;
		slot->delivery.pdu.length = (uint16_t)total;
		memcpy(slot->delivery.pdu.bytes + missing_smsc, pdu, length);
		slot->acknowledge = transaction != NULL;
		slot->ims = ims;
		if (transaction != NULL) memcpy(slot->transaction, transaction, sizeof(slot->transaction));
		queued = true;
	}
	lck_mtx_unlock(&x55_sms_lock);
	return queued;
}

static void
x55_sms_event(const uint8_t *tlv, size_t length)
{
	/* Validate the whole report and read its transport before queueing. */
	bool ims = false;
	for (size_t at = 0; at < length;) {
		if (length - at < 3 || le16(tlv + at + 1) > length - at - 3) {
			return;
		}
		uint16_t size = le16(tlv + at + 1);
		if (tlv[at] == 0x16 && size == 1) {
			ims = tlv[at + 3] == 1;
		}
		at += 3u + size;
	}
	for (size_t at = 0; at < length;) {
		uint16_t size = le16(tlv + at + 1);
		const uint8_t *value = tlv + at + 3;

		if (tlv[at] == 0x10 && size == 5 && x55_wms.stored_head - x55_wms.stored_tail < WMS_SLOTS) {
			memcpy(x55_wms.stored[x55_wms.stored_head++ % WMS_SLOTS], value, 5);
		} else if (tlv[at] == 0x11 && size >= 8 && value[5] == 6 && le16(value + 6) == size - 8) {
			(void)x55_sms_enqueue(value + 8, size - 8, true, value[0] == 0 ? value + 1 : NULL, ims);
		}
		at += 3u + size;
	}
}

static void
x55_sms_reset(void)
{
	bzero(&x55_wms, sizeof(x55_wms));
	lck_mtx_lock(&x55_sms_lock);
	x55_sms.ready = false;
	x55_sms.subscription = 0;
	x55_sms.sending = false;
	bzero(&x55_sms.tx, sizeof(x55_sms.tx));
	bzero(x55_sms.rx, sizeof(x55_sms.rx));
	x55_sms.head = x55_sms.tail = 0;
	if (x55_sms.waiter) {
		x55_sms.result = ENOTCONN;
		wakeup(&x55_sms);
	}
	lck_mtx_unlock(&x55_sms_lock);
}

static void
x55_sms_send_complete(int status)
{
	x55_say("munch-x55: WMS submit bytes %u, status %d\n", x55_wms.send_bytes, status);
	x55_wms.send_until = 0;
	lck_mtx_lock(&x55_sms_lock);
	x55_sms.sending = false;
	x55_sms.result = status;
	wakeup(&x55_sms);
	lck_mtx_unlock(&x55_sms_lock);
}

static void
x55_sms_send_response(const uint8_t *message, size_t length)
{
	int status = EPROTO;

	for (size_t at = 7; at < length;) {
		if (length - at < 3) return;
		uint16_t size = le16(message + at + 1);
		if (size > length - at - 3) return;
		if (message[at] == 2 && size == 4) {
			status = le16(message + at + 3) == 0 ? 0 : EIO;
		}
		at += 3u + size;
	}
	x55_sms_send_complete(status);
}

static const uint8_t *
x55_rpc_value(uint8_t type, uint16_t minimum, uint16_t *length)
{
	for (size_t at = 0; at < x55_rpc.length;) {
		uint16_t size = le16(x55_rpc.tlv + at + 1);
		if (x55_rpc.tlv[at] == type && size >= minimum) {
			if (length != NULL) {
				*length = size;
			}
			return x55_rpc.tlv + at + 3;
		}
		at += 3 + size;
	}
	return NULL;
}

static const uint8_t *
x55_rpc_tlv(uint8_t type, uint16_t minimum)
{
	return x55_rpc_value(type, minimum, NULL);
}

static bool
x55_mission_failed(void)
{
	if (hakios_munch_alt_modem()) return !x55_up;
	int pins = dms_target == 0 ? hakios_munch_modem_inputs() : -1;

	if ((pins >= 0 && (pins & 1) != 0) || x55_mhi.failed ||
	    x55_mhi.ee == HK_MHI_EE_RDDM || x55_op_read(NULL, 0) == 0xffffffffu) {
		x55_up = false;
	}
	return !x55_up;
}

static uint32_t x55_wds_handle, x55_wds_node, x55_wds_port;
static bool x55_wds_lost;
static uint32_t x55_ims_wds_node, x55_ims_wds_port;
static bool x55_ims_wds_lost, x55_voice_service_lost, x55_imsa_service_lost;

static void
x55_rpc_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t version, __unused uint32_t instance,
    uint32_t node, uint32_t port)
{
	if (!arrived && service == WMS_SERVICE && node == x55_wms.node && port == x55_wms.port) {
		x55_sms_reset();
	}
	if (!arrived && service == 1 && x55_wds_handle != 0 && node == x55_wds_node && port == x55_wds_port) {
		x55_wds_lost = true;
	}
	if (!arrived && service == 1 && node == x55_ims_wds_node && port == x55_ims_wds_port) {
		x55_ims_wds_lost = true;
	}
	if (!arrived && x55_rpc.voice_details && node == dms_node) {
		x55_voice_service_lost |= service == 9;
		x55_imsa_service_lost |= service == 33;
	}
	if (!arrived && service == 0x1a && node == dms_node) {
		x55_data_formatted = false;
	}
}

static void
x55_rpc_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	const uint8_t *result = NULL;
	bool disconnected = false;

	if (length < 7 || le16(m + 5) != length - 7) {
		return;
	}
	bool ims_client = context != NULL;
	if (!ims_client && m[0] == 4 && x55_wms.reporting && le16(m + 3) == WMS_EVENT && node == x55_wms.node && port == x55_wms.port && port != 0) {
		x55_sms_event(m + 7, length - 7);
		return;
	}
	if (!ims_client && m[0] == 2 && le16(m + 3) == WMS_RAW_SEND && x55_wms.send_until != 0 &&
	    node == x55_wms.node && port == x55_wms.port && le16(m + 1) == x55_wms.send_id) {
		x55_sms_send_response(m, length);
		return;
	}
	bool indication = m[0] == 4 && le16(m + 3) == 0x22 &&
	    (ims_client ? port != 0 && node == x55_ims_wds_node && port == x55_ims_wds_port :
	    x55_wds_handle != 0 && node == x55_wds_node && port == x55_wds_port);
	if (!indication && (x55_rpc.done || ims_client != x55_rpc.ims_client || node != x55_rpc.node || port != x55_rpc.port || m[0] != 2 ||
	    le16(m + 1) != x55_rpc.id || le16(m + 3) != x55_rpc.message ||
	    (x55_rpc.message != 0x2f && length - 7 > sizeof(x55_rpc.tlv)))) {
		return;
	}
	for (size_t at = 7; at < length;) {
		if (length - at < 3 || le16(m + at + 1) > length - at - 3) {
			return;
		}
		uint16_t size = le16(m + at + 1);
		if (m[at] == 2 && size == 4) {
			result = m + at + 3;
		}
		if (indication && m[at] == 1 && size >= 2 && m[at + 3] == 1) {
			disconnected = true;
		}
		at += 3u + size;
	}
	if (indication) {
		if (ims_client) x55_ims_wds_lost |= disconnected;
		else x55_wds_lost |= disconnected;
		return;
	}
	if (result == NULL) {
		return;
	}
	x55_rpc.result = le16(result) == 0 ? 0 : EIO;
	/* Keep only the fixed call-state TLV for active call control. */
	if (x55_rpc.message == 0x2f && x55_rpc.voice_details && x55_rpc.result == 0) {
		for (size_t at = 7; at < length; at += 3u + le16(m + at + 1)) {
			uint16_t size = le16(m + at + 1);

			if (m[at] == 0x10 && size + 3u <= sizeof(x55_rpc.tlv)) {
				x55_rpc.length = 3u + size;
				memcpy(x55_rpc.tlv, m + at, x55_rpc.length);
				break;
			}
		}
	} else if (x55_rpc.message != 0x2f && x55_rpc.result == 0) {
		x55_rpc.length = length - 7;
		memcpy(x55_rpc.tlv, m + 7, x55_rpc.length);
	}
	x55_rpc.done = true;
}

static int
x55_rpc_call_client(struct hakios_qrtr_port *client, uint32_t service, uint16_t message,
    const uint8_t *tlv, uint16_t bytes, uint64_t until, uint32_t timeout)
{
	uint8_t frame[7 + 6 + HAKIOS_SMS_MAX_PDU] = { 0 };

	if (!x55_tearing_down && __atomic_load_n(&x55_stop_requested, __ATOMIC_ACQUIRE)) {
		return ECANCELED;
	}
	if (client == NULL || bytes > sizeof(frame) - 7 || x55_op_nanoseconds(NULL) >= until ||
	    x55_mission_failed()) {
		return ENOTCONN;
	}
	x55_rpc.port = 0;
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		if (qrtr_servers[i].there && qrtr_servers[i].service == service &&
		    (dms_node == 0 || qrtr_servers[i].node == dms_node) &&
		    (service != 1 || (client == x55_rpc.client ?
		    x55_wds_port == 0 || (qrtr_servers[i].node == x55_wds_node && qrtr_servers[i].port == x55_wds_port) :
		    x55_ims_wds_port == 0 || (qrtr_servers[i].node == x55_ims_wds_node && qrtr_servers[i].port == x55_ims_wds_port))) &&
		    (service != 9 || !x55_rpc.voice_details || qrtr_servers[i].instance == 2) &&
		    (service != WMS_SERVICE || x55_wms.port == 0 ||
		    (qrtr_servers[i].node == x55_wms.node && qrtr_servers[i].port == x55_wms.port))) {
			x55_rpc.node = qrtr_servers[i].node;
			x55_rpc.port = qrtr_servers[i].port;
			break;
		}
	}
	if (x55_rpc.port == 0) {
		return ENOENT;
	}
	x55_rpc.id++;
	x55_rpc.message = message;
	x55_rpc.done = false;
	x55_rpc.ims_client = client != x55_rpc.client;
	x55_rpc.length = 0;
	frame[1] = (uint8_t)x55_rpc.id;
	frame[2] = (uint8_t)(x55_rpc.id >> 8);
	frame[3] = (uint8_t)message;
	frame[4] = (uint8_t)(message >> 8);
	frame[5] = (uint8_t)bytes;
	frame[6] = (uint8_t)(bytes >> 8);
	if (bytes != 0) {
		memcpy(frame + 7, tlv, bytes);
	}
	int error = x55_qrtr_send(client, x55_rpc.node, x55_rpc.port, frame, 7u + bytes);
	bzero(frame, sizeof(frame));
	if (error != 0) {
		return error;
	}
	until = MIN(until, x55_op_nanoseconds(NULL) + (uint64_t)timeout * NSEC_PER_MSEC);
	while (!x55_rpc.done && x55_op_nanoseconds(NULL) < until && !x55_mission_failed() &&
	    (x55_tearing_down || !__atomic_load_n(&x55_stop_requested, __ATOMIC_ACQUIRE))) {
		if (hakios_munch_alt_modem()) {
			if (munch_alt_transport_pump() != 0) {
				x55_up = false;
				return ENOTCONN;
			}
		} else {
			x55_pump(x55_tx.up ? 8 : 0);
		}
		if (!hakios_munch_alt_modem() && x55_tx.up && !x55_wds_lost && !x55_flow.failed) {
			x55_data_ack();
			x55_data_drain();
		}
		if (!x55_rpc.done) {
			delay_for_interval(2, NSEC_PER_MSEC);
		}
	}
	return x55_rpc.done ? x55_rpc.result : ETIMEDOUT;
}

static int
x55_rpc_call(uint32_t service, uint16_t message, const uint8_t *tlv, uint16_t bytes, uint64_t until, uint32_t timeout)
{
	return x55_rpc_call_client(x55_rpc.client, service, message, tlv, bytes, until, timeout);
}

/*
 * dekefake/hackios-op8pro 37f3812 (APSL 2.0): the telephony provider drives
 * one CS call by VOICE, and the DSP path starts when its radio mode is CS.
 */
#define VOICE_SERVICE 9
#define VOICE_INFO 0x2f
#define VOICE_BIND 0x44
#define IMSA_SERVICE 33
#define IMSS_SERVICE 18
#define IMS_UNKNOWN UINT8_MAX
static LCK_MTX_DECLARE(x55_voice_lock, &x55_lck_grp);
static struct {
	struct hakios_voice_request request;
	struct hakios_voice_status status;
	bool waiter, running;
	int result;
} x55_voice;
static uint64_t voice_next_poll, voice_dial_until;
static bool voice_audio_wanted, voice_audio_muted;
static unsigned voice_poll_failures;
static bool voice_end_pending;
static uint8_t voice_end_id, voice_subscription;
static uint8_t voice_ims_registration, voice_ims_service, voice_ims_technology;
static uint64_t voice_ims_again;
static bool voice_ims_bound, voice_user_muted;

static bool
x55_voice_allowed(void)
{
	char name[32];

	proc_selfname(name, sizeof(name));
	bool provider = strcmp(name, "hk_telephony") == 0 ||
	    (__atomic_load_n(&x55_commcenter_online, __ATOMIC_ACQUIRE) && strcmp(name, "munch_voice") == 0);
	return provider && IOCurrentTaskHasEntitlement("com.hakios.modem.voice");
}

static int
x55_voice_status_sysctl(__unused struct sysctl_oid *oid, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct hakios_voice_status status;

	if (!x55_voice_allowed()) {
		return EPERM;
	}
	lck_mtx_lock(&x55_voice_lock);
	status = x55_voice.status;
	lck_mtx_unlock(&x55_voice_lock);
	return SYSCTL_OUT(req, &status, sizeof(status));
}

static int
x55_voice_request_sysctl(__unused struct sysctl_oid *oid, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct hakios_voice_request request;
	int error;

	if (!x55_voice_allowed()) {
		return EPERM;
	}
	if (req->oldptr != USER_ADDR_NULL || req->newptr == USER_ADDR_NULL || req->newlen != sizeof(request)) {
		return EINVAL;
	}
	error = SYSCTL_IN(req, &request, sizeof(request));
	if (error == 0) {
		if (request.operation == HAKIOS_VOICE_DIAL && request.length > 0 && request.length <= sizeof(request.number)) {
			for (unsigned i = 0; i < request.length; i++) {
				char c = request.number[i];
				if ((c < '0' || c > '9') && (i != 0 || c != '+' || request.length == 1)) {
					error = EINVAL;
					break;
				}
			}
		} else if ((request.operation == HAKIOS_VOICE_MUTE && request.length != 1) ||
		    (request.operation != HAKIOS_VOICE_MUTE && (request.length != 0 ||
		    (request.operation != HAKIOS_VOICE_ANSWER && request.operation != HAKIOS_VOICE_END)))) {
			error = EINVAL;
		}
	}
	if (error == 0) {
		lck_mtx_lock(&x55_voice_lock);
		if (!x55_voice.status.ready && (request.operation != HAKIOS_VOICE_END ||
		    x55_voice.status.state == HAKIOS_VOICE_IDLE)) {
			error = ENOTCONN;
		} else if (x55_voice.waiter || x55_voice.running) {
			error = EBUSY;
		} else {
			const struct timespec timeout = { .tv_sec = 10 };

			x55_voice.request = request;
			x55_voice.result = EINPROGRESS;
			x55_voice.waiter = true;
			do {
				error = msleep(&x55_voice, &x55_voice_lock, PZERO | PCATCH, "x55voice", &timeout);
			} while (error == 0 && x55_voice.result == EINPROGRESS);
			if (error == 0) {
				error = x55_voice.result;
			}
			x55_voice.waiter = false;
			bzero(&x55_voice.request, sizeof(x55_voice.request));
		}
		lck_mtx_unlock(&x55_voice_lock);
	}
	bzero(&request, sizeof(request));
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_voice_status, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    NULL, 0, x55_voice_status_sysctl, "S,hakios_voice_status", "Call state for the telephony provider");
SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_voice_request, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    NULL, 0, x55_voice_request_sysctl, "S,hakios_voice_request", "Call control for the telephony provider");

static void
x55_voice_reset(void)
{
	lck_mtx_lock(&x55_voice_lock);
	bzero(&x55_voice.status, sizeof(x55_voice.status));
	bzero(&x55_voice.request, sizeof(x55_voice.request));
	if (x55_voice.waiter) {
		x55_voice.result = ENOTCONN;
		wakeup(&x55_voice);
	}
	lck_mtx_unlock(&x55_voice_lock);
	voice_audio_wanted = false;
	voice_audio_muted = true;
	voice_next_poll = voice_dial_until = 0;
	voice_poll_failures = 0;
	voice_end_pending = false;
	voice_subscription = 0;
	voice_ims_bound = voice_user_muted = false;
	voice_ims_again = 0;
	voice_ims_registration = voice_ims_service = voice_ims_technology = IMS_UNKNOWN;
}

static bool
x55_voice_bind(uint8_t subscription, uint64_t until)
{
	if (subscription == 0 || voice_subscription == subscription) return voice_subscription != 0;
	const uint8_t bind[] = { 1, 1, 0, subscription - 1 };
	int error = x55_rpc_call(VOICE_SERVICE, VOICE_BIND, bind, sizeof(bind), until, 1000);

	if (error != 0) return false;
	voice_subscription = subscription;
	voice_ims_bound = false;
	voice_ims_again = 0;
	voice_ims_registration = voice_ims_service = voice_ims_technology = IMS_UNKNOWN;
	__atomic_store_n(&voice_dsp.subscription, subscription, __ATOMIC_RELEASE);
	x55_say("munch-x55: VOICE bound subscription %u\n", subscription);
	return true;
}

static void
x55_voice_ims(uint64_t now, uint64_t until)
{
	if (voice_subscription == 0 || now < voice_ims_again) return;
	voice_ims_again = now + 12 * NSEC_PER_SEC;
	if (!voice_ims_bound) {
		const uint8_t imss[] = { 1, 4, 0, voice_subscription - 1, 0, 0, 0 };
		const uint8_t imsa[] = { 0x10, 4, 0, voice_subscription - 1, 0, 0, 0 };

		if (x55_rpc_call(IMSS_SERVICE, 0x98, imss, sizeof(imss), until, 400) == 0 &&
		    x55_rpc_call(IMSS_SERVICE, 0x90, NULL, 0, until, 400) == 0) {
			const uint8_t *enabled = x55_rpc_tlv(0x11, 1);
			if (enabled != NULL) x55_say("munch-x55: IMS settings VoLTE %u\n", *enabled);
		}
		voice_ims_bound = x55_rpc_call(IMSA_SERVICE, 0x33, imsa, sizeof(imsa), until, 400) == 0;
	}
	uint8_t registration = IMS_UNKNOWN, service = IMS_UNKNOWN, technology = IMS_UNKNOWN;
	if (voice_ims_bound && x55_rpc_call(IMSA_SERVICE, 0x20, NULL, 0, until, 400) == 0) {
		const uint8_t *modern = x55_rpc_tlv(0x12, 4), *legacy = x55_rpc_tlv(0x10, 1);

		if (modern != NULL && le16(modern) <= 2) registration = (uint8_t)le16(modern);
		else if (legacy != NULL && *legacy <= 1) registration = *legacy ? 2 : 0;
	}
	if (voice_ims_bound && x55_rpc_call(IMSA_SERVICE, 0x21, NULL, 0, until, 400) == 0) {
		const uint8_t *available = x55_rpc_tlv(0x11, 4), *rat = x55_rpc_tlv(0x14, 4);

		if (available != NULL && le16(available) <= 2) service = (uint8_t)le16(available);
		if (rat != NULL && le16(rat) < IMS_UNKNOWN) technology = (uint8_t)le16(rat);
	}
	if (registration != voice_ims_registration || service != voice_ims_service || technology != voice_ims_technology) {
		x55_say("munch-x55: IMS registration %u, voice availability %u, technology %u\n",
		    registration, service, technology);
	}
	voice_ims_registration = registration;
	voice_ims_service = service;
	voice_ims_technology = technology;
}

static void
x55_voice_tick(uint64_t now, uint64_t until, bool ready)
{
	struct hakios_voice_request request;
	struct hakios_voice_status status;
	bool audio_wanted = false, audio_muted = true;

	lck_mtx_lock(&x55_voice_lock);
	request = x55_voice.request;
	status = x55_voice.status;
	x55_voice.running = request.operation != 0;
	bzero(&x55_voice.request, sizeof(x55_voice.request));
	lck_mtx_unlock(&x55_voice_lock);
	if (request.operation != 0) {
		int result = EINVAL;
		static const uint8_t automatic[] = {
			0x16, 4, 0, 1, 0, 0, 0,
			0x18, 8, 0, 3, 0, 0, 0, 0, 0, 0, 0,
			0x19, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0,
			0x22, 1, 0, 0, 0x23, 4, 0, 0, 0, 0, 0
		};
		uint8_t tlv[7 + HAKIOS_VOICE_NUMBER_MAX + sizeof(automatic)] = { 1, 1, 0, request.id };

		if (request.operation == HAKIOS_VOICE_DIAL && ready && status.state == HAKIOS_VOICE_IDLE && now >= voice_dial_until) {
			tlv[1] = request.length;
			memcpy(tlv + 3, request.number, request.length);
			unsigned bytes = 3u + request.length;
			const uint8_t type[] = { 0x10, 1, 0, 0 };
			memcpy(tlv + bytes, type, sizeof(type));
			bytes += sizeof(type);
			bool ims = voice_ims_registration == 2 && voice_ims_service == 2 &&
			    voice_ims_technology != 0 && voice_ims_technology != 2;
			if (ims) {
				memcpy(tlv + bytes, automatic, sizeof(automatic));
				bytes += sizeof(automatic);
			}
			result = x55_rpc_call(VOICE_SERVICE, 0x20, tlv, (uint16_t)bytes, until, 6000);
			x55_say("munch-x55: VOICE dial format %s, status %d\n",
			    ims ? "automatic" : "CS", result);
			const uint8_t *id = result == 0 ? x55_rpc_tlv(0x10, 1) : NULL;
			if (id != NULL) {
				status.id = *id;
				status.state = HAKIOS_VOICE_DIALING;
				status.incoming = false;
			} else if (result == 0 || result == ETIMEDOUT) {
				result = EINPROGRESS;
			}
			/* Wait for call info before permitting a second dial. */
			if (result == 0 || result == EINPROGRESS) {
				voice_dial_until = x55_op_nanoseconds(NULL) + 3 * NSEC_PER_SEC;
			}
		} else if (request.id == status.id && status.state != HAKIOS_VOICE_IDLE) {
			if (request.operation == HAKIOS_VOICE_END) {
				result = x55_rpc_call(VOICE_SERVICE, 0x21, tlv, 4, until, 6000);
				if (result == 0) {
					voice_end_pending = true;
					voice_end_id = status.id;
					status.state = HAKIOS_VOICE_ENDING;
					voice_audio_wanted = false;
					voice_audio_muted = true;
				}
			} else if (request.operation == HAKIOS_VOICE_ANSWER && ready && status.state == HAKIOS_VOICE_RINGING) {
				result = x55_rpc_call(VOICE_SERVICE, 0x22, tlv, 4, until, 6000);
			} else if (request.operation == HAKIOS_VOICE_MUTE && status.state == HAKIOS_VOICE_CONNECTED) {
				voice_user_muted = request.number[0] != 0;
				result = 0;
			}
			x55_say("munch-x55: VOICE operation %u status %d\n", request.operation, result);
		}
		bzero(tlv, sizeof(tlv));
		lck_mtx_lock(&x55_voice_lock);
		x55_voice.status = status;
		x55_voice.result = result;
		x55_voice.running = false;
		wakeup(&x55_voice);
		lck_mtx_unlock(&x55_voice_lock);
	}
	bzero(&request, sizeof(request));

	if (now < voice_next_poll) {
		if (status.state == HAKIOS_VOICE_CONNECTED) voice_audio_muted = voice_user_muted;
		if (munch_call_stage()) munch_call_mute(voice_user_muted);
		return;
	}
	voice_next_poll = now + NSEC_PER_SEC;
	if (x55_rpc_call(VOICE_SERVICE, VOICE_INFO, NULL, 0, until, 500) != 0) {
		if (++voice_poll_failures < 3) {
			return;
		}
		ready = false;
		if (munch_call_stage()) munch_call_status(NULL, 0, voice_subscription);
	} else {
		uint16_t length = 0;
		const uint8_t *calls = x55_rpc_value(0x10, 1, &length);
		struct hakios_voice_status next = { .ready = ready };

		voice_poll_failures = 0;
		if (calls != NULL && length != 1u + 7u * calls[0]) {
			return;
		}
		if (munch_call_stage()) {
			munch_call_status(calls ? calls + 1 : NULL, calls ? calls[0] : 0, voice_subscription);
			munch_call_mute(voice_user_muted);
		}
		for (unsigned i = 1; i < length; i += 7) {
			const uint8_t *c = calls + i;
			if ((c[2] != 0 && c[2] != 2) || c[5] != 0 || c[1] == 0 || c[1] >= 8 ||
			    (status.state != HAKIOS_VOICE_IDLE && status.id != c[0])) {
				continue;
			}
			next.id = c[0];
			next.type = c[2];
			next.mode = c[4];
			next.incoming = c[3] == 2;
			next.state = c[1] == 3 ? HAKIOS_VOICE_CONNECTED :
			    next.incoming && c[1] == 2 ? HAKIOS_VOICE_RINGING : HAKIOS_VOICE_DIALING;
			if (c[1] == 3 || (!next.incoming && c[1] == 5)) {
				audio_wanted = true;
				audio_muted = c[1] != 3 || voice_user_muted;
			}
			break;
		}
		if (voice_end_pending) {
			if (next.state != HAKIOS_VOICE_IDLE && next.id == voice_end_id) {
				next.state = HAKIOS_VOICE_ENDING;
				audio_wanted = false;
				audio_muted = true;
			} else {
				voice_end_pending = false;
			}
		}
		if (next.state == HAKIOS_VOICE_IDLE && !status.incoming && now < voice_dial_until && !voice_end_pending) {
			next = status;
		}
		status = next;
	}
	if (voice_poll_failures >= 3) {
		bzero(&status, sizeof(status));
	}
	if (status.state == HAKIOS_VOICE_IDLE) voice_user_muted = false;
	status.ready = ready;
	status.ims_registration = voice_ims_registration;
	status.ims_voice = voice_ims_service;
	lck_mtx_lock(&x55_voice_lock);
	bool changed = status.state != x55_voice.status.state || status.mode != x55_voice.status.mode;
	x55_voice.status = status;
	lck_mtx_unlock(&x55_voice_lock);
	if (changed) {
		x55_say("munch-x55: VOICE state %u, incoming %u, type %u, mode %u\n",
		    status.state, status.incoming, status.type, status.mode);
	}
	voice_audio_wanted = audio_wanted;
	voice_audio_muted = audio_muted;
}

static void
x55_voice_hangup(uint64_t until)
{
	lck_mtx_lock(&x55_voice_lock);
	struct hakios_voice_status status = x55_voice.status;
	lck_mtx_unlock(&x55_voice_lock);
	if (status.state != HAKIOS_VOICE_IDLE && !voice_end_pending) {
		uint8_t tlv[] = { 1, 1, 0, status.id };
		(void)x55_rpc_call(VOICE_SERVICE, 0x21, tlv, sizeof(tlv), until, 1000);
	}
}

static void
x55_sms_finish(bool remote, uint64_t until)
{
	/* A reset callback can clear x55_wms while a command is in flight. */
	if (remote && x55_wms.port != 0) {
		if (x55_wms.changed_routes) {
			int status = x55_rpc_call(WMS_SERVICE, WMS_SET_ROUTES, x55_wms.saved_routes,
			    x55_wms.saved_length, until, 1000);

			x55_say("munch-x55: WMS restore routes status %d\n", status);
		}
		if (x55_wms.primary && x55_wms.port != 0) {
			const uint8_t primary[] = { 1, 1, 0, 0 };
			(void)x55_rpc_call(WMS_SERVICE, WMS_PRIMARY, primary, sizeof(primary), until, 1000);
		}
		if (x55_wms.reporting && x55_wms.port != 0) {
			const uint8_t report[] = { 0x10, 1, 0, 0 };
			(void)x55_rpc_call(WMS_SERVICE, WMS_EVENT, report, sizeof(report), until, 1000);
		}
	}
	x55_sms_reset();
}

static int
x55_sms_setup(uint8_t subscription, uint64_t until)
{
	const uint8_t bind[] = { 1, 1, 0, subscription - 1 };
	const uint8_t report[] = { 0x10, 1, 0, 1 };
	const uint8_t primary[] = { 1, 1, 0, 1 };
	uint8_t routes[sizeof(x55_wms.saved_routes)];
	uint16_t size = 0;

	int status = x55_rpc_call(WMS_SERVICE, WMS_BIND, bind, sizeof(bind), until, 1000);
	if (status != 0) {
		return status;
	}
	x55_wms.node = x55_rpc.node;
	x55_wms.port = x55_rpc.port;
	x55_wms.subscription = subscription;
	status = x55_rpc_call(WMS_SERVICE, WMS_GET_ROUTES, NULL, 0, until, 1000);
	const uint8_t *source = status == 0 ? x55_rpc_value(1, 2, &size) : NULL;
	if (source == NULL || le16(source) > WMS_ROUTE_MAX || size != 2u + 4u * le16(source)) {
		return status != 0 ? status : EPROTO;
	}
	x55_wms.saved_routes[0] = 1;
	x55_wms.saved_routes[1] = (uint8_t)size;
	memcpy(x55_wms.saved_routes + 3, source, size);
	x55_wms.saved_length = 3 + size;
	const uint8_t *report_setting = x55_rpc_tlv(0x10, 1);
	if (report_setting != NULL) {
		const uint8_t setting[] = { 0x10, 1, 0, *report_setting };
		memcpy(x55_wms.saved_routes + x55_wms.saved_length, setting, sizeof(setting));
		x55_wms.saved_length += sizeof(setting);
	}
	memcpy(routes, x55_wms.saved_routes, x55_wms.saved_length);
	bool have_default = false;
	for (unsigned at = 5; at < 3u + size; at += 4) {
		uint8_t *route = routes + at;

		if (route[0] == 0 && route[1] != 2 && route[1] <= 4) {
			have_default |= route[1] == 4;
			route[2] = 0xff;
			route[3] = 2;
		}
	}
	if (!have_default) {
		return ENOTSUP;
	}
	x55_wms.reporting = true;
	status = x55_rpc_call(WMS_SERVICE, WMS_EVENT, report, sizeof(report), until, 1000);
	if (status == 0 && x55_wms.port != 0) {
		x55_wms.primary = true;
		status = x55_rpc_call(WMS_SERVICE, WMS_PRIMARY, primary, sizeof(primary), until, 1000);
	}
	if (status == 0 && x55_wms.port != 0 &&
	    memcmp(routes, x55_wms.saved_routes, x55_wms.saved_length) != 0) {
		x55_wms.changed_routes = true;
		status = x55_rpc_call(WMS_SERVICE, WMS_SET_ROUTES, routes, x55_wms.saved_length, until, 1000);
	}
	if (status != 0 || x55_wms.port == 0) {
		return status != 0 ? status : ENOTCONN;
	}
	if (x55_rpc_call(WMS_SERVICE, WMS_TRANSPORT, NULL, 0, until, 1000) == 0) {
		const uint8_t *registration = x55_rpc_tlv(0x10, 1);
		if (registration != NULL) {
			x55_say("munch-x55: WMS transport state %u\n", *registration);
		}
	}
	if (x55_wms.port == 0) {
		return ENOTCONN;
	}
	lck_mtx_lock(&x55_sms_lock);
	x55_sms.ready = true;
	x55_sms.subscription = subscription;
	lck_mtx_unlock(&x55_sms_lock);
	x55_say("munch-x55: WMS ready, subscription %u\n", subscription);
	return 0;
}

static void
x55_sms_tick(uint64_t now, uint64_t until)
{
	struct hakios_sms_pdu pdu;
	uint8_t subscription = dms_mode == 0 ? x55_sim_status.selected : 0;
	lck_mtx_lock(&x55_sms_lock);
	bool consumer = x55_sms.consumer_until > now;
	lck_mtx_unlock(&x55_sms_lock);

	if (x55_wms.port != 0 && (!consumer || subscription != x55_wms.subscription)) {
		x55_sms_finish(true, until);
	}
	if (!consumer || subscription == 0) {
		return;
	}
	if (x55_wms.port == 0) {
		if (now < x55_wms.retry_at) {
			return;
		}
		int status = x55_sms_setup(subscription, until);
		if (status != 0) {
			x55_sms_finish(true, until);
			x55_wms.retry_at = x55_op_nanoseconds(NULL) + 5 * NSEC_PER_SEC;
			x55_say("munch-x55: WMS setup status %d\n", status);
			return;
		}
	}
	if (x55_wms.send_until != 0 && now >= x55_wms.send_until) {
		x55_sms_send_complete(ETIMEDOUT);
	}
	struct x55_sms_entry delivered = {0};
	lck_mtx_lock(&x55_sms_lock);
	struct x55_sms_entry *entry = &x55_sms.rx[x55_sms.tail % WMS_SLOTS];
	if (x55_sms.tail != x55_sms.head && entry->result != 0) {
		delivered = *entry;
		bzero(entry, sizeof(*entry));
		x55_sms.tail++;
	}
	lck_mtx_unlock(&x55_sms_lock);
	if (delivered.acknowledge) {
		bool accepted = delivered.result == HAKIOS_SMS_DELIVERED;
		uint8_t ack[] = { 1, 6, 0, 0, 0, 0, 0, 1, accepted, 0x12, 1, 0, delivered.ims,
			0x11, 2, 0, 0x6f, 0xff };
		memcpy(ack + 3, delivered.transaction, sizeof(delivered.transaction));
		int status = x55_rpc_call(WMS_SERVICE, WMS_ACK, ack, accepted ? 13 : sizeof(ack), until, 2000);
		x55_say("munch-x55: WMS disposition %u, acknowledgement status %d\n", delivered.result, status);
	}
	bzero(&delivered, sizeof(delivered));
	if (x55_wms.stored_head != x55_wms.stored_tail) {
		uint8_t read[] = { 1, 5, 0, 0, 0, 0, 0, 0, 0x10, 1, 0, 1 };

		memcpy(read + 3, x55_wms.stored[x55_wms.stored_tail++ % WMS_SLOTS], 5);
		if (x55_rpc_call(WMS_SERVICE, WMS_RAW_READ, read, sizeof(read), until, 2000) == 0) {
			/* Raw Read TLV 1 contains the message tag, format and PDU. */
			uint16_t size = 0;
			const uint8_t *raw = x55_rpc_value(1, 4, &size);

			if (raw != NULL && raw[1] == 6 && le16(raw + 2) == size - 4) {
				bool queued = x55_sms_enqueue(raw + 4, size - 4, false, NULL, false);
				x55_say("munch-x55: WMS stored PDU bytes %u, queued %u\n", size - 4, queued);
			}
		}
		bzero(x55_rpc.tlv, sizeof(x55_rpc.tlv));
		x55_rpc.length = 0;
		return;
	}
	if (x55_wms.send_until != 0) {
		return;
	}
	lck_mtx_lock(&x55_sms_lock);
	pdu = x55_sms.tx;
	x55_sms.sending = pdu.length != 0;
	bzero(&x55_sms.tx, sizeof(x55_sms.tx));
	lck_mtx_unlock(&x55_sms_lock);
	if (pdu.length != 0) {
		uint16_t id = ++x55_rpc.id;
		uint16_t bytes = pdu.length + 6;
		uint8_t frame[7 + 6 + HAKIOS_SMS_MAX_PDU] = {
			0, (uint8_t)id, (uint8_t)(id >> 8), WMS_RAW_SEND, 0, (uint8_t)bytes,
			(uint8_t)(bytes >> 8), 1, (uint8_t)(pdu.length + 3), 0, 6,
			(uint8_t)pdu.length, (uint8_t)(pdu.length >> 8)
		};

		memcpy(frame + 13, pdu.bytes, pdu.length);
		x55_wms.send_id = id;
		x55_wms.send_bytes = pdu.length;
		x55_wms.send_until = MIN(until, x55_op_nanoseconds(NULL) + 30 * NSEC_PER_SEC);
		int result = x55_qrtr_send(x55_rpc.client, x55_wms.node, x55_wms.port, frame, 7u + bytes);
		bzero(frame, sizeof(frame));
		if (result != 0) {
			x55_sms_send_complete(result);
		}
	}
	bzero(&pdu, sizeof(pdu));
}

static uint32_t
x55_rpc_uint32(uint8_t type)
{
	const uint8_t *v = x55_rpc_tlv(type, 4);

	return v != NULL ? (uint32_t)v[0] | (uint32_t)v[1] << 8 | (uint32_t)v[2] << 16 | (uint32_t)v[3] << 24 : 0;
}


static bool
x55_data_stop(bool remote, uint64_t until)
{
	lck_mtx_lock(&x55_tx_lock);
	bool was_up = x55_tx.up;

	x55_tx.up = false;
	x55_data_subscription = 0;
	x55_tx.tail = x55_tx.head;
	bzero(x55_tx.packet, sizeof(x55_tx.packet));
	lck_mtx_unlock(&x55_tx_lock);
	bzero(&x55_flow, sizeof(x55_flow));
	if (was_up && x55_tx.family == 6) {
		hakios_cell_session6(NULL, NULL, NULL, 0);
	} else if (was_up) {
		hakios_cell_session(false, 0, 0, 0, 0, 0, 0);
	}
	if (x55_wds_lost) {
		x55_wds_handle = 0;
		x55_wds_lost = false;
	}
	if (x55_wds_handle != 0) {
		uint32_t h = x55_wds_handle;
		uint8_t stop[] = { 1, 4, 0, (uint8_t)h, (uint8_t)(h >> 8), (uint8_t)(h >> 16), (uint8_t)(h >> 24) };

		if (!remote || (x55_rpc_call(1, 0x21, stop, sizeof(stop), until, 1000) != 0 && !x55_wds_lost)) {
			return false;
		}
		x55_wds_handle = 0;
	}
	x55_wds_port = 0;
	x55_wds_lost = false;
	return true;
}

static int
x55_data_format(uint64_t until)
{
	/* UMI QMAPv5 with aggregation bounded by Munch's DMA buffers. */
	static const uint8_t format[] = {
		0x11, 4, 0, 2, 0, 0, 0, 0x12, 4, 0, 9, 0, 0, 0, 0x13, 4, 0, 9, 0, 0, 0,
		0x15, 4, 0, 4, 0, 0, 0, 0x16, 4, 0, 0, 0x1c, 0, 0, 0x17, 8, 0, 3, 0, 0, 0, 4, 0, 0, 0,
		0x1b, 4, 0, 1, 0, 0, 0, 0x1c, 4, 0, 0, 0x20, 0, 0,
	};
	if (x55_data_formatted) return 0;
	if (hakios_munch_alt_modem()) return EAGAIN; /* The alternate host negotiates WDA. */
	int error = x55_rpc_call(0x1a, 0x20, format, sizeof(format), until, 3000);
	x55_data_formatted = error == 0;
	return error;
}

static int
x55_data_start(uint64_t until, bool ipv6, uint8_t subscription)
{
	int format_error = x55_data_format(until);
	if (format_error != 0) return format_error;
	uint8_t version = ipv6 ? 6 : 4, mux = ipv6 ? X55_DATA_MUX6 : X55_DATA_MUX4;
	/* Native pdp_ip0..3 use wire muxes 1..4. en1 keeps its logical 1/2. */
	uint8_t wire_mux = hakios_munch_alt_modem() ? mux + 4 : mux;
	const uint8_t bind[] = { 0x10, 8, 0, 3, 0, 0, 0, 4, 0, 0, 0, 0x11, 1, 0, wire_mux };
	const uint8_t sub[] = { 1, 4, 0, subscription, 0, 0, 0 };
	const uint8_t family[] = { 1, 1, 0, version }, start[] = { 0x19, 1, 0, version };
	static const uint8_t settings[] = { 0x10, 4, 0, 0x10, 0xa3, 0, 0 };
	const struct {
		uint8_t service;
		uint16_t message, length;
		const uint8_t *tlv;
	} steps[] = {
		{ 1, 0xa2, sizeof(bind), bind },
		/* Reassert the explicit subscription after every mux bind. */
		{ 1, 0xaf, sizeof(sub), sub }, { 1, 0x22, 0, NULL },
		{ 1, 0x4d, sizeof(family), family }, { 1, 0x20, sizeof(start), start },
		{ 1, 0x2d, sizeof(settings), settings }
	};

	for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
		int error = x55_rpc_call(steps[i].service, steps[i].message, steps[i].tlv, steps[i].length,
		    until, steps[i].tlv == start ? 15000 : 3000);

		if (error != 0) {
			x55_say("munch-x55: data: QMI service %#x message %#x failed (%d)\n", steps[i].service, steps[i].message, error);
			/* An unanswered START can already have a modem-side handle. End the mission
			 * instead of attempting a second session whose original handle is unknown.
			 */
			return steps[i].tlv == start && error != EIO ? EINPROGRESS : error;
		}
		if (steps[i].tlv == bind) {
			x55_wds_node = x55_rpc.node;
			x55_wds_port = x55_rpc.port;
		}
		if (steps[i].message == 0x22) {
			const uint8_t *status = x55_rpc_tlv(1, 1);

			if (status == NULL || status[0] != 1) {
				return EBUSY;
			}
		}
		if (steps[i].tlv == start) {
			x55_wds_handle = x55_rpc_uint32(1);
			if (x55_wds_handle == 0 || x55_wds_handle == UINT32_MAX) {
				x55_wds_handle = 0;
				return EINPROGRESS;
			}
		}
	}
	uint32_t address = x55_rpc_uint32(0x1e), mtu = x55_rpc_uint32(0x29);
	const uint8_t *address6 = ipv6 ? x55_rpc_tlv(0x25, 17) : NULL;

	/* This transport advertises a /64 SLAAC prefix. Keep unsupported settings down. */
	if (x55_wds_lost || (ipv6 ? (address6 == NULL || address6[16] != 64 ||
	    (address6[0] & 0xe0) != 0x20 || (mtu != 0 && mtu < 1280)) : (address >> 24 == 0 || address >> 24 == 127 || address >> 24 >= 224)) ||
	    !hakios_cell_attach_transport("the X55 through MHI IP_HW0", x55_data_transmit)) {
		return EIO;
	}
	mtu = mtu >= (ipv6 ? 1280u : 576u) ? MIN(mtu, X55_IP_MAX) : X55_IP_MAX;
	lck_mtx_lock(&x55_tx_lock);
	x55_tx.mtu = mtu;
	x55_tx.mux = mux;
	x55_tx.family = version;
	x55_tx.up = true;
	x55_data_subscription = subscription;
	lck_mtx_unlock(&x55_tx_lock);
	x55_say("munch-x55: data: WDS connected, subscription %u mux %u IPv%u, MTU %u\n",
	    subscription, mux, version, mtu);
	if (ipv6) {
		hakios_cell_session6(address6, x55_rpc_tlv(0x27, 16), x55_rpc_tlv(0x28, 16), mtu);
	} else {
		hakios_cell_session(true, address, x55_rpc_uint32(0x21), x55_rpc_uint32(0x20), x55_rpc_uint32(0x15),
		    x55_rpc_uint32(0x16), mtu);
	}
	return 0;
}

/*
 * The X55's own GNSS: a QMI LOC client (service 0x10) on the mission's QRTR, run by loc_tick(). Both
 * transports open it here: the mission thread (impl1) and the alternate clients beside stock
 * CommCenter's bridge (impl2, munch_alt_clients_online), which had no LOC client before.
 */
static void
x55_loc_open(void)
{
	uint32_t loc_enabled = 0, seed_auth = 0;
	uint32_t assist = 0, use_xtra = 1, use_time = 1, part_size = XTRA_PART_MAX, xtra_msg = 0;

	if (loc.client != NULL) return;
	PE_parse_boot_argn("munch_modem_loc", &loc_enabled, sizeof(loc_enabled));
	PE_parse_boot_argn("gnss_seed_auth", &seed_auth, sizeof(seed_auth));
	/* munch_modem_assist=1  Enables XTRA and UTC injection with munch_modem_loc. */
	PE_parse_boot_argn("munch_modem_assist", &assist, sizeof(assist));
	if (assist != 0 && loc_enabled != 0) {
		/* munch_modem_xtra=0  Skips predicted orbit upload when assistance is enabled. */
		PE_parse_boot_argn("munch_modem_xtra", &use_xtra, sizeof(use_xtra));
		/* munch_modem_time=0  Skips both calendar and network UTC injection when assistance is enabled. */
		PE_parse_boot_argn("munch_modem_time", &use_time, sizeof(use_time));
		/* munch_modem_xtra_part=NNN  Sets the size of each orbit part (64–1024 bytes). */
		PE_parse_boot_argn("munch_modem_xtra_part", &part_size, sizeof(part_size));
		/* munch_modem_xtra_msg=0x35  Forces LOC orbit message 0x35 (0xa7 also supported). */
		PE_parse_boot_argn("munch_modem_xtra_msg", &xtra_msg, sizeof(xtra_msg));
	}
	if (loc_enabled == 0) return;
	loc.client = x55_qrtr_open(loc_receive, loc_server, NULL);
	if (loc.client == NULL) {
		gnss_set_state(GNSS_ENDED);
		return;
	}
	lck_mtx_lock(&gnss_lock);
	seed_allowed = seed_auth != 0;
	time_allowed = assist != 0 && use_time != 0;
	if (assist != 0 && use_xtra != 0) {
		xtra.enabled = true;
		xtra.part_size = part_size >= 64 && part_size <= XTRA_PART_MAX ? part_size : XTRA_PART_MAX;
		if (xtra_msg == LOC_INJECT_PREDICTED || xtra_msg == LOC_INJECT_XTRA_DATA) {
			xtra.forced_msg = (uint16_t)xtra_msg;
		}
		xtra.state = GNSS_XTRA_WAITING;
	}
	lck_mtx_unlock(&gnss_lock);
	gnss_set_state(GNSS_WAITING);
	(void)x55_qrtr_lookup(loc.client, 0x10, 0, 0);
}

/* The client's end when the link is gone without a goodbye (impl2's munch_alt_clients_lost). */
static void
x55_loc_lost(void)
{
	if (loc.client == NULL) return;
	loc.port = 0;
	loc.pending = 0;
	loc.client = NULL;
	gnss_set_state(GNSS_ENDED);
}

#include <sys/hakios.munch_sdx55_ims.h>

/*
 * The public sysctls keep their original storage, permissions, completion and
 * subscription semantics. Only the alternate mission thread calls these hooks.
 * Its QRTR and IP_HW0 rings remain single-owner, including during an RPC wait.
 */
static struct {
	bool native, online, link, internet_active, sms, voice, ipv6, bearer_uncertain;
	uint64_t next_sim, next_data, next_voice, next_ra;
} alt_clients;

bool
munch_alt_clients_native(void)
{
	uint32_t cc = 0, bb = 0, saved_var = 0;
	char flash[32];

	PE_parse_boot_argn("baseband", &bb, sizeof(bb));
	PE_parse_boot_argn("munch_commcenter", &cc, sizeof(cc));
	PE_parse_boot_argn("var_store", &saved_var, sizeof(saved_var));
	if (saved_var || PE_parse_boot_arg_str("root_apfs", flash, sizeof(flash)) ||
	    PE_parse_boot_arg_str("var_hfs", flash, sizeof(flash))) return false;

	hakios_munch_x55_sim_init();
	alt_clients.native = cc == 1 && bb == 1 && x55_sim_profile && munch_commcenter_configured();
	__atomic_store_n(&x55_cc_mode, alt_clients.native ? 1 : 0, __ATOMIC_RELEASE);
	return alt_clients.native;
}

void
munch_alt_clients_server(bool arrived, uint32_t service, uint32_t instance, uint32_t node, uint32_t port)
{
	unsigned free_slot = UINT_MAX;
	if (service != 1 && service != 2 && service != 3 && service != 11 && service != WMS_SERVICE &&
	    service != VOICE_SERVICE && service != IMSS_SERVICE && service != IMSA_SERVICE && service != 0x1a &&
	    service != SDX55_DSD_SERVICE && service != 0x10)
		return;
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		if (!qrtr_servers[i].there) {
			if (free_slot == UINT_MAX) free_slot = i;
		} else if (qrtr_servers[i].node == node && qrtr_servers[i].port == port && qrtr_servers[i].service == service) {
			if (!arrived) {
				qrtr_servers[i].there = false;
				qrtr_tell(service, qrtr_servers[i].instance, node, port, false);
			}
			return;
		}
	}
	if (arrived && free_slot != UINT_MAX) {
		qrtr_servers[free_slot].service = service;
		qrtr_servers[free_slot].instance = instance;
		qrtr_servers[free_slot].node = node;
		qrtr_servers[free_slot].port = port;
		qrtr_servers[free_slot].there = true;
		qrtr_tell(service, instance, node, port, true);
	}
}

bool
munch_alt_clients_receive(uint32_t local, uint32_t node, uint32_t port, const void *body, uint32_t bytes)
{
	if (!alt_clients.online || !body || !bytes) return false;
	for (unsigned i = 0; i < sizeof(qrtr_ports) / sizeof(qrtr_ports[0]); i++) {
		struct hakios_qrtr_port *q = &qrtr_ports[i];
		if (q->number && q->number == local && q->receive) {
			q->receive(q->context, node, port, body, bytes);
			return true;
		}
	}
	return false;
}

void
munch_alt_clients_online(bool published)
{
	uint32_t sms = 0, voice = 0, ipv6 = 0;
	__atomic_store_n(&x55_commcenter_online, published && alt_clients.native, __ATOMIC_RELEASE);
	if (!x55_sim_profile || alt_clients.online) return;
	alt_clients.online = x55_up = true;
	if (x55_bb_only) {
		x55_say("munch-x55: bridge only (munch_modem_sim=2): stock CommCenter owns DMS, SIM, data, SMS and voice\n");
		return;
	}
	/* Reserve a client range disjoint from the native QMUX bridge, host services and DSDS probes. */
	qrtr_next_port = 0x4300;
	dms_native = alt_clients.native;
	dms_target = alt_clients.native ? -1 : 0;
	dms_online_prep = false; /* Transport enters this loop only after its own ONLINE preparation. */
	dms_identity_requested = !alt_clients.native;
	dms_port = x55_qrtr_open(dms_receive, dms_server, NULL);
	(void)x55_qrtr_lookup(dms_port, 2, 0, 0);
	x55_sim_open();
	x55_loc_open();
	PE_parse_boot_argn("munch_modem_data", &x55_data_enabled, sizeof(x55_data_enabled));
	PE_parse_boot_argn("munch_modem_sms", &sms, sizeof(sms));
	PE_parse_boot_argn("munch_modem_voice", &voice, sizeof(voice));
	PE_parse_boot_argn("munch_modem_ipv6", &ipv6, sizeof(ipv6));
	alt_clients.sms = x55_data_enabled == 1 && sms == 1;
	alt_clients.voice = alt_clients.sms && voice == 1;
	alt_clients.ipv6 = ipv6 == 1;
	if (x55_data_enabled != 1) return;
	x55_rpc.client = x55_qrtr_open(x55_rpc_receive, x55_rpc_server, NULL);
	x55_rpc.voice_details = alt_clients.voice;
	(void)x55_qrtr_lookup(x55_rpc.client, 1, 0, 0);
	(void)x55_qrtr_lookup(x55_rpc.client, 0x1a, 0, 0);
	if (alt_clients.sms) {
		(void)x55_qrtr_lookup(x55_rpc.client, WMS_SERVICE, 0, 0);
		lck_mtx_lock(&x55_sms_lock);
		x55_sms.enabled = true;
		lck_mtx_unlock(&x55_sms_lock);
	}
	if (alt_clients.voice) {
		(void)x55_qrtr_lookup(x55_rpc.client, VOICE_SERVICE, 0, 0);
		x55_voice_reset();
	}
	__atomic_store_n(&x55_data_requested, 1, __ATOMIC_RELEASE);
	x55_data_state(MUNCH_DATA_WAITING);
}

void
munch_alt_clients_link(bool available)
{
	alt_clients.link = available;
	/* The reference transport negotiates QMAP and opens IP_HW0 once for all muxes. */
	x55_data_formatted = available;
}

/* The Mav Internet bearer is pdp_ip0. Its activation owns the lifetime
 * of the optional en1 session when stock CommCenter controls the radio. */
bool
munch_alt_clients_pdp(bool internet_active)
{
	alt_clients.internet_active = internet_active;
	return x55_data_enabled != 1 || __atomic_load_n(&x55_data_requested, __ATOMIC_ACQUIRE);
}

void
munch_alt_clients_lost(void)
{
	__atomic_store_n(&x55_commcenter_online, 0, __ATOMIC_RELEASE);
	x55_up = alt_clients.online = alt_clients.link = alt_clients.internet_active = false;
	x55_wds_lost = true;
	(void)x55_data_stop(false, 0);
	x55_data_state(MUNCH_DATA_UNAVAILABLE);
	__atomic_store_n(&x55_data_requested, 0, __ATOMIC_RELEASE);
	lck_mtx_lock(&x55_sms_lock);
	x55_sms.enabled = false;
	x55_sms.consumer_until = 0;
	lck_mtx_unlock(&x55_sms_lock);
	x55_sms_reset();
	x55_voice_reset();
	x55_loc_lost();
	dms_leave();
	dms_node = 0;
	dms_port = NULL;
	x55_rpc.client = NULL;
	bzero(x55_rpc.tlv, sizeof(x55_rpc.tlv));
	bzero(&x55_uim, sizeof(x55_uim));
	bzero(x55_sim_nas, sizeof(x55_sim_nas));
	bzero(x55_sim_dsd, sizeof(x55_sim_dsd));
	x55_sim_publish(false);
	bzero(qrtr_servers, sizeof(qrtr_servers));
	bzero(qrtr_ports, sizeof(qrtr_ports));
	alt_clients.next_sim = alt_clients.next_data = alt_clients.next_voice = alt_clients.next_ra = 0;
	alt_clients.bearer_uncertain = false;
}

bool
munch_alt_clients_input(uint32_t mux, const uint8_t *ip, uint32_t bytes)
{
	if (!alt_clients.online || !x55_tx.up || mux != (uint32_t)x55_tx.mux + 4u ||
	    bytes > x55_tx.mtu || !bytes || ip[0] >> 4 != x55_tx.family ||
	    x55_ip_length(ip, bytes, x55_tx.family) != bytes) return false;
	hakios_cell_receive(x55_tx.mux, ip, bytes);
	x55_data_rx++;
	return true;
}

uint32_t
munch_alt_clients_take(uint8_t *mux, uint8_t *ip, uint32_t capacity)
{
	uint32_t bytes = 0;
	lck_mtx_lock(&x55_tx_lock);
	if (x55_pdp_discard) {
		if (x55_tx.family == 4) x55_tx.tail = x55_tx.head;
		x55_pdp_discard = false;
	}
	if (x55_tx.up && x55_tx.tail != x55_tx.head && !(x55_tx.family == 4 && x55_pdp_holds)) {
		unsigned at = x55_tx.tail++ % X55_TX_SLOTS;
		/* en1 queues validated datagrams with the existing eight-byte QMAPv5 header.
		 * The native transport owns the four-byte wire header negotiated by WDA. */
		if (x55_tx.length[at] > 8 && x55_tx.length[at] - 8u <= capacity) {
			bytes = x55_tx.length[at] - 8u;
			memcpy(ip, x55_tx.packet[at] + 8, bytes);
			*mux = x55_tx.mux + 4;
			x55_data_tx++;
		}
	}
	lck_mtx_unlock(&x55_tx_lock);
	return bytes;
}

static void
munch_alt_clients_data(uint64_t now)
{
	uint8_t sub = x55_packet_subscription();
	bool requested = __atomic_load_n(&x55_data_requested, __ATOMIC_ACQUIRE) != 0;
	bool active = requested && (!alt_clients.native || alt_clients.internet_active);
	if (x55_tx.up && (!active || !alt_clients.link || x55_wds_lost || x55_data_subscription != sub)) {
		x55_data_state(MUNCH_DATA_STOPPING);
		alt_clients.bearer_uncertain = !x55_data_stop(true, UINT64_MAX);
		alt_clients.next_data = now;
	}
	if (alt_clients.bearer_uncertain) {
		x55_data_state(MUNCH_DATA_UNAVAILABLE);
		return;
	}
	if (active && !x55_tx.up && sub && alt_clients.link && now >= alt_clients.next_data) {
		x55_data_state(MUNCH_DATA_STARTING);
		int e = x55_data_start(UINT64_MAX, alt_clients.ipv6, sub);
		if (e == EINPROGRESS || (e && !x55_data_stop(true, UINT64_MAX))) {
			alt_clients.bearer_uncertain = true;
			x55_data_state(MUNCH_DATA_UNAVAILABLE);
			return;
		}
		alt_clients.next_data = x55_op_nanoseconds(NULL) + 5 * NSEC_PER_SEC;
		alt_clients.next_ra = 0;
	}
	x55_data_state(x55_tx.up ? MUNCH_DATA_ON : requested ? MUNCH_DATA_WAITING : MUNCH_DATA_OFF);
	if (x55_tx.up && x55_tx.family == 6 && now >= alt_clients.next_ra) {
		hakios_cell_announce6();
		alt_clients.next_ra = now + 20 * NSEC_PER_SEC;
	}
}

void
munch_alt_clients_tick(void)
{
	if (!alt_clients.online || !x55_up) return;
	uint64_t now = x55_op_nanoseconds(NULL);
	qrtr_fresh();
	dms_tick(now);
	if (now >= alt_clients.next_sim) {
		x55_sim_tick(now);
		alt_clients.next_sim = now + 50 * NSEC_PER_MSEC;
	}
	if (loc.client != NULL) loc_tick(now);
	if (!x55_rpc.client) return;
	if (alt_clients.sms) x55_sms_tick(now, UINT64_MAX);
	if (alt_clients.voice && dms_mode == 0) {
		uint8_t sub = x55_sim_status.selected;
		if (x55_voice_service_lost) {
			x55_voice_service_lost = false;
			x55_voice_reset();
		}
		if (sub && voice_subscription != sub && !voice_audio_wanted && now >= alt_clients.next_voice) {
			(void)x55_voice_bind(sub, UINT64_MAX);
			alt_clients.next_voice = now + 5 * NSEC_PER_SEC;
		}
		if (voice_subscription) {
			x55_voice_ims(now, UINT64_MAX);
			x55_voice_tick(now, UINT64_MAX, cellular_registered && voice_subscription == sub);
		}
	}
	munch_alt_clients_data(now);
}

static uint8_t *sfr;

static bool
x55_mission_channels(void)
{
	extern bool hakios_munch_modem_mission_l0(void);

	if (x55_mission_l0 && x55_sim_profile && !hakios_munch_modem_mission_l0()) {
		return false;
	}
	/* Stale contexts are retired by recovery before this point. */
	x55_mission_vote();
	{
		uint64_t sfr_iova = 0;

		sfr = x55_op_alloc(NULL, 0x2000, 4096, &sfr_iova);
		int error = sfr != NULL ? hk_mhi_sfr_config(&x55_mhi, sfr_iova, 0x2000) : ENOMEM;

		hakios_munch_modem_progress("mission SFR buffer result %d", error);
	}
	hakios_munch_modem_progress("mission MHI channels setup");
	if (hk_mhi_start_mission(&x55_mhi) != 0) {
		x55_say("munch-x55: mission: the mission's channels did not start\n");
		return false;
	}
	hakios_munch_modem_progress("mission MHI channels started: EE %u, MHISTATUS %#x",
	    device_ee(&x55_mhi), x55_op_read(NULL, MHI_REG_MHISTATUS));
	return true;
}

static void
x55_sfr_say(void)
{
	if (sfr == NULL) {
		return;
	}
	for (vm_offset_t line = (vm_offset_t)sfr; line < (vm_offset_t)sfr + 0x2000; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	static const char remotefs[] = "remotefs_sahara.c";
	for (unsigned i = 0; i <= 0x2000 - sizeof(remotefs) + 1; i++) {
		if (memcmp(sfr + i, remotefs, sizeof(remotefs) - 1) == 0) {
			x55_say("munch-x55: sfr: modem reported a remotefs Sahara failure\n");
			return;
		}
	}
	for (unsigned i = 0; i < 0x2000; i++) {
		if (sfr[i] != 0) {
			x55_say("munch-x55: sfr: modem supplied crash data\n");
			return;
		}
	}
}

static bool
x55_online_ready(void)
{
	if (x55_sim_profile) {
		/* UMI starts RF after a responsive DMS and the ESOC run-state signal. */
		return hakios_munch_modem_inputs() == 2;
	}
	if (hakios_munch_modem_inputs() != 2 || !x55_nas.connected || x55_nas.answers == 0 || tftp_reads_complete == 0) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(tftp_transfers) / sizeof(tftp_transfers[0]); i++) {
		if (tftp_transfers[i].port != NULL) {
			return false;
		}
	}
	/* alioth's DMS setup runs after QMI LOC is advertised. */
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		if (qrtr_servers[i].there && qrtr_servers[i].service == 0x10) {
			return true;
		}
	}
	return false;
}

bool hakios_munch_x55_mode_init(void);

bool
hakios_munch_x55_mode_init(void)
{
	uint32_t mode = 1, online = 0, online_prep = 1;

	if (x55_sim_profile) {
		dms_target = 0;
	}
	if (PE_parse_boot_argn("munch_modem_opmode", &mode, sizeof(mode))) {
		if (mode != 0 && mode != 1 && mode != 3) {
			x55_say("munch-x55: dms: unsupported operating mode %u, using low power (1)\n", mode);
			mode = 1;
		}
		dms_target = (int)mode;
	} else if (PE_parse_boot_argn("munch_modem_online", &online, sizeof(online))) {
		dms_target = online ? 0 : -1;
	}
	PE_parse_boot_argn("munch_modem_online_prep", &online_prep, sizeof(online_prep));
	dms_online_prep = dms_target == 0 && online_prep != 0;
	if (dms_online_prep) {
		x55_say("munch-x55: dms: guarded ONLINE waits for DMS GET and healthy pins%s\n",
		    x55_sim_profile ? "" : ", NAS, LOC and a completed TFTP read");
	}
	return dms_online_prep;
}

static bool
x55_mission(void)
{
	uint32_t seconds = x55_sim_profile ? 0 : 240;
	uint32_t telephony = 0, idle_ms = 0;
	uint32_t ipv6 = 0, sms = 0, voice = 0, voice_audio = 0;
	uint32_t cc = 0, baseband = 0, mode = 0;
	bool cc_attempted = false;
	uint64_t until, next_poll = 0, data_again = 0, next_ra = 0, voice_bind_again = 0;
	bool voice_probed = false, voice_started = false;
	uint64_t voice_audio_again = 0;
	uint64_t idle_after, last_event, serviced, report_at;
	uint64_t irq_report_at, heartbeat_at = 0, repoll_until = 0;
	uint32_t irq_first = 0, irq_waits = 0, irq_woken = 0;
	bool irq_on = false;
	unsigned budget = 0, naps = 0, looks = 0;
	bool nas_open = false, link_lost = false;
	int gpio_last = -1;

	hakios_munch_modem_watch_stage("mission handoff");
	hakios_munch_modem_progress("mission configuration");
	PE_parse_boot_argn("munch_commcenter", &cc, sizeof(cc));
	PE_parse_boot_argn("baseband", &baseband, sizeof(baseband));
	PE_parse_boot_argn("munch_modem", &mode, sizeof(mode));
	cc = cc == 1 && baseband == 1 && mode == 7 && x55_sim_profile &&
	    munch_commcenter_configured();
	__atomic_store_n(&x55_cc_mode, cc ? 1 : 0, __ATOMIC_RELEASE);
	PE_parse_boot_argn("munch_modem_sms", &sms, sizeof(sms));
	PE_parse_boot_argn("munch_modem_voice", &voice, sizeof(voice));
	PE_parse_boot_argn("munch_modem_voice_audio", &voice_audio, sizeof(voice_audio));
	PE_parse_boot_argn("munch_modem_ipv6", &ipv6, sizeof(ipv6));
	char flash_root[32];
	uint32_t saved_var = 0;
	PE_parse_boot_argn("var_store", &saved_var, sizeof(saved_var));
	if (saved_var != 0 || PE_parse_boot_arg_str("root_apfs", flash_root, sizeof(flash_root)) ||
	    PE_parse_boot_arg_str("var_hfs", flash_root, sizeof(flash_root))) {
		x55_data_enabled = 0;
		sms = voice = voice_audio = ipv6 = cc = 0;
	}
	x55_data_enabled = x55_data_enabled == 1 && x55_sim_profile;
	sms = sms == 1 && x55_data_enabled != 0;
	voice = voice == 1 && sms == 1;
	unsigned call_stage = munch_call_stage();
	bool call_sat = munch_call_sat_enabled();
	voice_audio = voice_audio == 1 && voice == 1 && call_stage == 0;
	PE_parse_boot_argn("munch_modem_secs", &seconds, sizeof(seconds));
	PE_parse_boot_argn("munch_modem_telephony", &telephony, sizeof(telephony));
	hakios_idle_arg("mdm_idle", &idle_ms, HAKIOS_IDLE_MDM);
	idle_ms = MIN(idle_ms, 100u);
	thread_set_thread_name(current_thread(), "x55-mission");
	/* The existing-modem bridge has no Apple PCI QMUX transport. Its
	 * CommCenter and the replacement provider use the local DMS client. */
	dms_identity_requested = x55_sim_profile || telephony != 0;
	gpio_last = hakios_munch_modem_sample_inputs();
	if (gpio_last < 0) {
		x55_say("munch-x55: gpio: MDM2AP pins could not be sampled as inputs\n");
	}

	PE_parse_boot_argn("munch_modem_tftp_harden", &tftp_harden, sizeof(tftp_harden));
	PE_parse_boot_argn("munch_modem_qrtr_rehello", &qrtr_rehello, sizeof(qrtr_rehello));
	bzero(qrtr_hello_sent, sizeof(qrtr_hello_sent));
	tftp_port_number = 0;
	if (!x55_mission_channels()) {
		return false;
	}
	if (x55_sim_profile && seconds == 0) {
		x55_say("munch-x55: mission: SIM and signal for the RAM session\n");
	}
	if (x55_data_enabled != 0) {
		x55_say("munch-x55: mission: IP_HW0 100/101 ready; WDS waits for confirmed ONLINE and registration\n");
	}
	if (dms_target < 0) {
		x55_say("munch-x55: dms: operating mode query only\n");
	} else {
		x55_say("munch-x55: dms: target mode %d (0 online, 1 low power, 3 offline)\n", dms_target);
	}
	{
		tftp_port = x55_qrtr_open(tftp_receive, NULL, NULL);
		tftp_port_number = tftp_port != NULL ? tftp_port->number : 0;
	}
	hakios_munch_modem_progress("mission QRTR service discovery");
	dms_port = x55_qrtr_open(dms_receive, dms_server, NULL);
	(void)x55_qrtr_lookup(dms_port, 2, 0, 0);
	if (x55_sim_profile) {
		x55_sim_open();
	} else if (hakios_nas_client_open(&x55_nas, &x55_qrtr_ops, x55_nas_changed, NULL) == 0) {
		nas_open = true;
	}
	x55_loc_open();
	if (x55_data_enabled != 0 || telephony != 0 || sms == 1 || voice == 1) {
		x55_rpc.client = x55_qrtr_open(x55_rpc_receive, x55_rpc_server, NULL);
		x55_rpc.voice_details = voice == 1;
		if (voice == 1 && x55_rpc.client != NULL) {
			x55_voice_reset();
			voice_mailbox_memory = 0;
			voice_mailbox_config.modem = 0;
			x55_voice_service_lost = x55_imsa_service_lost = false;
			(void)x55_qrtr_lookup(x55_rpc.client, VOICE_SERVICE, 0, 0);
			x55_ims.dcm = x55_qrtr_open(x55_ims_receive, NULL, NULL);
			(void)x55_qrtr_lookup(x55_ims.dcm, IMSA_SERVICE, 0, 0);
			(void)x55_qrtr_lookup(x55_ims.dcm, IMSS_SERVICE, 0, 0);
		}
		if (sms == 1 && dms_target == 0 && x55_rpc.client != NULL) {
			lck_mtx_lock(&x55_sms_lock);
			x55_sms.enabled = true;
			lck_mtx_unlock(&x55_sms_lock);
			(void)x55_qrtr_lookup(x55_rpc.client, WMS_SERVICE, 0, 0);
		}
		if (x55_data_enabled != 0 && x55_rpc.client != NULL) {
			(void)x55_qrtr_lookup(x55_rpc.client, 1, 0, 0);
			(void)x55_qrtr_lookup(x55_rpc.client, 0x1a, 0, 0);
			x55_data_rx = x55_data_tx = 0;
			x55_data_formatted = false;
			__atomic_store_n(&x55_data_requested, 1, __ATOMIC_RELEASE);
			x55_data_state(MUNCH_DATA_WAITING);
		}
	}
	last_event = x55_op_nanoseconds(NULL);
	until = x55_sim_profile && seconds == 0 ? UINT64_MAX : last_event + (uint64_t)seconds * NSEC_PER_SEC;
	idle_after = report_at = last_event + 60 * NSEC_PER_SEC;
	irq_report_at = idle_after + 60 * NSEC_PER_SEC;
	serviced = x55_mhi.serviced;
	if (idle_ms != 0) {
		irq_first = hakios_munch_modem_irq_count();
		irq_on = hakios_munch_modem_irq_ready();
		x55_say("munch-x55: mission: after 60 s, checks every %u ms once quiet for 20 ms (mdm_idle)\n", idle_ms);
	}
	x55_tearing_down = false;
	__atomic_store_n(&x55_stop_requested, false, __ATOMIC_RELEASE);
	__atomic_store_n(&x55_cellular_running, x55_data_enabled != 0, __ATOMIC_RELEASE);
	hakios_munch_modem_watch_stage("mission service");
	hakios_munch_modem_progress("mission service loop, DMS target %d", dms_target);
	while (x55_op_nanoseconds(NULL) < until && !__atomic_load_n(&x55_stop_requested, __ATOMIC_ACQUIRE)) {
		uint64_t now = x55_op_nanoseconds(NULL);
		if (now >= heartbeat_at) {
			hakios_munch_modem_heartbeat(x55_mhi.serviced);
			heartbeat_at = now + NSEC_PER_SEC;
		}
		uint32_t received = sahara_in.head;
		uint32_t irqs_before = 0;

		gpio_last = hakios_munch_modem_sample_inputs();
		if (dms_target == 0 && gpio_last >= 0 && (gpio_last & 1) != 0) {
			link_lost = true;
			x55_say("munch-x55: mission: MDM2AP_ERRFATAL asserted, ending service\n");
			break;
		}
		if (x55_op_read(NULL, 0) == 0xffffffffu) {
			link_lost = true;
			x55_say("munch-x55: mission: THE LINK WENT DOWN (the X55 restarted?)\n");
			break;
		}
		/* Snapshot before polling so an interrupt between the poll and sleep is observed. */
		if (irq_on) {
			irqs_before = hakios_munch_modem_irq_count();
		}
		bool saturated = x55_pump(x55_tx.up ? 8 : budget);
		saturated |= munch_call_qrtr_drain(false, x55_voice_forward);
		if (munch_call_codec_enabled()) {
			for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
				if (qrtr_servers[i].there && qrtr_servers[i].service == 9) {
					munch_call_codec_poll(qrtr_servers[i].node, qrtr_servers[i].port, now / 1000,
					    x55_voice_codec_send);
					break;
				}
			}
		}
		if (x55_mission_failed()) {
			link_lost = true;
			x55_say("munch-x55: mission: MHI failed, ending service\n");
			break;
		}
		dms_tick(x55_op_nanoseconds(NULL));
		if ((call_stage || call_sat) && dms_mode == 0) {
			bool satellite = call_sat && munch_call_sat_poll(false);
			if (call_stage) munch_call_link(satellite, mca_impl1_mailbox);
		}
		if (cc && !cc_attempted && dms_mode == 0) {
			cc_attempted = true;
			hakios_munch_modem_progress("DMS ONLINE, publishing CommCenter services");
			if (munch_commcenter_start()) {
				__atomic_store_n(&x55_commcenter_online, 1, __ATOMIC_RELEASE);
				hakios_munch_modem_progress("CommCenter readiness set");
			}
		}
		if (loc.client != NULL) {
			loc_tick(x55_op_nanoseconds(NULL));
		}
		if (x55_sim_profile && now >= next_poll) {
			next_poll = now + 50 * NSEC_PER_MSEC;
			x55_sim_tick(now);
		} else if (nas_open && x55_nas.connected && now >= next_poll) {
			next_poll = now + NSEC_PER_SEC;
			cellular_up = 1;
			(void)hakios_nas_client_poll(&x55_nas);
		}
		if (x55_data_enabled != 0 && x55_rpc.client != NULL) {
			uint8_t subscription = x55_packet_subscription();
			bool requested = __atomic_load_n(&x55_data_requested, __ATOMIC_ACQUIRE) != 0;

			if (x55_tx.up && (!requested || x55_wds_lost || x55_flow.failed ||
			    subscription != x55_data_subscription)) {
				x55_data_state(MUNCH_DATA_STOPPING);
				if (!x55_data_stop(true, until)) {
					x55_say("munch-x55: data: WDS STOP could not be confirmed, ending mission\n");
					break;
				}
				data_again = now + (requested ? 5 * NSEC_PER_SEC : 0);
			}
			if (!x55_tx.up && requested && subscription != 0 && now >= data_again) {
				x55_data_state(MUNCH_DATA_STARTING);
				int status = x55_data_start(until, ipv6 != 0, subscription);

				next_ra = 0;
				if (status == EINPROGRESS || (status != 0 && !x55_data_stop(true, until))) {
					x55_say("munch-x55: data: WDS outcome unknown, ending mission\n");
					break;
				}
				data_again = x55_op_nanoseconds(NULL) + 5 * NSEC_PER_SEC;
			}
			x55_data_state(x55_tx.up ? MUNCH_DATA_ON : requested ? MUNCH_DATA_WAITING : MUNCH_DATA_OFF);
		}
		if (sms == 1 && x55_rpc.client != NULL) {
			x55_sms_tick(now, until);
		}
		if (dms_target == 0 && dms_mode == 0 && cellular_registered && x55_rpc.client != NULL) {
			/* dekefake/hackios-op8pro 0ffc98e: read-only VOICE Get All Call Info.
			 * Retain no call details. The Munch satellite audio transport is separate.
			 */
			if (telephony != 0 && voice != 1 && !voice_probed) {
				int status = x55_rpc_call(9, 0x2f, NULL, 0, until, 2000);

				voice_probed = status != ENOENT;
				if (voice_probed) {
					x55_say("munch-x55: VOICE Get All Call Info result %d\n", status);
				}
			}
		}
		if (voice == 1 && dms_target == 0 && dms_mode == 0 && x55_rpc.client != NULL) {
			bool satellite = voice_audio == 1 && sat_poll();
			if (satellite && now >= voice_audio_again && !__atomic_load_n(&voice_dsp.running, __ATOMIC_ACQUIRE)) {
				voice_audio_again = now + 5 * NSEC_PER_SEC;
				x55_say("munch-x55: voice worker start status %d\n", voice_start_dsp() ? 0 : ENXIO);
			}
			if (x55_voice_service_lost) {
				x55_voice_service_lost = false;
				x55_voice_reset();
				__atomic_store_n(&voice_dsp.wanted, false, __ATOMIC_RELEASE);
			}
			if (x55_imsa_service_lost) {
				x55_imsa_service_lost = false;
				voice_ims_bound = false;
				voice_ims_again = 0;
			}
			uint8_t subscription = x55_sim_status.selected;
			uint8_t packet_subscription = x55_packet_subscription();
			if (packet_subscription != 0 && now >= data_again && !x55_data_formatted) {
				(void)x55_data_format(until);
				data_again = x55_op_nanoseconds(NULL) + 5 * NSEC_PER_SEC;
			}
			x55_ims_tick(packet_subscription, now, until);
			if (subscription != 0 && voice_subscription != subscription &&
			    !voice_audio_wanted && now >= voice_bind_again) {
				(void)x55_voice_bind(subscription, until);
				voice_bind_again = now + 5 * NSEC_PER_SEC;
			}
			if (voice_subscription != 0) {
				voice_started = true;
				x55_voice_ims(now, until);
				x55_voice_tick(now, until, cellular_registered && voice_subscription == subscription &&
				    (voice_audio != 1 || (satellite && __atomic_load_n(&voice_dsp.ready, __ATOMIC_ACQUIRE))));
			}
			__atomic_store_n(&voice_dsp.mute, voice_audio_muted, __ATOMIC_RELEASE);
			__atomic_store_n(&voice_dsp.wanted, satellite && voice_audio_wanted, __ATOMIC_RELEASE);
		} else if (voice_started) {
			voice_started = false;
			x55_voice_reset();
			__atomic_store_n(&voice_dsp.wanted, false, __ATOMIC_RELEASE);
		}
		if (x55_tx.up) {
			x55_data_ack();
			x55_data_drain();
			if (x55_tx.family == 6 && now >= next_ra) {
				hakios_cell_announce6();
				next_ra = now + 20 * NSEC_PER_SEC;
			}
		}
		if (irq_on && now >= irq_report_at) {
			uint32_t interrupts = hakios_munch_modem_irq_count() - irq_first;

			x55_say("munch-x55: mission: mdm_irq: %u waits, %u interrupt wakes, %u interrupts total, %llu MHI events, %u dropped\n",
			    irq_waits, irq_woken, interrupts, x55_mhi.serviced, __atomic_load_n(&sahara_in.dropped, __ATOMIC_RELAXED));
			if (interrupts == 0) {
				x55_say("munch-x55: mission: mdm_irq: no interrupt by the end of the first idle minute; keeping polling\n");
				hakios_munch_modem_irq_stop();
				irq_on = false;
			}
			irq_waits = irq_woken = 0;
			irq_report_at = now + 60 * NSEC_PER_SEC;
		}
		if (idle_ms == 0 || x55_tx.up) {
			x55_poll_pause(2);
			continue;
		}
		bool busy = x55_mhi.serviced != serviced || sahara_in.head != received;
		uint32_t pause_ms = 2;

		looks++;
		serviced = x55_mhi.serviced;
		if (busy) {
			last_event = now;
		} else if (now >= idle_after && now - last_event >= 20 * NSEC_PER_MSEC) {
			pause_ms = idle_ms;
			naps++;
		}
		/* Three RX rings share 16 packet slots. Budget both event descriptors and coalesced RX buffers. */
		budget = pause_ms > 2 || (budget != 0 && busy) ? 4 : 0;
		if (now >= report_at) {
			x55_say("munch-x55: mission: mdm_idle %u ms: %u idle waits, %u polls, %llu MHI events total\n",
			    idle_ms, naps, looks, serviced);
			report_at = now + 60 * NSEC_PER_SEC;
		}
		/* Voice and SMS have locally queued work that does not generate modem interrupts. */
		if (irq_on && now >= idle_after && !(dms_target == 0 && (voice == 1 || sms == 1))) {
			budget = 4;
			/* Cap continuous immediate repolls, including IRQs that wake before blocking. */
			now = x55_op_nanoseconds(NULL);
			if (repoll_until == 0) {
				repoll_until = now + 8 * NSEC_PER_MSEC;
			} else if (now >= repoll_until) {
				x55_poll_pause(1);
				repoll_until = x55_op_nanoseconds(NULL) + 8 * NSEC_PER_MSEC;
				continue;
			}
			/* A partially drained coalesced completion may need a repoll
			 * even though its event counter has yet to advance. */
			if (saturated || sahara_in.head - received >= SAHARA_QUEUE) {
				continue;
			}
			now = x55_op_nanoseconds(NULL);
			uint64_t wake_at = MIN(now + NSEC_PER_SEC, MIN(until, MIN(report_at, irq_report_at)));

			/* Bound the wait by work that needs servicing even if the modem goes quiet. */
			if (x55_sim_profile || (nas_open && x55_nas.connected)) {
				wake_at = MIN(wake_at, next_poll);
			}
			if (dms_waiting != 0) {
				wake_at = MIN(wake_at, dms_deadline);
			} else if (dms_port_number != 0 && !dms_set_due) {
				if (dms_again > now && (dms_mode < 0 || (dms_target >= 0 && dms_mode != dms_target))) {
					wake_at = MIN(wake_at, dms_again);
				}
				if (dms_identity_requested && !dms_imei_ready && dms_identity_attempts < 5 &&
				    dms_identity_again > now) {
					wake_at = MIN(wake_at, dms_identity_again);
				}
			}
			if (loc.port != 0) {
				if (loc.pending != 0) {
					wake_at = MIN(wake_at, loc.deadline);
				} else if (loc.restart) {
					wake_at = MIN(wake_at, loc.next);
				}
			}
			if (x55_data_enabled != 0 && data_again > now) {
				wake_at = MIN(wake_at, data_again);
			}
			if (wake_at > now) {
				uint32_t wait_ms = (uint32_t)((wake_at - now + NSEC_PER_MSEC - 1) / NSEC_PER_MSEC);

				irq_waits++;
				irq_woken += hakios_munch_modem_irq_wait(irqs_before, wait_ms);
				if (x55_op_nanoseconds(NULL) - now >= NSEC_PER_MSEC) {
					repoll_until = 0;
				}
			}
			continue;
		}
		repoll_until = 0;
		x55_poll_pause(pause_ms);
	}
	hakios_munch_modem_watch_stage("mission teardown");
	if (irq_on) {
		hakios_munch_modem_irq_stop();
	}
	hakios_munch_modem_progress("mission teardown, link lost %u", link_lost);
	if (cc_attempted) {
		__atomic_store_n(&x55_commcenter_online, 0, __ATOMIC_RELEASE);
		munch_commcenter_stop();
	}
	x55_tearing_down = true;
	if (call_stage) munch_call_link_down();
	munch_call_qrtr_down(false);
	munch_call_codec_reset();
	if (call_sat) munch_call_sat_reset();
	link_lost = link_lost || x55_mission_failed();
	if (voice == 1) {
		if (voice_started && !link_lost) {
			x55_voice_hangup(x55_op_nanoseconds(NULL) + NSEC_PER_SEC);
		}
		x55_voice_reset();
		__atomic_store_n(&voice_dsp.wanted, false, __ATOMIC_RELEASE);
		__atomic_store_n(&voice_dsp.stop, true, __ATOMIC_RELEASE);
		while (__atomic_load_n(&voice_dsp.running, __ATOMIC_ACQUIRE)) {
			if (!link_lost && !x55_mission_failed()) {
				x55_pump(0);
				if (voice_audio == 1) {
					(void)sat_poll();
				}
			}
			delay_for_interval(10, NSEC_PER_MSEC);
		}
		if (voice_audio == 1 && !call_sat) {
			munch_call_sat_reset();
		}
		x55_ims_stop(!link_lost, x55_op_nanoseconds(NULL) + 2 * NSEC_PER_SEC);
		x55_qrtr_close(x55_ims.dcm);
		bzero(&x55_ims, sizeof(x55_ims));
	}
	(void)x55_data_stop(!link_lost, x55_op_nanoseconds(NULL) + NSEC_PER_SEC);
	x55_data_state(MUNCH_DATA_UNAVAILABLE);
	__atomic_store_n(&x55_data_requested, 0, __ATOMIC_RELEASE);
	if (link_lost || x55_mission_failed()) {
		link_lost = true;
		x55_up = false;
	}
	if (sms == 1) {
		lck_mtx_lock(&x55_sms_lock);
		x55_sms.enabled = false;
		x55_sms.consumer_until = 0;
		lck_mtx_unlock(&x55_sms_lock);
		x55_sms_finish(!link_lost, x55_op_nanoseconds(NULL) + 3 * NSEC_PER_SEC);
	}
	if (!link_lost && x55_data_enabled && x55_rpc.client != NULL && dms_node != 0) {
		const uint32_t del[] = { 6, QRTR_US, x55_rpc.client->number, 0, 0 };
		(void)qrtr_out_packet(6, x55_rpc.client->number, dms_node, QRTR_CONTROL, del, sizeof(del));
	}
	x55_qrtr_close(x55_rpc.client);
	x55_rpc.client = NULL;
	memset(x55_rpc.tlv, 0, sizeof(x55_rpc.tlv));
	if (loc.client != NULL) {
		if (!link_lost && loc.port != 0 && loc.attempts != 0) {
			uint8_t tlv[4];
			unsigned n = loc_tlv(tlv, 1, 1, 1);
			uint64_t now = x55_op_nanoseconds(NULL);

			loc_send(LOC_STOP, tlv, n, now);
			while (loc.pending == LOC_STOP && x55_op_nanoseconds(NULL) - now < 100 * NSEC_PER_MSEC &&
			    x55_op_read(NULL, 0) != 0xffffffffu) {
				x55_pump(0);
				delay_for_interval(2, NSEC_PER_MSEC);
			}
		}
		gnss_set_state(GNSS_ENDED);
		x55_qrtr_close(loc.client);
		loc.client = NULL;
	}
	if (dms_online_prep && !dms_online_sent && dms_mode != 0) {
		x55_say("munch-x55: dms: guarded ONLINE ended without sending SET\n");
	}
	x55_sfr_say();
	x55_say("munch-x55: mission: over: tftp %u requests, %u served, %u refused\n", tftp_requests, tftp_served, tftp_refused);
	if (x55_sim_profile) {
		x55_say("munch-x55: SIM profile ended: %u datagrams in, %u out; selected line %u, registered %d, %d bars\n",
		    qrtr_in, qrtr_out, x55_sim_status.selected, cellular_registered, cellular_bars);
		x55_sim_publish(false);
		x55_qrtr_close(x55_uim.endpoint.client);
		for (unsigned i = 0; i < X55_SIM_LINES; i++) {
			x55_qrtr_close(x55_sim_nas[i].endpoint.client);
			x55_qrtr_close(x55_sim_dsd[i].endpoint.client);
		}
		bzero(&x55_uim, sizeof(x55_uim));
		bzero(x55_sim_nas, sizeof(x55_sim_nas));
		bzero(x55_sim_dsd, sizeof(x55_sim_dsd));
	} else {
		x55_say("munch-x55: mission: over: %u datagrams in, %u out, %u services; NAS %s, %u answers; registered %d, %d bars, %d dBm\n",
		    qrtr_in, qrtr_out, qrtr_server_count, x55_nas.connected ? "connected" : "NOT FOUND", x55_nas.answers, cellular_registered,
		    cellular_bars, cellular_dbm);
		if (nas_open) hakios_nas_client_close(&x55_nas);
	}
	x55_qrtr_close(dms_port);
	if (x55_sim_profile) dms_leave();
	x55_qrtr_close(tftp_port);
	tftp_port = NULL;
	tftp_port_number = 0;
	for (unsigned i = 0; i < sizeof(tftp_transfers) / sizeof(tftp_transfers[0]); i++) {
		if (tftp_transfers[i].port != NULL) {
			tftp_transfer_end(&tftp_transfers[i]);
		}
	}
	cellular_up = cellular_registered = cellular_bars = cellular_dbm = cellular_radio = 0;
	cellular_operator[0] = 0;
	__atomic_store_n(&x55_cellular_running, false, __ATOMIC_RELEASE);
	return !link_lost;
}
#else

void
munch_commcenter_hold_tx(__unused bool hold)
{
}

int
munch_commcenter_report_throughput(__unused const struct munch_pdp_throughput *rates)
{
	return ENODEV;
}

static bool
x55_mission(void)
{
	x55_say("munch-x55: mission: hakios.mpss.c is built: its cellular sysctls are in the way\n");
	return false;
}
#endif
