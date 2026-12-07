/* Ported from xiongnemo/hakios-alioth 6dbd53e (devices/redmi-k40/overlays/wifi/lx/src/lx_bus.c), APSL 2.0. */
/*
 * Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/wifi/lx/src/lx_bus.c), APSL 2.0.
 * Short WLAN-off reply wait from xiongnemo/hakios-alioth (8f4b0b0, b0b440c).
 * Firmware log privacy for the Settings port from xiongnemo/hakios-alioth 3870751.
 *
 * The radio's bus, for as long as ath11k's own (ahb.c, pcic.c) is not built: what stands between
 * the driver's core and this phone's WCN6750. It does what ahb.c's probe does for this chip, in
 * its order, with what the files built so far need of it -- the chip's registers through the
 * three fixed windows, and a thread that looks at the copy engines every millisecond where the
 * driver would have their interrupts -- and it is where the driver's calls into the parts not
 * yet built are given something to do.
 *
 * Where this stage ends: qmi.c has its exchange with the firmware, core.c starts the firmware
 * in mission mode and has ce.c and hal.c set up the copy engines' rings, htc.c connects its
 * services over them and wmi.c has the firmware say what the radio is ("service ready") and,
 * given the driver's configuration, that it is ready for commands ("unified ready"); mac.c
 * registers the radio with what stands in for mac80211 (lx_80211.c) and sets the data path's
 * rings up. What the firmware said is then put in the log. With the boot-arg wifi_scan=1 the
 * station of lx_80211.c has the radio scan, and the driver is taken down again the way its own
 * removal does it (ath11k_core_deinit()); with wifi_join=1 the station joins the network the
 * kernel was given, and the driver stays up, carrying the kernel's frames, until lx_stop().
 *
 * The kernel's boot-arg wifi_lx says how far the radio's registers are touched: 1, not at all
 * (every write is said and dropped, every read is 0: the driver's own exchange and nothing
 * else); 2, for real.
 *
 * What the phone said, 13 October: all of that happens, 270 ms from the start of the bus to
 * "unified ready", with the copy engines looked at once a millisecond, and the scan hears the
 * networks around (drivers/wifi/hakios.wifi.c, step_driver(), has the account).
 *
 * The POCO F4's QCA6390 goes through the same functions (bus.pcie): the kernel has the card up as
 * far as its firmware in mission mode and QRTR on MHI's channels (devices/munch/drivers/wifi/hakios.munch_pcie.c,
 * hakios.munch_mhi.c, through lx_os_rproc_boot()), which takes the place of ath11k's pci.c and
 * mhi.c. Of those, here is only what the core needs of a bus: BAR0 with its one sliding window
 * (pci.c: ath11k_pci_window_read32()) and pcic.c's table of vectors for the chip. The chip keeps
 * awake, for the kernel holds its wake doorbell for as long as it runs.
 */
#define LX_QMI_AS_IT_IS				/* (this file is where the driver's requests go past) */
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/skbuff.h>

#include "core.h"
#include "ce.h"
#include "debug.h"
#include "hal.h"
#include "hif.h"
#include "htc.h"
#include "pcic.h"
#include "qmi.h"

#include <lx_os.h>
#include "lx.h"

static struct {
	unsigned how;				/* wifi_lx */
	bool pcie;				/* the QCA6390 behind PCIe, not the WCN6750 */
	spinlock_t window_lock;
	u32 window;				/* of BAR0's second half, what the chip's window register holds */
	bool mission;				/* the firmware has been asked for mission mode, and for no other since */
	bool closed;				/* the driver has stopped the bus: the registers are not touched again */
	unsigned reads, writes, said, refused;
	u32 last, last_value;			/* the register written last, and with what ... */
	unsigned again;				/* ... and how many writes to it in a row have not been said */
	bool looking;			/* the thread that looks at the copy engines is wanted ... */
	bool looks;			/* ... and runs */
	bool data;			/* ... and looks at the data path's rings as well */
	unsigned same;				/* it has written a ring's pointer what it held so many times */

	/* the radio's interrupts (wifi_irq=1): what the copy engines and the data path's groups are taken care of on */
	bool irq;
	struct mutex service;			/* one thing at a time looks at the rings: an interrupt's or the thread */
	int ce_vector[CE_COUNT_MAX];		/* a copy engine's vector, -1: it has none (ce.c: CE_ATTR_DIS_INTR) */
	int group_vector[ATH11K_EXT_IRQ_GRP_NUM_MAX];
	unsigned long long late;		/* work the thread found that no interrupt had brought */
	unsigned kicks, idle_ms;				/* protected by lx_os_lock */
} bus;

/* A host frame or a transport IRQ can end a long polling wait. */
void
lx_bus_kick(void)
{
	lx_os_lock();
	if (__atomic_load_n(&bus.looking, __ATOMIC_RELAXED) && bus.idle_ms != 0 && !bus.irq) {
		bus.kicks++;
		lx_os_wakeup(&bus.kicks);
	}
	lx_os_unlock();
}

/*
 * The radio's interrupt vectors, as pcic.c has them for this chip: 28 of the node's 32, ten for the
 * copy engines from vector 0 and eighteen for the data path's groups from vector 10.
 */
static struct ath11k_msi_user msi_users[] = {
	{ .name = "CE", .num_vectors = 10, .base_vector = 0 },
	{ .name = "DP", .num_vectors = 18, .base_vector = 10 },
};
static void irq_say(void);
/* xiongnemo/hakios-alioth b6f69df (lx_bus.c), APSL 2.0. */
static bool ce_storm_enabled;

static const struct ath11k_msi_config msi_config_wcn6750 = {
	.total_vectors = 28,
	.total_users = 2,
	.users = msi_users,
	.hw_rev = ATH11K_HW_WCN6750_HW10,
};

/* pcic.c: ath11k_msi_config[], the QCA6390's: the kernel's MHI has the first three, and looks at its rings instead */
static struct ath11k_msi_user msi_users_qca6390[] = {
	{ .name = "CE", .num_vectors = 10, .base_vector = 3 },
	{ .name = "DP", .num_vectors = 18, .base_vector = 14 },
};

static const struct ath11k_msi_config msi_config_qca6390 = {
	.total_vectors = 32,
	.total_users = 2,
	.users = msi_users_qca6390,
	.hw_rev = ATH11K_HW_QCA6390_HW20,
};
static const struct ath11k_msi_config *msi_config = &msi_config_wcn6750;

/* ---- what the driver says ---------------------------------------------------------------------- */

static void
driver_says(const char *kind, const char *format, va_list list)
{
	char line[320];
	size_t length;

	vsnprintf(line, sizeof(line), format, list);
	length = strlen(line);
	/* (Linux ends a line for whoever has not) */
	printf("ath11k%s: %s%s", kind, line, length != 0 && line[length - 1] == '\n' ? "" : "\n");
}

void
ath11k_info(struct ath11k_base *ab, const char *format, ...)
{
	va_list list;

	va_start(list, format);
	driver_says("", format, list);
	va_end(list);
}

/* (the driver's warnings and errors are said whatever happens to the rest) */
static void
driver_complains(const char *kind, const char *format, va_list list)
{
	char line[320];

	vsnprintf(line, sizeof(line), format, list);
	lx_tell("ath11k %s: %s%s", kind, line, line[0] != 0 && line[strlen(line) - 1] == '\n' ? "" : "\n");
}

void
ath11k_warn(struct ath11k_base *ab, const char *format, ...)
{
	va_list list;

	va_start(list, format);
	driver_complains("WARNS", format, list);
	va_end(list);
}

void
ath11k_err(struct ath11k_base *ab, const char *format, ...)
{
	va_list list;

	va_start(list, format);
	driver_complains("ERROR", format, list);
	va_end(list);
}

void
__ath11k_dbg(struct ath11k_base *ab, enum ath11k_debug_mask mask, const char *format, ...)
{
	va_list list;

	va_start(list, format);
	driver_says(" (debug)", format, list);
	va_end(list);
}

void
ath11k_dbg_dump(struct ath11k_base *ab, enum ath11k_debug_mask mask, const char *msg, const char *prefix, const void *buf,
    size_t len)
{
}

/* ---- the chip's registers ---------------------------------------------------------------------- */

/*
 * As ahb.c reaches them (ath11k_ahb_get_window_start_wcn6750()): the first 512K of the block
 * the firmware names are the chip's first 512K; the second 512K show its data path's
 * registers, the third its copy engines'.
 */
static u32
window(struct ath11k_base *ab, u32 offset)
{
	if (offset < ATH11K_PCI_WINDOW_START) {
		return (offset);
	}
	if ((offset ^ HAL_SEQ_WCSS_UMAC_OFFSET) < ATH11K_PCI_WINDOW_RANGE_MASK) {
		return (ATH11K_PCI_WINDOW_START + (offset & ATH11K_PCI_WINDOW_RANGE_MASK));
	}
	if ((offset ^ HAL_SEQ_WCSS_UMAC_CE0_SRC_REG(ab)) < ATH11K_PCI_WINDOW_RANGE_MASK) {
		return (2 * ATH11K_PCI_WINDOW_START + (offset & ATH11K_PCI_WINDOW_RANGE_MASK));
	}
	return (0);				/* (refused() has kept such a one out) */
}

/*
 * The registers answer while the firmware is in mission mode and at no other time: an access
 * outside it ends the kernel (drivers/wifi/hakios.wifi.c, step 16). The driver asks for that mode
 * before it first touches them; once it has stopped the bus, on its way to asking for the mode
 * "off", nothing is let through any more.
 */
static bool
refused(struct ath11k_base *ab, u32 offset)
{
	bool known = bus.pcie || offset < ATH11K_PCI_WINDOW_START || (offset ^ HAL_SEQ_WCSS_UMAC_OFFSET) <
	    ATH11K_PCI_WINDOW_RANGE_MASK || (offset ^ HAL_SEQ_WCSS_UMAC_CE0_SRC_REG(ab)) < ATH11K_PCI_WINDOW_RANGE_MASK;

	if (known && (bus.mission || bus.pcie) && !bus.closed) {
		return (false);
	}
	if (bus.refused++ < 8) {
		lx_tell("lx: the chip's %#x is reached for %s: NOT DONE\n", offset, !known ? "which no window shows" : bus.closed ?
		    "after the bus was stopped" : "while the firmware is not in mission mode");
	}
	return (true);
}

/*
 * The accesses are said one by one, up to a number of lines; of writes to one register in a row
 * (a ring's pointer, moved once for every buffer) the first three, and then how many followed.
 */
#define SAID_FIRST	600

static void
say_repeats(void)
{
	if (bus.again != 0) {
		printf("lx: ... and %u more to the chip's %#x, the last %#x\n", bus.again, bus.last, bus.last_value);
		bus.again = 0;
	}
}

static bool
said_write(u32 offset, u32 value)
{
	static struct {
		u32 offset, value;
	} pointers[24];				/* while the copy engines are looked at: what each pointer was moved to last */
	static unsigned row;

	if (__atomic_load_n(&bus.looks, __ATOMIC_ACQUIRE)) {
		for (unsigned i = 0; i < nitems(pointers); i++) {
			if (pointers[i].offset == offset || pointers[i].offset == 0) {
				bool moved = pointers[i].offset == 0 || pointers[i].value != value;

				pointers[i].offset = offset;
				pointers[i].value = value;
				bus.same += !moved;
				return (moved && bus.said < SAID_FIRST);
			}
		}
	}
	row = offset == bus.last ? row + 1 : 0;
	if (row >= 3) {
		bus.again++;
		bus.last_value = value;
		return (false);
	}
	say_repeats();
	bus.last = offset;
	return (bus.said < SAID_FIRST);
}

/* pci.c: ath11k_pci_select_window(): with bus.window_lock held, unless the offset is below the window */
static u8 *
pcie_at(struct ath11k_base *ab, u32 offset)
{
	u32 chosen = FIELD_GET(ATH11K_PCI_WINDOW_VALUE_MASK, offset);

	if (chosen != bus.window) {
		iowrite32(ATH11K_PCI_WINDOW_ENABLE_BIT | chosen, (u8 *)ab->mem + ATH11K_PCI_WINDOW_REG_ADDRESS);
		ioread32((u8 *)ab->mem + ATH11K_PCI_WINDOW_REG_ADDRESS);
		bus.window = chosen;
	}
	return ((u8 *)ab->mem + ATH11K_PCI_WINDOW_START + (offset & ATH11K_PCI_WINDOW_RANGE_MASK));
}

static u32
pcie_read32(struct ath11k_base *ab, u32 offset)
{
	u32 value;

	if (offset < ATH11K_PCI_WINDOW_START) {
		return (ioread32((u8 *)ab->mem + offset));
	}
	spin_lock_bh(&bus.window_lock);
	value = ioread32(pcie_at(ab, offset));
	spin_unlock_bh(&bus.window_lock);
	return (value);
}

static void
pcie_write32(struct ath11k_base *ab, u32 offset, u32 value)
{
	if (offset < ATH11K_PCI_WINDOW_START) {
		iowrite32(value, (u8 *)ab->mem + offset);
		return;
	}
	spin_lock_bh(&bus.window_lock);
	iowrite32(value, pcie_at(ab, offset));
	spin_unlock_bh(&bus.window_lock);
}

static u32
bus_read32(struct ath11k_base *ab, u32 offset)
{
	u32 value = 0;

	if (refused(ab, offset)) {
		return (0);
	}
	bus.reads++;
	if (bus.how >= 2 && ab->mem != NULL) {
		value = bus.pcie ? pcie_read32(ab, offset) : ioread32((u8 *)ab->mem + window(ab, offset));
	}
	if (bus.said < SAID_FIRST) {
		say_repeats();
		bus.last = ~0u;
		bus.said++;
		printf("lx: the chip's %#x reads %#x%s\n", offset, value, bus.how >= 2 ? "" : " (NOT READ: wifi_lx=1)");
	}
	return (value);
}

static void
bus_write32(struct ath11k_base *ab, u32 offset, u32 value)
{
	if (refused(ab, offset)) {
		return;
	}
	bus.writes++;
	if (said_write(offset, value)) {
		bus.said++;
		printf("lx: %s the chip's %#x (at +%#x of its block): %#x\n", bus.how >= 2 ? "about to write" : "NOT WRITTEN (wifi_lx=1):",
		    offset, window(ab, offset), value);
	}
	if (bus.how >= 2 && ab->mem != NULL) {
		__asm __volatile("dsb sy");	/* (what was written to a ring is in memory before the radio is told of it) */
		if (bus.pcie) {
			pcie_write32(ab, offset, value);
		} else {
			iowrite32(value, (u8 *)ab->mem + window(ab, offset));
		}
	}
}

/*
 * In place of the radio's interrupts: each copy engine is looked at as its interrupt would have
 * ath11k do (ce.c: ath11k_ce_per_engine_service(), which takes what has been received to its
 * owner and posts fresh buffers), and once the driver has "enabled the data path's interrupts"
 * so is each of the groups its rings are in (dp.c: ath11k_dp_service_srng(), which is what the
 * driver's NAPI poll calls: frames received, frames that have been sent, errors, the reorder
 * block's answers). Once a millisecond while nothing comes; again at once while a group has
 * used up what it was allowed in one go.
 *
 * With the radio's interrupts (wifi_irq=1) the rings are looked at when one arrives, on the
 * kernel's thread for them (irq_ce(), irq_group() below), and this thread looks only every 100 ms,
 * to count what the interrupts left behind and to take care of it.
 */
#define DATA_BUDGET	64

/* After ten quiet looks, polling can sleep until the next deadline or a kick. */
#define BUS_QUIET	10

/* Aggregate ring activity for the first ten minutes of idle diagnostics. */
static struct {
	unsigned long long looks, data, kicked, waits;
	unsigned long long group[ATH11K_EXT_IRQ_GRP_NUM_MAX];
	unsigned said;
} ring_count;

static void
ring_count_say(void)
{
	char groups[160] = "";
	size_t n = 0;

	for (unsigned i = 0; i < ATH11K_EXT_IRQ_GRP_NUM_MAX && n + 24 < sizeof(groups); i++) {
		if (ring_count.group[i] != 0) {
			n += (size_t)snprintf(groups + n, sizeof(groups) - n, " %u:%llu", i, ring_count.group[i]);
		}
	}
	lx_tell("lx: rings, the last minute: %llu looks, %llu with a data group's work (by group:%s), %llu with a kick, "
	    "%llu long waits\n", ring_count.looks, ring_count.data, groups[0] ? groups : " none", ring_count.kicked,
	    ring_count.waits);
	memset(&ring_count, 0, offsetof(typeof(ring_count), said));
}

static void
bus_looks(void *argument)
{
	struct ath11k_base *ab = argument;
	unsigned long long said = lx_os_nanoseconds(), counted = said;
	unsigned idle_ms, quiet = 0, kicks;
	bool looking;
	/* Groups reporting work in 99% of a 1000-look window are still
	 * serviced, but their work does not reset the next window's idle count. */
	unsigned window = 0, wgroup[ATH11K_EXT_IRQ_GRP_NUM_MAX] = { 0 }, steady = 0, steady_said = 0;

	lx_os_lock();
	idle_ms = bus.idle_ms;
	kicks = bus.kicks;
	looking = __atomic_load_n(&bus.looking, __ATOMIC_RELAXED);
	lx_os_unlock();
	memset(&ring_count, 0, sizeof(ring_count));
	if (idle_ms != 0 && !bus.irq) {
		lx_tell("lx: the rings are looked at %u ms apart after %u quiet looks (wifi_idle)\n", idle_ms, BUS_QUIET);
	}
	while (looking) {
		bool more = false, busy = false;

		if (lx_os_nanoseconds() - said > 300000000000ull) {	/* every five minutes: how the station and memory stand */
			said = lx_os_nanoseconds();
			lx_station_say();
			lx_memory_say();
			if (bus.irq) {
				irq_say();
			}
		}

		if (bus.irq) {
			mutex_lock(&bus.service);
		}
		for (unsigned i = 0; i < ab->hw_params.ce_count; i++) {
			ath11k_ce_per_engine_service(ab, i);
		}
		for (unsigned i = 0; __atomic_load_n(&bus.data, __ATOMIC_ACQUIRE) && i < ATH11K_EXT_IRQ_GRP_NUM_MAX; i++) {
			int done = ath11k_dp_service_srng(ab, &ab->ext_irq_grp[i], DATA_BUDGET);

			more |= done >= DATA_BUDGET;
			if (idle_ms != 0 && done > 0) {
				wgroup[i]++;
				busy |= !(steady & (1u << i));
			}
			if (idle_ms != 0) {
				ring_count.group[i] += done > 0;
			}
			bus.late += bus.irq && done > 0;
		}
		if (bus.irq) {
			mutex_unlock(&bus.service);
		}
		if (idle_ms != 0) {
			ring_count.looks++;
			ring_count.data += busy;
		}
		if (idle_ms != 0 && ++window >= 1000) {
			unsigned was = steady;

			steady = 0;
			for (unsigned i = 0; i < ATH11K_EXT_IRQ_GRP_NUM_MAX; i++) {
				steady |= wgroup[i] * 100 >= window * 99 ? 1u << i : 0;
				wgroup[i] = 0;
			}
			window = 0;
			if (steady != was && steady_said++ < 10) {
				lx_tell("lx: rings: data groups %#x had work at every look: not counted as activity (wifi_idle)\n",
				    steady);
			}
		}
		if (idle_ms != 0 && lx_os_nanoseconds() - counted > 60000000000ull) {
			counted = lx_os_nanoseconds();
			if (ring_count.said++ < 10) {
				ring_count_say();
			}
		}
		lx_os_lock();
		looking = __atomic_load_n(&bus.looking, __ATOMIC_RELAXED);
		if (idle_ms != 0 && bus.kicks != kicks) {
			kicks = bus.kicks;
			busy = true;
			ring_count.kicked++;
			more = true;
		}
		quiet = busy ? 0 : MIN(quiet + 1, BUS_QUIET);
		if (looking && !more) {
			if (!bus.irq && idle_ms != 0 && quiet >= BUS_QUIET) {
				ring_count.waits++;
				lx_os_sleep(&bus.kicks, idle_ms * 1000000ull);
			} else {
				lx_os_sleep(&bus.looking, (bus.irq ? 100 : 1) * 1000000ull);
			}
			looking = __atomic_load_n(&bus.looking, __ATOMIC_RELAXED);
		}
		lx_os_unlock();
	}
	lx_os_lock();
	__atomic_store_n(&bus.looks, false, __ATOMIC_RELEASE);
	lx_os_wakeup(&bus.looks);
	lx_os_unlock();
}

/*
 * The copy engines are looked at no more, and no register is touched from here on. This is what
 * the driver's "interrupts off" comes to here, and it comes in time: on its way down the driver
 * says that after its last word to the firmware over a copy engine and before it asks for the
 * mode "off".
 */
static void
bus_quiet(void)
{
	if (bus.irq && __atomic_load_n(&bus.looking, __ATOMIC_ACQUIRE)) {
		irq_say();
	}
	if (bus.irq) {
		lx_os_irq_detach_all();
	}
	lx_os_lock();
	__atomic_store_n(&bus.data, false, __ATOMIC_RELEASE);
	__atomic_store_n(&bus.looking, false, __ATOMIC_RELEASE);
	lx_os_wakeup(&bus.kicks);
	lx_os_wakeup(&bus.looking);
	while (__atomic_load_n(&bus.looks, __ATOMIC_RELAXED)) {
		lx_os_sleep(&bus.looks, 0);
	}
	lx_os_unlock();
	say_repeats();
}

/*
 * What the QCA6390's phone firmware wants to be told, which is not what ath11k tells a card in a
 * computer. ath11k's "host capabilities" say this is no Qualcomm platform and to run on the chip's
 * internal sleep clock, and say nothing of where its memory may be; the firmware then dies on the
 * memory it is given (1 November). So here the message goes as Android's cnss2 sends it
 * (cnss_wlfw_host_cap_send_sync()): no such word, the wake vector, and the range of addresses the
 * SMMU gives the card -- dt qcom,iommu-dma-addr-pool, and the 64 KB of smmu_iova_ipa behind it --
 * in field 0x1f, which ath11k's description of the message does not have. (The number of clients
 * stays 1: Android's second is its cnss-daemon, and there is none here.)
 */
#define HOST_DDR_RANGES		3
#define HOST_DDR_START		0xa0000000ull
#define HOST_DDR_SIZE		0x10010000ull
#define WAKE_VECTOR		13		/* pcic.c: ath11k_msi_config[] */
#define HOST_CAP_MAX_LEN	319

struct host_ddr_range {
	u64 start, size;
};

struct host_cap_phone {
	u8 num_clients_valid;
	u32 num_clients;
	u8 wake_msi_valid;
	u32 wake_msi;
	u8 bdf_support_valid, bdf_support;
	u8 m3_support_valid, m3_support;
	u8 m3_cache_support_valid, m3_cache_support;
	u8 cal_done_valid, cal_done;
	u8 ddr_range_valid;
	struct host_ddr_range ddr_range[HOST_DDR_RANGES];
};

static const struct qmi_elem_info host_ddr_range_ei[] = {
	{ .data_type = QMI_UNSIGNED_8_BYTE, .elem_len = 1, .elem_size = sizeof(u64), .array_type = NO_ARRAY, .tlv_type = 0,
	  .offset = offsetof(struct host_ddr_range, start) },
	{ .data_type = QMI_UNSIGNED_8_BYTE, .elem_len = 1, .elem_size = sizeof(u64), .array_type = NO_ARRAY, .tlv_type = 0,
	  .offset = offsetof(struct host_ddr_range, size) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

#define OPTIONAL(tlv, valid)	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY, \
				  .tlv_type = (tlv), .offset = offsetof(struct host_cap_phone, valid) }
#define VALUE(tlv, kind, type, field) { .data_type = (kind), .elem_len = 1, .elem_size = sizeof(type), .array_type = NO_ARRAY, \
				  .tlv_type = (tlv), .offset = offsetof(struct host_cap_phone, field) }

static const struct qmi_elem_info host_cap_phone_ei[] = {
	OPTIONAL(0x10, num_clients_valid), VALUE(0x10, QMI_UNSIGNED_4_BYTE, u32, num_clients),
	OPTIONAL(0x11, wake_msi_valid), VALUE(0x11, QMI_UNSIGNED_4_BYTE, u32, wake_msi),
	OPTIONAL(0x14, bdf_support_valid), VALUE(0x14, QMI_UNSIGNED_1_BYTE, u8, bdf_support),
	OPTIONAL(0x16, m3_support_valid), VALUE(0x16, QMI_UNSIGNED_1_BYTE, u8, m3_support),
	OPTIONAL(0x17, m3_cache_support_valid), VALUE(0x17, QMI_UNSIGNED_1_BYTE, u8, m3_cache_support),
	OPTIONAL(0x1a, cal_done_valid), VALUE(0x1a, QMI_UNSIGNED_1_BYTE, u8, cal_done),
	OPTIONAL(0x1f, ddr_range_valid),
	{ .data_type = QMI_STRUCT, .elem_len = HOST_DDR_RANGES, .elem_size = sizeof(struct host_ddr_range),
	  .array_type = STATIC_ARRAY, .tlv_type = 0x1f, .offset = offsetof(struct host_cap_phone, ddr_range),
	  .ei_array = host_ddr_range_ei },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

/*
 * A request of the driver's to the firmware, on its way out (linux/soc/qcom/qmi.h, ours). One
 * matters here: the mode. With any mode but mission the radio's registers stop answering, and
 * the driver does not always let go of the copy engines first -- where its start fails late,
 * core.c asks for the mode "off" and stops the bus after that (ath11k_core_stop()). So the
 * copy engines are let go of here, before the request leaves.
 */
int
lx_qmi_send_request(struct qmi_handle *qmi, struct sockaddr_qrtr *sq, struct qmi_txn *txn, int msg_id, size_t largest,
    const struct qmi_elem_info *ei, const void *structure)
{
	if (msg_id == QMI_WLANFW_HOST_CAP_REQ_V01 && bus.pcie) {
		const struct qmi_wlanfw_host_cap_req_msg_v01 *theirs = structure;
		struct ath11k_base *ab = container_of(qmi, struct ath11k_qmi, handle)->ab;
		static struct host_cap_phone cap;

		memset(&cap, 0, sizeof(cap));
		cap.num_clients_valid = 1;
		cap.num_clients = 1;
		cap.wake_msi_valid = bus.irq;
		cap.wake_msi = ab->pci.msi.ep_base_data + WAKE_VECTOR;
		cap.bdf_support_valid = cap.bdf_support = 1;
		cap.m3_support_valid = cap.m3_support = 1;
		cap.m3_cache_support_valid = cap.m3_cache_support = 1;
		cap.cal_done_valid = 1;
		cap.cal_done = theirs->cal_done;
		cap.ddr_range_valid = 1;
		cap.ddr_range[0].start = HOST_DDR_START;
		cap.ddr_range[0].size = HOST_DDR_SIZE;
		lx_tell("lx: the host capabilities as a phone's: wake vector data %u, addresses %#llx + %#llx, no \"nm_modem\"\n",
		    cap.wake_msi, HOST_DDR_START, HOST_DDR_SIZE);
		return (qmi_send_request(qmi, sq, txn, msg_id, HOST_CAP_MAX_LEN, host_cap_phone_ei, &cap));
	}
	if (msg_id == QMI_WLANFW_WLAN_MODE_REQ_V01) {
		u32 mode = ((const struct qmi_wlanfw_wlan_mode_req_msg_v01 *)structure)->mode;

		if (mode != ATH11K_FIRMWARE_MODE_NORMAL && __atomic_load_n(&bus.looking, __ATOMIC_ACQUIRE)) {
			printf("lx: the driver asks for mode %u while the copy engines are still looked at: they are let go of first\n",
			    mode);
		}
		if (mode != ATH11K_FIRMWARE_MODE_NORMAL) {
			bus_quiet();
		}
		/*
		 * From xiongnemo/hakios-alioth (8f4b0b0). Munch's MHI queues the packet;
		 * the separate QMI transaction wait is where the missing reply costs time.
		 * wifi_off_wait=N  Wait up to N ms for the PCIe WLAN-off reply (Munch: 300, 0: normal timeout).
		 */
		if (bus.pcie && mode == ATH11K_FIRMWARE_MODE_OFF) {
			unsigned wait_ms = lx_os_option("wifi_off_wait");

			txn->wlan_off_wait_ms = min_t(unsigned, wait_ms, ATH11K_QMI_WLANFW_TIMEOUT_MS);
		}
		bus.mission = mode == ATH11K_FIRMWARE_MODE_NORMAL;
		lx_tell("lx: the firmware is asked for mode %u (0: mission, 4: off, 7: calibration)\n", mode);
	}
	return (qmi_send_request(qmi, sq, txn, msg_id, largest, ei, structure));
}

/*
 * The caller waits only after a successful send. Keep any actual reply or transport error.
 * On a shortened WLAN-off timeout, ath11k accepts -ENETRESET and proceeds with shutdown.
 */
int
lx_qmi_txn_wait(struct qmi_txn *txn, unsigned long timeout)
{
	unsigned wait_ms = txn->wlan_off_wait_ms;

	if (wait_ms == 0) {
		return qmi_txn_wait(txn, timeout);
	}
	int ret = hakios_qmi_txn_wait_ms(txn, wait_ms);

	return ret == -ETIMEDOUT ? -ENETRESET : ret;
}

/* ---- the radio's interrupts ---------------------------------------------------------------------- */

/*
 * With wifi_ce_storm=1, per copy engine: interrupts, those whose service called none of the pipe's
 * callbacks (empty), and a guard -- CE_EMPTY_STORM empty ones within a second (a storm; one that did work starts the
 * count again) and the CE's vector is left masked, its ring served by the 100 ms look as without interrupts. (A CE
 * whose interrupts are empty by nature and few -- CE3's send completions, ~80 a run -- never reaches it: session
 * 201602 with a plain 64-in-a-row rule left CE3 too.) The callbacks are wrapped (one wrapper a pipe, so whoever serves
 * the ring, the look too, still reaches the driver's own) and only counted.
 */
#define CE_EMPTY_STORM	32			/* empty interrupts within one second: a storm */
static void (*ce_recv_orig[CE_COUNT_MAX])(struct ath11k_base *, struct sk_buff *);
static void (*ce_send_orig[CE_COUNT_MAX])(struct ath11k_base *, struct sk_buff *);
static unsigned long long ce_calls[CE_COUNT_MAX], ce_irqs[CE_COUNT_MAX], ce_empty[CE_COUNT_MAX];
static unsigned ce_empty_run[CE_COUNT_MAX];	/* empty ones in the current second */
static unsigned long long ce_window[CE_COUNT_MAX];	/* when that second began (ns) */
static bool ce_left[CE_COUNT_MAX];
#define CE_WRAP(n) \
	static void ce_recv_##n(struct ath11k_base *ab, struct sk_buff *skb) { __atomic_add_fetch(&ce_calls[n], 1, __ATOMIC_RELAXED); ce_recv_orig[n](ab, skb); } \
	static void ce_send_##n(struct ath11k_base *ab, struct sk_buff *skb) { __atomic_add_fetch(&ce_calls[n], 1, __ATOMIC_RELAXED); ce_send_orig[n](ab, skb); }
CE_WRAP(0) CE_WRAP(1) CE_WRAP(2) CE_WRAP(3) CE_WRAP(4) CE_WRAP(5) CE_WRAP(6) CE_WRAP(7) CE_WRAP(8) CE_WRAP(9)
CE_WRAP(10) CE_WRAP(11)
static void (*const ce_recv_wrap[])(struct ath11k_base *, struct sk_buff *) = { ce_recv_0, ce_recv_1, ce_recv_2,
	ce_recv_3, ce_recv_4, ce_recv_5, ce_recv_6, ce_recv_7, ce_recv_8, ce_recv_9, ce_recv_10, ce_recv_11 };
static void (*const ce_send_wrap[])(struct ath11k_base *, struct sk_buff *) = { ce_send_0, ce_send_1, ce_send_2,
	ce_send_3, ce_send_4, ce_send_5, ce_send_6, ce_send_7, ce_send_8, ce_send_9, ce_send_10, ce_send_11 };
_Static_assert(CE_COUNT_MAX <= 12, "one wrapper a pipe");

/* A copy engine's interrupt (pcic.c: ath11k_pcic_ce_interrupt_handler() and its tasklet). */
static void
irq_ce(void *argument)
{
	struct ath11k_ce_pipe *pipe = argument;

	unsigned n = pipe->pipe_num;
	unsigned long long before;
	bool has_cb = pipe->recv_cb == ce_recv_wrap[n];	/* (receive rings only: a send ring left masked starves the WMI commands, 211414) */

	mutex_lock(&bus.service);
	if (!ce_storm_enabled) {
		ath11k_ce_per_engine_service(pipe->ab, n);
		mutex_unlock(&bus.service);
		lx_os_irq_enable(bus.ce_vector[n]);
		return;
	}
	before = __atomic_load_n(&ce_calls[n], __ATOMIC_RELAXED);
	ath11k_ce_per_engine_service(pipe->ab, n);
	ce_irqs[n]++;
	if (__atomic_load_n(&ce_calls[n], __ATOMIC_RELAXED) == before) {
		unsigned long long now = lx_os_nanoseconds();

		ce_empty[n]++;
		if (now - ce_window[n] > 1000000000ull) {
			ce_window[n] = now;
			ce_empty_run[n] = 0;
		}
		ce_empty_run[n]++;
	} else {
		ce_empty_run[n] = 0;
	}
	if (has_cb && (ce_left[n] || ce_empty_run[n] >= CE_EMPTY_STORM)) {
		if (!ce_left[n]) {
			ce_left[n] = true;
			lx_tell("lx: CE%u: %u interrupts within a second brought nothing (%llu of %llu so far): its vector stays masked, the "
			    "100 ms look serves it\n", n, CE_EMPTY_STORM, ce_empty[n], ce_irqs[n]);
		}
		mutex_unlock(&bus.service);
		return;
	}
	mutex_unlock(&bus.service);
	lx_os_irq_enable(bus.ce_vector[n]);
}

/* A data path group's (pcic.c: ath11k_pcic_ext_interrupt_handler() and its NAPI poll, until it has less to do than allowed). */
static void
irq_group(void *argument)
{
	struct ath11k_ext_irq_grp *group = argument;
	int done;

	mutex_lock(&bus.service);
	do {
		done = __atomic_load_n(&bus.data, __ATOMIC_ACQUIRE) ? ath11k_dp_service_srng(group->ab, group, DATA_BUDGET) : 0;
	} while (done >= DATA_BUDGET);
	mutex_unlock(&bus.service);
	if (__atomic_load_n(&bus.data, __ATOMIC_ACQUIRE)) {
		lx_os_irq_enable(bus.group_vector[group->grp_id]);
	}
}

static void
irq_unwrap_ce(struct ath11k_base *ab)
{
	/* An HTC poll already in a wrapper still needs its original callback. */
	if (!ce_storm_enabled) {
		return;
	}
	for (unsigned i = 0; i < ab->hw_params.ce_count; i++) {
		struct ath11k_ce_pipe *pipe = &ab->ce.ce_pipe[i];

		if (pipe->recv_cb == ce_recv_wrap[i]) {
			pipe->recv_cb = ce_recv_orig[i];
		}
		if (pipe->send_cb == ce_send_wrap[i]) {
			pipe->send_cb = ce_send_orig[i];
		}
	}
}

/* pcic.c: ath11k_pcic_config_irq(), for this chip: which vector is whose, and the functions for them, all masked */
static int
irq_attach(struct ath11k_base *ab)
{
	const struct ath11k_msi_user *ce = &msi_config->users[0], *dp = &msi_config->users[1];
	unsigned index = 0;
	int ret;

	for (unsigned i = 0; i < CE_COUNT_MAX; i++) {
		bus.ce_vector[i] = -1;
		__atomic_store_n(&ce_calls[i], 0, __ATOMIC_RELAXED);
		ce_irqs[i] = ce_empty[i] = ce_window[i] = ce_empty_run[i] = 0;
		ce_left[i] = false;
	}
	for (unsigned i = 0; i < ATH11K_EXT_IRQ_GRP_NUM_MAX; i++) {
		bus.group_vector[i] = -1;
	}
	for (unsigned i = 0; i < ab->hw_params.ce_count; i++) {
		if (ath11k_ce_get_attr_flags(ab, i) & CE_ATTR_DIS_INTR) {
			continue;
		}
		struct ath11k_ce_pipe *pipe = &ab->ce.ce_pipe[i];

		bus.ce_vector[i] = (int)(index++ % ce->num_vectors + ce->base_vector);
		if (ce_storm_enabled && pipe->recv_cb != NULL) {
			ce_recv_orig[i] = pipe->recv_cb;
			pipe->recv_cb = ce_recv_wrap[i];
		}
		if (ce_storm_enabled && pipe->send_cb != NULL) {
			ce_send_orig[i] = pipe->send_cb;
			pipe->send_cb = ce_send_wrap[i];
		}
		if ((ret = lx_os_irq_attach((unsigned)bus.ce_vector[i], irq_ce, &ab->ce.ce_pipe[i])) != 0) {
			return (ret);
		}
	}
	for (unsigned i = 0; i < ATH11K_EXT_IRQ_GRP_NUM_MAX; i++) {
		const struct ath11k_hw_ring_mask *mask = ab->hw_params.ring_mask;

		ab->ext_irq_grp[i].ab = ab;
		ab->ext_irq_grp[i].grp_id = i;
		if (!(mask->tx[i] || mask->rx[i] || mask->rx_err[i] || mask->rx_wbm_rel[i] || mask->reo_status[i] ||
		    mask->rxdma2host[i] || mask->host2rxdma[i] || mask->rx_mon_status[i])) {
			continue;
		}
		bus.group_vector[i] = (int)(i % dp->num_vectors + dp->base_vector);
		if ((ret = lx_os_irq_attach((unsigned)bus.group_vector[i], irq_group, &ab->ext_irq_grp[i])) != 0) {
			return (ret);
		}
	}
	return (0);
}

/* What came, by vector: for the log. */
static void
irq_say(void)
{
	char line[400] = "";

	for (unsigned v = 0; v < msi_config->total_vectors; v++) {
		unsigned long long count = lx_os_irq_count(v);

		if (count != 0) {
			snprintf(line + strlen(line), sizeof(line) - strlen(line), " %u: %llu,", v, count);
		}
	}
	lx_tell("lx: the radio's interrupts by vector (the copy engines' first, then the data path's groups):%s the thread found "
	    "%llu times work no interrupt had brought\n", line[0] ? line : " NONE", bus.late);
	if (ce_storm_enabled) {
		line[0] = 0;
		mutex_lock(&bus.service);
		for (unsigned i = 0; i < CE_COUNT_MAX; i++) {
			if (ce_irqs[i] != 0) {
				snprintf(line + strlen(line), sizeof(line) - strlen(line), " CE%u %llu/%llu%s,", i, ce_irqs[i],
				    ce_empty[i], ce_left[i] ? " (polled)" : "");
			}
		}
		mutex_unlock(&bus.service);
		lx_tell("lx: copy engine interrupts / empty interrupts:%s\n", line[0] != 0 ? line : " none");
	}
}

static int
bus_get_user_msi_vector(struct ath11k_base *ab, char *user, int *count, u32 *user_base_data, u32 *base_vector)
{
	for (unsigned i = 0; i < msi_config->total_users; i++) {
		if (strcmp(user, msi_config->users[i].name) == 0) {
			*count = (int)msi_config->users[i].num_vectors;
			*base_vector = msi_config->users[i].base_vector;
			*user_base_data = msi_config->users[i].base_vector + ab->pci.msi.ep_base_data;
			return (0);
		}
	}
	return (-EINVAL);
}

static void
bus_get_msi_address(struct ath11k_base *ab, u32 *low, u32 *high)
{
	*low = ab->pci.msi.addr_lo;
	*high = ab->pci.msi.addr_hi;
}

/* pcic.c: ath11k_pcic_get_ce_msi_idx(): the copy engines with interrupts, counted */
static void
bus_get_ce_msi_idx(struct ath11k_base *ab, u32 ce_id, u32 *index)
{
	u32 n = 0;

	for (u32 i = 0; i < ab->hw_params.ce_count && i != ce_id; i++) {
		n += !(ath11k_ce_get_attr_flags(ab, i) & CE_ATTR_DIS_INTR);
	}
	*index = n;
}

/* pcic.c: ath11k_pcic_start(), with the thread above where it enables the interrupts */
static int
bus_start(struct ath11k_base *ab)
{
	int ret;

	set_bit(ATH11K_FLAG_DEVICE_INIT_DONE, &ab->dev_flags);
	printf("lx: the driver starts the bus: buffers for the copy engines that receive (%u reads and %u writes of the chip's "
	    "registers so far; the configuration the firmware was sent named %u shadow registers)\n", bus.reads, bus.writes,
	    ab->qmi.ce_cfg.shadow_reg_v2_len);
	ath11k_ce_rx_post_buf(ab);
	say_repeats();
	lx_tell("lx: the rings are set up and the copy engines have their buffers: the bus is started\n");
	/*
	 * (here and not when the driver is set up: the firmware is asked for calibration in between, and
	 * the copy engines are let go of for that, interrupts and all; see lx_qmi_send_request())
	 */
	if (bus.irq && (ret = irq_attach(ab)) != 0) {
		lx_tell("lx: wifi_irq: the radio's interrupts cannot be had (%d): its rings are looked at every 100 ms only\n", ret);
		lx_os_irq_detach_all();
		irq_unwrap_ce(ab);
	}
	if (bus.irq) {
		for (unsigned i = 0; i < CE_COUNT_MAX; i++) {
			if (bus.ce_vector[i] >= 0) {
				lx_os_irq_enable((unsigned)bus.ce_vector[i]);
			}
		}
	}
	unsigned idle_ms = lx_os_option("wifi_idle");

	lx_os_lock();
	bus.idle_ms = MIN(idle_ms, 500u);
	__atomic_store_n(&bus.looks, true, __ATOMIC_RELEASE);
	__atomic_store_n(&bus.looking, true, __ATOMIC_RELEASE);
	lx_os_unlock();
	if (lx_os_thread("wifi-rings", bus_looks, ab) != 0) {
		lx_os_lock();
		__atomic_store_n(&bus.looking, false, __ATOMIC_RELEASE);
		__atomic_store_n(&bus.looks, false, __ATOMIC_RELEASE);
		lx_os_wakeup(&bus.looks);
		lx_os_unlock();
		if (ce_storm_enabled) {
			lx_os_irq_detach_all();
			irq_unwrap_ce(ab);
		}
		return (-ENOMEM);
	}
	return (0);
}

/* pcic.c: ath11k_pcic_stop() */
static void
bus_stop(struct ath11k_base *ab)
{
	bus_quiet();
	irq_unwrap_ce(ab);
	bus.closed = true;
	timer_delete_sync(&ab->rx_replenish_retry);
	ath11k_ce_cleanup_pipes(ab);
	printf("lx: the driver stops the bus (%u reads and %u writes of the chip's registers in all, %u of the writes a ring's "
	    "pointer written what it held)\n", bus.reads, bus.writes, bus.same);
}

/* pcic.c: ath11k_pcic_map_service_to_pipe(): which copy engines carry a service, by the chip's table */
static int
bus_map_service_to_pipe(struct ath11k_base *ab, u16 service, u8 *up, u8 *down)
{
	bool has_up = false, has_down = false;

	for (u32 i = 0; i < ab->hw_params.svc_to_ce_map_len; i++) {
		const struct service_to_pipe *entry = &ab->hw_params.svc_to_ce_map[i];
		u32 direction = __le32_to_cpu(entry->pipedir);

		if (__le32_to_cpu(entry->service_id) != service) {
			continue;
		}
		if (direction == PIPEDIR_IN || direction == PIPEDIR_INOUT) {
			*down = (u8)__le32_to_cpu(entry->pipenum);
			has_down = true;
		}
		if (direction == PIPEDIR_OUT || direction == PIPEDIR_INOUT) {
			*up = (u8)__le32_to_cpu(entry->pipenum);
			has_up = true;
		}
	}
	return (has_up && has_down ? 0 : -ENOENT);
}

static int
bus_power_up(struct ath11k_base *ab)
{
	int ret = -lx_os_rproc_boot();

	if (ret == 0 && bus.pcie) {
		unsigned long size = 0;

		ab->mem = lx_os_radio_bar(&size);
		ab->mem_len = size;
		bus.window = ~0u;		/* (the chip's global reset has cleared the register) */
		printf("lx: the card is up, its registers mapped (%lu KB); hardware version %#x\n", size >> 10, ioread32((u8 *)ab->mem +
		    0x224));
	}
	return (ret);
}

static void
bus_power_down(struct ath11k_base *ab, bool is_suspend)
{
}

/* pcic.c: ath11k_pcic_ext_irq_enable(): the data path's rings are set up, and are looked at from here on */
static void
bus_irq_enable(struct ath11k_base *ab)
{
	for (unsigned i = 0; i < ATH11K_EXT_IRQ_GRP_NUM_MAX; i++) {
		ab->ext_irq_grp[i].ab = ab;
		ab->ext_irq_grp[i].grp_id = i;
	}
	__atomic_store_n(&bus.data, true, __ATOMIC_RELEASE);
	lx_bus_kick();
	for (unsigned i = 0; bus.irq && i < ATH11K_EXT_IRQ_GRP_NUM_MAX; i++) {
		if (bus.group_vector[i] >= 0) {
			lx_os_irq_enable((unsigned)bus.group_vector[i]);
		}
	}
}

static void
bus_irq_disable(struct ath11k_base *ab)
{
	bus_quiet();
}

static const struct ath11k_hif_ops bus_ops = {
	.read32 = bus_read32,
	.write32 = bus_write32,
	.irq_enable = bus_irq_enable,
	.irq_disable = bus_irq_disable,
	.start = bus_start,
	.stop = bus_stop,
	.map_service_to_pipe = bus_map_service_to_pipe,
	.power_up = bus_power_up,
	.power_down = bus_power_down,
	/* (no interrupt vectors are offered: the rings are then set up without any, see ce.c) */
};

/* ... and with the radio's interrupts: the vectors, and where the radio writes to raise one */
static const struct ath11k_hif_ops bus_ops_irq = {
	.read32 = bus_read32,
	.write32 = bus_write32,
	.irq_enable = bus_irq_enable,
	.irq_disable = bus_irq_disable,
	.start = bus_start,
	.stop = bus_stop,
	.map_service_to_pipe = bus_map_service_to_pipe,
	.power_up = bus_power_up,
	.power_down = bus_power_down,
	.get_user_msi_vector = bus_get_user_msi_vector,
	.get_msi_address = bus_get_msi_address,
	.get_ce_msi_idx = bus_get_ce_msi_idx,
};

/* ---- the device tree, of which there is none ------------------------------------------------------ */

int
of_property_read_string(const struct device_node *np, const char *name, const char **out)
{
	return (-EINVAL);
}

bool
of_machine_is_compatible(const char *compatible)
{
	return (false);
}

int
of_reserved_mem_region_to_resource(const struct device_node *np, unsigned int index, struct resource *res)
{
	return (-ENODEV);
}

/*
 * The radio's own address, which the driver asks its device for before it falls back on what the
 * firmware says (mac.c: ath11k_mac_register()); this radio's firmware says none. The kernel has
 * it, if it was given one. Nothing here says the address.
 */
int
linuxkpi_device_get_mac_address(struct device *dev, char *address)
{
	return (lx_os_radio_address((unsigned char *)address) ? 0 : -ENOENT);
}

/* ---- what the firmware has said of the radio ------------------------------------------------------- */

/* After "unified ready": what wmi.c has kept of the firmware's two announcements. */
static void
say_radio(struct ath11k_base *ab)
{
	const struct ath11k_targ_cap *t = &ab->target_caps;

	printf("lx: THE FIRMWARE SAYS OF THE RADIO: %u radio(s); %u chains (mask %#x); up to %u channels in a scan, %u MACs; "
	    "transmit power %d..%d; phy %#x, HT %#x, VHT %#x (MCS %#x), system %#x\n", ab->num_radios, t->num_rf_chains,
	    t->txrx_chainmask, t->max_num_scan_channels, t->max_supported_macs, (int)t->hw_min_tx_power, (int)t->hw_max_tx_power,
	    t->phy_capability, t->ht_cap_info, t->vht_cap_info, t->vht_supp_mcs, t->sys_cap_info);
	printf("lx: firmware ready, packet log definitions checksum %#x\n", ab->pktlog_defs_checksum);
	for (unsigned i = 0; i < ab->num_radios && i < MAX_RADIOS; i++) {
		const struct ath11k_hal_reg_capabilities_ext *r = &ab->hal_reg_cap[i];
		const struct ath11k_pdev_cap *c = &ab->pdevs[i].cap;

		printf("lx: radio %u (pdev %u, phy %u): bands%s%s (%#x); 2.4 GHz %u..%u MHz, 5 GHz and up %u..%u MHz; regulatory "
		    "domain %#x, wireless modes %#x; chains tx %#x rx %#x; VHT %#x, A-MPDU density %u\n", i, ab->pdevs[i].pdev_id,
		    r->phy_id, c->supported_bands & WMI_HOST_WLAN_2G_CAP ? " 2.4 GHz" : "", c->supported_bands &
		    WMI_HOST_WLAN_5G_CAP ? " 5 GHz" : "", c->supported_bands, r->low_2ghz_chan, r->high_2ghz_chan, r->low_5ghz_chan,
		    r->high_5ghz_chan, r->eeprom_reg_domain, r->wireless_modes, c->tx_chain_mask, c->rx_chain_mask, c->vht_cap,
		    c->ampdu_density);
		for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
			const struct ath11k_band_cap *b = &c->band[band];

			if (b->max_bw_supported == 0 && b->ht_cap_info == 0 && b->he_cap_info[0] == 0) {
				continue;
			}
			printf("lx: radio %u, band %u (0: 2.4 GHz, 1: 5 GHz, 3: 6 GHz): widest channel code %u, HT %#x, HE %#x %#x "
			    "(MCS %#x), HE at 6 GHz %#x\n", i, band, b->max_bw_supported, b->ht_cap_info, b->he_cap_info[0],
			    b->he_cap_info[1], b->he_mcs, b->he_6ghz_capa);
		}
	}
}

/* ---- the entries ---------------------------------------------------------------------------------- */

void lx_mon_timer_is(struct timer_list *timer);

static struct ath11k_base *volatile driver;	/* the driver, while it is up: between lx_start() and lx_stop() */

/* Report counters from the driver's receive error rings. */
void
lx_rx_errors(void)
{
	struct ath11k_base *ab = driver;
	char line[320];
	int at;

	if (ab == NULL) {
		return;
	}
	at = snprintf(line, sizeof(line), "lx: the driver's receive errors: %u frames to its error ring; DMA's by code:",
	    ab->soc_stats.err_ring_pkts);
	for (int i = 0; i < HAL_REO_ENTR_RING_RXDMA_ECODE_MAX && at < (int)sizeof(line) - 24; i++) {
		if (ab->soc_stats.rxdma_error[i] != 0) {
			at += snprintf(line + at, sizeof(line) - at, " %d: %u", i, ab->soc_stats.rxdma_error[i]);
		}
	}
	at += snprintf(line + at, sizeof(line) - at, "; reordering's by code:");
	for (int i = 0; i < HAL_REO_DEST_RING_ERROR_CODE_MAX && at < (int)sizeof(line) - 24; i++) {
		if (ab->soc_stats.reo_error[i] != 0) {
			at += snprintf(line + at, sizeof(line) - at, " %d: %u", i, ab->soc_stats.reo_error[i]);
		}
	}
	lx_tell("%s\n", line);
}

int
lx_start(void)
{
	static struct device device;
	static struct device_node node;
	struct ath11k_base *ab;
	unsigned long long began;
	bool up;
	int ret;

	bus.how = lx_os_option("wifi_lx");
	if (lx_prepare() != 0) {
		lx_tell("lx: no thread, or no memory the radio can be given\n");
		return (ENOMEM);
	}
	/* what the driver has to say while it is being looked into; not in a session that just uses the radio */
	if (lx_os_option("wifi_quiet")) {
		ath11k_debug_mask = 0;
		bus.said = SAID_FIRST;
	} else {
		ath11k_debug_mask = ATH11K_DBG_QMI | ATH11K_DBG_BOOT | ATH11K_DBG_AHB | ATH11K_DBG_WMI | ATH11K_DBG_REG | ATH11K_DBG_MAC;
	}
	/*
	 * The driver's parameter "frame_mode": Ethernet. The firmware then puts frames into 802.11
	 * and takes them out of it, and ciphers them: what passes between the driver and the layer
	 * above is what goes over a cable.
	 */
	ath11k_frame_mode = ATH11K_HW_TXRX_ETHERNET;
	device.of_node = &node;
	device.kobj.name = "wifi";

	/* ahb.c: ath11k_ahb_probe(), for this chip; or pci.c: ath11k_pci_probe() */
	bus.pcie = lx_os_radio_is_pcie() != 0;
	if (bus.pcie) {
		msi_config = &msi_config_qca6390;
		spin_lock_init(&bus.window_lock);
	}
	ab = ath11k_core_alloc(&device, 0, bus.pcie ? ATH11K_BUS_PCI : ATH11K_BUS_AHB);
	if (ab == NULL) {
		return (ENOMEM);
	}
	ab->hif.ops = &bus_ops;
	bus.irq = false;
	ce_storm_enabled = false;
	if (lx_os_option("wifi_irq")) {
		unsigned long long address;
		unsigned data;

		/* (pcic.c: ath11k_pcic_init_msi_config() and what ahb.c takes from the device tree for this chip) */
		if (lx_os_irq_msi(&address, &data)) {
			mutex_init(&bus.service);
			ab->pci.msi.config = msi_config;
			ab->pci.msi.addr_lo = (u32)address;
			ab->pci.msi.addr_hi = (u32)(address >> 32);
			ab->pci.msi.ep_base_data = data;
			set_bit(ATH11K_FLAG_MULTI_MSI_VECTORS, &ab->dev_flags);
			ab->hif.ops = &bus_ops_irq;
			bus.irq = true;
			ce_storm_enabled = bus.pcie && lx_os_option("wifi_ce_storm") == 1;
		} else {
			lx_tell("lx: wifi_irq: the radio cannot be shown where to raise an interrupt: the rings are looked at, as before\n");
		}
	}
	ab->hw_rev = bus.pcie ? ATH11K_HW_QCA6390_HW20 : ATH11K_HW_WCN6750_HW10;
	ab->fw_mode = ATH11K_FIRMWARE_MODE_NORMAL;
	if (bus.pcie) {
		ab->id.vendor = 0x17cb;
		ab->id.device = 0x1101;
		ab->id.subsystem_vendor = 0x17cb;
		ab->id.subsystem_device = 0x0108;
	}
	if ((ret = ath11k_core_pre_init(ab)) != 0 || (ret = ath11k_hal_srng_init(ab)) != 0 || (ret = ath11k_ce_alloc_pipes(ab)) != 0) {
		lx_tell("lx: the driver does not get as far as its exchange with the firmware: %d\n", ret);
		return (-ret);
	}
	ab->qmi.ce_cfg.tgt_ce_len = ab->hw_params.target_ce_count;
	ab->qmi.ce_cfg.tgt_ce = ab->hw_params.target_ce_config;
	ab->qmi.ce_cfg.svc_to_ce_map_len = ab->hw_params.svc_to_ce_map_len;
	ab->qmi.ce_cfg.svc_to_ce_map = ab->hw_params.svc_to_ce_map;
	ab->qmi.service_ins_id = ab->hw_params.qmi_service_ins_id;
	printf("lx: the driver (\"%s\") is set up; its exchange with the firmware begins (registers: %s)\n", ab->hw_params.name,
	    bus.how >= 2 ? "for real" : "NOT TOUCHED, wifi_lx=1");
	lx_mon_timer_is(&ab->mon_reap_timer);
	if ((ret = ath11k_core_init(ab)) != 0) {
		lx_mon_timer_is(NULL);
		lx_tell("lx: the driver's start fails: %d\n", ret);
		return (-ret);
	}

	/*
	 * The rest happens on the driver's own threads, until core.c has been through its start (it
	 * says so with the flag below, whether that went well or not) or the exchange has failed.
	 * It went well if the bus is still up: core.c stops it where it gives up.
	 */
	began = lx_os_nanoseconds();
	while (!test_bit(ATH11K_FLAG_REGISTERED, &ab->dev_flags) && !test_bit(ATH11K_FLAG_QMI_FAIL, &ab->dev_flags) &&
	    lx_os_nanoseconds() - began < 60000000000ull) {
		lx_pause_ms(10);
	}
	up = test_bit(ATH11K_FLAG_REGISTERED, &ab->dev_flags) && __atomic_load_n(&bus.looks, __ATOMIC_ACQUIRE);
	lx_tell("lx: %llu ms after its start the driver %s; its flags: %#lx\n", (lx_os_nanoseconds() - began) / 1000000ull,
	    up ? "IS UP as far as it is built: the firmware has said \"unified ready\"" : test_bit(ATH11K_FLAG_REGISTERED,
	    &ab->dev_flags) ? "HAS GIVEN UP on the way and wound itself down" : "HAS NOT GOT THROUGH its exchange with the firmware",
	    ab->dev_flags);
	if (!up) {
		lx_mon_timer_is(NULL);
		lx_pause_ms(600);		/* (for core.c to have wound down: the mode "off") */
		ath11k_qmi_deinit_service(ab);
		return (test_bit(ATH11K_FLAG_REGISTERED, &ab->dev_flags) ? ETIMEDOUT : EIO);
	}
	lx_pause_ms(1000);			/* (for what the firmware says unasked once it is ready) */
	say_radio(ab);

	driver = ab;
	if (lx_os_option("wifi_station")) {
		/* whoever wants a network asks the kernel, and the kernel asks the station: the driver stays up until lx_stop() */
		if ((ret = lx_station_offer()) == 0) {
			return (0);
		}
	} else if (lx_os_option("wifi_join")) {
		if ((ret = lx_station_join()) == 0) {
			if (lx_os_option("wifi_hold")) {	/* (seconds to stay before returning: to see frames pass) */
				lx_pause_ms(1000 * lx_os_option("wifi_hold"));
				lx_station_say();
			}
			return (0);			/* the network is joined, and the driver stays up until lx_stop() */
		}
	} else {
		ret = lx_os_option("wifi_scan") ? lx_station_scan() : 0;
	}
	lx_stop();
	return (ret);
}

/* The thread that counts the ticks, and the memory the radio is shown: once. 0, or an errno. */
int
lx_prepare(void)
{
	return (lx_base_init() != 0 || lx_pool_init() != 0 ? ENOMEM : 0);
}

/* The network left, and the driver down as its own removal does it (the copy engines are let go of on the way: bus_quiet()). */
void
lx_stop(void)
{
	struct ath11k_base *ab = driver;

	if (ab == NULL) {
		return;
	}
	driver = NULL;
	/*
	 * The QRTR transport outlives the driver. Drop late QMI events while
	 * tearing down the driver so a server exit cannot start crash recovery.
	 */
	set_bit(ATH11K_FLAG_UNREGISTERING, &ab->dev_flags);
	lx_station_withdraw();
	lx_station_leave();
	lx_mon_timer_is(NULL);
	ath11k_core_deinit(ab);
	lx_tell("lx: the driver is down again\n");
}

int
lx_transmit(const unsigned char *frame, unsigned long length)
{
	return (driver != NULL ? lx_station_send(frame, length) : ENETDOWN);
}
