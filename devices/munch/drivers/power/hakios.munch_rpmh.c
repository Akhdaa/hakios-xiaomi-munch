/*
 * Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/xnu/files/bsd/dev/umi_rpmh.c), APSL 2.0.
 *
 * Sleep/wake TCS adapted from printlndarling/hakios-thyme a1a0923.
 *
 * Original notice:
 * UMI PM8150A L1 ACTIVE vote through the SM8250 RPMh apps DRV.
 * Adapted from the validated older UMI project; bounded waits, no recovery
 * or sleep/wake programming. Used by the gated UMI touch and PCIe clients.
 *
 * Munch uses the ACTIVE client for display power-domain and bandwidth votes.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <machine/machine_routines.h>

/* Preserve hardware diagnostics in the USB log even in quiet UI boots. */
extern void hakios_tl(const char *, ...) __printflike(1, 2);
#define printf hakios_tl
extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern lck_mtx_t hakios_rsc_lock;
extern vm_offset_t ml_io_map_wcomb(vm_offset_t, vm_size_t);

/* Applications RSC DRV2, followed by its TCS bank. */
#define RH_RSC_PA       0x18220000u
#define RH_TCS_OFFSET   0x0d00u
#define RH_TCS_SIZE     0x3000u
#define RH_DB_PA        0x80860000u
#define RH_DB_SIZE      0x20000u
#define RH_GIC_PA       0x17a00000u
#define RH_DRV          2u
#define RH_ACTIVE_N     2u       /* DT order: ACTIVE 2, SLEEP 3, WAKE 3 */
#define RH_NORMAL_N     8u       /* hidden CONTROL TCS is not in this bank */
#define RH_TCS_STRIDE   0x2a0u
#define RH_CMD_STRIDE   0x14u
#define RH_IRQ_EN       0x00u
#define RH_IRQ_STATUS   0x04u
#define RH_IRQ_CLEAR    0x08u
#define RH_WAIT         0x10u
#define RH_CONTROL      0x14u
#define RH_STATUS       0x18u
#define RH_ENABLE       0x1cu
#define RH_MSGID        0x30u
#define RH_ADDR         0x34u
#define RH_DATA         0x38u
#define RH_CMD_STATUS   0x3cu
#define RH_AMC_EN       (1u << 16)
#define RH_TRIGGER      (1u << 24)
#define RH_ISSUED       (1u << 8)
#define RH_COMPLETE     (1u << 16)
#define RH_WRITE_ACK    (8u | (1u << 8) | (1u << 16))
#define RH_DB_MAGIC     0x0c0330dbu
#define RH_DB_HEADER    144u
#define RH_DB_ENTRY     24u
#define RH_DB_MAX       0x100000u /* policy bound, not a DT size */
#define RH_ARC          3u
#define RH_BCM          5u       /* bus clock manager */
#define RH_TIMEOUT_US   100000u

static vm_offset_t rh_rsc, rh_tcs, rh_db, rh_gic;
static uint32_t rh_db_size;
static unsigned rh_ncpt;
static bool rh_poisoned;
static uint32_t rh_uncertain_irq;

/* Serialize the cached mappings, cmd-db lookup and votes with the other APPS voters. */
static bool
rh_take(void)
{
	if (!ml_get_interrupts_enabled()) {
		return lck_mtx_try_lock(&hakios_rsc_lock);
	}
	for (unsigned waited = 0; waited < 500; waited++) {
		if (lck_mtx_try_lock(&hakios_rsc_lock)) {
			return true;
		}
		delay(1000);
	}
	printf("munch RPMh: the TCS stayed busy for 500 ms\n");
	return false;
}

static uint32_t
rh_read(vm_offset_t base, uint32_t off)
{
	uint32_t v = *(volatile uint32_t *)(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static void
rh_write(vm_offset_t base, uint32_t off, uint32_t value)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = value;
	__asm__ volatile("dsb osh" ::: "memory");
}

static bool
rh_sync(uint32_t off, uint32_t value)
{
	rh_write(rh_tcs, off, value);
	for (unsigned i = 0; i < 1000; ++i) {
		if (rh_read(rh_tcs, off) == value) {
			return true;
		}
		delay(1);
	}
	printf("munch RPMh: readback timeout off=%#x want=%#x got=%#x\n",
	    off, value, rh_read(rh_tcs, off));
	return false;
}

/* DB is little endian; avoid packed structs and unaligned Device loads. */
static uint16_t
rh_db16(uint32_t off)
{
	uint32_t v = rh_read(rh_db, off & ~3u);
	return (uint16_t)(v >> (8u * (off & 3u)));
}

static bool
rh_range(uint32_t off, uint32_t size)
{
	return off <= rh_db_size && size <= rh_db_size - off;
}

static int
rh_map(void)
{
	if (!rh_gic) {
		rh_gic = ml_io_map(RH_GIC_PA, 0x10000);
	}
	if (!rh_rsc) {
		rh_rsc = ml_io_map(RH_RSC_PA, RH_TCS_OFFSET + RH_TCS_SIZE);
		if (!rh_rsc) {
			printf("munch RPMh: RSC mapping failed\n");
			return ENOMEM;
		}
		rh_tcs = rh_rsc + RH_TCS_OFFSET;
	}
	uint32_t id = rh_read(rh_rsc, 0);
	uint32_t solver = rh_read(rh_rsc, 4);
	uint32_t config = rh_read(rh_rsc, 0x0c);
	unsigned major = (id >> 16) & 0xffu;
	unsigned count = (config >> (6u * RH_DRV)) & 0x3fu;
	rh_ncpt = (config >> 27) & 0x1fu;
	printf("munch RPMh: rsc=%#x tcs=%#x DRV=%u id=%#x solver=%#x config=%#x TCS=%u ncpt=%u\n",
	    RH_RSC_PA, RH_RSC_PA + RH_TCS_OFFSET, RH_DRV, id, solver, config, count, rh_ncpt);
	/* This client implements the pre-v3 layout only; do not guess v3 offsets. */
	if ((major != 1 && major != 2) || config == 0xffffffffu ||
	    solver == 0xffffffffu || count < RH_NORMAL_N ||
	    count > RH_TCS_SIZE / RH_TCS_STRIDE || rh_ncpt < 3 || rh_ncpt > 16) {
		printf("munch RPMh: unsupported RSC geometry/revision\n");
		return ENODEV;
	}
	if (!rh_db) {
		/* The Munch firmware reserves this cmd-db range in RAM. */
		uint32_t pa = RH_DB_PA;
		uint32_t size = RH_DB_SIZE;
		printf("munch RPMh: cmd-db pa=%#x size=%#x\n", pa, size);
		/* Firmware supplies the reserved RAM address; never scan physical RAM. */
		if (pa < 0x80000000u || (pa & 3u) || (size & 3u) ||
		    size < RH_DB_HEADER || size > RH_DB_MAX ||
		    (uint64_t)pa + size > 0x100000000ULL) {
			printf("munch RPMh: invalid cmd-db range\n");
			return EINVAL;
		}
		rh_db = ml_io_map_wcomb(pa, size);
		if (!rh_db) {
			return ENOMEM;
		}
		rh_db_size = size;
	}
	uint32_t db_version = rh_read(rh_db, 0);
	uint32_t magic = rh_read(rh_db, 4);
	uint32_t flags = rh_read(rh_db, 140);
	printf("munch RPMh: cmd-db version=%#x magic=%#x checksum=%#x flags=%#x\n",
	    db_version, magic, rh_read(rh_db, 136), flags);
	/* Linux only checks magic; version 1 is an intentionally stricter policy. */
	if (magic != RH_DB_MAGIC || db_version != 1 || (flags & 1u)) {
		printf("munch RPMh: unsupported/standalone cmd-db\n");
		return EINVAL;
	}
	return 0;
}

/* Look up a cmd-db resource address and its auxiliary data. */
static int
rh_lookup_slave(const char *res, unsigned want, uint32_t *address, uint32_t *aux_at, uint32_t *aux_len)
{
	uint32_t key[2] = {0, 0};
	if (res == NULL || res[0] == '\0' || strnlen(res, 9) > 8) {
		return EINVAL;
	}
	for (unsigned i = 0; i < 8 && res[i]; ++i) {
		key[i / 4] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4));
	}
	unsigned matches = 0;
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t h = 8u + 16u * i;
		unsigned slave = rh_db16(h);
		if (!slave) {
			break;
		}
		uint32_t entries = RH_DB_HEADER + rh_db16(h + 2);
		uint32_t aux = RH_DB_HEADER + rh_db16(h + 4);
		unsigned count = rh_db16(h + 6);
		if (slave < 3 || slave > 5 || (entries & 3u) ||
		    !rh_range(entries, count * RH_DB_ENTRY) || !rh_range(aux, 0)) {
			printf("munch RPMh: malformed cmd-db slave header %u\n", i);
			return EINVAL;
		}
		for (unsigned j = 0; j < count; ++j) {
			uint32_t e = entries + RH_DB_ENTRY * j;
			if (rh_read(rh_db, e) != key[0] || rh_read(rh_db, e + 4) != key[1]) {
				continue;
			}
			uint32_t addr = rh_read(rh_db, e + 16);
			uint32_t resource_aux = aux + rh_db16(e + 22);
			uint32_t resource_len = rh_db16(e + 20);
			/* BCMs are only word-aligned (SH0 need not be 16-byte aligned). */
			if (slave != want || (addr >> 16) != want || (addr & (want == RH_BCM ? 3u : 15u)) ||
			    !rh_range(resource_aux, resource_len) || (want == RH_ARC && (resource_aux & 1u))) {
				printf("munch RPMh: invalid entry for %s (slave %u, wanted %u)\n", res, slave, want);
				return EINVAL;
			}
			if (matches && (*address != addr || *aux_at != resource_aux || *aux_len != resource_len)) {
				printf("munch RPMh: conflicting entries for %s\n", res);
				return EINVAL;
			}
			*aux_at = resource_aux;
			*aux_len = resource_len;
			*address = addr;
			++matches;
			printf("munch RPMh: %s addr=%#x slave=%u aux-version=%#x priority=%#x:%#x\n",
			    res, addr, slave, rh_db16(h + 8),
			    rh_read(rh_db, e + 8), rh_read(rh_db, e + 12));
		}
	}
	if (matches == 0) {
		printf("munch RPMh: %s lookup matches=%u; refusing\n", res, matches);
		return ENODEV;
	}
	return 0;
}

static bool
rh_free(unsigned t)
{
	uint32_t b = t * RH_TCS_STRIDE;
	uint32_t status = rh_read(rh_tcs, b + RH_STATUS);

	/* UEFI leaves AMC_EN set on an empty idle ACTIVE slot. No trigger,
	 * commands, wait mask or pending completion may remain. */
	return status != 0 && status != 0xffffffffu &&
	    (rh_read(rh_tcs, b + RH_CONTROL) & ~RH_AMC_EN) == 0 &&
	    rh_read(rh_tcs, b + RH_ENABLE) == 0 &&
	    rh_read(rh_tcs, b + RH_WAIT) == 0 &&
	    !(rh_read(rh_tcs, RH_IRQ_STATUS) & (1u << t));
}

/*
 * The APPS DRV2 bank on SM8250 has ACTIVE 0-1, SLEEP 2-4 and WAKE 5-7.
 * Preserve the firmware's sleep/wake commands and restore our two slots before wake.
 */
#define RH_SLEEP_FIRST 2u
#define RH_WAKE_FIRST  5u
#define RH_SW_CMDS     7u
#define RH_BCM_COMMIT  (1u << 30)
#define RH_BCM_VOTE(v) (RH_BCM_COMMIT | (1u << 29) | ((v) << 14) | (v))

struct rh_sw_cmd {
	uint32_t msg, addr, data;
};

struct rh_sw_slot {
	uint32_t enable, wait;
	struct rh_sw_cmd cmd[16];
};

static struct rh_sw_slot rh_sw_saved[2];
static bool rh_sw_armed;

static void
rh_sw_read(unsigned t, struct rh_sw_slot *slot)
{
	uint32_t base = t * RH_TCS_STRIDE;

	slot->enable = rh_read(rh_tcs, base + RH_ENABLE);
	slot->wait = rh_read(rh_tcs, base + RH_WAIT);
	for (unsigned i = 0; i < rh_ncpt; i++) {
		uint32_t off = base + RH_CMD_STRIDE * i;

		slot->cmd[i] = (struct rh_sw_cmd){
			rh_read(rh_tcs, off + RH_MSGID), rh_read(rh_tcs, off + RH_ADDR),
			rh_read(rh_tcs, off + RH_DATA),
		};
	}
}

static void
rh_sw_write(unsigned t, const struct rh_sw_slot *slot)
{
	uint32_t base = t * RH_TCS_STRIDE;

	rh_write(rh_tcs, base + RH_ENABLE, 0);
	for (unsigned i = 0; i < rh_ncpt; i++) {
		uint32_t off = base + RH_CMD_STRIDE * i;

		rh_write(rh_tcs, off + RH_MSGID, slot->cmd[i].msg);
		rh_write(rh_tcs, off + RH_ADDR, slot->cmd[i].addr);
		rh_write(rh_tcs, off + RH_DATA, slot->cmd[i].data);
	}
	rh_write(rh_tcs, base + RH_WAIT, slot->wait);
	rh_write(rh_tcs, base + RH_ENABLE, slot->enable);
}

static bool
rh_sw_add(struct rh_sw_slot *slot, uint32_t addr, uint32_t data, bool wake)
{
	/* Append as a group after the firmware's other resources. */
	unsigned index = slot->enable == 0 ? 0 : 32u - __builtin_clz(slot->enable);

	if (index >= rh_ncpt) {
		return false;
	}
	uint32_t bit = 1u << index;
	slot->cmd[index] = (struct rh_sw_cmd){wake ? RH_WRITE_ACK : 0x10008u, addr, data};
	slot->enable |= bit;
	slot->wait = (slot->wait & ~bit) | (wake ? bit : 0);
	return true;
}

static void
rh_sw_remove(struct rh_sw_slot *slot, const uint32_t addresses[RH_SW_CMDS])
{
	unsigned next = 0;
	uint32_t wait = 0;

	for (unsigned i = 0; i < rh_ncpt; i++) {
		if (!(slot->enable & (1u << i))) {
			continue;
		}
		unsigned j = 0;
		while (j < RH_SW_CMDS && addresses[j] != slot->cmd[i].addr) {
			j++;
		}
		if (j == RH_SW_CMDS) {
			slot->cmd[next] = slot->cmd[i];
			wait |= ((slot->wait >> i) & 1u) << next;
			next++;
		}
	}
	slot->enable = (1u << next) - 1u;
	slot->wait = wait;
}

static int
rh_arc_corner(uint32_t aux, uint32_t len, unsigned corner)
{
	if (len < 2 || len > 32 || (len & 1u)) {
		return -1;
	}
	for (unsigned i = 0; i < len / 2; i++) {
		if (rh_db16(aux + 2 * i) >= corner) {
			return (int)i;
		}
	}
	return -1;
}

/* Called under hakios_rsc_lock, or after the other CPUs stop on loader return. */
int hakios_munch_rpmh_sleep_wake_locked(bool enable, uint32_t vote);

int
hakios_munch_rpmh_sleep_wake_locked(bool enable, uint32_t vote)
{
	static const char *const names[RH_SW_CMDS] = {"mx.lvl", "cx.lvl", "MC0", "SH0", "SN0", "CN0", "ACV"};
	struct rh_sw_slot sleep, wake, other;
	uint32_t addresses[RH_SW_CMDS], wake_data[RH_SW_CMDS];

	if (!enable) {
		if (rh_sw_armed) {
			rh_sw_write(RH_SLEEP_FIRST, &rh_sw_saved[0]);
			rh_sw_write(RH_WAKE_FIRST, &rh_sw_saved[1]);
			rh_sw_armed = false;
			printf("ddr: restored APPS RSC sleep/wake TCS\n");
		}
		return 0;
	}
	if (rh_sw_armed) {
		return 0;
	}
	int error = rh_map();
	if (error != 0 || rh_poisoned || rh_ncpt < RH_SW_CMDS || vote > 0x3fff) {
		return error != 0 ? error : EINVAL;
	}
	for (unsigned i = 0; i < RH_SW_CMDS; i++) {
		uint32_t aux, len;

		error = rh_lookup_slave(names[i], i < 2 ? RH_ARC : RH_BCM, &addresses[i], &aux, &len);
		if (error != 0) {
			return error;
		}
		if (i < 2) {
			/* Kona RPMH_REGULATOR_LEVEL_SVS (64); cmd-db supplies the index. */
			int level = rh_arc_corner(aux, len, 64);

			if (level < 0 || rh_db16(aux) != 0) {
				return ERANGE;
			}
			wake_data[i] = (uint32_t)level;
		} else {
			wake_data[i] = i == RH_SW_CMDS - 1 ? RH_BCM_COMMIT | (1u << 29) | 8u : RH_BCM_VOTE(vote);
		}
		for (unsigned j = 0; j < i; j++) {
			if (addresses[j] == addresses[i]) {
				return EINVAL;
			}
		}
	}
	rh_sw_read(RH_SLEEP_FIRST, &rh_sw_saved[0]);
	rh_sw_read(RH_WAKE_FIRST, &rh_sw_saved[1]);
	sleep = rh_sw_saved[0];
	wake = rh_sw_saved[1];
	for (unsigned t = RH_SLEEP_FIRST; t < RH_NORMAL_N; t++) {
		if (t == RH_SLEEP_FIRST || t == RH_WAKE_FIRST) {
			continue;
		}
		rh_sw_read(t, &other);
		for (unsigned i = 0; i < rh_ncpt; i++) {
			for (unsigned j = 0; (other.enable & (1u << i)) && j < RH_SW_CMDS; j++) {
				if (other.cmd[i].addr == addresses[j]) {
					return EBUSY;
				}
			}
		}
	}
	rh_sw_remove(&sleep, addresses);
	rh_sw_remove(&wake, addresses);
	/* Drop rails after the BCM votes on sleep, restore rails first on wake. */
	for (unsigned i = 0; i < RH_SW_CMDS; i++) {
		unsigned j = (i + 2) % RH_SW_CMDS;

		if (!rh_sw_add(&sleep, addresses[j], j < 2 ? 0 : RH_BCM_COMMIT, false) ||
		    !rh_sw_add(&wake, addresses[i], wake_data[i], true)) {
			return ENOSPC;
		}
	}
	rh_sw_write(RH_WAKE_FIRST, &wake);
	rh_sw_write(RH_SLEEP_FIRST, &sleep);
	rh_sw_armed = true;
	printf("ddr: armed APPS RSC sleep TCS %u (%#x) and wake TCS %u (%#x)\n",
	    RH_SLEEP_FIRST, sleep.enable, RH_WAKE_FIRST, wake.enable);
	return 0;
}

/* One ACTIVE request of up to three commands. */
static int
rh_send_cmds_locked(const uint32_t *addresses, const uint32_t *values, unsigned commands, bool *triggered)
{
	int chosen = -1;
	for (unsigned t = 0; t < RH_ACTIVE_N; ++t) {
		uint32_t b = t * RH_TCS_STRIDE;
		uint32_t enabled = rh_read(rh_tcs, b + RH_ENABLE);
		printf("munch RPMh: ACTIVE TCS%u idle=%#x control=%#x enable=%#x wait=%#x\n",
		    t, rh_read(rh_tcs, b + RH_STATUS), rh_read(rh_tcs, b + RH_CONTROL),
		    enabled, rh_read(rh_tcs, b + RH_WAIT));
		if (enabled & ~((1u << rh_ncpt) - 1u)) {
			return EIO;
		}
		for (unsigned c = 0; c < rh_ncpt; ++c) {
			if (enabled & (1u << c)) {
				uint32_t inherited_addr = rh_read(rh_tcs, b + RH_ADDR + c * RH_CMD_STRIDE);

				for (unsigned request = 0; request < commands; ++request) {
					if (inherited_addr == addresses[request]) {
						printf("munch RPMh: conflicting inherited request in TCS%u\n", t);
						return EBUSY;
					}
				}
			}
		}
		if (chosen < 0 && rh_free(t)) {
			chosen = (int)t;
		}
	}
	if (chosen < 0) {
		printf("munch RPMh: no empty idle ACTIVE TCS; leaving inherited state intact\n");
		return EBUSY;
	}
	unsigned t = (unsigned)chosen;
	uint32_t b = t * RH_TCS_STRIDE, bit = 1u << t;
	uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
	uint32_t inherited_control = rh_read(rh_tcs, b + RH_CONTROL);
	if (irq_en == 0xffffffffu || !rh_free(t)) {
		return EBUSY;
	}
	rh_uncertain_irq = bit;
	/* Only this TCS's source is masked. Other sources/CPU IRQs remain intact. */
	if (!rh_sync(RH_IRQ_EN, irq_en & ~bit)) {
		rh_poisoned = true;
		return EIO;
	}
	if (!rh_free(t)) {
		/* No payload was touched. Do not acknowledge somebody else's IRQ. */
		if (!rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
			rh_poisoned = true;
		}
		return EBUSY;
	}
	/* From here an uncertain write/timeout quarantines our slot for this boot. */
	rh_poisoned = true;
	uint32_t command_mask = (1u << commands) - 1;
	printf("munch RPMh: TCS%u ACTIVE %#x = %u commands=%u second=%u irq-enable=%#x\n",
	    t, addresses[0], values[0], commands, commands > 1 ? values[1] : 0, irq_en);
	for (unsigned c = 0; c < commands; ++c) {
		uint32_t cmd = b + c * RH_CMD_STRIDE;
		if (!rh_sync(cmd + RH_MSGID, RH_WRITE_ACK) ||
		    !rh_sync(cmd + RH_ADDR, addresses[c]) ||
		    !rh_sync(cmd + RH_DATA, values[c])) {
			return EIO;
		}
	}
	if (!rh_sync(b + RH_WAIT, command_mask) || !rh_sync(b + RH_ENABLE, command_mask) ||
	    !rh_sync(b + RH_CONTROL, 0) || !rh_sync(b + RH_CONTROL, RH_AMC_EN)) {
		return EIO;
	}
	/* The SM8250 APPS DRV2 interrupt is SPI5 (GIC INTID37), level high.
	 * Latch a completion IRQ only while that line is masked at the GIC and
	 * belongs to nonsecure Group1. No GIC state is changed. Without this
	 * latch, a fast transaction can finish before the first busy sample and
	 * leave only CMD_STATUS values identical to the previous transaction.
	 */
	bool latch_irq = rh_gic && (rh_read(rh_gic, 0x84) & (1u << 5)) &&
	    !(rh_read(rh_gic, 0xd04) & (1u << 5)) &&
	    !(rh_read(rh_gic, 0x104) & (1u << 5)) && !(rh_read(rh_gic, 0xc08) & (2u << 10));
	if (latch_irq && !rh_sync(RH_IRQ_EN, rh_read(rh_tcs, RH_IRQ_EN) | bit)) return EIO;
	if (triggered != NULL) {
		*triggered = true;
	}
	rh_write(rh_tcs, b + RH_CONTROL, RH_AMC_EN | RH_TRIGGER);
	uint32_t irq = 0, idle = 0, status[3] = {0, 0, 0};
	bool done = false, progress = false;
	for (unsigned us = 0; us < RH_TIMEOUT_US; ++us) {
		irq = rh_read(rh_tcs, RH_IRQ_STATUS);
		idle = rh_read(rh_tcs, b + RH_STATUS);
		bool complete = true;
		for (unsigned c = 0; c < commands; ++c) {
			status[c] = rh_read(rh_tcs, b + RH_CMD_STATUS + c * RH_CMD_STRIDE);
			complete &= status[c] != 0xffffffffu &&
			    (status[c] & (RH_ISSUED | RH_COMPLETE)) == (RH_ISSUED | RH_COMPLETE);
		}
		/* A fresh IRQ or observed execution transition excludes stale CMD_STATUS. */
		progress |= idle == 0 || !complete;
		if (idle && idle != 0xffffffffu && irq != 0xffffffffu &&
		    ((irq & bit) || progress) && complete) {
			done = true;
			break;
		}
		delay(1);
	}
	printf("munch RPMh: TCS%u done=%d latch=%d irq=%#x idle=%#x control=%#x cmd-status=%#x/%#x/%#x\n",
	    t, done, latch_irq, irq, idle, rh_read(rh_tcs, b + RH_CONTROL), status[0], status[1], status[2]);
	if (!done) {
		printf("munch RPMh: timeout; TCS quarantined, IRQ remains masked; no reset/retry\n");
		return ETIMEDOUT;
	}
	/* Proven completion: clear trigger before mode, then free only our commands. */
	if (!rh_sync(RH_IRQ_EN, rh_read(rh_tcs, RH_IRQ_EN) & ~bit) ||
	    !rh_sync(b + RH_CONTROL, RH_AMC_EN) || !rh_sync(b + RH_CONTROL, inherited_control) ||
	    !rh_sync(b + RH_ENABLE, 0) || !rh_sync(b + RH_WAIT, 0)) {
		return EIO;
	}
	rh_write(rh_tcs, RH_IRQ_CLEAR, bit); /* W1C: never clear other TCS bits */
	if ((rh_read(rh_tcs, RH_IRQ_STATUS) & bit) ||
	    !rh_sync(RH_IRQ_EN, (rh_read(rh_tcs, RH_IRQ_EN) & ~bit) | (irq_en & bit))) {
		return EIO;
	}
	rh_poisoned = false;
	printf("munch RPMh: ACTIVE vote complete\n");
	return 0;
}

static int
rh_send_cmds(const uint32_t *addresses, const uint32_t *values, unsigned commands, bool *triggered)
{
	int error = rh_send_cmds_locked(addresses, values, commands, triggered);
	if (rh_poisoned && rh_uncertain_irq) {
		uint32_t irq_en = rh_read(rh_tcs, RH_IRQ_EN);
		if (irq_en != 0xffffffffu) (void)rh_sync(RH_IRQ_EN, irq_en & ~rh_uncertain_irq);
	}
	if (!rh_poisoned) rh_uncertain_irq = 0;
	return error;
}

/*
 * An ACTIVE vote for a power domain's level (an ARC resource of cmd-db, "mmcx.lvl", say): the lowest of
 * its levels (cmd-db's aux data, 16-bit corners: 64 low SVS, 128 SVS, 192 SVS L1, 256 NOM, 384 turbo) that
 * is at least `corner`, sent as that level's index -- as Linux rpmhpd does. Held until reset; a vote
 * only raises the domain (the levels of the other voters still count).
 */
int hakios_munch_rpmh_arc_level(const char *res, unsigned corner);
int hakios_munch_rpmh_bcm_vote(const char *res, unsigned vote_x, unsigned vote_y);
int hakios_munch_rpmh_ddr_vote_locked(uint32_t vote, bool *triggered);

/*
 * An ACTIVE vote of a bus clock manager (a BCM resource of cmd-db: "MC0" the DDR, "SH0" the system
 * cache's fabric): x the average, y the peak, in the BCM's own units, 14 bits each (Linux
 * include/soc/qcom/tcs.h BCM_TCS_CMD: commit 30, valid 29, x << 14, y). 0x3fff each asks for the most
 * the bus has. Held until reset.
 */

int
hakios_munch_rpmh_bcm_vote(const char *res, unsigned vote_x, unsigned vote_y)
{
	uint32_t address = 0, aux = 0, len = 0;
	int error = EIO;

	if (!rh_take()) return EBUSY;
	if (rh_poisoned) goto out;
	error = rh_map();
	if (!error) error = rh_lookup_slave(res, RH_BCM, &address, &aux, &len);
	if (!error) {
		const uint32_t values[1] = {1u << 30 | 1u << 29 | (vote_x & 0x3fffu) << 14 | (vote_y & 0x3fffu)};

		printf("munch RPMh: %s BCM unit data %#x %#x\n", res, len >= 4 && !(aux & 3u) ? rh_read(rh_db, aux) : 0, len);
		error = rh_send_cmds(&address, values, 1, NULL);
	}
out:
	printf("munch RPMh: %s ACTIVE bus vote %#x/%#x: error %d\n", res, vote_x, vote_y, error);
	lck_mtx_unlock(&hakios_rsc_lock);
	return error;
}

/*
 * With hakios_rsc_lock held. Resolve both resources before touching the TCS and
 * require both acknowledgements. The caller handles a possibly applied low vote
 * if the trigger was written but the transaction did not complete.
 */
int
hakios_munch_rpmh_ddr_vote_locked(uint32_t vote, bool *triggered)
{
	uint32_t addresses[2], aux, len;
	uint32_t data = 1u << 30 | 1u << 29 | (vote & 0x3fffu) << 14 | (vote & 0x3fffu);
	const uint32_t values[] = {data, data};
	int error;

	if (triggered != NULL) {
		*triggered = false;
	}
	if (rh_poisoned) {
		return EIO;
	}
	error = rh_map();
	if (!error) {
		error = rh_lookup_slave("MC0", RH_BCM, &addresses[0], &aux, &len);
	}
	if (!error) {
		error = rh_lookup_slave("SH0", RH_BCM, &addresses[1], &aux, &len);
	}
	if (!error) {
		if (addresses[0] == addresses[1]) {
			return EINVAL;
		}
		error = rh_send_cmds(addresses, values, 2, triggered);
	}
	return error;
}

int
hakios_munch_rpmh_arc_level(const char *res, unsigned corner)
{
	uint32_t address = 0, aux = 0, len = 0, level = 0;
	int error = EIO;
	char levels[16 * sizeof(" 65535")];
	int n = 0;
	bool found = false;

	if (!rh_take()) return EBUSY;
	if (rh_poisoned) goto out;
	error = rh_map();
	if (!error) error = rh_lookup_slave(res, RH_ARC, &address, &aux, &len);
	if (!error && (len < 2 || len > 32 || (len & 1u))) {
		printf("munch RPMh: %s has %u bytes of levels\n", res, len);
		error = EINVAL;
	}
	for (uint32_t i = 0; !error && i < len / 2; i++) {
		unsigned c = rh_db16(aux + 2 * i);

		n += snprintf(levels + n, sizeof(levels) - (size_t)n, " %u", c);
		if (!found && c >= corner) {
			level = i;
			found = true;
		}
	}
	if (!error) {
		printf("munch RPMh: %s levels:%s; corner %u is level %u\n", res, levels, corner, found ? level : 99);
		if (!found) error = ERANGE;
	}
	if (!error) {
		const uint32_t values[1] = {level};

		error = rh_send_cmds(&address, values, 1, NULL);
	}
out:
	printf("munch RPMh: %s ACTIVE corner %u: error %d\n", res, corner, error);
	lck_mtx_unlock(&hakios_rsc_lock);
	return error;
}
