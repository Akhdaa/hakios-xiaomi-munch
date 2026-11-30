/*
 * The POCO F4's (munch's) flashlight: the PM8150L's flash LED module (SPMI slave 5, peripheral 0xd3: Android's
 * pm8150l.dtsi flash_led, "qcom,qpnp-flash-led-v2"), its torch channel 0 (pm8150l_torch0, what munch-sm8250-camera-sensor-
 * mtp.dtsi gives every camera as its torch-source). The hardware sequence is adapted from xiongnemo/hakios-alioth:
 *
 *   HDRM_AUTO_MODE (0x50) = 0, ISC_DELAY (0x52) [1:0] = 3 (192 us)
 *   STROBE_CTRL0 (0x49) bit 2 clear: software strobe
 *   SAFETY_TIMER0 (0x40) = 0x13: no hardware time limit for torch, as in Android
 *   IRES (0x47) [1:0] = 0: channel 0 uses 12.5 mA steps
 *   ITARGET0 (0x43) [6:0] = round(mA / 12.5) - 1
 *   MODULE_EN (0x46) bit 7: the module on
 *   EN_LED_CTRL (0x4c) bit 0: channel 0 on
 *
 *   munch_torch=1   a look: the module's type, subtype and status, its channel at the arbiter and whether it is ours
 *   munch_torch=2   ... and, 45 s after the start, the torch on for torch_secs (default 2) at munch_torch_ma (150 mA if not given, never over 300: Android's
 *                   own), then off; then sysctl kern.hakios.torch (0 or 1) switches it, for the system's flashlight
 *   munch_torch=3   no light at the start; the light is Darwin's: /dev/hakios-torch, the POCO X5 Pro's driver's device
 *                   (drivers/camera/hakios.torch.c), which mediaserverd's camera device (userland/src/camera_device.c)
 *                   writes the back camera's TorchLevel to, in thousandths -- what Control Center's flashlight sets. 1000
 *                   is munch_torch_ma; less is that share of it, never under 25 mA. Software requests off after
 *                   torch_max_s if set (0 by default for no limit, 1..3600 seconds for a limit), on a fault or high
 *                   battery temperature, or when the run ends in order (hakios_munch_torch_stop()).
 *
 * Each write is read back. After a fault, the driver disallows further activation and retries unconfirmed shutdown.
 * At loader return it restores the register fields saved before the first write.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.idle.h>
#include <sys/hakios.input.h>
#include <sys/hakios.version.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <kern/thread_call.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/uio.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void loader_log_putc(char c);

SYSCTL_DECL(_kern_hakios);

static LCK_GRP_DECLARE(torch_lock_group, "munch-torch");
static LCK_MTX_DECLARE(torch_lock, &torch_lock_group);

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
	__asm__ volatile ("dsb sy");
}

/* ---- the PMIC arbiter (version 5), one transfer at a time with the other drivers ---------------------------- */

#define ARB_CORE_PHYS           0x0c440000UL
#define ARB_CORE_SIZE           0x1100UL
#define ARB_CNFG_PHYS           0x0c40a000UL
#define ARB_CNFG_SIZE           0x1000UL
#define ARB_OBSERVER_PHYS       0x0e600000UL
#define ARB_OBSERVER_SIZE       0x10000UL
#define ARB_CHNLS_PHYS          0x0c600000UL
#define ARB_SYSTEM              0
#define ARB_CHANNEL(n)          (0x900 + 4 * (n))
#define ARB_OWNER(n)            (0x700 + 4 * (n))
#define ARB_MAX_CHANNELS        512
#define CHANNEL_COMMAND         0x00
#define CHANNEL_STATUS          0x08
#define CHANNEL_WDATA0          0x10
#define OBSERVER_DATA0          0x18
#define STATUS_DONE             0x1
#define STATUS_FAILURE          0x2
#define STATUS_DENIED           0x4
#define STATUS_DROPPED          0x8
#define COMMAND_WRITE           (0u << 27)
#define COMMAND_READ            (1u << 27)

/* the flash LED module (pm8150l.dtsi: qcom,pm8150l@5, qcom,leds@d300) */
#define FLASH_ID                0x5d3
#define FLASH_TYPE              0x04
#define FLASH_SUBTYPE           0x05
#define FLASH_STATUS1           0x08
#define FLASH_STATUS2           0x09
#define FLASH_INT_RT_STS        0x10
#define FLASH_RT_FAULT          0x01
#define FLASH_RAMP_UP_DONE      0x10
#define FLASH_VPH_LOW           0x10
#define FLASH_SAFETY_TIMER0     0x40
#define FLASH_ITARGET0          0x43
#define FLASH_MODULE_EN         0x46
#define FLASH_IRES              0x47
#define FLASH_STROBE_CTRL0      0x49
#define FLASH_EN_LED_CTRL       0x4c
#define FLASH_HDRM_AUTO_MODE    0x50
#define FLASH_ISC_DELAY         0x52
#define FLASH_TIMER_DISABLED    0x13
#define MOD_ENABLE              0x80
#define TORCH_LED_ENABLE        0x01
#define FLASH_LED_ENABLE_MASK   0x07
#define FLASH_ITARGET_MASK      0x7f
#define TORCH_IRES_MASK         0x03
#define STROBE_HW_SELECT        0x04
#define ISC_DELAY_MASK          0x03

/* The same PM8150L temperature alarm used by Alioth, through the read observer. */
#define ALARM_ID                0x424
#define ALARM_SUBTYPE           0x05
#define ALARM_STATUS            0x08

#define TORCH_MA_MIN            25
#define TORCH_MA_MOST           300             /* Android's torch current (pm8150l_torch0 qcom,current-ma) */
#define IRES_UA                 12500
#define TORCH_RAMP_MS           50
#define TORCH_MONITOR_MS        100
#define TORCH_RETRY_MS          250
#define HOTTEST_BATTERY_C       45

/* Write allowlist and saved fields, in restore order. Restore module power last. */
static struct {
	uint8_t reg, mask, original;
} flash_registers[] = {
	{ FLASH_HDRM_AUTO_MODE, 0xff, 0 },
	{ FLASH_ISC_DELAY, ISC_DELAY_MASK, 0 },
	{ FLASH_STROBE_CTRL0, STROBE_HW_SELECT, 0 },
	{ FLASH_SAFETY_TIMER0, 0xff, 0 },
	{ FLASH_IRES, TORCH_IRES_MASK, 0 },
	{ FLASH_ITARGET0, FLASH_ITARGET_MASK, 0 },
	{ FLASH_EN_LED_CTRL, TORCH_LED_ENABLE, 0 },
	{ FLASH_MODULE_EN, 0xff, 0 },
};

static vm_offset_t arb_core, arb_cnfg, arb_observer, flash_write;
static int flash_channel = -1, alarm_channel = -1;
static uint8_t alarm_subtype;
static bool flash_ours, broken, flash_saved, configured;
static uint32_t level, torch_ma = 150;
static uint32_t torch_share = 1000;     /* of torch_ma, in thousandths: Darwin's level (munch_torch=3) */
static bool torch_on;               /* set before programming, clear only after verified shutdown */
static uint32_t shown, max_secs, probe_secs = 2;
static uint64_t torch_deadline;
static bool needs_zero, torch_unknown, leaving;
static thread_call_t limit_call;

static const char *
transfer_wait(vm_offset_t channel)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t status;

	nanoseconds_to_absolutetime(2000 * NSEC_PER_USEC, &interval);
	do {
		status = rd(channel + CHANNEL_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	return !(status & STATUS_DONE) ? "no answer from the arbiter" : (status & STATUS_DENIED) ? "the arbiter refuses" :
	       (status & STATUS_FAILURE) ? "the transfer failed" : (status & STATUS_DROPPED) ? "the transfer was dropped" : NULL;
}

static const char *
spmi_get(int peripheral_channel, uint8_t reg, uint8_t *value)
{
	vm_offset_t channel = arb_observer + 0x10000UL * ARB_SYSTEM + 0x80UL * (uint32_t)peripheral_channel;
	const char *problem;

	hakios_spmi_lock();
	wr(channel + CHANNEL_COMMAND, COMMAND_READ | (uint32_t)reg << 4);
	problem = transfer_wait(channel);
	*value = (uint8_t)rd(channel + OBSERVER_DATA0);
	hakios_spmi_unlock();
	return problem;
}

static const char *
flash_get(uint8_t reg, uint8_t *value)
{
	return spmi_get(flash_channel, reg, value);
}

/* One of the allowed registers, written and read back. Shutdown may still be attempted after a failure. */
static bool
flash_put(uint8_t reg, uint8_t value)
{
	const char *problem, *read_problem;
	uint8_t back = 0xff;
	bool ok = false;

	for (unsigned i = 0; i < sizeof(flash_registers) / sizeof(flash_registers[0]); i++) {
		ok |= flash_registers[i].reg == reg;
	}
	hakios_spmi_lock();
	if (!ok || !flash_saved || !flash_ours || flash_write == 0 ||
	    ((rd(arb_core + ARB_CHANNEL(flash_channel)) >> 8) & 0xfff) != FLASH_ID ||
	    (rd(arb_cnfg + ARB_OWNER(flash_channel)) & 7) != ARB_SYSTEM) {
		hakios_spmi_unlock();
		say("munch-torch: %#x <- %#x is not to be written\n", reg, value);
		broken = true;
		return false;
	}
	wr(flash_write + CHANNEL_WDATA0, value);
	wr(flash_write + CHANNEL_COMMAND, COMMAND_WRITE | (uint32_t)reg << 4);
	problem = transfer_wait(flash_write);
	hakios_spmi_unlock();
	read_problem = flash_get(reg, &back);
	if (problem == NULL) {
		problem = read_problem;
	}
	if (problem != NULL || back != value) {
		say("munch-torch: %#x <- %#x: %s (reads %#x)\n", reg, value, problem ? problem : "not read back", back);
		broken = true;
		return false;
	}
	return true;
}

/* Preserve the other channels and unrelated fields on shared registers. */
static bool
flash_put_bits(uint8_t reg, uint8_t mask, uint8_t value)
{
	uint8_t current;
	const char *problem = flash_get(reg, &current);

	if (problem != NULL) {
		say("munch-torch: reading %#x for masked write: %s\n", reg, problem);
		broken = true;
		return false;
	}
	return (current & mask) == (value & mask) ||
	       flash_put(reg, (uint8_t)((current & ~mask) | (value & mask)));
}

static uint8_t
temperature_stage(uint8_t status)
{
	return alarm_subtype == 0x08 ? status & 0x03 : (status >> 4) & 0x07;
}

static bool
look(void)
{
	uint8_t type = 0, subtype = 0, s1 = 0, s2 = 0, rt = 0, mod = 0, en = 0, alarm_status;
	const char *problem;

	arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
	arb_cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	arb_observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
	for (int n = 0; n < ARB_MAX_CHANNELS; n++) {
		uint32_t id = (rd(arb_core + ARB_CHANNEL(n)) >> 8) & 0xfff;

		if (id == FLASH_ID && flash_channel < 0) {
			flash_channel = n;
			flash_ours = (rd(arb_cnfg + ARB_OWNER(n)) & 7) == ARB_SYSTEM;
		}
		if (id == ALARM_ID && alarm_channel < 0) {
			alarm_channel = n;
		}
		if (flash_channel >= 0 && alarm_channel >= 0) {
			break;
		}
	}
	if (flash_channel < 0) {
		say("munch-torch: the PM8150L's flash LED module (%#x) has no channel at the arbiter\n", FLASH_ID);
		return false;
	}
	if ((problem = flash_get(FLASH_TYPE, &type)) != NULL || (problem = flash_get(FLASH_SUBTYPE, &subtype)) != NULL ||
	    (problem = flash_get(FLASH_STATUS1, &s1)) != NULL || (problem = flash_get(FLASH_STATUS2, &s2)) != NULL ||
	    (problem = flash_get(FLASH_INT_RT_STS, &rt)) != NULL || (problem = flash_get(FLASH_MODULE_EN, &mod)) != NULL ||
	    (problem = flash_get(FLASH_EN_LED_CTRL, &en)) != NULL) {
		say("munch-torch: reading the flash LED module: %s\n", problem);
		return false;
	}
	say("munch-torch: the PM8150L's flash LED module: channel %d (%s), type %#x, subtype %#x, status %#x %#x, interrupts "
	    "%#x, module %#x, channels on %#x\n", flash_channel, flash_ours ? "ours to write" : "NOT ours to write", type, subtype,
	    s1, s2, rt, mod, en);
	if (alarm_channel >= 0 && spmi_get(alarm_channel, ALARM_SUBTYPE, &alarm_subtype) == NULL &&
	    spmi_get(alarm_channel, ALARM_STATUS, &alarm_status) == NULL) {
		say("munch-torch: the PMIC temperature alarm (subtype %#x) reads %#x, stage %u\n",
		    alarm_subtype, alarm_status, temperature_stage(alarm_status));
	} else {
		alarm_channel = -1;
	}
	if (flash_ours && type == 0x18 && subtype == 0x04) {
		flash_write = ml_io_map(ARB_CHNLS_PHYS + 0x10000UL * (uint32_t)flash_channel, 0x1000);
	}
	return true;
}

/* Capture the baseline before any write. The module must have no active LEDs. */
static bool
flash_save(void)
{
	if (flash_saved) {
		return true;
	}
	for (unsigned i = 0; i < sizeof(flash_registers) / sizeof(flash_registers[0]); i++) {
		uint8_t reg = flash_registers[i].reg;
		uint8_t *original = &flash_registers[i].original;
		const char *problem = flash_get(reg, original);

		if (problem != NULL) {
			say("munch-torch: cannot save register %#x: %s\n", reg, problem);
			return false;
		}
		if (reg == FLASH_EN_LED_CTRL && (*original & FLASH_LED_ENABLE_MASK)) {
			say("munch-torch: the flash module already has an active LED\n");
			return false;
		}
	}
	flash_saved = true;
	return true;
}

static bool
flash_restore(void)
{
	bool ok = true;

	for (unsigned i = 0; i < sizeof(flash_registers) / sizeof(flash_registers[0]); i++) {
		ok &= flash_put_bits(flash_registers[i].reg, flash_registers[i].mask, flash_registers[i].original);
	}
	if (ok) {
		flash_saved = false;
	}
	return ok;
}

/* Verify shutdown, adapted from xiongnemo/hakios-alioth. Under torch_lock. */
static bool
torch_dark(void)
{
	bool ok = true;

	if (torch_on) {
		ok &= flash_put_bits(FLASH_EN_LED_CTRL, TORCH_LED_ENABLE, 0);
		ok &= flash_put(FLASH_MODULE_EN, 0);
		ok &= flash_put_bits(FLASH_ITARGET0, FLASH_ITARGET_MASK, 0);
		ok &= flash_put(FLASH_SAFETY_TIMER0, FLASH_TIMER_DISABLED);
		torch_on = !ok;
	}
	if (ok && leaving && flash_saved) {
		ok = flash_restore();
	}
	torch_unknown = !ok;
	if (torch_unknown) {
		uint64_t next;

		clock_interval_to_deadline(TORCH_RETRY_MS, NSEC_PER_MSEC, &next);
		thread_call_enter_delayed(limit_call, next);
	} else {
		shown = 0;
		if (limit_call != NULL) {
			thread_call_cancel(limit_call);
		}
	}
	return !torch_unknown;
}

/* Fault and battery checks adapted from xiongnemo/hakios-alioth. */
static const char *
torch_problem(uint8_t *ramp_status)
{
	uint8_t rt, s1, s2, alarm_status = 0;
	uint8_t stage;

	if (flash_get(FLASH_INT_RT_STS, &rt) != NULL ||
	    flash_get(FLASH_STATUS1, &s1) != NULL || flash_get(FLASH_STATUS2, &s2) != NULL ||
	    (alarm_channel >= 0 && spmi_get(alarm_channel, ALARM_STATUS, &alarm_status) != NULL)) {
		return "cannot read the flash or PMIC fault flags";
	}
	stage = temperature_stage(alarm_status);
	if ((rt & FLASH_RT_FAULT) || s1 != 0 || (s2 & FLASH_VPH_LOW) || stage != 0) {
		say("munch-torch: flash interrupts %#x, channels %#x, supply/status %#x, PMIC temperature stage %u\n",
		    rt, s1, s2, stage);
		return "the flash module or PMIC reports a fault";
	}
	if (ramp_status != NULL) {
		*ramp_status = rt;
	}
	return hakios_battery_temperature() >= HOTTEST_BATTERY_C ? "battery at or above 45 C" : NULL;
}

/* Alioth's setup order for the software-strobed channel. */
static bool
torch_configure(void)
{
	if (!configured) {
		configured = flash_put(FLASH_HDRM_AUTO_MODE, 0) &&
		    flash_put_bits(FLASH_ISC_DELAY, ISC_DELAY_MASK, 3) &&
		    flash_put_bits(FLASH_STROBE_CTRL0, STROBE_HW_SELECT, 0) &&
		    flash_put(FLASH_SAFETY_TIMER0, FLASH_TIMER_DISABLED);
	}
	return configured;
}

/* Under torch_lock. Keep watching only while the light is on. */
static void
schedule_limit(void)
{
	uint64_t next;

	clock_interval_to_deadline(TORCH_MONITOR_MS, NSEC_PER_MSEC, &next);
	if (max_secs != 0) {
		next = MIN(next, torch_deadline);
	}
	thread_call_enter_delayed(limit_call, next);
}

/* The torch on (at torch_ma) or off; under torch_lock. */
static bool
torch_locked(bool on)
{
	uint32_t ua;
	uint8_t code;
	const char *problem;
	bool was_on = torch_on;

	if (!on) {
		needs_zero = false;
		return torch_dark();
	}
	if (broken || needs_zero || torch_unknown || leaving || flash_write == 0 || limit_call == NULL) {
		return false;
	}
	if ((problem = torch_problem(NULL)) != NULL) {
		goto fault;
	}
	if (!flash_save()) {
		return false;
	}
	ua = (uint32_t)MIN((uint64_t)torch_ma * torch_share, TORCH_MA_MOST * 1000u);
	ua = MAX(ua, TORCH_MA_MIN * 1000u);
	code = (uint8_t)((ua + IRES_UA / 2) / IRES_UA - 1);
	torch_on = true; /* Even a write whose readback fails must be rolled back. */
	if (!torch_configure() || !flash_put_bits(FLASH_IRES, TORCH_IRES_MASK, 0) ||
	    !flash_put_bits(FLASH_ITARGET0, FLASH_ITARGET_MASK, code)) {
		(void)torch_dark();
		return false;
	}
	if (!was_on) {
		uint8_t rt;

		if (max_secs != 0) {
			clock_interval_to_deadline(max_secs, NSEC_PER_SEC, &torch_deadline);
		}
		schedule_limit();
		if (!flash_put(FLASH_MODULE_EN, MOD_ENABLE) ||
		    !flash_put_bits(FLASH_EN_LED_CTRL, TORCH_LED_ENABLE, TORCH_LED_ENABLE)) {
			(void)torch_dark();
			return false;
		}
		delay_for_interval(TORCH_RAMP_MS, NSEC_PER_MSEC);
		if ((problem = torch_problem(&rt)) != NULL) {
			goto fault;
		}
		say("munch-torch: ramp status after %u ms: %#x (%s)\n", TORCH_RAMP_MS, rt,
		    (rt & FLASH_RAMP_UP_DONE) ? "ramp-up done" : "ramp-up bit clear");
	}
	shown = torch_share;
	say("munch-torch: THE TORCH IS ON at %u mA (code %#x)\n", ua / 1000, code);
	return true;

fault:
	say("munch-torch: requesting off: %s\n", problem);
	broken = true;
	(void)torch_dark();
	return false;
}

static int
torch_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	lck_mtx_lock(&torch_lock);
	int value = torch_on || torch_unknown;
	bool unknown = torch_unknown;
	lck_mtx_unlock(&torch_lock);
	if (unknown && req->newptr == USER_ADDR_NULL) {
		return EIO;
	}
	int error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (level < 2 || flash_channel < 0 || limit_call == NULL) {
		return ENXIO;
	}
	lck_mtx_lock(&torch_lock);
	error = torch_locked(value != 0) ? 0 : EIO;
	lck_mtx_unlock(&torch_lock);
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, torch, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0, torch_sysctl,
    "I", "the POCO F4's torch: 1 on, 0 off (munch_torch=2)");

/* ---- munch_torch=3: the light for Darwin (/dev/hakios-torch, as drivers/camera/hakios.torch.c has it) ---- */

static void
limit_reached(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	const char *problem;

	lck_mtx_lock(&torch_lock);
	if (torch_unknown) {
		(void)torch_dark();
	} else if (torch_on) {
		if (max_secs != 0 && mach_absolute_time() >= torch_deadline) {
			say("munch-torch: %u s elapsed: requesting off (torch_max_s)\n", max_secs);
			needs_zero = true;
		} else if ((problem = torch_problem(NULL)) != NULL) {
			say("munch-torch: requesting off: %s\n", problem);
			broken = true;
		}
		if (needs_zero || broken) {
			(void)torch_dark();
		} else {
			schedule_limit();
		}
	}
	lck_mtx_unlock(&torch_lock);
}

static int
torchdev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	uint32_t value = 0;
	int error;
	bool ok;

	while (uio_resid(uio) >= (user_ssize_t)sizeof(value)) {
		if ((error = uiomove((caddr_t)&value, sizeof(value), uio)) != 0) {
			return error;
		}
	}
	value = value > 1000 ? 1000 : value;
	lck_mtx_lock(&torch_lock);
	if (value == 0) {
		ok = torch_locked(false);
	} else {
		torch_share = value;
		ok = torch_locked(true);
	}
	lck_mtx_unlock(&torch_lock);
	say("munch-torch: Darwin asks for %u of 1000: %s\n", value, !ok ? "NOT DONE" : value ? "lit" : "dark");
	return ok ? 0 : EIO;
}

static int
torchdev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	lck_mtx_lock(&torch_lock);
	uint32_t value = shown;
	bool unknown = torch_unknown;
	lck_mtx_unlock(&torch_lock);
	if (unknown) {
		return EIO;
	}

	return uiomove((caddr_t)&value, (int)MIN(sizeof(value), (size_t)uio_resid(uio)), uio);
}

static int
torchdev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	return 0;
}

static const struct cdevsw torchdev_cdevsw = {
	.d_open = torchdev_open, .d_close = torchdev_open, .d_read = torchdev_read, .d_write = torchdev_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/* From osfmk/arm64/loader_return.c, in a thread, before a run's ordinary end. */
void
hakios_munch_torch_stop(void)
{
	if (level < 2) {
		return;
	}
	lck_mtx_lock(&torch_lock);
	leaving = true;
	for (unsigned attempt = 0; attempt < 3 && (torch_on || flash_saved); attempt++) {
		if (torch_dark()) {
			break;
		}
		if (attempt < 2) {
			delay_for_interval(10, NSEC_PER_MSEC);
		}
	}
	if (torch_unknown) {
		say("munch-torch: shutdown or register restoration remains unconfirmed at loader return\n");
	}
	lck_mtx_unlock(&torch_lock);
}

static void
torch_thread(__unused void *parameter, __unused wait_result_t result)
{
	if (level >= 2) {
		limit_call = thread_call_allocate(limit_reached, NULL);
		if (limit_call == NULL) {
			say("munch-torch: no timer for the torch watch\n");
			thread_terminate(current_thread());
			return;
		}
	}
	if (level >= 3) {
		int major;

		/* (the device before mediaserverd looks for it; the module itself is looked at once, 5 s in) */
		delay_for_interval(5, NSEC_PER_SEC);
		say("munch-torch: a look at the flash LED module (munch_torch=%u)\n", level);
		if (!look()) {
			thread_terminate(current_thread());
		}
		/* The idle option comes from xiongnemo/hakios-alioth. Writes already run
		 * synchronously here, and the timer stops when darkness is confirmed. */
		uint32_t idle_ms = 0;
		if (hakios_idle_arg("torch_idle", &idle_ms, HAKIOS_IDLE_TORCH) && idle_ms != 0) {
			say("munch-torch: dark-state writes are already event driven (torch_idle)\n");
		}
		major = cdevsw_add(-1, &torchdev_cdevsw);
		if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-torch") == NULL) {
			say("munch-torch: /dev/hakios-torch cannot be made\n");
		} else if (max_secs != 0) {
			say("munch-torch: THE LIGHT IS DARWIN'S (/dev/hakios-torch): at most %u mA, software requests off after %u s\n",
			    torch_ma > TORCH_MA_MOST ? TORCH_MA_MOST : torch_ma, max_secs);
		} else {
			say("munch-torch: THE LIGHT IS DARWIN'S (/dev/hakios-torch): at most %u mA, no software time limit\n",
			    torch_ma > TORCH_MA_MOST ? TORCH_MA_MOST : torch_ma);
		}
		thread_terminate(current_thread());
	}
	/* (45 s: past the Apple logo, so that the light is seen; it was missed at 20 s) */
	delay_for_interval(45, NSEC_PER_SEC);
	say("munch-torch: a look at the flash LED module (munch_torch=%u)\n", level);
	if (look() && level >= 2) {
		lck_mtx_lock(&torch_lock);
		if (torch_locked(true)) {
			lck_mtx_unlock(&torch_lock);
			delay_for_interval(probe_secs, NSEC_PER_SEC);
			lck_mtx_lock(&torch_lock);
			if (torch_locked(false)) {
				say("munch-torch: the torch is off; kern.hakios.torch switches it from here on\n");
			}
		}
		lck_mtx_unlock(&torch_lock);
	}
	thread_terminate(current_thread());
}

__startup_func
static void
torch_init(void)
{
	thread_t thread;

	if (!hakios_soc_is("sm8250") || !PE_parse_boot_argn("munch_torch", &level, sizeof(level)) || level == 0) {
		return;
	}
	PE_parse_boot_argn("munch_torch_ma", &torch_ma, sizeof(torch_ma));
	PE_parse_boot_argn("munch_torch_secs", &max_secs, sizeof(max_secs));
	PE_parse_boot_argn("torch_max_s", &max_secs, sizeof(max_secs));
	max_secs = MIN(max_secs, 3600u);
	PE_parse_boot_argn("torch_secs", &probe_secs, sizeof(probe_secs));
	probe_secs = MIN(MAX(probe_secs, 1u), 30u);
	if (max_secs != 0) {
		probe_secs = MIN(probe_secs, max_secs);
	}
	if (kernel_thread_start(torch_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, torch_init);
