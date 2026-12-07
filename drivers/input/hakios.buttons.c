/* Based on xiongnemo/hakios-alioth a26de6c devices/redmi-k40/overlays/xnu/files/bsd/dev/umi_keys.c. */
/*
 * The buttons of the POCO X5 Pro (redwood) -- power, volume up, volume down -- as a source of
 * button records for /dev/hakios-touch (sys/hakios.input.h). Only with boot-arg buttons=1:
 * every address below belongs to this phone.
 *
 * None of the three is a pin of the SoC. They are inputs of two of the power management chips:
 *   power        KPDPWR_N of the power-on block ("PON") of the PMK8350
 *   volume down  RESIN_N of the same block
 *   volume up    GPIO6 of the PM7325, pulled up; the key pulls it low
 * On the POCO F4 (munch, hw=munch) all three are of one chip, the PM8150 (slave 0): power and volume
 * down are KPDPWR_N and RESIN_N of its power-on block (an older kind, "generation 2", with the two
 * bits low in its status), volume up is its GPIO6. Its arbiter is where redwood's is.
 * Both chips sit on the SPMI bus (slaves 0 and 1), and the way to that bus is the SoC's "PMIC
 * arbiter": it owns the bus and gives each of the systems on the chip (this one, the modem, the
 * always-on processor, TrustZone...) a set of registers per PMIC peripheral -- a "channel" -- to
 * ask for a transfer with. Reads go through the "observer" channels, which every system has for
 * every peripheral, whoever owns it.
 *
 * The button paths only read. They write neither a register of a PMIC nor
 * the configuration of the pin: the PMICs make the phone's supplies, and a wrong write there
 * can switch one off. The firmware reads the same keys itself (volume down and volume up choose
 * between fastboot and recovery) and has left both inputs as they are needed; the driver checks
 * that before it believes them, and where it finds something else it says so and leaves that
 * key alone. The only thing written is the command word that asks the arbiter for a read.
 *
 * What a press is: the PON's "real time status" has a bit per key, set while the key is held
 * (after the block's own debouncing); the GPIO's has the level of the pin. A thread reads the
 * two registers 60 times a second, and a key has changed when two looks in a row say so. A key
 * that reads as held before it has ever been seen released is not believed (a pin that is not
 * what it was taken for must not become a volume key held down for the whole session).
 * No interrupt is used; what one would take is said at the end of this file.
 *
 * The mapping: the phone has what the iPhone X has, whose user space runs here -- a side button
 * and two volume keys, no home button. Power is the side button (HAKIOS_BUTTON_LOCK).
 *
 * The bring-up is made in steps, each said in the log before it is made. Boot-arg
 * buttons_steps=N stops after the first N:
 *   1  map the arbiter and read its version             (the first access to that block)
 *   2  find the channels of the two peripherals         (reads of the arbiter's tables)
 *   3  ask each peripheral what it is                   (the first transfers on the bus)
 *   4  read how the keys' inputs are set up, and what they say now
 *   5  watch them                                       (the default)
 *
 * Register layouts: Linux drivers/spmi/spmi-pmic-arb.c (arbiter version 5),
 * drivers/input/misc/pm8941-pwrkey.c (the "pmk8350" kind), drivers/pinctrl/qcom/pinctrl-spmi-gpio.c,
 * and the phone's own device tree (qcom,spmi@c440000, pon_hlos@1300, gpio_keys).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/hakios.version.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);

/*
 * Every line goes to the loader's log directly as well: without -v the kernel's own messages
 * reach that log only at the end of a run (with the kernel's message buffer), and "xl log"
 * during a run is to show a press when it happens.
 */
extern void loader_log_putc(char c);

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	return printf("%s", line);
}
#define printf say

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

/* ---- the PMIC arbiter ---------------------------------------------------------------------------- */

#define ARB_CORE_PHYS           0x0c440000UL    /* "core": the version, and which peripheral each channel is */
#define ARB_CORE_SIZE           0x1100UL
#define ARB_CNFG_PHYS           0x0c40a000UL    /* "cnfg": which system owns each channel */
#define ARB_CNFG_SIZE           0x1000UL
#define ARB_OBSERVER_PHYS       0x0e600000UL    /* "obsrvr": 0x10000 per system, 0x80 per channel in it */
#define ARB_OBSERVER_SIZE       0x10000UL       /* ours is the first */
#define ARB_SYSTEM              0               /* who we are to the arbiter: the device tree's "qcom,ee" */

#define ARB_VERSION             0x000
#define ARB_VERSION_5           0x50000000u     /* what follows is version 5's; 7 moved things again */
#define ARB_VERSION_7           0x70000000u
#define ARB_FEATURES            0x004           /* [10:0] the number of channels */
#define ARB_CHANNEL(n)          (0x900 + 4 * (n))       /* core: [19:8] slave and peripheral, [24] interrupts go to the owner */
#define ARB_CHANNEL_INTERRUPTS  (1u << 24)
#define ARB_OWNER(n)            (0x700 + 4 * (n))       /* cnfg: [2:0] the system that may write through channel n */
#define ARB_MAX_CHANNELS        512

#define OBSERVER_COMMAND        0x00
#define OBSERVER_STATUS         0x08
#define OBSERVER_DATA0          0x18            /* the bytes read, the first in the lowest byte */
#define OBSERVER_DATA1          0x1c
#define STATUS_DONE             0x1
#define STATUS_FAILURE          0x2
#define STATUS_DENIED           0x4
#define STATUS_DROPPED          0x8
#define COMMAND_READ            (1u << 27)      /* "extended register read long"; [11:4] register, [2:0] bytes - 1 */
#define READ_TIMEOUT_US         2000            /* a read takes some tens of microseconds */

static vm_offset_t arb_core, arb_cnfg, arb_observer;

/* one transfer at a time through the arbiter: hakios_spmi_lock() (drivers/core/hakios.platform.c) */

struct peripheral {
	const char *    name;
	uint16_t        id;             /* slave << 8 | peripheral: the high byte of its register addresses */
	uint16_t        channel;
	bool            found;
};
static struct peripheral pon = { .name = "the PMK8350's power-on block", .id = 0x013 };          /* registers 0x1300 of slave 0 */
static struct peripheral pin = { .name = "GPIO6 of the PM7325", .id = 0x18d };                   /* registers 0x8d00 of slave 1 */

/* How the reads have gone: said once a minute. */
static struct {
	uint64_t reads, failed, total_ns, longest_ns, last_ns;
} bus;

/*
 * Read `count` (1 to 8) registers of a peripheral, from register `reg` on. Returns NULL, or what
 * went wrong.
 */
static const char *
spmi_read(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	vm_offset_t channel = arb_observer + 0x10000UL * ARB_SYSTEM + 0x80UL * p->channel;
	uint64_t start = mach_absolute_time(), now, interval, taken;
	uint32_t status, data[2];
	const char *problem = NULL;

	nanoseconds_to_absolutetime(READ_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	hakios_spmi_lock();
	wr(channel + OBSERVER_COMMAND, COMMAND_READ | (uint32_t)reg << 4 | (count - 1));
	do {
		status = rd(channel + OBSERVER_STATUS);
		now = mach_absolute_time();
	} while (!(status & STATUS_DONE) && now - start < interval);
	data[0] = rd(channel + OBSERVER_DATA0);
	data[1] = count > 4 ? rd(channel + OBSERVER_DATA1) : 0;
	hakios_spmi_unlock();

	if (!(status & STATUS_DONE)) {
		problem = "no answer from the arbiter";
	} else if (status & STATUS_DENIED) {
		problem = "the arbiter refuses";
	} else if (status & STATUS_FAILURE) {
		problem = "the transfer failed (nobody at that address?)";
	} else if (status & STATUS_DROPPED) {
		problem = "the transfer was dropped";
	} else {
		for (uint32_t i = 0; i < count; i++) {
			bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
		}
	}
	absolutetime_to_nanoseconds(now - start, &taken);
	bus.reads++;
	bus.total_ns += taken;
	bus.last_ns = taken;
	if (taken > bus.longest_ns) {
		bus.longest_ns = taken;
	}
	if (problem != NULL) {
		bus.failed++;
	}
	return problem;
}

/*
 * Which channel is that peripheral's. Several can be: one per system that may write to it. As
 * Linux chooses: the first, unless a later one is ours to write through.
 */
static void
find_channel(struct peripheral *p, uint32_t channels)
{
	for (uint32_t n = 0; n < channels; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL(n)), owner;

		if (map == 0 || ((map >> 8) & 0xfff) != p->id) {
			continue;
		}
		owner = rd(arb_cnfg + ARB_OWNER(n)) & 7;
		printf("buttons: channel %u is %s (%#x); written by system %u%s\n", n, p->name, map, owner,
		    (map & ARB_CHANNEL_INTERRUPTS) ? ", which also gets its interrupts" : "");
		if (!p->found || owner == ARB_SYSTEM) {
			p->found = true;
			p->channel = (uint16_t)n;
		}
	}
	if (!p->found) {
		printf("buttons: no channel of the arbiter is %s (slave %u, peripheral %#x)\n", p->name, p->id >> 8, p->id & 0xff);
	}
}

/* ---- the two peripherals ------------------------------------------------------------------------- */

/* every peripheral of these PMICs */
#define REG_TYPE                0x04
#define REG_SUBTYPE             0x05
#define REG_RT_STATUS           0x10            /* the inputs as they are now */
#define REG_INT_SET_TYPE        0x11            /* interrupts: a bit per input in each of these */
#define REG_INT_POLARITY_HIGH   0x12
#define REG_INT_POLARITY_LOW    0x13
#define REG_INT_ENABLED         0x15
#define REG_INT_LATCHED         0x18
#define REG_INT_PENDING         0x19

/* the power-on block, of the kind that is split in two ("generation 3"): this is its half for the operating system */
#define PON_TYPE                0x01
#define PON_SUBTYPE_HLOS        0x09
#define PON_KPDPWR              0x80            /* in the status and in the interrupt registers */
#define PON_RESIN               0x40
/* munch's PM8150: a power-on block in one piece ("generation 2", qpnp-power-on.c), its keys in bits 0 and 1 */
#define PON_SUBTYPE_GEN2_PRIMARY 0x04
#define PON_GEN2_KPDPWR         0x01
#define PON_GEN2_RESIN          0x02

static uint8_t pon_subtype = PON_SUBTYPE_HLOS, pon_kpdpwr = PON_KPDPWR, pon_resin = PON_RESIN;

/* a GPIO of the low or medium voltage kind */
#define GPIO_TYPE               0x10
#define GPIO_SUBTYPE_LV         0x10
#define GPIO_SUBTYPE_MV_VIN3    0x13            /* 0x10 to 0x13: one layout */
#define GPIO_LEVEL              0x01            /* in the status */
#define GPIO_REG_MODE           0x40            /* [1:0]: 0 input, 1 output, 2 both, 3 analog */
#define GPIO_REG_SUPPLY         0x41
#define GPIO_REG_PULL           0x42            /* [2:0]: 0 to 3 up (30, 1.5, 31.5 uA, 1.5 with a boost), 4 down, 5 none */
#define GPIO_REG_ENABLE         0x46            /* [7] */

/* Ported from xiongnemo/hakios-alioth 8c3ae66 overlays/xnu/files/bsd/dev/umi_keys.c. */
extern bool hakios_munch_panel_dark(void) __attribute__((weak));
static uint32_t keys_dark_ms, keys_let_go;
#define KEY_LET_GO_MS 1000
#define USBIN_VBUS_PRESENT (1u << 4)

static struct peripheral sleep_usbin = { .name = "PM8150B USB input", .id = 0x213 };
static bool sleep_keys_ready;
volatile bool hakios_buttons_sleep_woke;

bool hakios_buttons_sleep_ready(void);
int hakios_buttons_sleep_power(void);
int hakios_buttons_sleep_vbus(void);

#define POLL_MS                 16
#define MINUTE_TICKS            (60 * 1000 / POLL_MS)

static struct button {
	const char *    name;
	uint32_t        record;         /* HAKIOS_BUTTON_* */
	bool            usable;         /* its input is what it was taken for */
	bool            live;           /* it has been seen released */
	bool            last;           /* the look before this one */
	bool            down;           /* as reported */
	uint64_t        unread_since;   /* first failed status read with a key held */
	uint64_t        since;          /* when it went down */
	uint32_t        presses;
} power = { .name = "power", .record = HAKIOS_BUTTON_LOCK },
    volume_up = { .name = "volume up", .record = HAKIOS_BUTTON_VOLUME_UP },
    volume_down = { .name = "volume down", .record = HAKIOS_BUTTON_VOLUME_DOWN };

/* "12.345 s (08:13:05.918 UTC)": since boot as in the log's own stamps, and as the daemons' lines have it */
static void
now_text(char *text, size_t size, uint64_t now)
{
	clock_sec_t seconds;
	clock_usec_t micro;
	uint64_t up;

	absolutetime_to_nanoseconds(now, &up);
	clock_get_calendar_microtime(&seconds, &micro);
	snprintf(text, size, "%llu.%03llu s (%02u:%02u:%02u.%03u UTC)", up / NSEC_PER_SEC, up / NSEC_PER_MSEC % 1000,
	    (unsigned)(seconds / 3600 % 24), (unsigned)(seconds / 60 % 60), (unsigned)(seconds % 60), (unsigned)(micro / 1000));
}

static void
button_look(struct button *b, bool pressed)
{
	uint64_t now = mach_absolute_time(), held;
	bool steady = pressed == b->last;
	char when[64];

	b->unread_since = 0;
	b->last = pressed;
	if (!b->usable || !steady) {
		return;
	}
	if (!b->live) {
		if (!pressed) {
			b->live = true;
			printf("buttons: %s is released now: believed from here on\n", b->name);
		}
		return;
	}
	if (pressed == b->down) {
		return;
	}
	b->down = pressed;
	now_text(when, sizeof(when), now);
	if (pressed) {
		b->since = now;
		b->presses++;
		printf("buttons: %s PRESSED at %s\n", b->name, when);
	} else {
		absolutetime_to_nanoseconds(now - b->since, &held);
		printf("buttons: %s released at %s, after %llu ms\n", b->name, when, held / NSEC_PER_MSEC);
	}
	hakios_touch_post(pressed ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, b->record, 0, 0);
}

bool
hakios_buttons_sleep_ready(void)
{
	return os_atomic_load(&sleep_keys_ready, acquire) && power.live;
}

/* The sleeping CPU polls the read-only observer for both wake sources. */
int
hakios_buttons_sleep_power(void)
{
	uint8_t status;

	if (!hakios_buttons_sleep_ready() || spmi_read(&pon, REG_RT_STATUS, &status, 1) != NULL) {
		return -1;
	}
	return (status & pon_kpdpwr) != 0;
}

int
hakios_buttons_sleep_vbus(void)
{
	uint8_t status;

	if (!os_atomic_load(&sleep_keys_ready, acquire) || !sleep_usbin.found ||
	    spmi_read(&sleep_usbin, REG_RT_STATUS, &status, 1) != NULL) {
		return -1;
	}
	return (status & USBIN_VBUS_PRESENT) != 0;
}

/* A missing peripheral cannot leave its last reported key held indefinitely. */
static void
button_unread(struct button *b, bool giving_up)
{
	uint64_t now, deadline;

	if (!keys_let_go || !b->down) {
		return;
	}
	now = mach_absolute_time();
	if (b->unread_since == 0) {
		b->unread_since = now;
	}
	nanoseconds_to_absolutetime(KEY_LET_GO_MS * (uint64_t)NSEC_PER_MSEC, &deadline);
	if (giving_up || now - b->unread_since >= deadline) {
		b->down = b->last = false;
		hakios_touch_post(HAKIOS_BUTTON_UP, b->record, 0, 0);
		printf("buttons: %s released after failed reads (keys_let_go=1)\n", b->name);
	}
}

/* One look at both peripherals. */
static void
buttons_poll(void)
{
	static unsigned said;
	const char *problem;
	uint8_t status;

	if (power.usable || volume_down.usable) {
		problem = spmi_read(&pon, REG_RT_STATUS, &status, 1);
		if (problem == NULL) {
			if (hakios_buttons_sleep_woke) {
				hakios_buttons_sleep_woke = false;
				if (power.live && !power.down && !(status & pon_kpdpwr)) {
					power.last = true;
					button_look(&power, true);
					power.last = false;
					button_look(&power, false);
					printf("buttons: replayed the power key that woke the system\n");
				}
			}
			button_look(&power, status & pon_kpdpwr);
			button_look(&volume_down, status & pon_resin);
		} else {
			button_unread(&power, false);
			button_unread(&volume_down, false);
			if (said < 8) {
				said++;
				printf("buttons: reading %s: %s\n", pon.name, problem);
			}
		}
	}
	if (volume_up.usable) {
		problem = spmi_read(&pin, REG_RT_STATUS, &status, 1);
		if (problem == NULL) {
			button_look(&volume_up, !(status & GPIO_LEVEL));
		} else {
			button_unread(&volume_up, false);
			if (said < 8) {
				said++;
				printf("buttons: reading %s: %s\n", pin.name, problem);
			}
		}
	}
}

/* Step 3: is each peripheral what the registers above are those of? */
static bool
identify(const struct peripheral *p, uint8_t type, uint8_t subtype_from, uint8_t subtype_to)
{
	const char *problem;
	uint8_t is[2];

	if (!p->found) {
		return false;
	}
	printf("buttons: next: read the type of %s through channel %u (2 registers, 0x%02x04)\n", p->name, p->channel, p->id & 0xff);
	problem = spmi_read(p, REG_TYPE, is, 2);
	if (problem != NULL) {
		printf("buttons: %s: %s\n", p->name, problem);
		return false;
	}
	printf("buttons: %s says type %#x, subtype %#x (the read took %llu us)\n", p->name, is[0], is[1], bus.last_ns / 1000);
	if (is[0] != type || is[1] < subtype_from || is[1] > subtype_to) {
		printf("buttons: ... which is not what this driver knows (type %#x, subtype %#x to %#x): left alone\n", type,
		    subtype_from, subtype_to);
		return false;
	}
	return true;
}

/* Step 4 for the power-on block: nothing to check but what it says now; its interrupt setup goes to the log. */
static void
pon_inputs(void)
{
	const char *problem;
	uint8_t r[8], more[2];

	printf("buttons: next: read the status and the interrupt setup of %s (registers 0x%02x10 to 0x%02x19)\n", pon.name,
	    pon.id & 0xff, pon.id & 0xff);
	problem = spmi_read(&pon, REG_RT_STATUS, r, 8);
	if (problem == NULL) {
		problem = spmi_read(&pon, REG_INT_LATCHED, more, 2);
	}
	if (problem != NULL) {
		printf("buttons: %s: %s\n", pon.name, problem);
		return;
	}
	printf("buttons: power-on block: status %#x (power %s, volume down %s); interrupts: edge %#x, high %#x, low %#x, "
	    "enabled %#x, latched %#x, pending %#x\n", r[0], (r[0] & pon_kpdpwr) ? "HELD" : "released",
	    (r[0] & pon_resin) ? "HELD" : "released", r[REG_INT_SET_TYPE - REG_RT_STATUS], r[REG_INT_POLARITY_HIGH - REG_RT_STATUS],
	    r[REG_INT_POLARITY_LOW - REG_RT_STATUS], r[REG_INT_ENABLED - REG_RT_STATUS], more[0], more[1]);
	power.usable = volume_down.usable = true;
	power.last = r[0] & pon_kpdpwr;
	volume_down.last = r[0] & pon_resin;
}

/* Step 4 for the pin: it is volume up only if it is an input with a pull-up, and switched on. */
static void
pin_input(void)
{
	const char *problem;
	uint8_t c[8], status = 0;
	unsigned mode, pull;

	printf("buttons: next: read the setup and the level of %s (registers 0x%02x40 to 0x%02x47, 0x%02x10)\n", pin.name,
	    pin.id & 0xff, pin.id & 0xff, pin.id & 0xff);
	problem = spmi_read(&pin, GPIO_REG_MODE, c, 8);
	if (problem == NULL) {
		problem = spmi_read(&pin, REG_RT_STATUS, &status, 1);
	}
	if (problem != NULL) {
		printf("buttons: %s: %s\n", pin.name, problem);
		return;
	}
	mode = c[0] & 3;
	pull = c[GPIO_REG_PULL - GPIO_REG_MODE] & 7;
	printf("buttons: volume up's pin: mode %u (%s), supply %u, pull %u (%s), %s; registers 0x40.. = %02x %02x %02x %02x %02x %02x "
	    "%02x %02x; level %s\n", mode, mode == 0 ? "input" : mode == 1 ? "output" : mode == 2 ? "input and output" : "analog",
	    c[GPIO_REG_SUPPLY - GPIO_REG_MODE] & 7, pull, pull < 4 ? "up" : pull == 4 ? "down" : "none",
	    (c[GPIO_REG_ENABLE - GPIO_REG_MODE] & 0x80) ? "enabled" : "DISABLED", c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7],
	    (status & GPIO_LEVEL) ? "high (released)" : "LOW (held)");
	if (mode != 0 || pull >= 4 || !(c[GPIO_REG_ENABLE - GPIO_REG_MODE] & 0x80)) {
		printf("buttons: volume up's pin is not an enabled input with a pull-up. Making it one is a write to the PMIC, "
		    "which this driver does not do: volume up is left alone\n");
		return;
	}
	volume_up.usable = true;
	volume_up.last = !(status & GPIO_LEVEL);
}

static void
say_summary(void)
{
	printf("buttons: so far %u presses of power, %u of volume up, %u of volume down; now%s%s%s%s; %llu reads of the bus, "
	    "%llu us each (the longest %llu), %llu failed\n", power.presses, volume_up.presses, volume_down.presses,
	    power.down ? " power" : "", volume_up.down ? " volume-up" : "", volume_down.down ? " volume-down" : "",
	    (power.down || volume_up.down || volume_down.down) ? " held" : " none held", bus.reads,
	    bus.reads ? bus.total_ns / bus.reads / 1000 : 0, bus.longest_ns / 1000, bus.failed);
}

static void
buttons_thread(void *parameter, __unused wait_result_t result)
{
	uint32_t steps = (uint32_t)(uintptr_t)parameter, version, channels;
	bool pon_known, pin_known;

	printf("buttons: step 1: map the PMIC arbiter (%#lx, %#lx, %#lx) and read its version\n", ARB_CORE_PHYS, ARB_CNFG_PHYS,
	    ARB_OBSERVER_PHYS);
	arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
	arb_cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	arb_observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
	version = rd(arb_core + ARB_VERSION);
	channels = rd(arb_core + ARB_FEATURES) & 0x7ff;
	printf("buttons: PMIC arbiter version %#x, %u channels\n", version, channels);
	if (version < ARB_VERSION_5 || version >= ARB_VERSION_7) {
		printf("buttons: this driver knows version 5 of the arbiter only: no buttons\n");
		goto out;
	}
	if (channels == 0 || channels > ARB_MAX_CHANNELS) {
		channels = ARB_MAX_CHANNELS;
	}
	if (steps < 2) {
		goto out;
	}

	printf("buttons: step 2: look through the arbiter's table for the channels of the two peripherals\n");
	find_channel(&pon, channels);
	find_channel(&pin, channels);
	uint32_t sleep_on = 0;
	if (hakios_soc_is("sm8250") && PE_parse_boot_argn("syssleep", &sleep_on, sizeof(sleep_on)) && sleep_on) {
		find_channel(&sleep_usbin, channels);
	}
	if (steps < 3) {
		goto out;
	}

	printf("buttons: step 3: the first transfers on the SPMI bus\n");
	pon_known = identify(&pon, PON_TYPE, pon_subtype, pon_subtype);
	pin_known = identify(&pin, GPIO_TYPE, GPIO_SUBTYPE_LV, GPIO_SUBTYPE_MV_VIN3);
	if (steps < 4) {
		goto out;
	}

	printf("buttons: step 4: how the keys' inputs are set up\n");
	if (pon_known) {
		pon_inputs();
	}
	if (pin_known) {
		pin_input();
	}
	if (!power.usable && !volume_up.usable) {
		printf("buttons: nothing that can be read: no buttons\n");
		goto out;
	}
	if (power.last || volume_down.last || volume_up.last) {
		printf("buttons: a key reads as held before anything was watched:%s%s%s. It is not reported until it has been "
		    "seen released\n", power.last ? " power" : "", volume_up.last ? " volume-up" : "",
		    volume_down.last ? " volume-down" : "");
	}
	/* (a key that is released now is believed at once) */
	power.live = power.usable && !power.last;
	volume_down.live = volume_down.usable && !volume_down.last;
	volume_up.live = volume_up.usable && !volume_up.last;
	if (steps < 5) {
		goto out;
	}

	printf("buttons: step 5: watching%s%s%s, every %u ms: power is the side button\n", power.usable ? " power" : "",
	    volume_up.usable ? " volume-up" : "", volume_down.usable ? " volume-down" : "", POLL_MS);
	os_atomic_store(&sleep_keys_ready, sleep_on != 0 && power.usable, release);
	for (unsigned tick = 1;; tick++) {
		buttons_poll();
		/* once early on as well: a short run is to say what the reads cost too */
		if (tick % MINUTE_TICKS == 0 || tick == 10 * 1000 / POLL_MS) {
			say_summary();
		}
		if (bus.failed >= 1000 && bus.failed * 2 > bus.reads) {
			button_unread(&power, true);
			button_unread(&volume_down, true);
			button_unread(&volume_up, true);
			printf("buttons: more than half of %llu reads have failed: giving up\n", bus.reads);
			break;
		}
		delay_for_interval(keys_dark_ms != 0 && hakios_munch_panel_dark != NULL && hakios_munch_panel_dark() ?
		    keys_dark_ms : POLL_MS, NSEC_PER_MSEC);
	}
out:
	os_atomic_store(&sleep_keys_ready, false, release);
	if (steps < 5) {
		printf("buttons: stopping here (buttons_steps=%u)\n", steps);
	}
	thread_terminate(current_thread());
}

/*
 * munch's charger as its PMIC has it, for the fuel gauge's driver (devices/munch: hakios.munch_battery.c): the PM8150B
 * (slave 2; Android's drivers/power/supply/qcom/smb5-reg.h), three registers READ, never written -- the USB input's
 * status (0x1310, bit 4: something is plugged in), what its detection found the port to be (0x1308: bit 0 a
 * computer's, 1 OCP, 2 a computer's charging port, 3 a charger, 4 a floating one, 5 and 6 Quick Charge) and the
 * charger's state (0x1006, [2:0]: 0 inhibited, 1 trickle, 2 pre-charge, 3 full current, 4 taper, 5 terminated,
 * 6 paused, 7 disabled). The arbiter is mapped and the two channels found on the first call. One caller at a time.
 */
static struct peripheral usbin = { .name = "the PM8150B's USB input", .id = 0x213 };     /* registers 0x1300 of slave 2 */
static struct peripheral chgr = { .name = "the PM8150B's charger", .id = 0x210 };        /* registers 0x1000 of slave 2 */

bool
hakios_munch_charger(uint8_t *input_status, uint8_t *port_kind, uint8_t *charger_state)
{
	static bool tried, usable;

	if (!hakios_soc_is("sm8250")) {
		return false;
	}
	if (!tried) {
		uint32_t version, channels;

		tried = true;
		if (arb_core == 0 || arb_cnfg == 0 || arb_observer == 0) {
			arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
			arb_cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
			arb_observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
		}
		if (arb_core == 0 || arb_cnfg == 0 || arb_observer == 0) {
			return false;
		}
		version = rd(arb_core + ARB_VERSION);
		channels = rd(arb_core + ARB_FEATURES) & 0x7ff;
		if (version < ARB_VERSION_5 || version >= ARB_VERSION_7) {
			printf("battery: munch: PMIC arbiter version %#x, not 5: the charger is not read\n", version);
			return false;
		}
		if (channels == 0 || channels > ARB_MAX_CHANNELS) {
			channels = ARB_MAX_CHANNELS;
		}
		find_channel(&usbin, channels);
		find_channel(&chgr, channels);
		usable = usbin.found && chgr.found;
	}
	return usable && spmi_read(&usbin, REG_RT_STATUS, input_status, 1) == NULL &&
	       spmi_read(&usbin, 0x08, port_kind, 1) == NULL && spmi_read(&chgr, 0x06, charger_state, 1) == NULL;
}

/*
 * boot-arg munch_charger_look=1, for the fuel gauge's driver once: the PM8150B's charger blocks (Android's smb5-reg.h: CHGR
 * 0x10, DCDC 0x11, BATIF 0x12, USBIN 0x13, DCIN 0x14, TYPEC 0x15, MISC 0x16 of slave 2), each block's channel and the
 * system that may write through it, and its 256 registers, READ only. Why the phone charges slowly here is in them: the
 * input's current limit as set and as the hardware's AICL found it, the fast-charge current, the port detection's result,
 * the Type-C current the charger advertises. Nothing is written: whether any of it is this system's to change is what the
 * owners say.
 */
void hakios_munch_charger_look(void);
void
hakios_munch_charger_look(void)
{
	static const char *const names[] = { "CHGR", "DCDC", "BATIF", "USBIN", "DCIN", "TYPEC", "MISC" };
	uint8_t a, b, c;
	uint32_t channels;

	if (!hakios_munch_charger(&a, &b, &c)) {
		printf("battery: munch: charger look: the charger cannot be read\n");
		return;
	}
	channels = rd(arb_core + ARB_FEATURES) & 0x7ff;
	if (channels == 0 || channels > ARB_MAX_CHANNELS) {
		channels = ARB_MAX_CHANNELS;
	}
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		struct peripheral p = { .name = names[i], .id = (uint16_t)(0x210 + i) };

		find_channel(&p, channels);
		if (!p.found) {
			continue;
		}
		printf("battery: munch: charger look: %s (0x%x00 of slave 2), channel %u, written by system %u%s\n", names[i], 0x10 + i,
		    p.channel, rd(arb_cnfg + ARB_OWNER(p.channel)) & 7,
		    (rd(arb_cnfg + ARB_OWNER(p.channel)) & 7) == ARB_SYSTEM ? " (ours)" : " (NOT ours)");
		for (unsigned row = 0; row < 256; row += 16) {
			uint8_t v[16];
			bool ok = spmi_read(&p, (uint8_t)row, v, 8) == NULL && spmi_read(&p, (uint8_t)(row + 8), v + 8, 8) == NULL;

			if (!ok) {
				printf("battery: munch: charger look: %s %02x: not read\n", names[i], row);
				continue;
			}
			printf("battery: munch: charger look: %s %02x: %02x %02x %02x %02x %02x %02x %02x %02x  %02x %02x %02x %02x %02x %02x %02x %02x\n",
			    names[i], row, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15]);
		}
	}
}

/*
 * boot-arg munch_charge=1: the POCO F4's charger kept charging, as Android's qpnp-smb5 keeps it, for the fuel gauge's
 * driver every 10 s (hakios_munch_charger_keep()). Its writes use channels the arbiter gives this system
 * (the owner is read; a block that is another system's is never written):
 *
 *  - the charger's watchdog petted (MISC 0x43 <- 1). Android sets it up (qpnp-smb5.c smb5_init_hw: bark after 16 s, bite
 *    8 s later, BITE_WDOG_DISABLE_CHARGING) and enables it on plugin, and pets it at every bark; the PMIC keeps that set-up
 *    through a reboot to the bootloader, so under this kernel nothing pets it and the bite stops the charging. A pet with
 *    the watchdog off does nothing.
 *  - on a charger (APSD: DCP) or a computer's charging port (CDP), the input's current limit and the fast-charge current
 *    raised to what Android uses on such a port, if they are below it: the input to 1500 mA in high-current mode
 *    (smblib_set_icl_current() with SW_OVERRIDE_HC_MODE: USBIN 0x70 in 50 mA steps, ICL_OPTIONS bit 0 set, ICL_OVERRIDE
 *    cleared, ICL_OVERRIDE_AFTER_APSD set), the battery to 1800 mA (CHGR 0x61 in 50 mA steps; the device tree's
 *    qcom,thermal-mitigation-dcp level 0). A computer's ordinary port (SDP) keeps its 500 mA. The hardware's AICL still
 *    lowers the input if the charger cannot give it. The float voltage, the termination and the temperature limits are
 *    left to firmware. The opt-in charge limit also controls the enable bit and watchdog policy.
 *
 * Every write is read back; a write that does not read back, or a refusal, ends all writing for the run.
 */
#define CHARGER_ARB_CHNLS_PHYS  0x0c600000UL    /* "chnls": 0x10000 per channel, for its owner's writes */
#define CHARGER_CHANNEL_WDATA0  0x10
#define CHARGER_CHANNEL_WDATA1  0x14
#define CHARGER_COMMAND_WRITE   (0u << 27)
#define CHARGE_ICL_MA           1500
#define CHARGE_FCC_MA           1800
#define APSD_CDP                (1u << 2)
#define APSD_DCP                (1u << 3)

struct charger_block {
	struct peripheral p;
	vm_offset_t write;              /* its write window, if it is ours */
};
static struct charger_block keep_usbin = { { .name = "the PM8150B's USB input (to write)", .id = 0x213 }, 0 };
static struct charger_block keep_chgr = { { .name = "the PM8150B's charger (to write)", .id = 0x210 }, 0 };
static struct charger_block keep_misc = { { .name = "the PM8150B's misc block (to write)", .id = 0x216 }, 0 };
static bool keep_broken;

static bool
charger_block_open(struct charger_block *b, uint32_t channels)
{
	uint32_t owner;

	find_channel(&b->p, channels);
	if (!b->p.found) {
		return false;
	}
	owner = rd(arb_cnfg + ARB_OWNER(b->p.channel)) & 7;
	if (owner != ARB_SYSTEM) {
		printf("battery: munch: charge: %s is system %u's, not ours: it is not written\n", b->p.name, owner);
		return false;
	}
	b->write = ml_io_map(CHARGER_ARB_CHNLS_PHYS + 0x10000UL * b->p.channel, 0x1000);
	return b->write != 0;
}

/* The shared transport checks the live mapping and write owner under the arbiter lock. */
static const char *
charger_write(struct charger_block *b, uint8_t reg, const uint8_t *bytes, unsigned count)
{
	uint64_t start, interval;
	uint32_t status, data[2] = { 0, 0 };

	if (b->write == 0) {
		return "no owned channel";
	}
	for (unsigned i = 0; i < count; i++) {
		data[i / 4] |= (uint32_t)bytes[i] << (8 * (i % 4));
	}
	nanoseconds_to_absolutetime(READ_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	hakios_spmi_lock();
	if (((rd(arb_core + ARB_CHANNEL(b->p.channel)) >> 8) & 0xfff) != b->p.id ||
	    (rd(arb_cnfg + ARB_OWNER(b->p.channel)) & 7) != ARB_SYSTEM) {
		hakios_spmi_unlock();
		return "channel mapping or owner changed";
	}
	wr(b->write + CHARGER_CHANNEL_WDATA0, data[0]);
	if (count > 4) {
		wr(b->write + CHARGER_CHANNEL_WDATA1, data[1]);
	}
	wr(b->write + OBSERVER_COMMAND, CHARGER_COMMAND_WRITE | (uint32_t)reg << 4 | (count - 1));
	start = mach_absolute_time();
	do {
		status = rd(b->write + OBSERVER_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	hakios_spmi_unlock();
	return !(status & STATUS_DONE) ? "no answer from the arbiter" : (status & STATUS_DENIED) ? "the arbiter refuses" :
	       (status & STATUS_FAILURE) ? "the write failed" : (status & STATUS_DROPPED) ? "the write was dropped" : NULL;
}

/* Keep the legacy path's readback and write latch. */
static bool
charger_put(struct charger_block *b, uint8_t reg, uint8_t mask, uint8_t value, const char *what)
{
	uint8_t was = 0, now = value, back = 0;
	const char *problem = NULL;

	if (keep_broken || b->write == 0 || ((rd(arb_core + ARB_CHANNEL(b->p.channel)) >> 8) & 0xfff) != b->p.id) {
		return false;
	}
	if (mask != 0) {
		problem = spmi_read(&b->p, reg, &was, 1);
		if (problem == NULL) {
			now = (uint8_t)((was & ~mask) | (value & mask));
			if (now == was) {
				return true;
			}
		}
	}
	if (problem == NULL) {
		problem = charger_write(b, reg, &now, 1);
	}
	if (problem == NULL && mask != 0) {
		problem = spmi_read(&b->p, reg, &back, 1);
		if (problem == NULL && (back & mask) != (now & mask)) {
			problem = "it does not read back";
		}
	}
	if (problem != NULL) {
		printf("battery: munch: charge: %s (%#x <- %#x, was %#x): %s: no more writing this run\n", what, reg, now, was, problem);
		keep_broken = true;
		return false;
	}
	if (mask != 0) {
		printf("battery: munch: charge: %s: %#x -> %#x\n", what, was, now);
	}
	return true;
}

bool hakios_munch_spmi_open(uint8_t peripheral, bool write);
bool hakios_munch_spmi_read(uint16_t reg, uint8_t *bytes, unsigned count);
bool hakios_munch_spmi_write(uint16_t reg, const uint8_t *bytes, unsigned count);

static struct charger_block charge_blocks[] = {
	{ .p = { .name = "PM8150B CHGR", .id = 0x210 } },
	{ .p = { .name = "PM8150B DCDC", .id = 0x211 } },
	{ .p = { .name = "PM8150B USBIN", .id = 0x213 } },
	{ .p = { .name = "PM8150B TYPEC", .id = 0x215 } },
	{ .p = { .name = "PM8150B MISC", .id = 0x216 } },
	{ .p = { .name = "PM8150B PD PHY", .id = 0x217 } },
	{ .p = { .name = "PM8150B ADC5", .id = 0x231 } },
	{ .p = { .name = "PM8150B ADC5 calibration", .id = 0x237 } },
};

static struct charger_block *
munch_spmi_block(uint8_t peripheral)
{
	for (unsigned i = 0; i < sizeof(charge_blocks) / sizeof(charge_blocks[0]); i++) {
		if (charge_blocks[i].p.id == (0x200u | peripheral)) {
			return &charge_blocks[i];
		}
	}
	return NULL;
}

bool
hakios_munch_spmi_open(uint8_t peripheral, bool write)
{
	struct charger_block *b = munch_spmi_block(peripheral);
	uint8_t input, port, state;
	uint32_t channels;

	if (b == NULL || !hakios_munch_charger(&input, &port, &state)) {
		return false;
	}
	channels = rd(arb_core + ARB_FEATURES) & 0x7ff;
	if (channels == 0 || channels > ARB_MAX_CHANNELS) {
		channels = ARB_MAX_CHANNELS;
	}
	if (write) {
		return b->write != 0 || charger_block_open(b, channels);
	}
	if (!b->p.found) {
		find_channel(&b->p, channels);
	}
	return b->p.found;
}

bool
hakios_munch_spmi_read(uint16_t reg, uint8_t *bytes, unsigned count)
{
	struct charger_block *b = munch_spmi_block(reg >> 8);

	return b != NULL && b->p.found && count != 0 && count <= 8 &&
	       (reg & 0xff) + count <= 256 &&
	       ((rd(arb_core + ARB_CHANNEL(b->p.channel)) >> 8) & 0xfff) == b->p.id &&
	       spmi_read(&b->p, (uint8_t)reg, bytes, count) == NULL;
}

bool
hakios_munch_spmi_write(uint16_t reg, const uint8_t *bytes, unsigned count)
{
	struct charger_block *b = munch_spmi_block(reg >> 8);

	return b != NULL && count != 0 && count <= 8 && (reg & 0xff) + count <= 256 &&
	       charger_write(b, (uint8_t)reg, bytes, count) == NULL;
}

/*
 * dekefake/hackios-op8pro c20a282c: use the SMB5 enable bit and the PMIC watchdog.
 * The only re-enable is of an enable bit this driver cleared. Munch keeps its own FCC limit.
 */
#define CHARGE_ENABLE_REG       0x42
#define CHARGE_ENABLE_BIT       0x01
#define CHARGE_WDOG_PET          0x43
#define CHARGE_WDOG_CONTROL      0x51
#define CHARGE_WDOG_TIMEOUT      0x53
#define CHARGE_WDOG_ON_PLUGIN    (1u << 1)
#define CHARGE_WDOG_TRIGGER_AFP  (1u << 7)
#define CHARGE_WDOG_BITE_DISABLE (1u << 7)

void hakios_munch_charger_keep(bool keep_current, bool limit, bool hold);

void
hakios_munch_charger_keep(bool keep_current, bool limit, bool hold)
{
	static bool tried, stopped_by_us, watchdog_ready;
	uint8_t apsd = 0, icl = 0, fcc = 0, input = 0, port = 0, state = 0;

	if (keep_broken) {
		return;
	}
	if (!tried) {
		uint32_t channels;

		tried = true;
		if (!hakios_munch_charger(&input, &port, &state)) {
			printf("battery: munch: charge: the charger cannot be read: nothing is written\n");
			return;
		}
		channels = rd(arb_core + ARB_FEATURES) & 0x7ff;
		if (channels == 0 || channels > ARB_MAX_CHANNELS) {
			channels = ARB_MAX_CHANNELS;
		}
		(void)charger_block_open(&keep_misc, channels);
		if (keep_current) {
			(void)charger_block_open(&keep_usbin, channels);
		}
		if (limit || (keep_misc.write != 0 && keep_usbin.write != 0)) {
			(void)charger_block_open(&keep_chgr, channels);
		}
	}
	if (limit && keep_chgr.write != 0) {
		uint8_t enabled = 0;
		if (spmi_read(&keep_chgr.p, CHARGE_ENABLE_REG, &enabled, 1) != NULL) {
			return;
		}
		if (hold && (enabled & CHARGE_ENABLE_BIT)) {
			if (!charger_put(&keep_chgr, CHARGE_ENABLE_REG, CHARGE_ENABLE_BIT, 0, "charging held")) {
				return;
			}
			stopped_by_us = true;
		}
		if (!watchdog_ready && keep_misc.write != 0) {
			/* Preserve shorter firmware timeouts if a disabling bite is already configured. */
			uint8_t timeout;
			if (spmi_read(&keep_misc.p, CHARGE_WDOG_TIMEOUT, &timeout, 1) != NULL) {
				return;
			}
			watchdog_ready =
			    charger_put(&keep_misc, CHARGE_WDOG_PET, 0, 1, "the watchdog petted") &&
			    ((timeout & CHARGE_WDOG_BITE_DISABLE) ||
			    charger_put(&keep_misc, CHARGE_WDOG_TIMEOUT, 0xff, 0xf7, "watchdog: 32 s bark, 8 s disabling bite")) &&
			    charger_put(&keep_misc, CHARGE_WDOG_CONTROL, CHARGE_WDOG_ON_PLUGIN | CHARGE_WDOG_TRIGGER_AFP,
			    CHARGE_WDOG_ON_PLUGIN,
			    "watchdog enabled on plug-in");
		}
		if (stopped_by_us && !hold &&
		    charger_put(&keep_chgr, CHARGE_ENABLE_REG, CHARGE_ENABLE_BIT, CHARGE_ENABLE_BIT, "charging resumed")) {
			stopped_by_us = false;
		}
	}
	if (keep_misc.write != 0 && (keep_current || watchdog_ready)) {
		(void)charger_put(&keep_misc, CHARGE_WDOG_PET, 0, 1, "the watchdog petted");
	}
	if (!keep_current || (limit && hold) ||
	    keep_misc.write == 0 || keep_usbin.write == 0 || keep_chgr.write == 0) {
		return;
	}
	if (spmi_read(&keep_usbin.p, REG_RT_STATUS, &input, 1) != NULL || !(input & (1u << 4)) ||
	    spmi_read(&keep_usbin.p, 0x08, &apsd, 1) != NULL || !(apsd & (APSD_DCP | APSD_CDP))) {
		return;         /* nothing plugged in, or a computer's ordinary port: as it is */
	}
	if (spmi_read(&keep_usbin.p, 0x70, &icl, 1) == NULL && icl < CHARGE_ICL_MA / 50) {
		(void)(charger_put(&keep_usbin, 0x70, 0xff, CHARGE_ICL_MA / 50, "the input's current limit: 1500 mA") &&
		    charger_put(&keep_usbin, 0x66, 0x01, 0x01, "ICL options: high-current mode") &&
		    charger_put(&keep_usbin, 0x42, 0x01, 0x00, "ICL override: off") &&
		    charger_put(&keep_usbin, 0x65, 0x10, 0x10, "ICL override after APSD: on"));
		if (spmi_read(&keep_usbin.p, 0x70, &icl, 1) == NULL) {
			printf("battery: munch: charge: the input's current limit now %u mA (port %s)\n", icl * 50,
			    (apsd & APSD_DCP) ? "a charger" : "a charging port");
		}
	}
	if (spmi_read(&keep_chgr.p, 0x61, &fcc, 1) == NULL && fcc < CHARGE_FCC_MA / 50) {
		if (charger_put(&keep_chgr, 0x61, 0xff, CHARGE_FCC_MA / 50, "the fast-charge current: 1800 mA") &&
		    spmi_read(&keep_chgr.p, 0x61, &fcc, 1) == NULL) {
			printf("battery: munch: charge: the fast-charge current now %u mA (was below %u)\n", fcc * 50, CHARGE_FCC_MA);
		}
	}
}

/*
 * boot-arg press_power=<seconds>: a short press of the power key that many seconds after boot, and another ten
 * seconds later, given to Darwin as the key's own are (hakios_touch_post): the lock and the wake, tried with nobody at the phone.
 * press_power_ms=<ms> is how long each is held (default 150: a tap). press_power_n=<n>: so many presses (default 2).
 */
static uint32_t press_ms = 150, press_left = 2;
static thread_call_t press_call;

static void
press_step(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	static bool down;
	uint64_t deadline;
	char when[64];

	down = !down;
	now_text(when, sizeof(when), mach_absolute_time());
	printf("buttons: press_power: power %s at %s\n", down ? "PRESSED (by the test)" : "released (by the test)", when);
	hakios_touch_post(down ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK, 0, 0);
	if (down) {
		clock_interval_to_deadline(press_ms, NSEC_PER_MSEC, &deadline);
	} else if (--press_left > 0) {
		clock_interval_to_deadline(10, NSEC_PER_SEC, &deadline);
	} else {
		return;
	}
	thread_call_enter_delayed(press_call, deadline);
}

static void
press_power_init(void)
{
	uint32_t seconds = 0;
	uint64_t deadline;

	if (!PE_parse_boot_argn("press_power", &seconds, sizeof(seconds)) || seconds == 0) {
		return;
	}
	PE_parse_boot_argn("press_power_ms", &press_ms, sizeof(press_ms));
	PE_parse_boot_argn("press_power_n", &press_left, sizeof(press_left));
	press_call = thread_call_allocate(press_step, NULL);
	clock_interval_to_deadline(seconds, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(press_call, deadline);
	printf("buttons: press_power: the power key will be pressed for %u ms, %u times, from %u s on, ten seconds apart\n", press_ms,
	    press_left, seconds);
}

void
hakios_buttons_init(void)
{
	uint32_t enabled = 0, steps = 5;
	thread_t thread;

	PE_parse_boot_argn("keys_let_go", &keys_let_go, sizeof(keys_let_go));
	PE_parse_boot_argn("keys_dark_ms", &keys_dark_ms, sizeof(keys_dark_ms));
	if (keys_dark_ms < 20 || keys_dark_ms > 100) {
		keys_dark_ms = 0;
	}
	press_power_init();

	/*
	 * On with the touch screen (the phone, somebody at it) unless buttons=0 says otherwise: a hand
	 * has pressed all three keys and each press and release was read as it was made.
	 */
	if (hakios_soc_is("sm8250")) {
		pon = (struct peripheral){ .name = "the PM8150's power-on block", .id = 0x008 };     /* registers 0x0800 of slave 0 */
		pin = (struct peripheral){ .name = "GPIO6 of the PM8150", .id = 0x0c5 };             /* registers 0xc500 of slave 0 */
		pon_subtype = PON_SUBTYPE_GEN2_PRIMARY;
		pon_kpdpwr = PON_GEN2_KPDPWR;
		pon_resin = PON_GEN2_RESIN;
	} else if (!hakios_soc_is("sc7280")) {
		return;         /* the keys of another phone's PMICs */
	}
	if (!PE_parse_boot_argn("buttons", &enabled, sizeof(enabled))) {
		uint32_t touch_screen = 0;

		enabled = PE_parse_boot_argn("touchscreen", &touch_screen, sizeof(touch_screen)) && touch_screen != 0;
	}
	if (!enabled) {
		return;
	}
	PE_parse_boot_argn("buttons_steps", &steps, sizeof(steps));
	if (steps == 0) {
		return;
	}
	if (kernel_thread_start(buttons_thread, (void *)(uintptr_t)steps, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * What interrupts would take, instead of looking 60 times a second:
 *
 *   - The arbiter has one interrupt line for all the PMICs' peripherals ("periph_irq": through the
 *     power domain controller's pin 1 to the interrupt controller's SPI 481). This kernel has no
 *     driver that takes a hardware interrupt other than the timer's so far; that is the first
 *     thing to add (a handler registered for one more interrupt of the GICv3 the kernel already
 *     drives, and that line unmasked and set to level, high).
 *   - Per channel, the arbiter has an enable bit ("ACC_ENABLE"), a status and a clear register
 *     (in the "chnls" region: 0x100, 0x104, 0x108 of 0x10000 per channel), and per system a
 *     summary of which channels have something. Those are writes to the arbiter, not to a PMIC.
 *   - But the peripheral must be told to raise them as well: for each key a bit in "interrupt
 *     type" (edge), "polarity high" and "polarity low" (both edges), and "enable set". Those are
 *     WRITES TO THE PMIC -- to the power-on block for power and volume down, to the GPIO for
 *     volume up -- unless the firmware has left them set; step 4 prints what it finds there.
 *     After an interrupt the peripheral's latched status is cleared by another write to it.
 *   - Only the system that owns a peripheral's channel gets its interrupts (step 2 prints the
 *     owners).
 * Looking costs two reads of some tens of microseconds each, 60 times a second (the minute's
 * summary line says what they really take), so the reason to want interrupts would not be
 * processor time; it would be a system that sleeps and is to be woken by a key, and this one
 * does not sleep.
 */
