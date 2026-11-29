/*
 * Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/xnu/files/bsd/dev/alioth_mdm.c), APSL 2.0.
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
 * munch_modem_ipv6=1  Select an IPv6 PDN on IP_HW0 when modem data is enabled.
 * munch_modem_sms=1  Enable WMS for the Messages bridge once the modem is online.
 * munch_modem_voice=1  Enable circuit-switched call control for CallKit.
 * munch_modem_voice_audio=1  Add the ADSP satellite and loudspeaker path to call control.
 *
 * What the X55 is given: the files of the phone's firmware partition (fw-modem/sdx55m, devices/munch/pull-firmware.sh),
 * read from the system image in RAM. Its EFS image IDs (16, 17, 20) are served from synthetic zeroes. Nothing of
 * the phone's flash is touched.
 */
#include <sys/hakios.idle.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <machine/machine_routines.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <stdarg.h>

extern bool hakios_munch_modem_bar_live(vm_offset_t mapping, uint32_t offset);
extern void hakios_munch_modem_bhi_fingerprint(const char *label, const uint8_t *image, size_t size);
extern void hakios_munch_modem_bhi_before(void);
extern void hakios_munch_modem_bhi_after(uint64_t address, vm_offset_t va, uint64_t physical, size_t size, bool diagnostics);
extern void hakios_munch_modem_boot_status(const char *step, bool ok);
extern int hakios_munch_modem_inputs(void);
static bool manifest_enabled;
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
int	hk_mhi_power_up(struct hk_mhi *host);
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
	return (h->bhi != 0 ? rd(h, h->bhi + MHI_BHI_EXECENV) : ~0u);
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
static void
service_ring(struct hk_mhi *h, unsigned e, unsigned budget)
{
	struct hk_mhi_ring *r = &h->events[e];
	uint8_t *ctx = event_context(h, e);
	bool told_mission = false, told_error = false, told_rddm = false;
	unsigned processed = 0;

	if (h->event_busy[e]) {
		h->event_again[e] = true;
		return;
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

static void
service_all(struct hk_mhi *h, unsigned budget)
{
	service_bhi(h);
	if (h->channel_doorbells != 0) {		/* (the rings are the device's to write once the MMIO is set up) */
		for (unsigned e = 0; e < h->config.event_count; e++) {
			if (!h->config.events[e].offload) {
				service_ring(h, e, budget);
			}
		}
	}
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

/* The device's contexts and doorbells, given the device in READY. */
static void
setup_mmio(struct hk_mhi *h)
{
	uint32_t cfg;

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
	cfg = rd(h, MHI_REG_MHICFG);
	wr(h, MHI_REG_MHICFG, (cfg & 0x0000ffffu) | h->config.event_count << 16 | h->config.hw_event_rings << 24);	/* event rings, the last hw_event_rings of them the hardware's (NER, NHWER) */
}

/* MHICTRL.RESET, and until the device has cleared it. 0, or ETIMEDOUT. */
static int
device_reset(struct hk_mhi *h)
{
	wr(h, MHI_REG_MHICTRL, MHI_CTRL_RESET);
	return (wait_for(h, reset_done, h->config.timeout_ms));
}

int
hk_mhi_power_up(struct hk_mhi *h)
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
	h->mission = h->failed = h->mission_told = false;
	h->wakes = 0;
	h->channel_doorbells = h->event_doorbells = 0;
	h->bhi = rd(h, MHI_REG_BHIOFF);
	h->bhie = rd(h, MHI_REG_BHIEOFF);
	if (h->bhi == 0xffffffffu || h->bhi == 0 || (h->bhie == 0 && !h->config.no_bhie)) {
		say(h, "mhi: the device has no BHI (BHIOFF %#x, BHIEOFF %#x): it does not answer", h->bhi, h->bhie);
		error = ENODEV;
		goto out;
	}
	for (uint32_t at = MHI_BHIE_RXVECADDR_LOW; at < MHI_BHIE_RXVECSTATUS; at += 4) {
		wr(h, h->bhie + at, 0);			/* (no crash dump is asked for) */
	}
	wr(h, h->bhi + MHI_BHI_INTVEC, 0);
	ee = device_ee(h);
	status = rd(h, MHI_REG_MHISTATUS);
	h->ee = ee;
	h->state = status >> 8 & 0xff;
	say(h, "mhi: power-up: EE %u, state %#x (MHISTATUS %#x)", ee, h->state, status);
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
	wr(h, h->bhi + MHI_BHI_IMGTXDB, transaction(h));
	if (manifest_enabled) {
		h->bhi_started = now_ms(h);
		h->bhi_last_status = rd(h, h->bhi + MHI_BHI_STATUS);
		h->bhi_status_changes = 0;
		say(h, "mhi: BHI rung at %#llx for %zu bytes, initial status %#x",
		    (unsigned long long)h->image_address, bhi_size, h->bhi_last_status);
	}
	loaded = wait_for(h, bhi_done, h->config.timeout_ms) == 0 && (rd(h, h->bhi + MHI_BHI_STATUS) >> 30) == 2;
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
	h->powered = h->mission = h->mission_told = false;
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

int
hk_mhi_wake_get(struct hk_mhi *h)
{
	int error = 0;

	h->ops->lock(h->context);
	if (!h->powered || h->channel_doorbells == 0) {
		h->ops->unlock(h->context);
		return (0);
	}
	if (h->wakes++ == 0) {
		doorbell(h, h->channel_doorbells + 8 * MHI_WAKE_DOORBELL, 1);
	}
	if (h->state == HK_MHI_STATE_M3) {
		;				/* (suspended: hk_mhi_resume() is what brings it back) */
	} else if (h->state != HK_MHI_STATE_M0) {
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
	if (kmem_alloc(kernel_map, &va, size, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		x55_say("munch-x55: no %lu KB of memory\n", (unsigned long)(size >> 10));
		return NULL;
	}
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
	(void)size;             /* (the window is handed out upwards and given back whole, with the SMMU context) */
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

static void
x55_op_pause(void *context, unsigned microseconds)
{
	(void)context;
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
} sahara_in;

static void
x55_op_receive(void *context, unsigned channel, const void *data, size_t length)
{
	uint32_t at = sahara_in.head % SAHARA_QUEUE;

	(void)context;
	if (sahara_in.head - sahara_in.tail >= SAHARA_QUEUE) {
		x55_say("munch-x55: mhi: a packet of %zu bytes on channel %u dropped\n", length, channel);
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

#define X55_BHI_MAX 0x200000
#define X55_MANIFEST_MAX 4096
#define X55_SAHARA_REQUEST_MAX (256u << 20)
#define X55_SAHARA_PROGRESS (8u << 20)
#define X55_SAHARA_QUIET_NS (5ull * NSEC_PER_SEC)
#define X55_EMPTY_EFS_SIZE (8u << 20)
#define SAHARA_MAP_MAX 32

static char bhi_name[40];
static struct { uint32_t id; char name[sizeof(bhi_name)]; } images[SAHARA_MAP_MAX];
static unsigned image_count;

static bool
empty_efs(uint32_t id)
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

/* fw/sdx55m/sahara.txt: "bhi FILE", "ID FILE", "ID zero" for empty EFS, and '#' comments. */
static bool
config_load(void)
{
	uint64_t size = 0;
	const char *text = (const char *)hakios_image_file("fw/sdx55m", "sahara.txt", &size, NULL), *end;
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
		    (empty_efs(id) ? (length != 4 || memcmp(name, "zero", 4)) : !firmware_name(name, length))) {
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
	*size = 0;
	/* The image cache owns this buffer for the lifetime of the RAM image. */
	return hakios_image_file("fw/sdx55m", name, size, NULL);
}

static const uint8_t *
mdm_image(uint32_t id, const char **name, uint64_t *size)
{
	for (unsigned i = 0; i < image_count; i++) {
		if (images[i].id == id) {
			const uint8_t *data;

			*name = images[i].name;
			if (empty_efs(id)) {
				*size = X55_EMPTY_EFS_SIZE;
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
		name = bhi_name;
	}
	*sbl = image_named(name, sbl_size);
	if (*sbl == NULL || *sbl_size < 4 || *sbl_size > X55_BHI_MAX) {
		x55_say("munch-x55: 4: missing or invalid BHI image in fw/sdx55m\n");
		return false;
	}
	if (manifest_enabled) {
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
static unsigned sahara_mapped = 17;
static const char *const sahara_candidates[] = { "apdp.mbn", "sec.elf", "acdb.mbn", "apps.mbn" };

static struct {
	uint32_t served_images;
	uint64_t bytes;
	bool done, finished;
	uint32_t unknown, active_id;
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
	if (sahara_send(packet, 8 + 4 * count) != 0) {
		x55_say("munch-x55: sahara: sending command %u failed\n", cmd);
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
	const bool synthetic = empty_efs(id);
	const char *file = NULL;
	const uint8_t *image = NULL;
	uint64_t size = 0;
	uint64_t sent = 0;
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
		if (synthetic) {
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
	if (image == NULL && !synthetic) {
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

static void
sahara_packet(const uint8_t *p, uint32_t length)
{
	const uint32_t *w = (const uint32_t *)p;

	if (length < 8) {
		return;
	}
	if (manifest_enabled && w[1] != length) {
		goto invalid;
	}
	switch (w[0]) {
	case SAHARA_HELLO: {
		uint32_t reply[10] = { 2, 1, 0 };

		if (length < 24 || (manifest_enabled &&
		    (length != 48 || w[3] > 2 || (w[5] != 0 && w[5] != 1 && w[5] != 3)))) {
			goto invalid;
		}
		reply[3] = w[5];
		x55_say("munch-x55: sahara: HELLO: version %u (compatible from %u), command packets up to %u bytes, mode %u\n", w[2], w[3], w[4], w[5]);
		sahara_word_packet(SAHARA_HELLO_RESP, reply, 10);
		break;
	}
	case SAHARA_READ_DATA:
		if (length < 20 || (manifest_enabled && length != 20)) {
			goto invalid;
		}
		sahara_read_data(w[2], w[3], w[4]);
		break;
	case SAHARA_READ_DATA64:
		if (length < 32 || (manifest_enabled && (length != 32 || w[3] != 0))) {
			goto invalid;
		}
		sahara_read_data(w[2], (uint64_t)w[5] << 32 | w[4], (uint64_t)w[7] << 32 | w[6]);
		break;
	case SAHARA_END_IMAGE_TX:
		if (length < 16 || (manifest_enabled && (length != 16 ||
		    (sahara.active_name != NULL && w[2] != sahara.active_id)))) {
			goto invalid;
		}
		x55_say("munch-x55: sahara: image %u ends with status %u\n", w[2], w[3]);
		if (manifest_enabled) {
			sahara.active_name = NULL;
			sahara.active_data = NULL;
			sahara.active_size = 0;
		}
		if (w[3] == 0) {
			sahara.served_images++;
			sahara_word_packet(SAHARA_DONE, NULL, 0);
		} else if (!manifest_enabled) {
			sahara.done = true;
		}
		break;
	case SAHARA_DONE_RESP:
		if (length < 12 || (manifest_enabled && length != 12)) {
			goto invalid;
		}
		x55_say("munch-x55: sahara: DONE answered: image transfer status %u (0: more images, 1: complete)\n", w[2]);
		if (manifest_enabled ? w[2] == 1 : w[2] != 0) {
			sahara.finished = true;
		}
		break;
	case SAHARA_RESET_RESP:
		break;
	case SAHARA_CMD_READY: {
		uint32_t mode = 0;

		x55_say("munch-x55: sahara: command mode ready: switched to image transfer\n");
		sahara_word_packet(SAHARA_CMD_SWITCH_MODE, &mode, 1);
		break;
	}
	case SAHARA_MEM_DEBUG:
	case SAHARA_64BIT_MEM_DEBUG:
		x55_say("munch-x55: sahara: the X55 offers a crash dump: not taken, it is asked to reset\n");
		sahara_word_packet(SAHARA_RESET, NULL, 0);
		sahara.done = true;
		break;
	default:
		x55_say("munch-x55: sahara: UNEXPECTED command %u, %u bytes\n", w[0], length);
		if (manifest_enabled) {
			goto invalid;
		}
		break;
	}
	return;

invalid:
	x55_say("munch-x55: sahara: invalid command %u (%u bytes)\n", w[0], length);
	if (manifest_enabled) {
		sahara_word_packet(SAHARA_RESET, NULL, 0);
	}
	sahara.done = true;
}

/*
 * The X55, in its boot ROM (EE PBL), with its MSI on and our SMMU context for its stream (hakios.munch_modem.c has done
 * both): MHI brought up through BHI and its SBL, the Sahara channels started, and the images served until it has them all,
 * fails, or `seconds` pass; then `watch` seconds of what it does. The MHI configuration is the device tree's (qcom,mhi@0),
 * as the OnePlus 8 Pro's port has it; only the Sahara pair is started.
 */
bool hakios_munch_x55_sahara(vm_offset_t bar, const uint8_t *sbl, uint64_t size, unsigned seconds, unsigned watch,
    unsigned level, vm_offset_t (*cycle)(void));
static void x55_mission(vm_offset_t (*cycle)(void));

bool
hakios_munch_x55_sahara(vm_offset_t bar, const uint8_t *sbl, uint64_t size, unsigned seconds, unsigned watch,
    unsigned level, vm_offset_t (*cycle)(void))
{
	static const struct { uint32_t elements, vector, intmod; bool offload; } rings[17] = {
		{ 32, 1, 0, false }, { 256, 2, 0, false }, { 256, 3, 0, false }, { 256, 4, 0, false }, { 512, 0, 5, true }, { 512, 0, 5, true },
		{ 64, 0, 0, false }, { 1024, 5, 5, false }, { 2048, 6, 5, false }, { 0, 0, 0, true }, { 1024, 7, 5, false }, { 0, 0, 0, true },
		{ 0, 0, 0, true }, { 0, 0, 0, true }, { 0, 0, 0, true }, { 1024, 8, 1, false }, { 1024, 9, 0, false },
	};
	static struct hk_mhi_config cfg;
	uint64_t until, last_packet;

	x55_bar = bar;
	x55_up = true;
	memset(&cfg, 0, sizeof(cfg));
	memset(&x55_mhi, 0, sizeof(x55_mhi));
	memset(&sahara, 0, sizeof(sahara));
	sahara_in.head = sahara_in.tail = 0;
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
		if (x55_data_enabled != 0) {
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
		cfg.channels[cfg.channel_count++] = (struct hk_mhi_channel_config){ .number = 32, .elements = 16, .event_ring = 3, .inbound = false, .ee_mask = 1u << 2 };
		cfg.channels[cfg.channel_count++] = (struct hk_mhi_channel_config){ .number = 33, .elements = 16, .event_ring = 3, .inbound = true, .ee_mask = 1u << 2 };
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
	if (hk_mhi_init(&x55_mhi, &x55_ops, NULL, &cfg) != 0 || hk_mhi_power_up(&x55_mhi) != 0) {
		x55_say("munch-x55: mhi: the X55 did not come up through its SBL (EE %u, state %#x, MHISTATUS %#x)\n", x55_mhi.ee,
		    x55_mhi.state, x55_op_read(NULL, MHI_REG_MHISTATUS));
		if (manifest_enabled) {
			hakios_munch_modem_boot_status("4: MHI", false);
		}
		x55_up = false;
		return false;
	}
	if (manifest_enabled) {
		hakios_munch_modem_boot_status("4: MHI", true);
	}
	last_packet = x55_op_nanoseconds(NULL);
	for (until = last_packet + (uint64_t)seconds * NSEC_PER_SEC;
	    x55_op_nanoseconds(NULL) < until && !sahara.done && !sahara.finished;) {
		if (x55_op_read(NULL, 0) == 0xffffffffu) {
			x55_say("munch-x55: sahara: the link is down (the X55 restarted?)\n");
			break;
		}
		hk_mhi_interrupt(&x55_mhi, -1);
		while (sahara_in.tail != sahara_in.head && !sahara.done && !sahara.finished) {
			uint32_t at = sahara_in.tail % SAHARA_QUEUE;

			__asm__ volatile ("dmb ish" ::: "memory");
			if (sahara_in.channel[at] == 3) {
				sahara_packet(sahara_in.data[at], sahara_in.length[at]);
				last_packet = x55_op_nanoseconds(NULL);
			}
			sahara_in.tail++;
		}
		if (manifest_enabled && !sahara.done && !sahara.finished &&
		    x55_op_nanoseconds(NULL) - last_packet >= X55_SAHARA_QUIET_NS) {
			x55_say("munch-x55: sahara: no boot packet in 5 seconds\n");
			break;
		}
		delay_for_interval(500, NSEC_PER_USEC);
	}
	x55_say("munch-x55: sahara: %s: %u images, %llu KB served%s\n", sahara.finished ? "ALL IMAGES TAKEN" : sahara.done ? "stopped" :
	    "out of time", sahara.served_images, sahara.bytes >> 10, sahara.unknown ? " (an unknown image was asked for)" : "");
	if (manifest_enabled) {
		x55_say("munch-x55: 5: Sahara ended in EE %u with %llu events and %u link requests\n",
		    x55_mhi.ee, x55_mhi.serviced, x55_mhi.bandwidth_requests);
		hakios_munch_modem_boot_status("5: Sahara", sahara.finished);
	}
	if (sahara.finished && level >= 7 && cycle != NULL) {
		x55_mission(cycle);
	} else if (sahara.finished) {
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
			delay_for_interval(20, NSEC_PER_MSEC);
		}
	}
	hk_mhi_power_down(&x55_mhi);
	x55_up = false;
	return sahara.finished;
}

/* ================================ THE MISSION: QRTR, DMS and NAS (munch_modem=7) ================================ */

/*
 * After Sahara the X55 runs its mission (EE AMSS). As Android does (mhi_qcom.c's MHI_CB_EE_MISSION_MODE, and as the
 * OnePlus 8 Pro's port found: without it the X55 resets itself some 2.5 s later), MHI goes to M3, the endpoint to D3hot,
 * the link down and up again (hakios.munch_modem.c's cycle), MHI back to M0; then the mission's channels start, and
 * QRTR runs on 20/21 (and 32/33): the X55's services are announced to a router of ours (node 1, as Android's) -- the
 * one of hakios.mpss.c, on MHI here -- and hakios.nas.c's client asks NAS for the serving system and the signal every
 * second; what it says goes to sysctl kern.hakios.cellular_*, which SpringBoard's status bar shows (inject_sb.c). DMS is
 * asked for low power by default (munch_modem_opmode sets the mode). Nothing else is asked of it: no SIM PIN, no call, no
 * data session; nothing personal (no IMEI, no number) is read or printed.
 */
#ifndef HAKIOS_MODEM            /* (hakios.mpss.c, the SM7325's modem, has these when it is built; never on this phone) */
#include <sys/kauth.h>
#include <sys/hakios.gnss.h>
#include <sys/hakios.ipa.h>
#include <sys/hakios.sms.h>
#include <sys/hakios.voice.h>
#include <sys/hakios.audio.h>
#include <sys/proc.h>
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

static struct hakios_qrtr_port qrtr_ports[8];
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
	if (h.type == QRTR_RESUME_TX) {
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

#define DMS_GET_IDS             0x25
#define DMS_GET_OPERATING_MODE  0x2d
#define DMS_SET_OPERATING_MODE  0x2e

static struct hakios_qrtr_port *dms_port;
static uint32_t dms_node, dms_port_number;
static int dms_mode = -1, dms_target = 1;
static uint16_t dms_transaction, dms_waiting;
static uint64_t dms_deadline, dms_again;
static bool dms_set_due, dms_online_prep, dms_online_sent;
static bool x55_online_ready(void);

/* Private in-memory transport to the signed telephony daemon. */
#define DMS_IMEI_DIGITS 15
static LCK_MTX_DECLARE(dms_identity_lock, &x55_lck_grp);
static char dms_imei[DMS_IMEI_DIGITS];
static bool dms_identity_requested, dms_imei_ready;
static unsigned dms_identity_attempts;
static uint64_t dms_identity_again;

static int
munch_imei_sysctl(__unused struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	char imei[DMS_IMEI_DIGITS];
	int error = ENOENT;

	if (req->newptr != USER_ADDR_NULL || !kauth_cred_issuser(kauth_cred_get()) ||
	    !IOCurrentTaskHasEntitlement("com.hakios.modem.identity-read")) {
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
	const uint8_t *m = data, *imei = NULL;
	uint16_t message, bytes;
	uint32_t result = ~0u, error = ~0u;
	int mode = -1;

	(void)context;
	if (length < 7 || m[0] != 2 || node != dms_node || port != dms_port_number || dms_waiting == 0 ||
	    (uint16_t)(m[1] | m[2] << 8) != dms_transaction) {
		return;
	}
	message = (uint16_t)(m[3] | m[4] << 8);
	bytes = (uint16_t)(m[5] | m[6] << 8);
	if (message != dms_waiting || bytes > length - 7) {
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
			result = (uint32_t)(m[at + 3] | m[at + 4] << 8);
			error = (uint32_t)(m[at + 5] | m[at + 6] << 8);
		} else if (m[at] == 1 && size == 1 && message == DMS_GET_OPERATING_MODE) {
			mode = m[at + 3];
		} else if (message == DMS_GET_IDS && m[at] == 0x11 && size == DMS_IMEI_DIGITS) {
			imei = m + at + 3;
		}
		at += 3 + size;
	}
	dms_waiting = 0;
	if (message == DMS_GET_OPERATING_MODE) {
		dms_mode = result == 0 ? mode : -1;
		dms_set_due = dms_target >= 0 && dms_mode != dms_target;
		x55_say("munch-x55: dms: GET 0x2d: result %u, error %u%s, mode %d\n", result, error,
		    result == 1 && error == 74 ? " (information unavailable)" : "", dms_mode);
	} else if (message == DMS_GET_IDS) {
		if (dms_identity_requested && result == 0 && imei != NULL) {
			dms_keep_imei(imei);
		}
	} else {
		x55_say("munch-x55: dms: SET 0x2e mode %d: result %u, error %u\n", dms_target, result, error);
		if (dms_target == 0 && result == 0) {
			dms_again = 0; /* Confirm ONLINE before WDS or VOICE. */
		}
	}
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
		dms_port_number = 0;
		dms_mode = -1;
		dms_waiting = 0;
		dms_again = 0;
		dms_set_due = false;
		dms_identity_attempts = 0;
		dms_identity_again = 0;
		lck_mtx_lock(&dms_identity_lock);
		bzero(dms_imei, sizeof(dms_imei));
		dms_imei_ready = false;
		lck_mtx_unlock(&dms_identity_lock);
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
	if (dms_port_number == 0 || (dms_waiting != 0 && now < dms_deadline)) {
		return;
	}
	if (dms_waiting != 0) {
		if (dms_waiting != DMS_GET_IDS) {
			x55_say("munch-x55: dms: no reply to %#x in 2 s\n", dms_waiting);
		}
		if (dms_waiting == DMS_GET_OPERATING_MODE && dms_target == 0) {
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
		if (dms_online_sent) {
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
	} else if (now >= dms_again && (dms_mode < 0 || (dms_target >= 0 && dms_mode != dms_target))) {
		dms_again = now + 20 * NSEC_PER_SEC;
		dms_request(DMS_GET_OPERATING_MODE, NULL, 0, now);
	} else if (dms_identity_requested && !dms_imei_ready && dms_identity_attempts < 5 && now >= dms_identity_again) {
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
		    (dms_waiting != 0 && dms_waiting != DMS_GET_IDS))) {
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
	tftp_cache[free_slot].data = hakios_image_file("fw", name, &tftp_cache[free_slot].size, NULL);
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
 * munch_modem_tftp_harden=1  Restrict writes to /readwrite/ and reclaim stalled slots under load.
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
	bool writing, borrowed;                 /* borrowed data belongs to the firmware cache */
	uint8_t *written;                       /* a write: what has come, up to TFTP_WRITE_MAX */
	uint32_t written_size, expected;
	char name[96];
};
static struct tftp_transfer tftp_transfers[4];

/* What the modem writes, kept for the run (it reads some of it back); not on the storage. */
#define TFTP_WRITE_MAX          (1u << 20)
static struct {
	char name[96];
	uint8_t *data;
	uint32_t size;
} tftp_files[8];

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
	if (t->data != NULL && !t->borrowed) {
		uint8_t *data = __DECONST(uint8_t *, t->data);

		kfree_data(data, t->size != 0 ? t->size : 1);
	}
	t->data = NULL;
	if (t->written != NULL) {
		kfree_data(t->written, TFTP_WRITE_MAX);
		t->written = NULL;
	}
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

		if (block != t->expected) {
			tftp_error(t->port, node, port, TFTP_EBADOP, "block out of sequence");
			tftp_transfer_end(t);
			return;
		}
		if (n > TFTP_WRITE_MAX - t->written_size) {
			tftp_error(t->port, node, port, 3, "too much");
			tftp_transfer_end(t);
			return;
		}
		memcpy(t->written + t->written_size, m + 4, n);
		t->written_size += (uint32_t)n;
		t->active_at = x55_op_nanoseconds(NULL);
		t->expected++;
		if (block % t->wsize == 0 || n < t->blksize) {
			x55_qrtr_send(t->port, node, port, ack, sizeof(ack));
		}
		if (n < t->blksize) {
			/* the last block: the file is kept, under its name, for the run */
			unsigned f, free_slot = 8;

			for (f = 0; f < 8; f++) {
				if (tftp_files[f].data != NULL && strcmp(tftp_files[f].name, t->name) == 0) {
					break;
				}
				if (tftp_files[f].data == NULL && free_slot == 8) {
					free_slot = f;
				}
			}
			if (f == 8) {
				f = free_slot;
			}
			if (f < 8) {
				if (tftp_files[f].data != NULL) {
					kfree_data(tftp_files[f].data, tftp_files[f].size != 0 ? tftp_files[f].size : 1);
				}
				tftp_files[f].data = kalloc_data(t->written_size ? t->written_size : 1, Z_WAITOK);
				if (tftp_files[f].data != NULL) {
					memcpy(tftp_files[f].data, t->written, t->written_size);
					tftp_files[f].size = t->written_size;
					strlcpy(tftp_files[f].name, t->name, sizeof(tftp_files[f].name));
				}
			}
			x55_say("munch-x55: tftp: write complete: %u bytes, retained %d\n", t->written_size, f < 8);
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
	if (writing && (strlen(name) >= sizeof(t->name) || (tftp_harden != 0 && !readwrite))) {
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
		t->written = kalloc_data(TFTP_WRITE_MAX, Z_WAITOK);
		t->port = t->written == NULL ? NULL : x55_qrtr_open(tftp_transfer_receive, NULL, t);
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
		strlcpy(t->name, name, sizeof(t->name));
		x55_say("munch-x55: tftp: write into RAM, block size %u, window %u\n", blksize, wsize);
		if (!options) {
			uint8_t ack[4] = { 0, TFTP_ACK, 0, 0 };

			x55_qrtr_send(t->port, node, port, ack, sizeof(ack));
			return;
		}
		size = 0;
		goto oack;
	}
	/* A read of a retained write owns a snapshot, since a later write can replace the entry. */
	bzero(t, sizeof(*t));
	file = NULL;
	for (unsigned f = 0; f < 8 && file == NULL && (tftp_harden == 0 || readwrite); f++) {
		if (tftp_files[f].data != NULL && strcmp(tftp_files[f].name, name) == 0) {
			size = tftp_files[f].size;
			uint8_t *copy = kalloc_data(size != 0 ? size : 1, Z_WAITOK);

			if (copy == NULL) {
				tftp_error(tftp_port, node, port, TFTP_ENOENT, "no transfer buffer");
				tftp_refused++;
				return;
			}
			memcpy(copy, tftp_files[f].data, size);
			file = copy;
		}
	}
	if (file == NULL) {
		const char *path = tftp_file_of(name);

		if (path != NULL && snprintf(fwname, sizeof(fwname), "image/%s", path) < (int)sizeof(fwname)) {
			file = root_file(fwname, &size);
			t->borrowed = true;
		}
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
	strlcpy(t->name, name, sizeof(t->name));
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
enum { EFS_IDLE, EFS_TABLE, EFS_REGION };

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
		efs.state = EFS_IDLE;
		efs_send(reset, 8);
	}
}

static void
efs_packet(const uint8_t *p, uint32_t length)
{
	const uint32_t *w = (const uint32_t *)p;

	if (efs.state == EFS_TABLE || efs.state == EFS_REGION) {
		uint32_t take = length < efs.want - efs.got ? length : efs.want - efs.got;

		if (efs.state == EFS_TABLE) {
			memcpy(efs.table + efs.got, p, take < sizeof(efs.table) - efs.got ? take : sizeof(efs.table) - efs.got);
		} else {
			efs.bytes += take;
		}
		efs.got += take;
		if (efs.got < efs.want) {
			return;
		}
		if (efs.state == EFS_TABLE) {
			uint32_t entry_size = efs.is64 ? 64 : 52;

			efs.entries = efs.table_length / entry_size;
			efs.entries = efs.entries > 16 ? 16 : efs.entries;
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
	if (length < 8) {
		return;
	}
	if (efs.logged++ < 20) {
		x55_say("munch-x55: efs: command %u, %u bytes\n", w[0], length);
	}
	switch (w[0]) {
	case SAHARA_HELLO: {
		uint32_t reply[12] = { SAHARA_HELLO_RESP, 0x30, 2, 1, 0, w[5], 0, 0, 0, 0, 0, 0 };

		efs_send(reply, 0x30);
		break;
	}
	case SAHARA_MEM_DEBUG:
	case SAHARA_64BIT_MEM_DEBUG: {
		uint64_t address, table_length;

		if (manifest_enabled) {
			const uint32_t reset[2] = { SAHARA_RESET, 8 };

			efs_send(reset, sizeof(reset));
			break;
		}
		efs.is64 = w[0] == SAHARA_64BIT_MEM_DEBUG;
		address = efs.is64 ? ((uint64_t)w[3] << 32 | w[2]) : w[2];
		table_length = efs.is64 ? ((uint64_t)w[5] << 32 | w[4]) : w[3];
		efs.table_length = table_length > sizeof(efs.table) ? (uint32_t)sizeof(efs.table) : (uint32_t)table_length;
		efs.want = efs.table_length;
		efs.got = 0;
		efs.bytes = 0;
		efs.state = EFS_TABLE;
		efs_read(address, efs.table_length);
		break;
	}
	default:
		break;
	}
}

/* ---- NAS: what the status bar shows ---- */

static struct hakios_nas_client x55_nas;

static void
x55_nas_changed(void *context, const struct hakios_nas_state *state)
{
	(void)context;
	cellular_up = 1;
	cellular_registered = state->registered;
	snprintf(cellular_operator, sizeof(cellular_operator), "%s", state->registered ? state->operator_name : "");
	cellular_bars = state->bars;
	cellular_dbm = state->has_signal ? state->dbm : 0;
	cellular_radio = state->has_signal ? state->radio_interface : 0;
	x55_say("munch-x55: nas: %s (%u-%u); signal %s%d dBm (radio %u): %u BARS\n",
	    state->registered ? "registered" : "not registered", state->mcc, state->mnc,
	    state->has_signal ? "" : "none read, ", state->has_signal ? state->dbm : 0, state->radio_interface, state->bars);
}

/*
 * dekefake/hackios-op8pro befec8d / 37f3812 (APSL 2.0): WDA/WDS over QRTR, raw IPv4 or IPv6 over
 * QMAP/IP_HW0. Only the mission thread touches MHI. Network output queues a copy,
 * so closing the queue fences the BSD interface before the PCIe link goes down.
 */
static bool x55_mission_failed(void);

#define X55_DATA_MUX4 1
#define X55_DATA_MUX6 2
#define X55_TX_SLOTS 16
#define X55_IP_MAX 1500
static LCK_MTX_DECLARE(x55_tx_lock, &x55_lck_grp);
static struct {
	uint8_t packet[X55_TX_SLOTS][4 + X55_IP_MAX + 3];
	uint16_t length[X55_TX_SLOTS];
	unsigned head, tail;
	uint32_t mtu;
	uint8_t mux, family;
	bool up;
} x55_tx;

static size_t
x55_ip_length(const uint8_t *ip, size_t available, uint8_t family)
{
	size_t size;

	if (available < (family == 6 ? 40u : 20u) || (ip[0] >> 4) != family) {
		return 0;
	}
	if (family == 6) {
		size = 40u + (size_t)(ip[4] << 8 | ip[5]);
	} else {
		size = (size_t)(ip[2] << 8 | ip[3]);
		size_t header = 4u * (ip[0] & 0xf);

		if (header < 20 || size < header) {
			return 0;
		}
	}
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
	    x55_tx.head - x55_tx.tail < X55_TX_SLOTS) {
		unsigned at = x55_tx.head++ % X55_TX_SLOTS;
		uint8_t *frame = x55_tx.packet[at];
		size_t pad = (4 - size % 4) % 4;

		frame[0] = (uint8_t)pad;
		frame[1] = mux;
		frame[2] = (uint8_t)((size + pad) >> 8);
		frame[3] = (uint8_t)(size + pad);
		memcpy(frame + 4, ip, size);
		memset(frame + 4 + size, 0, pad);
		x55_tx.length[at] = (uint16_t)(4 + size + pad);
		queued = true;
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
		if (x55_tx.head == x55_tx.tail) {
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
		lck_mtx_unlock(&x55_tx_lock);
	}
}

static void
x55_data_input(const uint8_t *frame, size_t length)
{
	while (length >= 4) {
		size_t size = (size_t)(frame[2] << 8 | frame[3]), pad = frame[0] & 0x3f;
		const uint8_t *ip = frame + 4;

		if (size > length - 4) {
			return;
		}
		if ((frame[0] & 0xc0) == 0 && frame[1] == x55_tx.mux && size >= pad) {
			size_t ip_length = x55_ip_length(ip, size - pad, x55_tx.family);

			if (ip_length != 0 && ip_length <= x55_tx.mtu) {
				hakios_cell_receive(x55_tx.mux, ip, ip_length);
			}
		}
		length -= 4 + size;
		frame += 4 + size;
	}
}

/* what came on the mission's channels, to the router */
static void
x55_pump(unsigned budget)
{
	if (budget == 0 || !x55_mhi.allocated) {
		hk_mhi_interrupt(&x55_mhi, -1);
	} else {
		x55_mhi.ops->lock(x55_mhi.context);
		service_all(&x55_mhi, budget);
		x55_mhi.ops->unlock(x55_mhi.context);
	}
	while (sahara_in.tail != sahara_in.head) {
		uint32_t at = sahara_in.tail % SAHARA_QUEUE;

		__asm__ volatile ("dmb ish" ::: "memory");
		if (sahara_in.channel[at] == 21 || sahara_in.channel[at] == 33) {
			qrtr_input(sahara_in.channel[at], sahara_in.data[at], sahara_in.length[at]);
		} else if (sahara_in.channel[at] == 11) {
			efs_packet(sahara_in.data[at], sahara_in.length[at]);
		} else if (sahara_in.channel[at] == 101 && x55_tx.up) {
			x55_data_input(sahara_in.data[at], sahara_in.length[at]);
		}
		sahara_in.tail++;
	}
	qrtr_fresh();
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
static bool sat_hello;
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
	    !hakios_munch_modem_map_satellite(page, span, &iova)) {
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
			ok = hk_mhi_sat_context(&x55_mhi, event, number, pointer, bytes) == 0;
			if (ok) {
				sat_contexts |= event ? 0x10 : channel;
			}
		}
		break;
	case 0x12:
	case 0x10:
		if (!event && channel != 0 && (sat_contexts & channel) && (sat_contexts & 0x10)) {
			ok = hk_mhi_sat_command(&x55_mhi, number, type == 0x12) == 0;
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

static void
sat_reset(void)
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

/* dekefake/hackios-op8pro 37f3812 (APSL 2.0): the shared voice mailbox
 * and passive MVM/CVS plus CVP setup for CS calls. Munch's AFE workers
 * retain ownership of the existing microphone and loudspeaker ports.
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

static struct {
	uint64_t adsp, modem;
	uint32_t bytes;
} __attribute__((packed)) voice_mailbox_config;

static struct {
	bool running, stop, ready, wanted, mute;
} voice_dsp;

static bool
voice_apr(uint8_t service, uint16_t port, uint32_t opcode, const void *data, uint32_t len, uint16_t *handle)
{
	struct hakios_apr_answer answer = {0};
	bool ok = hakios_adsp_apr(service, port, 0, opcode, data, len, 1000, &answer) &&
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
voice_parameter(uint16_t cvp, uint32_t parameter, const void *data, uint16_t bytes)
{
	struct {
		uint32_t address[2], mapping, payload_size;
		uint32_t module, parameter;
		uint16_t bytes, reserved;
		uint8_t data[20];
	} command = { .payload_size = 12u + bytes, .module = 0x0001316e, .parameter = parameter, .bytes = bytes };

	memcpy(command.data, data, bytes);
	return voice_apr(VOICE_CVP, cvp, 0x0001133d, &command, 28u + bytes, NULL);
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
	static const char session[20] = "11C05000";
	const uint16_t dual = 1;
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
	if (!voice_apr(VOICE_MVM, 0, 0x000110ff, session, sizeof(session), mvm) ||
	    (*cvs == 0 && !voice_apr(VOICE_CVS, 0, 0x00011140, session, sizeof(session), cvs)) ||
	    !voice_apr(VOICE_MVM, *mvm, 0x00011327, &dual, sizeof(dual), NULL) ||
	    !voice_apr(VOICE_CVP, 0, 0x00013169, &create, sizeof(create), cvp)) {
		return false;
	}

	const struct { uint32_t channels, format; uint8_t map[8]; } rx = { 1, format, {3} }, tx = { 1, 2, {1} };
	const struct { uint32_t port; uint16_t channels, format; uint32_t rate; uint8_t map[8]; }
	    rx_media = { 0x1004, 1, format, rate, {3} }, tx_media = { 0xb037, 1, 2, 48000, {1} };
	if (!voice_parameter(*cvp, 0x0001328f, &rx, sizeof(rx)) ||
	    !voice_parameter(*cvp, 0x0001328e, &tx, sizeof(tx)) ||
	    !voice_parameter(*cvp, 0x00013290, &rx, sizeof(rx)) ||
	    !voice_parameter(*cvp, 0x00013254, &rx_media, sizeof(rx_media)) ||
	    !voice_parameter(*cvp, 0x00013253, &tx_media, sizeof(tx_media)) ||
	    !voice_apr(VOICE_CVP, *cvp, 0x00013198, NULL, 0, NULL) ||
	    !voice_apr(VOICE_CVP, *cvp, 0x000100c6, NULL, 0, NULL) ||
	    !voice_apr(VOICE_MVM, *mvm, 0x0001123e, cvp, sizeof(*cvp), NULL) ||
	    !voice_mute(*cvs, muted) ||
	    !__atomic_load_n(&voice_dsp.wanted, __ATOMIC_ACQUIRE) ||
	    !voice_apr(VOICE_MVM, *mvm, 0x00011190, NULL, 0, NULL)) {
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
	bool attempted = false, active = false, muted = true;

	bool mailbox_ready = voice_apr(VOICE_MVM, 0, 0x0001333b, &voice_mailbox_config, sizeof(voice_mailbox_config), NULL);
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
				}
			} else if (active && wanted && muted != mute && voice_mute(cvs, mute)) {
				muted = mute;
			} else if (!wanted && attempted) {
				attempted = false;
				if (active) {
					voice_path_stop(&mvm, &cvs, &cvp);
					active = false;
				}
			}
			delay_for_interval(30, NSEC_PER_MSEC);
		}
	}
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

	if (hakios_adsp_apr == NULL || hakios_audio_voice_mailbox == NULL || hakios_audio_voice_mailbox_put == NULL ||
	    hakios_sound_voice_format == NULL || hakios_sound_voice_hold == NULL || hakios_mic_voice_hold == NULL ||
	    !hakios_audio_voice_mailbox(&memory, &adsp)) {
		return false;
	}
	if (!hakios_munch_modem_map(memory, HAKIOS_VOICE_MAILBOX_BYTES, HAKIOS_VOICE_MAILBOX_BYTES, &modem)) {
		hakios_audio_voice_mailbox_put();
		return false;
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
	bool voice_details;
} x55_rpc;

/* dekefake/hackios-op8pro befec8d (APSL 2.0): 3GPP WMS event reports, raw read,
 * raw send and transport acknowledgement. PDUs only cross the imagent boundary.
 */
#define WMS_SERVICE 5
#define WMS_EVENT 0x01
#define WMS_RAW_SEND 0x20
#define WMS_RAW_READ 0x22
#define WMS_ACK 0x37
#define WMS_SLOTS 8

static LCK_MTX_DECLARE(x55_sms_lock, &x55_lck_grp);
static struct {
	struct hakios_sms_pdu rx[WMS_SLOTS], tx;
	unsigned head, tail, sequence;
	int result;
	uint64_t consumer_until;
	bool enabled, ready, waiter, sending, fetching;
} x55_sms;

/* Written by the mission thread, including the receive callback it pumps. */
static struct {
	uint32_t node, port;
	uint8_t ack[WMS_SLOTS][5], stored[WMS_SLOTS][5];
	unsigned ack_head, ack_tail, stored_head, stored_tail;
	uint64_t retry_at;
} x55_wms;

static bool
x55_sms_allowed(void)
{
	char name[32];

	proc_selfname(name, sizeof(name));
	return strcmp(name, "imagent") == 0 && IOCurrentTaskHasEntitlement("com.apple.CommCenter.Messages-send");
}

static int
x55_sms_submit(__unused struct sysctl_oid *oid, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct hakios_sms_pdu pdu;
	int error;

	if (!x55_sms_allowed()) {
		return EPERM;
	}
	if (req->newptr == USER_ADDR_NULL || req->oldptr != USER_ADDR_NULL || req->newlen != sizeof(pdu)) {
		return EINVAL;
	}
	error = SYSCTL_IN(req, &pdu, sizeof(pdu));
	if (error != 0) {
		return error;
	}
	if (pdu.length < 3 || pdu.length > sizeof(pdu.bytes) || pdu.bytes[0] != 0 || (pdu.bytes[1] & 3) != 1) {
		bzero(&pdu, sizeof(pdu));
		return EINVAL;
	}
	lck_mtx_lock(&x55_sms_lock);
	if (!x55_sms.ready || x55_sms.waiter || x55_sms.sending || x55_sms.tx.length != 0) {
		error = x55_sms.ready ? EBUSY : ENOTCONN;
	} else {
		const struct timespec timeout = { .tv_sec = 33 };

		x55_sms.tx = pdu;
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
	bzero(&pdu, sizeof(pdu));
	return error;
}

static int
x55_sms_fetch(__unused struct sysctl_oid *oid, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	struct hakios_sms_pdu pdu;
	unsigned sequence, tail;
	int error;

	if (!x55_sms_allowed() || req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	lck_mtx_lock(&x55_sms_lock);
	if (!x55_sms.enabled) {
		lck_mtx_unlock(&x55_sms_lock);
		return ENOTCONN;
	}
	x55_sms.consumer_until = x55_op_nanoseconds(NULL) + 5 * NSEC_PER_SEC;
	if (x55_sms.fetching) {
		lck_mtx_unlock(&x55_sms_lock);
		return EBUSY;
	}
	if (x55_sms.head == x55_sms.tail) {
		lck_mtx_unlock(&x55_sms_lock);
		return ENOENT;
	}
	x55_sms.fetching = true;
	sequence = x55_sms.sequence;
	tail = x55_sms.tail;
	pdu = x55_sms.rx[tail % WMS_SLOTS];
	lck_mtx_unlock(&x55_sms_lock);
	error = SYSCTL_OUT(req, &pdu, sizeof(pdu));
	bzero(&pdu, sizeof(pdu));
	lck_mtx_lock(&x55_sms_lock);
	if (error == 0 && req->oldptr != USER_ADDR_NULL && x55_sms.sequence == sequence && x55_sms.tail == tail) {
		bzero(&x55_sms.rx[tail % WMS_SLOTS], sizeof(pdu));
		x55_sms.tail++;
	}
	x55_sms.fetching = false;
	lck_mtx_unlock(&x55_sms_lock);
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_sms_submit,
    CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    NULL, 0, x55_sms_submit, "S,hakios_sms_pdu", "submit one 3GPP SMS PDU from imagent");
SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_sms_fetch,
    CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    NULL, 0, x55_sms_fetch, "S,hakios_sms_pdu", "receive one 3GPP SMS PDU in imagent");

static bool
x55_sms_enqueue(const uint8_t *pdu, size_t length, bool missing_smsc)
{
	size_t total = length + missing_smsc;
	bool queued = false;

	if (length == 0 || total > HAKIOS_SMS_MAX_PDU) {
		return false;
	}
	lck_mtx_lock(&x55_sms_lock);
	if (x55_sms.consumer_until > x55_op_nanoseconds(NULL) && x55_sms.head - x55_sms.tail < WMS_SLOTS) {
		struct hakios_sms_pdu *slot = &x55_sms.rx[x55_sms.head++ % WMS_SLOTS];

		slot->length = (uint16_t)total;
		slot->bytes[0] = 0;
		memcpy(slot->bytes + missing_smsc, pdu, length);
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
			bool acknowledge = value[0] == 0;
			bool ack_room = x55_wms.ack_head - x55_wms.ack_tail < WMS_SLOTS;

			if ((!acknowledge || ack_room) && x55_sms_enqueue(value + 8, size - 8, true) && acknowledge) {
				uint8_t *ack = x55_wms.ack[x55_wms.ack_head++ % WMS_SLOTS];
				memcpy(ack, value + 1, 4);
				ack[4] = ims;
			}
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
	bzero(&x55_sms.tx, sizeof(x55_sms.tx));
	bzero(x55_sms.rx, sizeof(x55_sms.rx));
	x55_sms.head = x55_sms.tail = 0;
	x55_sms.sequence++;
	if (x55_sms.waiter) {
		x55_sms.result = ENOTCONN;
		wakeup(&x55_sms);
	}
	lck_mtx_unlock(&x55_sms_lock);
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
	int pins = dms_target == 0 ? hakios_munch_modem_inputs() : -1;

	if ((pins >= 0 && (pins & 1) != 0) || x55_mhi.failed ||
	    x55_mhi.ee == HK_MHI_EE_RDDM || x55_op_read(NULL, 0) == 0xffffffffu) {
		x55_up = false;
	}
	return !x55_up;
}

static uint32_t x55_wds_handle, x55_wds_node, x55_wds_port;
static bool x55_wds_lost;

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
}

static void
x55_rpc_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	const uint8_t *m = data;
	const uint8_t *result = NULL;
	bool disconnected = false;

	if (length < 7 || le16(m + 5) != length - 7) {
		return;
	}
	if (m[0] == 4 && le16(m + 3) == WMS_EVENT && node == x55_wms.node && port == x55_wms.port && port != 0) {
		x55_sms_event(m + 7, length - 7);
		return;
	}
	bool indication = m[0] == 4 && le16(m + 3) == 0x22 &&
	    x55_wds_handle != 0 && node == x55_wds_node && port == x55_wds_port;
	if (!indication && (x55_rpc.done || node != x55_rpc.node || port != x55_rpc.port || m[0] != 2 ||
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
		x55_wds_lost |= disconnected;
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
x55_rpc_call(uint32_t service, uint16_t message, const uint8_t *tlv, uint16_t bytes, uint64_t until, uint32_t timeout)
{
	uint8_t frame[7 + 6 + HAKIOS_SMS_MAX_PDU] = { 0 };

	if (x55_rpc.client == NULL || bytes > sizeof(frame) - 7 || x55_op_nanoseconds(NULL) >= until ||
	    x55_mission_failed()) {
		return ENOTCONN;
	}
	x55_rpc.port = 0;
	for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
		if (qrtr_servers[i].there && qrtr_servers[i].service == service &&
		    (service != 1 || x55_wds_port == 0 ||
		    (qrtr_servers[i].node == x55_wds_node && qrtr_servers[i].port == x55_wds_port)) &&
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
	int error = x55_qrtr_send(x55_rpc.client, x55_rpc.node, x55_rpc.port, frame, 7u + bytes);
	bzero(frame, sizeof(frame));
	if (error != 0) {
		return error;
	}
	until = MIN(until, x55_op_nanoseconds(NULL) + (uint64_t)timeout * NSEC_PER_MSEC);
	while (!x55_rpc.done && x55_op_nanoseconds(NULL) < until && !x55_mission_failed()) {
		x55_pump(0);
		if (!x55_rpc.done) {
			delay_for_interval(2, NSEC_PER_MSEC);
		}
	}
	return x55_rpc.done ? x55_rpc.result : ETIMEDOUT;
}

/*
 * dekefake/hackios-op8pro 37f3812 (APSL 2.0): the telephony provider drives
 * one CS call by VOICE, and the DSP path starts when its radio mode is CS.
 */
#define VOICE_SERVICE 9
#define VOICE_INFO 0x2f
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
static uint8_t voice_end_id;

static bool
x55_voice_allowed(void)
{
	char name[32];

	proc_selfname(name, sizeof(name));
	return strcmp(name, "hk_telephony") == 0 && IOCurrentTaskHasEntitlement("com.hakios.modem.voice");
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
		} else if (request.length != 0 ||
		    (request.operation != HAKIOS_VOICE_ANSWER && request.operation != HAKIOS_VOICE_END)) {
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
    NULL, 0, x55_voice_status_sysctl, "S,hakios_voice_status", "CS call state for the telephony provider");
SYSCTL_PROC(_kern_hakios, OID_AUTO, munch_voice_request, CTLTYPE_OPAQUE | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_MASKED,
    NULL, 0, x55_voice_request_sysctl, "S,hakios_voice_request", "CS call control for the telephony provider");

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
		uint8_t tlv[3 + HAKIOS_VOICE_NUMBER_MAX] = { 1, 1, 0, request.id };

		if (request.operation == HAKIOS_VOICE_DIAL && ready && status.state == HAKIOS_VOICE_IDLE && now >= voice_dial_until) {
			tlv[1] = request.length;
			memcpy(tlv + 3, request.number, request.length);
			result = x55_rpc_call(VOICE_SERVICE, 0x20, tlv, 3u + request.length, until, 6000);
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
					status.state = HAKIOS_VOICE_DIALING;    /* wait for the modem to drop the call */
					voice_audio_wanted = false;
					voice_audio_muted = true;
				}
			} else if (request.operation == HAKIOS_VOICE_ANSWER && ready && status.state == HAKIOS_VOICE_RINGING) {
				result = x55_rpc_call(VOICE_SERVICE, 0x22, tlv, 4, until, 6000);
			}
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
		return;
	}
	voice_next_poll = now + NSEC_PER_SEC;
	if (x55_rpc_call(VOICE_SERVICE, VOICE_INFO, NULL, 0, until, 500) != 0) {
		if (++voice_poll_failures < 3) {
			return;
		}
		ready = false;
	} else {
		uint16_t length = 0;
		const uint8_t *calls = x55_rpc_value(0x10, 1, &length);
		struct hakios_voice_status next = { .ready = ready };

		voice_poll_failures = 0;
		if (calls != NULL && length != 1u + 7u * calls[0]) {
			return;
		}
		for (unsigned i = 1; i < length; i += 7) {
			const uint8_t *c = calls + i;
			if (c[2] != 0 || c[5] != 0 || c[1] == 0 || c[1] >= 8 ||
			    (status.state != HAKIOS_VOICE_IDLE && status.id != c[0])) {
				continue;
			}
			next.id = c[0];
			next.incoming = c[3] == 2;
			next.state = c[1] == 3 ? HAKIOS_VOICE_CONNECTED :
			    next.incoming && c[1] == 2 ? HAKIOS_VOICE_RINGING : HAKIOS_VOICE_DIALING;
			if ((c[4] == 2 || c[4] == 3) && (c[1] == 3 || (!next.incoming && c[1] == 5))) {
				audio_wanted = true;
				audio_muted = c[1] != 3;
			}
			break;
		}
		if (voice_end_pending) {
			if (next.state != HAKIOS_VOICE_IDLE && next.id == voice_end_id) {
				next.state = HAKIOS_VOICE_DIALING;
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
	status.ready = ready;
	lck_mtx_lock(&x55_voice_lock);
	x55_voice.status = status;
	lck_mtx_unlock(&x55_voice_lock);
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
x55_sms_tick(uint64_t now, uint64_t until)
{
	static const uint8_t report[] = { 0x10, 1, 0, 1 };
	struct hakios_sms_pdu pdu;

	if (x55_wms.port == 0) {
		lck_mtx_lock(&x55_sms_lock);
		bool consumer = x55_sms.consumer_until > now;
		lck_mtx_unlock(&x55_sms_lock);
		if (!consumer || now < x55_wms.retry_at) {
			return;
		}
		x55_wms.retry_at = now + 5 * NSEC_PER_SEC;
		int status = x55_rpc_call(WMS_SERVICE, WMS_EVENT, report, sizeof(report), until, 1000);
		x55_say("munch-x55: WMS event report status %d\n", status);
		if (status != 0) {
			return;
		}
		x55_wms.node = x55_rpc.node;
		x55_wms.port = x55_rpc.port;
		lck_mtx_lock(&x55_sms_lock);
		x55_sms.ready = true;
		lck_mtx_unlock(&x55_sms_lock);
	}
	if (x55_wms.ack_head != x55_wms.ack_tail) {
		uint8_t ack[] = { 1, 6, 0, 0, 0, 0, 0, 1, 1, 0x12, 1, 0, 1 };
		const uint8_t *pending = x55_wms.ack[x55_wms.ack_tail++ % WMS_SLOTS];

		memcpy(ack + 3, pending, 4);
		(void)x55_rpc_call(WMS_SERVICE, WMS_ACK, ack, pending[4] ? sizeof(ack) : 9, until, 2000);
		return;
	}
	if (x55_wms.stored_head != x55_wms.stored_tail) {
		uint8_t read[] = { 1, 5, 0, 0, 0, 0, 0, 0, 0x10, 1, 0, 1 };

		memcpy(read + 3, x55_wms.stored[x55_wms.stored_tail++ % WMS_SLOTS], 5);
		if (x55_rpc_call(WMS_SERVICE, WMS_RAW_READ, read, sizeof(read), until, 2000) == 0) {
			/* Raw Read TLV 1 contains the message tag, format and PDU. */
			uint16_t size = 0;
			const uint8_t *raw = x55_rpc_value(1, 4, &size);

			if (raw != NULL && raw[1] == 6 && le16(raw + 2) == size - 4) {
				(void)x55_sms_enqueue(raw + 4, size - 4, false);
			}
		}
		bzero(x55_rpc.tlv, sizeof(x55_rpc.tlv));
		x55_rpc.length = 0;
		return;
	}
	lck_mtx_lock(&x55_sms_lock);
	pdu = x55_sms.tx;
	x55_sms.sending = pdu.length != 0;
	bzero(&x55_sms.tx, sizeof(x55_sms.tx));
	lck_mtx_unlock(&x55_sms_lock);
	if (pdu.length != 0) {
		uint8_t raw[6 + HAKIOS_SMS_MAX_PDU] = { 1, 0, 0, 6, (uint8_t)pdu.length, 0 };

		raw[1] = (uint8_t)(pdu.length + 3);
		memcpy(raw + 6, pdu.bytes, pdu.length);
		int result = x55_rpc_call(WMS_SERVICE, WMS_RAW_SEND, raw, (uint16_t)(6 + pdu.length), until, 30000);

		bzero(raw, sizeof(raw));
		x55_say("munch-x55: WMS submit status %d\n", result);
		lck_mtx_lock(&x55_sms_lock);
		x55_sms.sending = false;
		x55_sms.result = result;
		wakeup(&x55_sms);
		lck_mtx_unlock(&x55_sms_lock);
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
	x55_tx.tail = x55_tx.head;
	lck_mtx_unlock(&x55_tx_lock);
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
x55_data_start(uint64_t until, bool ipv6)
{
	/* Reference WDA raw-IP/QMAP and WDS bind on Munch PCIe endpoint 4. */
	static const uint8_t format[] = {
		0x11, 4, 0, 2, 0, 0, 0, 0x12, 4, 0, 5, 0, 0, 0, 0x13, 4, 0, 5, 0, 0, 0,
		0x15, 4, 0, 4, 0, 0, 0, 0x16, 4, 0, 0, 0x1c, 0, 0, 0x17, 8, 0, 3, 0, 0, 0, 4, 0, 0, 0
	};
	uint8_t version = ipv6 ? 6 : 4, mux = ipv6 ? X55_DATA_MUX6 : X55_DATA_MUX4;
	const uint8_t bind[] = { 0x10, 8, 0, 3, 0, 0, 0, 4, 0, 0, 0, 0x11, 1, 0, mux };
	const uint8_t family[] = { 1, 1, 0, version }, start[] = { 0x19, 1, 0, version };
	static const uint8_t settings[] = { 0x10, 4, 0, 0x10, 0xa3, 0, 0 };
	const struct {
		uint8_t service;
		uint16_t message, length;
		const uint8_t *tlv;
	} steps[] = {
		{ 0x1a, 0x20, sizeof(format), format }, { 1, 0xa2, sizeof(bind), bind },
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
		if (steps[i].tlv == start) {
			x55_wds_handle = x55_rpc_uint32(1);
			if (x55_wds_handle == 0) {
				return EINPROGRESS;
			}
		}
	}
	uint32_t address = x55_rpc_uint32(0x1e), mtu = x55_rpc_uint32(0x29);
	const uint8_t *address6 = ipv6 ? x55_rpc_tlv(0x25, 17) : NULL;

	/* This transport advertises a /64 SLAAC prefix. Keep unsupported settings down. */
	if (x55_wds_lost || (ipv6 ? (address6 == NULL || address6[16] != 64 ||
	    (address6[0] & 0xe0) != 0x20 || (mtu != 0 && mtu < 1280)) : address == 0) ||
	    !hakios_cell_attach_transport("the X55 through MHI IP_HW0", x55_data_transmit)) {
		return EIO;
	}
	mtu = mtu >= (ipv6 ? 1280u : 576u) ? MIN(mtu, X55_IP_MAX) : X55_IP_MAX;
	lck_mtx_lock(&x55_tx_lock);
	x55_tx.mtu = mtu;
	x55_tx.mux = mux;
	x55_tx.family = version;
	x55_tx.up = true;
	lck_mtx_unlock(&x55_tx_lock);
	if (ipv6) {
		hakios_cell_session6(address6, x55_rpc_tlv(0x27, 16), x55_rpc_tlv(0x28, 16), mtu);
	} else {
		hakios_cell_session(true, address, x55_rpc_uint32(0x21), x55_rpc_uint32(0x20), x55_rpc_uint32(0x15),
		    x55_rpc_uint32(0x16), mtu);
	}
	return 0;
}

static uint8_t *sfr;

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

static void
x55_watch_inputs(int *last, uint64_t start)
{
	int pins = hakios_munch_modem_inputs();

	if (pins < 0 || pins == *last) {
		return;
	}
	uint64_t ms = (x55_op_nanoseconds(NULL) - start) / NSEC_PER_MSEC;

	if (*last < 0) {
		x55_say("munch-x55: gpio: %llu ms: MDM2AP_ERRFATAL %d, MDM2AP_STATUS %d (initial)\n", ms, pins & 1, pins >> 1);
	} else {
		if ((pins ^ *last) & 1) {
			x55_say("munch-x55: gpio: %llu ms: MDM2AP_ERRFATAL %d -> %d\n", ms, *last & 1, pins & 1);
		}
		if ((pins ^ *last) & 2) {
			x55_say("munch-x55: gpio: %llu ms: MDM2AP_STATUS %d -> %d\n", ms, *last >> 1, pins >> 1);
		}
	}
	*last = pins;
}

bool hakios_munch_x55_mode_init(void);

bool
hakios_munch_x55_mode_init(void)
{
	uint32_t mode = 1, online = 0, online_prep = 1;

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
		x55_say("munch-x55: dms: guarded ONLINE waits for DMS GET, healthy pins, NAS, LOC and a completed TFTP read\n");
	}
	return dms_online_prep;
}

static void
x55_mission(vm_offset_t (*cycle)(void))
{
	uint32_t seconds = 240, telephony = 0, loc_enabled = 0, seed_auth = 0, idle_ms = 0;
	uint32_t assist = 0, use_xtra = 1, use_time = 1, part_size = XTRA_PART_MAX, xtra_msg = 0;
	uint32_t ipv6 = 0, sms = 0, voice = 0, voice_audio = 0;
	uint64_t until, next_poll = 0, data_again = 0, next_ra = 0;
	unsigned data_attempts = 0;
	bool voice_probed = false, voice_started = false, voice_audio_attempted = false;
	uint64_t idle_after, last_event, serviced, report_at;
	unsigned budget = 0, naps = 0, looks = 0;
	vm_offset_t again;
	int e;
	bool nas_open = false, link_lost = false;
	uint64_t gpio_start = x55_op_nanoseconds(NULL);
	int gpio_last = -1;

	PE_parse_boot_argn("munch_modem_sms", &sms, sizeof(sms));
	PE_parse_boot_argn("munch_modem_voice", &voice, sizeof(voice));
	PE_parse_boot_argn("munch_modem_voice_audio", &voice_audio, sizeof(voice_audio));
	PE_parse_boot_argn("munch_modem_ipv6", &ipv6, sizeof(ipv6));
	char flash_root[32];
	if (PE_parse_boot_arg_str("root_apfs", flash_root, sizeof(flash_root))) {
		if (ipv6 != 0) {
			x55_data_enabled = 0;
		}
		sms = voice = voice_audio = ipv6 = 0;
	}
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
	PE_parse_boot_argn("munch_modem_secs", &seconds, sizeof(seconds));
	PE_parse_boot_argn("munch_modem_telephony", &telephony, sizeof(telephony));
	hakios_idle_arg("mdm_idle", &idle_ms, HAKIOS_IDLE_MDM);
	idle_ms = MIN(idle_ms, 100u);
	thread_set_thread_name(current_thread(), "x55-mission");
	dms_identity_requested = telephony != 0;
	x55_watch_inputs(&gpio_last, gpio_start);
	if (gpio_last < 0) {
		x55_say("munch-x55: gpio: MDM2AP pins could not be sampled as inputs\n");
	}

	PE_parse_boot_argn("munch_modem_tftp_harden", &tftp_harden, sizeof(tftp_harden));
	PE_parse_boot_argn("munch_modem_qrtr_rehello", &qrtr_rehello, sizeof(qrtr_rehello));
	bzero(qrtr_hello_sent, sizeof(qrtr_hello_sent));
	tftp_port_number = 0;
	for (unsigned ms = 0; ms < 10000 && !x55_mhi.mission; ms++) {
		x55_watch_inputs(&gpio_last, gpio_start);
		hk_mhi_interrupt(&x55_mhi, -1);
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	x55_say("munch-x55: mission: the X55 reports its mission: %s\n", x55_mhi.mission ? "yes" : "NO");
	/*
	 * With the phone's own EFS the X55 is busy for a while after its mission: M3 timed out at once, or was taken and the
	 * X55 then did not answer PME_Turn_Off and came back in its boot ROM (19 November). It is given munch_modem_m3_ms
	 * (1500) first, its events served; then M3 is asked, up to five times.
	 */
	{
		uint32_t wait_ms = 1500;

		PE_parse_boot_argn("munch_modem_m3_ms", &wait_ms, sizeof(wait_ms));
		for (uint32_t ms = 0; ms < wait_ms; ms++) {
			x55_watch_inputs(&gpio_last, gpio_start);
			hk_mhi_interrupt(&x55_mhi, -1);
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		x55_say("munch-x55: mission: %u ms after it: EE %u, MHISTATUS %#x; M3 asked\n", wait_ms,
		    x55_op_read(NULL, x55_mhi.bhi + MHI_BHI_EXECENV), x55_op_read(NULL, MHI_REG_MHISTATUS));
	}
	e = ETIMEDOUT;
	{
		uint32_t do_cycle = 1;

		PE_parse_boot_argn("munch_modem_cycle", &do_cycle, sizeof(do_cycle));
		if (!do_cycle) {
			x55_say("munch-x55: mission: no cycle (munch_modem_cycle=0): the channels at once\n");
			goto channels;
		}
	}
	for (unsigned tries = 0; tries < 5 && e != 0; tries++) {
		for (unsigned ms = 0; ms < 500; ms++) {
			x55_watch_inputs(&gpio_last, gpio_start);
			hk_mhi_interrupt(&x55_mhi, -1);
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		e = hk_mhi_suspend(&x55_mhi);
		x55_say("munch-x55: mission: MHI to M3 (try %u): %d (state %#x)\n", tries + 1, e, x55_mhi.state);
	}
	if (e == 0) {
		x55_up = false;
		again = cycle();                /* D3hot, PME_Turn_Off, the link down and up again, its MSI on */
		if (again == 0) {
			x55_say("munch-x55: mission: the link did not come back\n");
			return;
		}
		x55_bar = again;
		x55_up = true;
		x55_watch_inputs(&gpio_last, gpio_start);
		if (x55_op_read(NULL, x55_mhi.bhi + MHI_BHI_EXECENV) == HK_MHI_EE_PBL) {
			x55_say("munch-x55: mission: THE X55 IS BACK IN ITS BOOT ROM after the cycle: it restarted (try munch_modem_m3_ms)\n");
			return;
		}
	} else {
		x55_say("munch-x55: mission: no M3: the link is not cycled (the X55 may reset itself in some seconds)\n");
	}
	e = hk_mhi_resume(&x55_mhi);
channels:
	x55_say("munch-x55: mission: MHI back to M0: %d (state %#x, MHISTATUS %#x)\n", e, x55_mhi.state, x55_op_read(NULL, MHI_REG_MHISTATUS));
	if (hk_mhi_start_mission(&x55_mhi) != 0) {
		x55_say("munch-x55: mission: the mission's channels did not start\n");
		return;
	}
	x55_say("munch-x55: mission: channels 20/21 and 32/33 started; wake vote %d; QRTR, DMS and NAS for %u s\n",
	    hk_mhi_wake_get(&x55_mhi), seconds);
	if (x55_data_enabled != 0) {
		x55_say("munch-x55: mission: IP_HW0 100/101 ready; WDS waits for confirmed ONLINE and registration\n");
	}
	if (dms_target < 0) {
		x55_say("munch-x55: dms: operating mode query only\n");
	} else {
		x55_say("munch-x55: dms: target mode %d (0 online, 1 low power, 3 offline)\n", dms_target);
	}
	/* the X55's failure reason, written by it before it restarts (MHI_CMD_SFR_CFG), as the OnePlus 8 Pro port reads it */
	{
		uint64_t sfr_iova = 0;

		sfr = x55_op_alloc(NULL, 0x2000, 4096, &sfr_iova);
		if (sfr != NULL) {
			x55_say("munch-x55: mission: failure reason buffer for the X55: %d\n", hk_mhi_sfr_config(&x55_mhi, sfr_iova, 0x2000));
		}
	}
	{
		tftp_port = x55_qrtr_open(tftp_receive, NULL, NULL);
		tftp_port_number = tftp_port != NULL ? tftp_port->number : 0;
	}
	dms_port = x55_qrtr_open(dms_receive, dms_server, NULL);
	(void)x55_qrtr_lookup(dms_port, 2, 0, 0);
	if (hakios_nas_client_open(&x55_nas, &x55_qrtr_ops, x55_nas_changed, NULL) == 0) {
		nas_open = true;
	}
	if (loc_enabled != 0) {
		loc.client = x55_qrtr_open(loc_receive, loc_server, NULL);
		if (loc.client != NULL) {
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
		} else {
			gnss_set_state(GNSS_ENDED);
		}
	}
	if (x55_data_enabled != 0 || telephony != 0 || sms == 1 || voice == 1) {
		x55_rpc.client = x55_qrtr_open(x55_rpc_receive, x55_rpc_server, NULL);
		x55_rpc.voice_details = voice == 1;
		if (sms == 1 && dms_target == 0 && x55_rpc.client != NULL) {
			lck_mtx_lock(&x55_sms_lock);
			x55_sms.enabled = true;
			lck_mtx_unlock(&x55_sms_lock);
			(void)x55_qrtr_lookup(x55_rpc.client, WMS_SERVICE, 0, 0);
		}
		if (x55_data_enabled != 0 && x55_rpc.client != NULL) {
			(void)x55_qrtr_lookup(x55_rpc.client, 1, 0, 0);
		}
	}
	last_event = x55_op_nanoseconds(NULL);
	until = last_event + (uint64_t)seconds * NSEC_PER_SEC;
	idle_after = report_at = last_event + 60 * NSEC_PER_SEC;
	serviced = x55_mhi.serviced;
	if (idle_ms != 0) {
		x55_say("munch-x55: mission: after 60 s, checks every %u ms once quiet for 20 ms (mdm_idle)\n", idle_ms);
	}
	while (x55_op_nanoseconds(NULL) < until) {
		uint64_t now = x55_op_nanoseconds(NULL);
		uint32_t received = sahara_in.head;

		x55_watch_inputs(&gpio_last, gpio_start);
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
		x55_pump(x55_tx.up ? 8 : budget);
		if (x55_mission_failed()) {
			link_lost = true;
			x55_say("munch-x55: mission: MHI failed, ending service\n");
			break;
		}
		if (x55_wds_lost) {
			(void)x55_data_stop(false, until);
			data_again = now + 5 * NSEC_PER_SEC;
			x55_say("munch-x55: data: WDS disconnected\n");
		}
		dms_tick(x55_op_nanoseconds(NULL));
		if (loc.client != NULL) {
			loc_tick(x55_op_nanoseconds(NULL));
		}
		if (nas_open && x55_nas.connected && now >= next_poll) {
			next_poll = now + NSEC_PER_SEC;
			cellular_up = 1;
			(void)hakios_nas_client_poll(&x55_nas);
		}
		if (dms_target == 0 && dms_mode == 0 && cellular_registered && x55_rpc.client != NULL) {
			if (x55_data_enabled != 0 && !x55_tx.up && data_attempts < 3 && now >= data_again) {
				data_attempts++;
				int status = x55_data_start(until, ipv6 != 0);
				next_ra = 0;
				if (status == EINPROGRESS) {
					x55_say("munch-x55: data: WDS START outcome unknown, ending mission\n");
					break;
				}
				if (status != 0) {
					if (!x55_data_stop(true, until)) {
						x55_say("munch-x55: data: WDS STOP unconfirmed, ending mission\n");
						break;
					}
					data_again = x55_op_nanoseconds(NULL) + 5 * NSEC_PER_SEC;
				}
			}
			if (sms == 1) {
				x55_sms_tick(now, until);
			}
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
			if (satellite && !voice_audio_attempted) {
				voice_audio_attempted = true;
				x55_say("munch-x55: voice worker start status %d\n", voice_start_dsp() ? 0 : ENXIO);
			}
			voice_started = true;
			x55_voice_tick(now, until, cellular_registered &&
			    (voice_audio != 1 || (satellite && __atomic_load_n(&voice_dsp.ready, __ATOMIC_ACQUIRE))));
			__atomic_store_n(&voice_dsp.mute, voice_audio_muted, __ATOMIC_RELEASE);
			__atomic_store_n(&voice_dsp.wanted, satellite && voice_audio_wanted, __ATOMIC_RELEASE);
		} else if (voice_started) {
			voice_started = false;
			x55_voice_reset();
			__atomic_store_n(&voice_dsp.wanted, false, __ATOMIC_RELEASE);
		}
		if (x55_tx.up) {
			x55_data_drain();
			if (x55_tx.family == 6 && now >= next_ra) {
				hakios_cell_announce6();
				next_ra = now + 20 * NSEC_PER_SEC;
			}
		}
		if (idle_ms == 0 || x55_tx.up) {
			delay_for_interval(2, NSEC_PER_MSEC);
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
		delay_for_interval(pause_ms, NSEC_PER_MSEC);
	}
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
		if (voice_audio == 1) {
			sat_reset();
		}
	}
	(void)x55_data_stop(!link_lost, x55_op_nanoseconds(NULL) + NSEC_PER_SEC);
	if (link_lost || x55_mission_failed()) {
		link_lost = true;
		x55_up = false;
	}
	if (sms == 1) {
		lck_mtx_lock(&x55_sms_lock);
		x55_sms.enabled = false;
		x55_sms.consumer_until = 0;
		lck_mtx_unlock(&x55_sms_lock);
		x55_sms_reset();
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
	x55_say("munch-x55: mission: over: %u datagrams in, %u out, %u services; NAS %s, %u answers; registered %d, %d bars, %d dBm\n",
	    qrtr_in, qrtr_out, qrtr_server_count, x55_nas.connected ? "connected" : "NOT FOUND", x55_nas.answers, cellular_registered,
	    cellular_bars, cellular_dbm);
	if (nas_open) {
		hakios_nas_client_close(&x55_nas);
	}
	x55_qrtr_close(dms_port);
	x55_qrtr_close(tftp_port);
	tftp_port = NULL;
	tftp_port_number = 0;
	for (unsigned i = 0; i < sizeof(tftp_transfers) / sizeof(tftp_transfers[0]); i++) {
		if (tftp_transfers[i].port != NULL) {
			tftp_transfer_end(&tftp_transfers[i]);
		}
	}
	for (unsigned i = 0; i < sizeof(tftp_files) / sizeof(tftp_files[0]); i++) {
		if (tftp_files[i].data != NULL) {
			kfree_data(tftp_files[i].data, tftp_files[i].size != 0 ? tftp_files[i].size : 1);
		}
	}
	cellular_up = cellular_registered = cellular_bars = cellular_dbm = cellular_radio = 0;
	cellular_operator[0] = 0;
}
#else
static void
x55_mission(vm_offset_t (*cycle)(void))
{
	(void)cycle;
	x55_say("munch-x55: mission: hakios.mpss.c is built: its cellular sysctls are in the way\n");
}
#endif
