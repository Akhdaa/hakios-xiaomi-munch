/*
 * The SoC's temperature sensors: sysctl kern.hakios.thermal_*, a line in the log, and a stop for a phone that is
 * getting too hot to be left alone. Munch enables it with cpufreq by default, and thermal=0 turns it off.
 *
 * Munch's per-group caps, battery pressure and thermal_hold are adapted from xiongnemo/hakios-alioth (b0b440c).
 * They run alongside Munch's prime, GPU, and emergency trips and use Munch's TSENS mapping.
 *
 * Staged cooling adapted from printlndarling/hakios-thyme c58155b, 0dbb5e9 and f9f560b.
 * thermal_rise_stop=0|1|2  Off (default), strict sustained-rise return, or staged cooling on Munch.
 * thermal_battery_stop=N  Return at N degrees Celsius from a fresh Munch fuel-gauge sample (default 0).
 *
 * What is here. The chip has two blocks of temperature sensors ("TSENS", dt: tsens@c222000 and tsens@c223000,
 * compatible qcom,tsens26xx, which Linux's tsens-v2.c drives): 15 sensors in the first (the CPU cores, the CPU
 * subsystem, the always-on block) and 12 in the second (the GPU, the neural processors, video, memory, the
 * modem, the camera). The blocks measure by themselves, all the time, and keep the last reading of each sensor in
 * a status word that anyone may read: bits [11:0] the temperature in tenths of a degree, signed, and bit 21 set
 * when there is a reading. THIS DRIVER ONLY READS those words (one 32-bit load each); it writes nothing, it
 * takes no interrupt and it sets no threshold. Calibration is the firmware's: the blocks are calibrated from the
 * fuses by the secure side before the operating system runs (Linux's tsens does it too, from the QFPROM, for its
 * own use of the raw codes; the status words used here are already degrees).
 *
 * What a temperature is worth. A reading is believed when it has its valid bit and lies between -40 and 160
 * degrees; anything else is a sensor that is not connected, or not yet measured, and is left out of the maximum.
 * The table of sensors (names, which block, which number, and the temperatures at which the vendor slows
 * things down and gives up) is the phone's own device tree's thermal-zones, made by tools/dt-thermal.py: the
 * numbers are the vendor's, not ours.
 *
 * What it does with them.
 *   - every thermal_poll milliseconds (default 2000) it reads all sensors;
 *   - sysctl kern.hakios.thermal_max_mc (the hottest, in millidegrees), thermal_hottest (its name), thermal_sensors and
 *     thermal ("cpu-0-0=41.2 ... " in degrees), thermal_reads, thermal_running, and thermal_pressure, iOS's own scale, which
 *     userland/src/thermald.c passes on to apps: 1 moderate from 80 degrees, 2 heavy from 90, 3 trapping from 100;
 *   - a line in the log (and the loader's log) every thermal_log seconds (default 60) and at once when the
 *     hottest sensor crosses a multiple of 5 degrees upwards from 60;
 *   - the slowing down, on the POCO F4: from thermal_slow degrees (default 90) the prime core goes back to its old limit
 *     of 2361 MHz and stays there until the hottest sensor is under thermal_slow - 10 (hakios_cpufreq_hot()). That limit
 *     is what the phone ran at for days; cpufreq_prime_mhz above it is what this is here for. GPU throttling
 *     uses the same trip, and a per-group CPU cap accounts for local, package and battery temperature;
 *   - the stop: when the hottest valid sensor reads at least thermal_stop degrees three times in a row (default
 *     105; thermal_stop=0 turns the stop off) over at least two seconds on Munch, it says so and hands control back to the boot loader the way
 *     "xl stop" does (the GPU, Wi-Fi and audio DSP given back first). The vendor slows the big cores at 110 degrees and the
 *     GPU at 95 on the F4; a hot phone is hot for minutes after.
 *
 * Status: from hackios-xnu-kernel's hakios.thermal.c, RUN THERE on the POCO X5 Pro (27 of 27 sensors read; the stop never seen
 * firing). The POCO F4's blocks are at the same addresses (dt tsens0 and tsens1, 0xc263000 and 0xc265000, compatible
 * qcom,tsens24xx) with another list of sensors, its kona-thermal.dtsi. Not yet seen on that phone. Not run in QEMU, and
 * thermal=1 must not be given there: it has no such blocks, and a load from an address it does not map faults.
 *
 * Boot-args:
 *   thermal=1          read the sensors and apply caps (implicit with cpufreq on Munch)
 *   thermal=2          monitor sensors and emergency trips without setting performance caps
 *   thermal_poll=<ms>  how often (200 to 60000; 250 on Munch, 2000 otherwise)
 *   thermal_hold=<s>   Time below the moderate threshold plus margin before returning to nominal (0 to 60, default 5).
 *   thermal_log=<s>    a summary line this often (0: only on a rise; 60)
 *   thermal_stop=<C>   stop the run at this temperature (0: never; 105)
 *   thermal_slow=<C>   slow the prime core from this temperature (0: never; 90)
 */
#include <stdint.h>
#include <kern/clock.h>
#include <kern/startup.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <os/atomic_private.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/hakios.version.h>
#include <sys/hakios.thermal_rise.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);
extern void loader_return(void);
extern void hakios_munch_torch_stop(void) __attribute__((weak));
extern void hakios_munch_charge_cp_thermal_stop(void) __attribute__((weak));
extern void hakios_var_save_on_return(void);
extern void hakios_adreno_stop(void);
extern void hakios_wifi_stop(void);
extern void hakios_adsp_stop(void);
extern void hakios_cpufreq_hot(bool hot);
extern bool hakios_cpufreq_thermal(uint32_t domain, int step, unsigned ceiling_pct, bool *lowered);
extern bool hakios_battery_fresh_temperature(int *tenths);
extern void hakios_adreno_hot(bool hot);
extern int hakios_munch_panel_power(bool on) __attribute__((weak));

SYSCTL_DECL(_kern_hakios);

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[700];                                 /* the line of all the sensors is the long one */
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	return printf("%s", line);
}

#define TM_SIZE                 0x200
#define TM_STATUS(sensor)       (0xa0 + 4 * (sensor))           /* one word a sensor */
#define TM_VALID                (1u << 21)
#define TEMP_MIN_TENTHS         (-400)
#define TEMP_MAX_TENTHS         1600
#define TSENS_TRIES             4
#define THERMAL_DOMAINS         3
#define THERMAL_BATTERY_WARM    450
#define THERMAL_BATTERY_HOT     500
#define THERMAL_BATTERY_DANGER  580
#define THERMAL_BATTERY_MAX_VALID 800   /* tenths of C: at or above, a gauge glitch */
#define THERMAL_BATTERY_STOP_MS 2000    /* thermal_battery_stop holds this long before the stop */

/* made by tools/dt-thermal.py from the phone's device tree: name, block, sensor, slow down at, gives up at (millidegrees) */
struct sensor_info {
	const char *    name;
	uint32_t        tm;
	uint32_t        number;
	int32_t         slow_mc;
	int32_t         limit_mc;
};

static const struct sensor_info sensors_sc7280[] = {
	{ "aoss-0", 0xc263000, 0, 115000, 125000 },
	{ "cpu-0-0", 0xc263000, 1, 110000, 125000 },
	{ "cpu-0-1", 0xc263000, 2, 110000, 125000 },
	{ "cpu-0-2", 0xc263000, 3, 110000, 125000 },
	{ "cpu-0-3", 0xc263000, 4, 110000, 125000 },
	{ "cpuss-0", 0xc263000, 5, 115000, 125000 },
	{ "cpuss-1", 0xc263000, 6, 115000, 125000 },
	{ "cpu-1-0", 0xc263000, 7, 108000, 125000 },
	{ "cpu-1-1", 0xc263000, 8, 108000, 125000 },
	{ "cpu-1-2", 0xc263000, 9, 108000, 125000 },
	{ "cpu-1-3", 0xc263000, 10, 108000, 125000 },
	{ "cpu-1-4", 0xc263000, 11, 108000, 125000 },
	{ "cpu-1-5", 0xc263000, 12, 108000, 125000 },
	{ "cpu-1-6", 0xc263000, 13, 108000, 125000 },
	{ "cpu-1-7", 0xc263000, 14, 108000, 125000 },
	{ "aoss-1", 0xc265000, 0, 115000, 125000 },
	{ "gpuss-0", 0xc265000, 1, 95000, 125000 },
	{ "gpuss-1", 0xc265000, 2, 95000, 125000 },
	{ "nspss-0", 0xc265000, 3, 100000, 125000 },
	{ "nspss-1", 0xc265000, 4, 100000, 125000 },
	{ "video", 0xc265000, 5, 100000, 125000 },
	{ "ddr", 0xc265000, 6, 115000, 125000 },
	{ "mdmss-0", 0xc265000, 7, 95000, 125000 },
	{ "mdmss-1", 0xc265000, 8, 95000, 125000 },
	{ "mdmss-2", 0xc265000, 9, 95000, 125000 },
	{ "mdmss-3", 0xc265000, 10, 95000, 125000 },
	{ "camera-0", 0xc265000, 11, 100000, 125000 },
};
/* the SM8250 family's (the POCO F4's kona-thermal.dtsi), by hand: the zones "-usr" for the numbers, "-step" for where the vendor slows down */
static const struct sensor_info sensors_sm8250[] = {
	{ "aoss-0", 0xc263000, 0, 115000, 125000 },
	{ "cpu-0-0", 0xc263000, 1, 110000, 125000 },
	{ "cpu-0-1", 0xc263000, 2, 110000, 125000 },
	{ "cpu-0-2", 0xc263000, 3, 110000, 125000 },
	{ "cpu-0-3", 0xc263000, 4, 110000, 125000 },
	{ "cpuss-0", 0xc263000, 5, 115000, 125000 },
	{ "cpuss-1", 0xc263000, 6, 115000, 125000 },
	{ "cpu-1-0", 0xc263000, 7, 110000, 125000 },
	{ "cpu-1-1", 0xc263000, 8, 110000, 125000 },
	{ "cpu-1-2", 0xc263000, 9, 110000, 125000 },
	{ "cpu-1-3", 0xc263000, 10, 110000, 125000 },
	{ "cpu-1-4", 0xc263000, 11, 110000, 125000 },
	{ "cpu-1-5", 0xc263000, 12, 110000, 125000 },
	{ "cpu-1-6", 0xc263000, 13, 110000, 125000 },
	{ "cpu-1-7", 0xc263000, 14, 110000, 125000 },
	{ "gpuss-0", 0xc263000, 15, 95000, 125000 },
	{ "aoss-1", 0xc265000, 0, 115000, 125000 },
	{ "cwlan", 0xc265000, 1, 100000, 125000 },
	{ "video", 0xc265000, 2, 100000, 125000 },
	{ "ddr", 0xc265000, 3, 95000, 125000 },
	{ "q6-hvx", 0xc265000, 4, 100000, 125000 },
	{ "camera", 0xc265000, 5, 100000, 125000 },
	{ "cmpss", 0xc265000, 6, 100000, 125000 },
	{ "npu", 0xc265000, 7, 100000, 125000 },
	{ "gpuss-1", 0xc265000, 8, 95000, 125000 },
};
#define MAX_SENSORS     THERMAL_RISE_MAX_SENSORS

static const struct sensor_info *sensors = sensors_sc7280;
static unsigned nsensors = sizeof(sensors_sc7280) / sizeof(sensors_sc7280[0]);
#define REFERENCE_TM0   0xc263000u
#define REFERENCE_TM1   0xc265000u

static vm_offset_t tm_va[2];
static uint32_t tm_pa[2] = { REFERENCE_TM0, REFERENCE_TM1 };
static int32_t tenths[MAX_SENSORS];                /* the last good reading; INT32_MIN: none yet */
static uint32_t poll_ms = 2000, log_seconds = 60, stop_celsius = 105, slow_celsius = 90;
static uint64_t last_log, reads;
static int strikes, last_step;
static bool stopping, slowed, thermal_control, munch_thermal;
static uint32_t thermal_hold, thermal_rise_stop, thermal_battery_stop;
static struct thermal_rise_guard rise_guard;
static struct thermal_rise_response rise_response;
static uint64_t blind_since, cool_since[THERMAL_DOMAINS], calm_since, critical_since;

static int thermal_max_mc = -273000;
static char thermal_hottest[16] = "";
static char thermal_list[MAX_SENSORS * 16 + 8];
static int thermal_reads_value, thermal_running, thermal_pressure, thermal_throttles;

SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_max_mc, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_max_mc, 0,
    "the hottest valid temperature sensor of the SoC, in millidegrees (-273000: none read)");
SYSCTL_STRING(_kern_hakios, OID_AUTO, thermal_hottest, CTLFLAG_RD | CTLFLAG_LOCKED, thermal_hottest, 0, "the name of that sensor");
SYSCTL_STRING(_kern_hakios, OID_AUTO, thermal_sensors, CTLFLAG_RD | CTLFLAG_LOCKED, thermal_list, 0,
    "every sensor and its temperature in degrees: \"cpu-0-0=41.2 gpuss-0=38.0 ...\"");
SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_reads, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_reads_value, 0, "how many times the sensors were read");

SYSCTL_STRING(_kern_hakios, OID_AUTO, thermal, CTLFLAG_RD | CTLFLAG_LOCKED, thermal_list, 0, "the same, for thermald show");
SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_running, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_running, 0, "1: the sensors are being read");
SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_pressure, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_pressure, 0,
    "iOS's scale: 0 nominal, 1 moderate, 2 heavy, 3 trapping, 4 sleeping");
SYSCTL_INT(_kern_hakios, OID_AUTO, thermal_throttles, CTLFLAG_RD | CTLFLAG_LOCKED, &thermal_throttles, 0,
    "number of reductions to a CPU group's thermal cap");

/* For other drivers (a GPU or modem that wants to back off): the hottest temperature, in millidegrees; -273000: not read. */
int
hakios_thermal_max_mc(void)
{
	return thermal_max_mc;
}

/* The charge pump requires live pressure and stops on the emergency trip. */
static int charge_pressure = -1;
int hakios_thermal_charge_pressure(void);

int
hakios_thermal_charge_pressure(void)
{
	return os_atomic_load(&charge_pressure, relaxed);
}

static thread_call_t call;

static void
text_of(char *out, size_t size, int32_t tenth)
{
	int whole = tenth / 10, frac = tenth % 10;

	snprintf(out, size, "%s%d.%d", (tenth < 0 && whole == 0) ? "-" : "", whole, frac < 0 ? -frac : frac);
}

static int32_t
read_sensor(const struct sensor_info *sensor)
{
	vm_offset_t addr = tm_va[sensor->tm == REFERENCE_TM0 ? 0 : 1] + TM_STATUS(sensor->number);

	for (unsigned attempt = 0; attempt < TSENS_TRIES; attempt++) {
		uint32_t status = *(volatile uint32_t *)addr;
		int32_t value = (int32_t)(status << 20) >> 20;

		if ((status & TM_VALID) && value >= TEMP_MIN_TENTHS && value <= TEMP_MAX_TENTHS) {
			return value;
		}
	}
	return INT32_MIN;
}

/* TSENS0 sensors 5 and 6 measure the shared CPU package. */
static int
cpu_domain(const struct sensor_info *sensor)
{
	if (sensor->tm != REFERENCE_TM0 || sensor->number == 0 || sensor->number > 14) {
		return -1;
	}
	if (sensor->number <= 4) {
		return 0;
	}
	if (sensor->number <= 6) {
		return -1;
	}
	return sensor->number <= 12 ? 1 : 2;
}

static uint64_t
elapsed_ns(uint64_t now, uint64_t since)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(now - since, &ns);
	return ns;
}

static int
munch_thermal_step(const int32_t *sample, int32_t hottest, int battery, uint64_t now, int level,
    bool managed)
{
	int excess[THERMAL_DOMAINS] = { INT32_MIN, INT32_MIN, INT32_MIN };
	int package = INT32_MIN, worst;
	bool cpu_seen = false, limited = false;
	static bool has_reported[MAX_SENSORS], was_missing;
	bool missing = false;

	/* oosexgang/hakios-xnu-kernel 5d5b7e3c: intermittent TSENS loss must not relax EPSS caps. */
	for (unsigned i = 0; i < nsensors; i++) {
		if (sample[i] == INT32_MIN) {
			missing |= has_reported[i];
			continue;
		}
		has_reported[i] = true;
		int domain = cpu_domain(&sensors[i]);
		bool cpu = sensors[i].tm == REFERENCE_TM0 && sensors[i].number >= 1 && sensors[i].number <= 14;
		int over = sample[i] - MIN(sensors[i].slow_mc / 100, cpu ? 950 : 1000);

		cpu_seen |= cpu;
		if (domain >= 0) {
			excess[domain] = MAX(excess[domain], over);
		} else {
			package = MAX(package, over);
		}
	}
	if (missing && !was_missing) {
		say("thermal: a previously readable sensor is missing; holding frequency caps\n");
	}
	was_missing = missing;
	if (cpu_seen) {
		blind_since = 0;
	} else if (blind_since == 0) {
		blind_since = now;
	}
	bool blind = blind_since != 0 && elapsed_ns(now, blind_since) >= 5 * NSEC_PER_SEC;
	bool critical = (!managed && stop_celsius != 0 && hottest >= (int)stop_celsius * 10) ||
	    (managed && hottest >= THERMAL_MANAGED_HARD);
	bool hot_battery = battery >= THERMAL_BATTERY_HOT;
	int stage_domain = rise_response.stage != 0 ? cpu_domain(&sensors[rise_response.zone]) : -1;
	unsigned ceiling = critical || (hot_battery && battery >= THERMAL_BATTERY_DANGER) ? 0 :
	    hot_battery || blind ? 50 : 100;

	worst = package;
	for (unsigned d = 0; d < THERMAL_DOMAINS; d++) {
		int over = MAX(excess[d], package), step = 0;
		bool lowered;
		worst = MAX(worst, over);
		if (!thermal_control) {
			continue;
		}
		if (over >= 0 || ceiling < 100 || !cpu_seen || missing) {
			step = over >= 50 ? -3 : over >= 0 ? -1 : 0;
			cool_since[d] = 0;
		} else if (over < -50) {
			if (cool_since[d] == 0) {
				cool_since[d] = now;
			} else if (elapsed_ns(now, cool_since[d]) >= NSEC_PER_SEC) {
				step = 1;
				cool_since[d] = now;
			}
		} else {
			cool_since[d] = 0;
		}
		unsigned cap = ceiling;

		if (rise_response.stage != 0 && (stage_domain < 0 || (unsigned)stage_domain == d)) {
			cap = MIN(cap, rise_response.stage == 1 ? 66u : 50u);
			cool_since[d] = 0;
		}
		limited |= hakios_cpufreq_thermal(d, step, cap, &lowered);
		if (lowered) {
			thermal_throttles++;
		}
	}

	if (critical) {
		level = 4;
	} else if (battery >= THERMAL_BATTERY_DANGER) {
		level = MAX(level, 3);
	} else if (hot_battery || blind || limited || worst >= 0) {
		level = MAX(level, 2);
	} else if (battery >= THERMAL_BATTERY_WARM || worst >= -100) {
		level = MAX(level, 1);
	}

	if (thermal_hold != 0 && level == 0 && thermal_pressure > 0) {
		bool calm = cpu_seen && worst < -130 && hottest < 770 && battery < THERMAL_BATTERY_WARM - 30;

		if (!calm) {
			calm_since = 0;
		} else if (calm_since == 0) {
			calm_since = now;
		}
		if (calm_since == 0 || elapsed_ns(now, calm_since) < thermal_hold * NSEC_PER_SEC) {
			level = 1;
		}
	} else {
		calm_since = 0;
	}
	return level;
}

static void
look(void)
{
	int32_t hottest = INT32_MIN, sample[MAX_SENSORS];
	unsigned hot = 0, good = 0;
	int step;
	uint64_t now = mach_absolute_time(), seconds;
	char list[sizeof(thermal_list)], one[16];

	list[0] = 0;
	for (unsigned i = 0; i < nsensors; i++) {
		int32_t value = sample[i] = read_sensor(&sensors[i]);

		if (value == INT32_MIN) {
			continue;
		}
		tenths[i] = value;
		good++;
		if (value > hottest) {
			hottest = value;
			hot = i;
		}
		text_of(one, sizeof(one), value);
		if (strlen(list) + strlen(sensors[i].name) + strlen(one) + 3 < sizeof(list)) {
			strlcat(list, sensors[i].name, sizeof(list));
			strlcat(list, "=", sizeof(list));
			strlcat(list, one, sizeof(list));
			strlcat(list, " ", sizeof(list));
		}
	}
	reads++;
	thermal_reads_value = (int)reads;
	int level = hottest >= 1000 ? 3 : hottest >= 900 ? 2 : hottest >= 800 ? 1 : 0;
	int battery = INT32_MIN, rising = -1;
	enum thermal_managed_exit managed_exit = THERMAL_MANAGED_CONTINUE;
	bool battery_valid = munch_thermal && hakios_battery_fresh_temperature(&battery);
	static unsigned implausible_battery_logs;
	static uint64_t battery_over_since_ms;

	/*
	 * A gauge reading of 80 C or more is an open-circuit glitch (125.0 C), not the battery: ignore it. The
	 * battery stop also needs THERMAL_BATTERY_STOP_MS at or above thermal_battery_stop, not one sample.
	 * Based on printlndarling/hakios-thyme 8551993 (hakios.thyme_thermal.c).
	 */
	if (battery_valid && battery >= THERMAL_BATTERY_MAX_VALID) {
		if (implausible_battery_logs < 8) {
			implausible_battery_logs++;
			text_of(one, sizeof(one), battery);
			say("thermal: ignoring implausible battery reading %s C\n", one);
		}
		battery_valid = false;
		battery = INT32_MIN;
	}
	bool battery_hot = false;
	if (battery_valid && thermal_battery_stop != 0 && battery >= (int)thermal_battery_stop * 10) {
		const uint64_t over_now_ms = elapsed_ns(now, 0) / NSEC_PER_MSEC;

		if (battery_over_since_ms == 0) {
			battery_over_since_ms = over_now_ms ? over_now_ms : 1;
		}
		battery_hot = over_now_ms - battery_over_since_ms >= THERMAL_BATTERY_STOP_MS;
	} else {
		battery_over_since_ms = 0;
	}
	const bool managed = thermal_rise_stop == 2 && battery_valid;

	if (thermal_rise_stop != 0) {
		const uint64_t now_ms = elapsed_ns(now, 0) / NSEC_PER_MSEC;
		const int prior_stage = rise_response.stage;

		rising = thermal_rise_step(&rise_guard, sample, nsensors, now_ms);
		if (managed) {
			managed_exit = thermal_rise_response_step(&rise_response, now_ms, rising,
			    good != 0 ? (int)hot : -1, hottest);
		} else {
			rise_response = (struct thermal_rise_response){0};
		}
		if (prior_stage != rise_response.stage) {
			say("thermal-rise: cooling stage=%d zone=%s hottest_deci_C=%d\n",
			    rise_response.stage, rise_response.zone >= 0 && rise_response.stage != 0 ?
			    sensors[rise_response.zone].name : "-", hottest);
		}
	}
	if (munch_thermal) {
		level = munch_thermal_step(sample, hottest, battery, now, level, managed);
	}
	if (good == 0) {
		/* Missing samples do not count toward the emergency trip or lower a published pressure. */
		strikes = 0;
		critical_since = 0;
		thermal_pressure = MAX(thermal_pressure, level);
		os_atomic_store(&charge_pressure, -1, relaxed);
		if (battery_hot) {
			goto check_stop;
		}
		return;
	}
	thermal_pressure = level;
	os_atomic_store(&charge_pressure, level, relaxed);
	strlcpy(thermal_list, list, sizeof(thermal_list));
	strlcpy(thermal_hottest, sensors[hot].name, sizeof(thermal_hottest));
	thermal_max_mc = hottest * 100;

	step = hottest >= 600 ? hottest / 50 : 0;           /* a step each 5 degrees from 60 */

	absolutetime_to_nanoseconds(now - last_log, &seconds);
	seconds /= NSEC_PER_SEC;
	if (step > last_step || last_log == 0 || (log_seconds != 0 && seconds >= log_seconds)) {
		text_of(one, sizeof(one), hottest);
		say("thermal: %u of %u sensors read; hottest %s at %s C; %s\n", good, nsensors, sensors[hot].name, one, thermal_list);
		last_log = now;
	}
	last_step = step;
	if (thermal_control && slow_celsius != 0 && !slowed && hottest >= (int32_t)slow_celsius * 10) {
		slowed = true;
		text_of(one, sizeof(one), hottest);
		say("thermal: %s reads %s C, at or above thermal_slow=%u: the prime core is slowed\n", sensors[hot].name, one, slow_celsius);
		hakios_cpufreq_hot(true);
		hakios_adreno_hot(true);
	} else if (slowed && hottest < ((int32_t)slow_celsius - 10) * 10) {
		slowed = false;
		text_of(one, sizeof(one), hottest);
		say("thermal: %s reads %s C: the prime core goes back up\n", sensors[hot].name, one);
		hakios_cpufreq_hot(false);
		hakios_adreno_hot(false);
	}

check_stop:
	if (stop_celsius != 0 && hottest >= (int32_t)stop_celsius * 10) {
		if (strikes == 0) {
			critical_since = now;
		}
		strikes++;
	} else {
		strikes = 0;
		critical_since = 0;
	}
	const bool rise_exit = managed ? managed_exit == THERMAL_MANAGED_RISE_EXIT : rising >= 0;
	const bool chip_exit = managed ? managed_exit != THERMAL_MANAGED_CONTINUE :
	    strikes >= 3 && (!munch_thermal || elapsed_ns(now, critical_since) >= 2 * NSEC_PER_SEC);

	if (!stopping && (battery_hot || rise_exit || chip_exit)) {
		stopping = true;
		os_atomic_store(&charge_pressure, 4, relaxed);
		if (hakios_munch_charge_cp_thermal_stop != NULL) {
			hakios_munch_charge_cp_thermal_stop();
		}
		if (thermal_control && (thermal_rise_stop != 0 || thermal_battery_stop != 0)) {
			for (unsigned d = 0; d < THERMAL_DOMAINS; d++) {
				bool lowered;
				(void)hakios_cpufreq_thermal(d, 0, 0, &lowered);
			}
			hakios_adreno_hot(true);
		}
		if (battery_hot) {
			text_of(one, sizeof(one), battery);
			say("thermal: battery reads %s C at thermal_battery_stop=%u for %d ms: back to the loader\n",
			    one, thermal_battery_stop, THERMAL_BATTERY_STOP_MS);
		} else if (rise_exit) {
			const struct thermal_rise_observation *trip = &rise_guard.trip;

			say("thermal: %s sustained rise: back to the loader\n", sensors[rising].name);
			say("thermal-rise: zone=%s samples_deci_C=%d,%d,%d windows_ms=%u,%u\n", sensors[rising].name,
			    trip->earlier, trip->previous, sample[rising], trip->earlier_window_ms, trip->latest_window_ms);
		} else if (managed) {
			text_of(one, sizeof(one), hottest);
			say("thermal: %s reads %s C: %s: back to the loader\n", sensors[hot].name, one,
			    managed_exit == THERMAL_MANAGED_HARD_EXIT ? "staged hard ceiling" : "stayed hot under staged cooling");
		} else {
			text_of(one, sizeof(one), hottest);
			say("\n--- thermal: %s reads %s C, at or above thermal_stop=%u during the emergency confirmation window: back to the loader ---\n",
			    sensors[hot].name, one, stop_celsius);
		}
		if (hakios_munch_torch_stop != NULL) {
			hakios_munch_torch_stop();
		}
		if (thermal_rise_stop == 0 && thermal_battery_stop == 0) {
			hakios_var_save_on_return();
		} else if (hakios_munch_panel_power != NULL) {
			(void)hakios_munch_panel_power(true);
		}
		hakios_adreno_stop();
		hakios_wifi_stop();
		hakios_adsp_stop();
		loader_return();
	}
}

static void
tick(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;

	look();
	clock_interval_to_deadline(poll_ms, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(call, deadline);
}

__startup_func
static void
thermal_init(void)
{
	uint32_t mode = 0, cpufreq = 0, value;

	munch_thermal = hakios_soc_is("sm8250");
	if (munch_thermal && PE_parse_boot_argn("cpufreq", &cpufreq, sizeof(cpufreq)) && cpufreq != 0) {
		mode = 1;
	}
	PE_parse_boot_argn("thermal", &mode, sizeof(mode));
	if (mode == 0) {
		return;
	}
	thermal_control = mode != 2;
	if (munch_thermal) {
		sensors = sensors_sm8250;
		nsensors = sizeof(sensors_sm8250) / sizeof(sensors_sm8250[0]);
		poll_ms = 250;
		thermal_hold = 5;
		PE_parse_boot_argn("thermal_hold", &thermal_hold, sizeof(thermal_hold));
		thermal_hold = MIN(thermal_hold, 60);
	} else if (!hakios_soc_is("sc7280")) {
		return;                                 /* (another device's sensors are elsewhere, or there are none) */
	}
	for (unsigned i = 0; i < nsensors; i++) {
		tenths[i] = INT32_MIN;
	}
	if (PE_parse_boot_argn("thermal_poll", &value, sizeof(value)) && value >= 200 && value <= 60000) {
		poll_ms = value;
	}
	if (PE_parse_boot_argn("thermal_log", &value, sizeof(value)) && value <= 86400) {
		log_seconds = value;
	}
	if (PE_parse_boot_argn("thermal_stop", &value, sizeof(value)) && value <= 160) {
		stop_celsius = value;
	}
	if (PE_parse_boot_argn("thermal_slow", &value, sizeof(value)) && value <= 160) {
		slow_celsius = value;
	}
	if (munch_thermal) {
		PE_parse_boot_argn("thermal_rise_stop", &thermal_rise_stop, sizeof(thermal_rise_stop));
		if (PE_parse_boot_argn("thermal_battery_stop", &value, sizeof(value)) && value <= 45) {
			thermal_battery_stop = value;
		}
		if (thermal_rise_stop > 2 || (thermal_rise_stop == 2 && (!thermal_control || cpufreq == 0 ||
		    stop_celsius != THERMAL_MANAGED_STOP_C || thermal_battery_stop == 0 || thermal_battery_stop > 40))) {
			thermal_rise_stop = 1;
			say("thermal: using strict rise protection; staged mode requires active caps and standard limits\n");
		}
		if (thermal_rise_stop != 0 || thermal_battery_stop != 0) {
			say("thermal: supplemental guards battery=%u C rise=%u\n", thermal_battery_stop, thermal_rise_stop);
		}
		if (thermal_rise_stop == 2) {
			say("thermal: staged chip limit: %u C for %u ms, hard limit %u C\n",
			    THERMAL_MANAGED_STOP_C, THERMAL_MANAGED_HOT_MS, THERMAL_MANAGED_HARD / 10);
		}
	}
	for (unsigned b = 0; b < 2; b++) {
		tm_va[b] = ml_io_map(tm_pa[b], TM_SIZE);
		if (tm_va[b] == 0) {
			say("thermal: could not map the sensors' block at %#x; off\n", tm_pa[b]);
			return;
		}
	}
	say("thermal: %u sensors in two blocks (%#x, %#x), every %u ms; stop at %u C%s\n", nsensors, tm_pa[0], tm_pa[1], poll_ms,
	    stop_celsius, stop_celsius ? "" : " (off)");
	thermal_running = 1;
	call = thread_call_allocate(tick, NULL);
	tick(NULL, NULL);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, thermal_init);
