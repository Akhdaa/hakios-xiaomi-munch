/* Based on xiongnemo/hakios-alioth 29f29481, itself after lingchenma/hackios-xnu-kernel-umi 32ca205 (devices/redmi-k40/overlays/xnu/files/bsd/dev/hakios.cpufreq.c). */
/* Based on xiongnemo/hakios-alioth 88691a0 devices/redmi-k40/overlays/xnu/files/bsd/dev/hakios.cpufreq.c. */
/* Ported from xiongnemo/hakios-alioth 86bf981 (devices/redmi-k40/overlays/xnu/files/bsd/dev/hakios.cpufreq.c), APSL 2.0. */
/*
 * Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/xnu/files/bsd/dev/hakios.cpufreq.c), APSL 2.0.
 *
 * Sleep/wake TCS coordination adapted from printlndarling/hakios-thyme a1a0923.
 *
 * ddr_sleep_tcs=1  Arm Munch APPS RSC sleep/wake votes after panel sleep (default 0).
 * screen_power=1  Coordinate the Munch CPU and DDR policies with display power.
 * screen_off_mhz=1000  Maximum CPU frequency while the display is off (subject to the allowed rows).
 * ddr_off=1024  Display-off MC0/SH0 vote after panel sleep. Zero skips the reduction.
 *
 * The clock speed of the processor cores the kernel runs on, on the POCO X5 Pro (redwood).
 * Only with boot-arg cpufreq=1: the addresses are this phone's.
 *
 * The boot loader leaves each group of cores at a modest frequency and expects the operating
 * system to ask for more. On this SoC that is one register write: the hardware ("EPSS") has
 * a table of frequencies per group and switches the clock source and the supply voltage by
 * itself when told which row is wanted. There is no reason for us ever to want less than the
 * top row, for every group that has a core of ours in it (one core, unless boot-arg cpus=N
 * says more).
 *
 * Register layout: Linux drivers/cpufreq/qcom-cpufreq-hw.c ("epss" variant).
 *
 * The POCO F4 (munch, hw=munch) has the same block at the same address (dt qcom,cpufreq-hw-epss,
 * a 4-byte row as here) and the same groups: cores 0-3 Cortex-A55s, 4-6 Cortex-A77s, 7 the prime
 * A77. Its prime core is not raised to its top row (3187 MHz) but to the highest at or under
 * 2800 MHz: boot-arg cpufreq_prime_mhz=N for another limit, 0 for none. It goes back to the highest at
 * or under 2400 MHz (2361.6), what it ran at before, while bsd/dev/hakios_thermal.c finds the phone
 * hot (hakios_cpufreq_hot()). Its memory bandwidth vote is off unless ddr=2 asks for it. There, the rows are not
 * kept at the top: the governor below (cpugov) moves each group between its lowest row and that limit with the load.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/locks.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/board_config.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/hakios.version.h>
#include <vm/vm_kern.h>
SYSCTL_DECL(_kern_hakios);
#if defined(GENERIC_PSCI_SMP)
/* osfmk/arm64/psci_smp.c (its header is not visible to BSD code) */
extern void psci_idle_start(void);
extern size_t psci_idle_text(char *buf, size_t size);


static int
cpuidle_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	const size_t size = 2048;
	char *buf = kalloc_data(size, Z_WAITOK | Z_ZERO);
	size_t length;
	int error;

	if (buf == NULL) {
		return ENOMEM;
	}
	length = psci_idle_text(buf, size);
	error = SYSCTL_OUT(req, buf, length + 1);
	kfree_data(buf, size);
	return error;
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, cpuidle, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, cpuidle_sysctl, "A", "PSCI CPU suspend counters");
#endif

bool hakios_cpufreq_thermal(uint32_t domain, int step, unsigned ceiling_pct, bool *lowered);
void hakios_cpufreq_hot(bool hot);
bool hakios_screen_power(bool on);
void hakios_screen_ddr_off(void);
void hakios_screen_note_ddr_vote(uint32_t vote);
bool hakios_screen_restore_ddr(void);
extern int hakios_munch_rpmh_sleep_wake_locked(bool enable, uint32_t vote) __attribute__((weak));
extern int hakios_munch_rpmh_ddr_vote_locked(uint32_t vote, bool *triggered) __attribute__((weak));

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern void loader_log_putc(char c);
extern void hakios_tl(const char *format, ...) __printflike(1, 2);
extern bool ml_cpu_idle_time(int cpu_id, uint64_t *idle);
extern lck_mtx_t hakios_rsc_lock;      /* RPMh's sequencer, shared with the supplies' and the touch screen's drivers */

/*
 * The loader's log as well: this runs early, and the kernel's own log of a run keeps only its end. With
 * interrupts off -- on the way back to the loader (hakios_ddr_quiesce()) -- the loader's log only: the
 * kernel's console may not be written there, and printf was a panic ("Console I/O from interrupt-disabled
 * context") at the end of every run once the memory vote was taken away on the way back.
 */
static void
tell(const char *format, ...) __printflike(1, 2);

static void
tell(const char *format, ...)
{
	char line[256];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (ml_get_interrupts_enabled()) {
		printf("%s", line);
	}
}

#define EPSS_PHYS               0x18591000UL    /* three groups ("domains") of 0x1000: small cores, big, biggest */
#define EPSS_DOMAIN_SIZE        0x1000UL
#define EPSS_DOMAINS            3
#define EPSS_FREQ_TABLE         0x100           /* a word per row: [31:30] clock source, [7:0] multiple of 19.2 MHz */
#define EPSS_TABLE_ROWS         40
#define EPSS_PERF_STATE         0x320           /* requested row, optionally a word per core */
#define EPSS_DOMAIN_STATE       0x020           /* effective frequency in XO steps */
#define EPSS_DCVS_CTRL          0x0b0           /* bit 0: per-core vote words */
#define XO_KHZ                  19200
#define ALTERNATE_KHZ           300000          /* source 0: a fixed 300 MHz */

/* How fast a simple loop runs, in thousands of iterations per millisecond. */
static uint32_t
loop_speed(void)
{
	volatile uint64_t sink = 0;
	uint64_t start = mach_absolute_time(), nanos;

	for (uint32_t i = 0; i < 2000000; i++) {
		sink += i;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - start, &nanos);
	return nanos ? (uint32_t)(2000000ULL * 1000 / nanos) : 0;
}

/* The group of the core with that number in its MPIDR (the device tree's "reg": the number is the second field). */
static uint32_t
domain_of(uint32_t phys_id)
{
	uint32_t core = (phys_id >> 8) & 0xff;

	return core < 4 ? 0 : core < 7 ? 1 : 2;
}

/* The most a group is raised to, in kHz; 0: its top row. */
static uint32_t domain_cap_khz[EPSS_DOMAINS];
#define PRIME_HOT_KHZ           2400000         /* the most the prime core runs at while the phone is hot */
#define PRIME_DOMAIN            2
static uint32_t prime_hot_row;
static bool prime_hot;

#define GOV_EVERY_MS            10
#define GOV_DECAY_256           206             /* 256 x 0.5^(10/32) */
#define GOV_HEADROOM            125
#define GOV_NOTE_SECONDS        30

/* gov_idle=N stretches the next look when every active group is at its lowest
 * row, no downshift is pending, and each busiest core used less than 30%. */
#define GOV_IDLE_MIN            40
#define GOV_IDLE_MAX            1000
#define GOV_IDLE_PCT            30

/* Explicit cpugov=1 uses the burst and input policy from xiongnemo/hakios-alioth. */
#define GOV_ALIOTH_MS           20
#define GOV_ALIOTH_FULL         90
#define GOV_ALIOTH_DOWN         80
#define GOV_ALIOTH_TOUCH        500
#define GOV_ALIOTH_NOTE_SECONDS 60

static bool gov_on, gov_input_policy;
static vm_offset_t gov_base[EPSS_DOMAINS];
static uint32_t gov_khz[EPSS_DOMAINS][EPSS_TABLE_ROWS], gov_top_khz[EPSS_DOMAINS];
static uint32_t gov_top[EPSS_DOMAINS], gov_bottom[EPSS_DOMAINS], gov_now[EPSS_DOMAINS], gov_want[EPSS_DOMAINS];
static uint32_t gov_thermal_cap[EPSS_DOMAINS], gov_vote_words[EPSS_DOMAINS];
static bool gov_allowed[EPSS_DOMAINS][EPSS_TABLE_ROWS];
static const uint32_t gov_screen_off_khz[EPSS_DOMAINS] = { 1171200, 1382400, 1401600 };
static const uint32_t epss_group_cores[EPSS_DOMAINS] = { 4, 3, 1 };
static bool gov_screen_off;
static bool screen_policy_active, screen_policy_off;
static uint32_t screen_off_khz;
static LCK_GRP_DECLARE(cpufreq_lock_grp, "hakios.cpufreq");
static LCK_SPIN_DECLARE(cpufreq_lock, &cpufreq_lock_grp);

/* munch's dt cpufreq-hw node: qcom,cpufreq-table-0..2 (kHz), the frequencies E404 lets each group run at */
static const uint32_t munch_table0[] = { 883200, 979200, 1075200, 1171200, 1248000, 1344000, 1420800, 1516800, 1612800,
	                                  1708800, 1804800 };
static const uint32_t munch_table1[] = { 825600, 940800, 1056000, 1171200, 1286400, 1382400, 1478400, 1574400, 1670400,
	                                  1766400, 1862400, 1958400, 2054400, 2150400, 2246400, 2342400, 2419200 };
static const uint32_t munch_table2[] = { 844800, 960000, 1075200, 1190400, 1305600, 1401600, 1516800, 1632000, 1747200,
	                                  1862400, 1977600, 2073600, 2169600, 2265600, 2361600, 2457600, 2553600, 2649600,
	                                  2745600, 2841600, 3187200 };

static bool
gov_in_table(uint32_t domain, uint32_t khz)
{
	const uint32_t *t = domain == 0 ? munch_table0 : domain == 1 ? munch_table1 : munch_table2;
	unsigned n = domain == 0 ? sizeof(munch_table0) / 4 : domain == 1 ? sizeof(munch_table1) / 4 : sizeof(munch_table2) / 4;

	if (!hakios_soc_is("sm8250")) {
		return true;
	}
	for (unsigned i = 0; i < n; i++) {
		if (t[i] == khz) {
			return true;
		}
	}
	return false;
}

/*
 * EPSS shares the register layout with alioth. Per-core DCVS votes are applied to every word
 * because the hardware takes their maximum. Keep Munch's device-tree rows and safety caps.
 */
static void
epss_write(uint32_t domain, uint32_t row)
{
	for (uint32_t core = 0; core < gov_vote_words[domain]; core++) {
		*(volatile uint32_t *)(gov_base[domain] + EPSS_PERF_STATE + 4 * core) = row;
	}
}

static uint32_t
epss_now_khz(vm_offset_t base)
{
	return XO_KHZ * (*(volatile uint32_t *)(base + EPSS_DOMAIN_STATE) & 0xff);
}

/* Highest permitted row at or under a frequency ceiling. */
static uint32_t
gov_ceiling_row(uint32_t domain, uint32_t row, uint32_t ceiling_khz)
{
	while (row > gov_bottom[domain] && (!gov_allowed[domain][row] || gov_khz[domain][row] > ceiling_khz)) {
		row--;
	}
	return row;
}

/*
 * (2026-12-06, W8) The system's sleep (syssleep=1, osfmk/arm64/psci_smp.c psci_sleep_clock_hook): the boot processor's
 * group at its lowest row for as long as it sleeps, and its votes back as they were on waking -- an A77 waiting in WFI at
 * a high row and voltage leaks much of what the sleep saves (upstream common 8637bd1a left it out). Called with
 * interrupts off and every other core switched off, so nothing else writes the group's votes meanwhile: the words are
 * saved and written back as they were, with no lock (apply_row_locked()'s mutex may not be taken there; the thermal
 * cap and the screen's rows are therefore untouched -- what was voted comes back). sleep_clock=0: not set.
 */
extern void (*psci_sleep_clock_hook)(bool asleep);
static uint32_t sleep_saved[4];
static uint32_t sleep_saved_domain = EPSS_DOMAINS;

static void
sleep_clock(bool asleep)
{
	uint32_t domain = domain_of((uint32_t)__builtin_arm_rsr64("MPIDR_EL1"));
	uint32_t words;

	if (domain >= EPSS_DOMAINS || gov_base[domain] == 0) {
		return;
	}
	words = gov_vote_words[domain];
	if (asleep) {
		for (uint32_t i = 0; i < words && i < 4; i++) {
			sleep_saved[i] = *(volatile uint32_t *)(gov_base[domain] + EPSS_PERF_STATE + 4 * i);
		}
		sleep_saved_domain = domain;
		epss_write(domain, gov_bottom[domain]);
	} else if (sleep_saved_domain == domain) {
		for (uint32_t i = 0; i < words && i < 4; i++) {
			*(volatile uint32_t *)(gov_base[domain] + EPSS_PERF_STATE + 4 * i) = sleep_saved[i];
		}
		sleep_saved_domain = EPSS_DOMAINS;
	}
	__builtin_arm_dsb(15);
}

/* Lowest permitted row that can meet a load estimate. */
static uint32_t
gov_target_row(uint32_t domain, uint64_t need_khz)
{
	for (uint32_t row = gov_bottom[domain]; row < gov_top[domain]; row++) {
		if (gov_allowed[domain][row] && gov_khz[domain][row] >= need_khz) {
			return row;
		}
	}
	return gov_top[domain];
}

static void
raise_domain(uint32_t domain, uint32_t cores)
{
	uint32_t was, raw_top = 0, highest = 0, hwtop = 0, first = EPSS_TABLE_ROWS, last = 0;
	vm_offset_t base = ml_io_map(EPSS_PHYS + domain * EPSS_DOMAIN_SIZE, EPSS_DOMAIN_SIZE);

	if (base == 0) {
		tell("cpufreq: group %u could not be mapped\n", domain);
		return;
	}
	for (uint32_t row = 0; row < EPSS_TABLE_ROWS; row++) {
		uint32_t entry = *(volatile uint32_t *)(base + EPSS_FREQ_TABLE + 4 * row);
		uint32_t khz = (entry >> 30) ? XO_KHZ * (entry & 0xff) : ALTERNATE_KHZ;

		if (row > 0 && khz <= raw_top) {
			break;
		}
		raw_top = khz;
		gov_khz[domain][row] = khz;
		if ((domain_cap_khz[domain] != 0 && khz > domain_cap_khz[domain]) || !gov_in_table(domain, khz)) {
			continue;
		}
		gov_allowed[domain][row] = true;
		first = MIN(first, row);
		last = row;
	}
	if (first == EPSS_TABLE_ROWS) {
		tell("cpufreq: group %u has no usable table rows below its cap\n", domain);
		return;
	}
	highest = gov_khz[domain][last];
	gov_bottom[domain] = first;
	gov_top_khz[domain] = raw_top;
	gov_vote_words[domain] = hakios_soc_is("sm8250") &&
	    (*(volatile uint32_t *)(base + EPSS_DCVS_CTRL) & 1) ? epss_group_cores[domain] : 1;
	was = *(volatile uint32_t *)(base + EPSS_PERF_STATE);

	lck_spin_lock(&cpufreq_lock);
	gov_base[domain] = base;
	gov_top[domain] = gov_thermal_cap[domain] = gov_now[domain] = gov_want[domain] = last;
	epss_write(domain, last);
	if (domain == PRIME_DOMAIN) {
		prime_hot_row = gov_ceiling_row(domain, last, PRIME_HOT_KHZ);
		if (prime_hot) {
			epss_write(domain, prime_hot_row);
			gov_now[domain] = prime_hot_row;
		}
	}
	lck_spin_unlock(&cpufreq_lock);

	delay_for_interval(20, NSEC_PER_MSEC);
	uint32_t hardware = epss_now_khz(base);
	tell("cpufreq: group %u (%u of our cores): row %u -> %u, %u MHz (%u MHz reported), %u vote words\n",
	    domain, cores, was, last, highest / 1000, hardware / 1000, gov_vote_words[domain]);
	if (hakios_soc_is("sm8250") &&
	    PE_parse_boot_argn("cpufreq_hwtop", &hwtop, sizeof(hwtop)) && hwtop != 0 && hardware != 0 && hardware < highest) {
		uint32_t top = gov_ceiling_row(domain, last, hardware);

		lck_spin_lock(&cpufreq_lock);
		/* Preserve any thermal reduction already applied while reading the hardware. */
		gov_top[domain] = gov_want[domain] = top;
		gov_thermal_cap[domain] = MIN(gov_thermal_cap[domain], top);
		if (gov_now[domain] > top) {
			epss_write(domain, top);
			gov_now[domain] = top;
		}
		lck_spin_unlock(&cpufreq_lock);
		tell("cpufreq: group %u limited to row %u (%u MHz) by cpufreq_hwtop\n",
		    domain, top, gov_khz[domain][top] / 1000);
	}
}

static uint32_t
gov_apply_locked(uint32_t domain)
{
	uint32_t cap = gov_thermal_cap[domain];

	if (domain == PRIME_DOMAIN && prime_hot) {
		cap = MIN(cap, prime_hot_row);
	}
	if (screen_policy_off) {
		cap = gov_ceiling_row(domain, cap, screen_off_khz);
	} else if (!screen_policy_active && gov_on && gov_screen_off) {
		cap = gov_ceiling_row(domain, cap, gov_screen_off_khz[domain]);
	}
	uint32_t run = MIN(gov_want[domain], cap);
	if (run != gov_now[domain]) {
		epss_write(domain, run);
		gov_now[domain] = run;
	}
	return run;
}

/* Step through allowed rows and keep the stricter of the current and requested thermal ceilings. */
bool
hakios_cpufreq_thermal(uint32_t domain, int step, unsigned ceiling_pct, bool *lowered)
{
	*lowered = false;
	lck_spin_lock(&cpufreq_lock);
	if (gov_base[domain] == 0) {
		lck_spin_unlock(&cpufreq_lock);
		return false;
	}
	uint32_t before = gov_thermal_cap[domain], row = before;

	while (step < 0 && row > gov_bottom[domain]) {
		row = gov_ceiling_row(domain, row - 1, UINT32_MAX);
		step++;
	}
	if (step > 0 && row < gov_top[domain]) {
		row = gov_target_row(domain, gov_khz[domain][row] + 1);
	}
	uint32_t ceiling = gov_khz[domain][gov_top[domain]] * ceiling_pct / 100;

	row = gov_ceiling_row(domain, row, ceiling);
	bool limited = row < gov_top[domain];

	*lowered = row < before;
	gov_thermal_cap[domain] = row;
	gov_apply_locked(domain);
	lck_spin_unlock(&cpufreq_lock);
	return limited;
}

static _Atomic uint32_t ddr_on_demand;
static void ddr_cpu_look(const uint32_t busy_pct[EPSS_DOMAINS], bool touched);
static void ddr_report(void);

static void
gov_thread(void *arg __unused, wait_result_t wr __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	static const char *const names[EPSS_DOMAINS] = { "small", "big", "prime" };
	uint64_t idle_before[MAX_CPUS] = { 0 }, then, last_note, note_every, touch_window, down_window;
	uint64_t khz_time[EPSS_DOMAINS] = { 0 }, top_time[EPSS_DOMAINS] = { 0 }, bottom_time[EPSS_DOMAINS] = { 0 };
	uint64_t down_since[EPSS_DOMAINS] = { 0 }, window_time = 0;
	uint32_t changes = 0, util[EPSS_DOMAINS] = { 0 }, lower_max[EPSS_DOMAINS] = { 0 };
	unsigned period = gov_input_policy ? GOV_ALIOTH_MS : GOV_EVERY_MS;
	unsigned report_seconds = gov_input_policy ? GOV_ALIOTH_NOTE_SECONDS : GOV_NOTE_SECONDS;
	uint32_t gov_idle = 0, looks = 0, naps = 0, nap_touches = 0;
	uint64_t last_input = hakios_input_activity(), touch_lag_max = 0, last_ddr_note, ddr_note_every;
	bool nap_next = false;
	/*
	 * (gov_why, 2026-12-06: why gov_idle never naps -- the 12-05 power test: 2874 looks a minute, not one after a nap.
	 * A diagnostic, on whenever gov_idle is; gov_why=0 off. Each minute: of the looks that could have napped (no touch),
	 * how many each group refused and why -- its row not the bottom, a step down pending, its busiest core at
	 * GOV_IDLE_PCT or more -- the spread of that busiest core's share, and each core's busy share of the minute.)
	 */
	uint32_t idle_pct = GOV_IDLE_PCT, gov_why = 1, refused = 0, why_row[EPSS_DOMAINS] = { 0 }, why_lower[EPSS_DOMAINS] = { 0 };
	uint32_t why_busy[EPSS_DOMAINS] = { 0 }, busy_hist[EPSS_DOMAINS][5] = { 0 };
	uint64_t busy_sum[MAX_CPUS] = { 0 };

	if (PE_parse_boot_argn("gov_idle", &gov_idle, sizeof(gov_idle)) && gov_idle != 0 &&
	    (gov_idle < GOV_IDLE_MIN || gov_idle > GOV_IDLE_MAX)) {
		tell("cpugov: gov_idle=%u is outside %u..%u ms, using the ordinary sample interval\n",
		    gov_idle, GOV_IDLE_MIN, GOV_IDLE_MAX);
		gov_idle = 0;
	}
	if (gov_idle != 0) {
		tell("cpugov: gov_idle: at the lowest rows under %u%% busy and outside the %u ms input window, "
		    "waiting up to %u ms instead of %u ms, interrupted by hardware input\n",
		    GOV_IDLE_PCT, GOV_ALIOTH_TOUCH, gov_idle, period);
	}

	nanoseconds_to_absolutetime((uint64_t)report_seconds * NSEC_PER_SEC, &note_every);
	nanoseconds_to_absolutetime(GOV_ALIOTH_TOUCH * NSEC_PER_MSEC, &touch_window);
	nanoseconds_to_absolutetime(GOV_ALIOTH_DOWN * NSEC_PER_MSEC, &down_window);
	PE_parse_boot_argn("gov_why", &gov_why, sizeof(gov_why));
	PE_parse_boot_argn("gov_idle_pct", &idle_pct, sizeof(idle_pct));
	if (idle_pct < 10 || idle_pct > 90) {
		idle_pct = GOV_IDLE_PCT;
	}
	for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
		(void)ml_cpu_idle_time((int)i, &idle_before[i]);
	}
	nanoseconds_to_absolutetime(60ull * NSEC_PER_SEC, &ddr_note_every);
	then = last_note = last_ddr_note = mach_absolute_time();
	tell("cpugov: sampling every %u ms, input boost %s\n", period, gov_input_policy ? "enabled" : "off");
	for (;;) {
		uint32_t busy_pct[EPSS_DOMAINS] = { 0 };
		uint64_t now, span, input_at;
		bool boost, woke_by_touch = false;

		if (nap_next) {
			uint64_t deadline;
			wait_result_t waited;

			clock_interval_to_deadline(gov_idle, NSEC_PER_MSEC, &deadline);
			(void)assert_wait_deadline((event_t)&hakios_gov_napping, THREAD_UNINT, deadline);
			__atomic_store_n(&hakios_gov_napping, true, __ATOMIC_RELAXED);
			__atomic_thread_fence(__ATOMIC_SEQ_CST);
			if (hakios_input_activity() != last_input) {
				clear_wait(current_thread(), THREAD_AWAKENED);
				waited = THREAD_AWAKENED;
			} else {
				waited = thread_block(THREAD_CONTINUE_NULL);
			}
			__atomic_store_n(&hakios_gov_napping, false, __ATOMIC_RELAXED);
			naps++;
			woke_by_touch = waited == THREAD_AWAKENED;
		} else {
			delay_for_interval(period, NSEC_PER_MSEC);
		}
		looks++;
		now = mach_absolute_time();
		span = now - then;
		if (span == 0) {
			continue;
		}
		for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
			uint64_t idle, busy;
			uint32_t d = domain_of(topology->cpus[i].phys_id);

			if (!ml_cpu_idle_time((int)i, &idle)) {
				continue;
			}
			busy = span > idle - idle_before[i] ? span - (idle - idle_before[i]) : 0;
			idle_before[i] = idle;
			busy_sum[i] += busy;
			/* Keep Munch's 1/1024 load precision for the legacy policy. */
			busy_pct[d] = MAX(busy_pct[d], (uint32_t)(1024 * busy / span));
		}
		input_at = gov_input_policy ? hakios_input_last_activity() : 0;
		boost = input_at != 0 && now >= input_at && now - input_at < touch_window;
		if (gov_idle != 0) {
			input_at = hakios_input_activity();
			if (woke_by_touch && input_at != last_input) {
				nap_touches++;
				touch_lag_max = MAX(touch_lag_max, now > input_at ? now - input_at : 0);
			}
			last_input = input_at;
			nap_next = input_at == 0 || (now >= input_at && now - input_at >= touch_window);
		}
		lck_spin_lock(&cpufreq_lock);
		for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
			if (gov_base[d] == 0) {
				continue;
			}
			uint32_t running = gov_now[d], want;
			uint64_t need;

			khz_time[d] += (uint64_t)gov_khz[d][running] * span;
			top_time[d] += running == gov_top[d] ? span : 0;
			bottom_time[d] += running == gov_bottom[d] ? span : 0;
			if (gov_input_policy) {
				if (busy_pct[d] * 100 >= GOV_ALIOTH_FULL * 1024 || (boost && d != 0)) {
					want = gov_top[d];
				} else {
					need = (uint64_t)gov_khz[d][running] * busy_pct[d] * GOV_HEADROOM / 100 / 1024;
					want = gov_target_row(d, need);
				}
				if (want < gov_want[d]) {
					if (down_since[d] == 0) {
						down_since[d] = then;
						lower_max[d] = want;
					}
					lower_max[d] = MAX(lower_max[d], want);
					if (now - down_since[d] < down_window) {
						continue;
					}
					want = lower_max[d];
				}
				down_since[d] = 0;
			} else {
				uint32_t seen = busy_pct[d] * gov_khz[d][running] / gov_top_khz[d];

				util[d] = (util[d] * GOV_DECAY_256 + seen * (256 - GOV_DECAY_256)) / 256;
				util[d] = MAX(util[d], seen);
				need = (uint64_t)gov_top_khz[d] * util[d] * GOV_HEADROOM / 100 / 1024;
				want = gov_target_row(d, need);
			}
			gov_want[d] = want;
			gov_apply_locked(d);
			changes += gov_now[d] != running;
		}
		bool can_nap = nap_next;
		for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
			if (gov_base[d] == 0) {
				continue;
			}
			uint32_t pct = busy_pct[d] * 100 / 1024;
			bool row_high = gov_now[d] != gov_bottom[d] || gov_want[d] != gov_bottom[d];
			bool lowering = down_since[d] != 0;
			bool busy = pct >= idle_pct;

			nap_next &= !(row_high || lowering || busy);
			if (gov_idle != 0 && gov_why != 0) {
				busy_hist[d][pct < 10 ? 0 : pct < 30 ? 1 : pct < 60 ? 2 : pct < 80 ? 3 : 4]++;
				if (can_nap) {
					why_row[d] += row_high;
					why_lower[d] += lowering;
					why_busy[d] += busy;
				}
			}
		}
		refused += can_nap && !nap_next;
		lck_spin_unlock(&cpufreq_lock);

		if (ddr_on_demand) {
			uint32_t pct[EPSS_DOMAINS];
			uint64_t touch = hakios_input_activity();

			for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
				pct[d] = busy_pct[d] * 100 / 1024;
			}
			ddr_cpu_look(pct, touch != 0 && now >= touch && now - touch < touch_window);
		}
		then = now;
		window_time += span;
		if (now - last_note >= note_every) {
			char line[280];
			size_t at = snprintf(line, sizeof(line), "cpugov: over %u s:", report_seconds);

			for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
				if (gov_base[d] != 0 && at < sizeof(line) - 86) {
					at += snprintf(line + at, sizeof(line) - at, " %s %llu MHz avg, %llu%% top, %llu%% bottom, %u MHz now;",
					    names[d], khz_time[d] / window_time / 1000, 100 * top_time[d] / window_time,
					    100 * bottom_time[d] / window_time, epss_now_khz(gov_base[d]) / 1000);
				}
			}
			tell("%s %u changes\n", line, changes);
			if (gov_idle != 0) {
				uint64_t lag_ns;

				absolutetime_to_nanoseconds(touch_lag_max, &lag_ns);
				tell("cpugov: gov_idle: %u looks in %u s, %u idle waits of up to %u ms, %u ended by input "
				    "(longest wake latency %llu us)\n", looks, report_seconds, naps, gov_idle, nap_touches, lag_ns / 1000);
			}
			if (gov_idle != 0 && gov_why != 0) {
				char why[480];
				int w = snprintf(why, sizeof(why), "cpugov: gov_why: the last %u s: %u looks refused a nap:", report_seconds,
				    refused);

				for (uint32_t d = 0; d < EPSS_DOMAINS && w < (int)sizeof(why) - 120; d++) {
					if (gov_base[d] == 0) {
						continue;
					}
					w += snprintf(why + w, sizeof(why) - w, " %s: row %u, step down %u, busy>=%u %u (busiest core "
					    "<10/<30/<60/<80/more %%: %u/%u/%u/%u/%u);", d == 0 ? "small" : d == 1 ? "big" : "biggest", why_row[d],
					    why_lower[d], idle_pct, why_busy[d], busy_hist[d][0], busy_hist[d][1], busy_hist[d][2],
					    busy_hist[d][3], busy_hist[d][4]);
				}
				tell("%s\n", why);
				w = snprintf(why, sizeof(why), "cpugov: gov_why: each core's busy share of the last %u s:", report_seconds);
				for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS && w < (int)sizeof(why) - 40; i++) {
					uint64_t permille = 1000 * busy_sum[i] / window_time;

					w += snprintf(why + w, sizeof(why) - w, " cpu%u %llu.%llu%%", i, permille / 10, permille % 10);
				}
				tell("%s\n", why);
			}
			if (ddr_on_demand && now - last_ddr_note >= ddr_note_every) {
				ddr_report();
				last_ddr_note = now;
			}
			refused = 0;
			bzero(why_row, sizeof(why_row));
			bzero(why_lower, sizeof(why_lower));
			bzero(why_busy, sizeof(why_busy));
			bzero(busy_hist, sizeof(busy_hist));
			bzero(busy_sum, sizeof(busy_sum));
			looks = naps = nap_touches = 0;
			touch_lag_max = 0;
			bzero(khz_time, sizeof(khz_time));
			bzero(top_time, sizeof(top_time));
			bzero(bottom_time, sizeof(bottom_time));
			window_time = 0;
			changes = 0;
			last_note = now;
		}
	}
}

/* From the panel's driver (devices/munch/drivers/display/munch_dsi.c): the screen is blanked, or back. */
void
hakios_cpufreq_screen(bool off)
{
	lck_spin_lock(&cpufreq_lock);
	gov_screen_off = off;
	for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
		if (gov_base[d] != 0) {
			gov_apply_locked(d);
		}
	}
	lck_spin_unlock(&cpufreq_lock);
}

/* Keep the existing emergency prime ceiling alongside the per-group governor caps. */
void
hakios_cpufreq_hot(bool hot)
{
	lck_spin_lock(&cpufreq_lock);
	prime_hot = hot;
	if (gov_base[PRIME_DOMAIN] != 0) {
		gov_apply_locked(PRIME_DOMAIN);
	}
	lck_spin_unlock(&cpufreq_lock);
}

/*
 * Boot-arg membench=1: how fast this processor reads, writes and copies memory, in MB a second
 * (32 MB at a time, far more than any cache): what the memory's clock allows a processor, which
 * nobody here asks to be raised.
 */
static void
memory_bench(void)
{
	const vm_size_t size = 32u << 20;
	vm_offset_t a = 0, b = 0;
	uint64_t began, ns[3] = { 0, 0, 0 };
	volatile uint64_t sum = 0;

	if (kmem_alloc(kernel_map, &a, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &b, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS) {
		printf("membench: no memory\n");
		return;
	}
	memset((void *)a, 1, size);
	memset((void *)b, 2, size);
	for (int round = 0; round < 4; round++) {
		uint64_t t;

		began = mach_absolute_time();
		memset((void *)a, round, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[0] += t;
		began = mach_absolute_time();
		for (const uint64_t *p = (const uint64_t *)b, *end = (const uint64_t *)(b + size); p < end; p += 8) {
			sum += p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6] + p[7];
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[1] += t;
		began = mach_absolute_time();
		memcpy((void *)b, (const void *)a, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		ns[2] += t;
	}
	tell("membench: on core %llu: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n",
	    (__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff, 4ull * (size >> 20) * 1000000000ull / ns[0],
	    4ull * (size >> 20) * 1000000000ull / ns[1], 4ull * (size >> 20) * 1000000000ull / ns[2]);
	kmem_free(kernel_map, a, size);
	kmem_free(kernel_map, b, size);
}

/*
 * Boot-arg membench=2: the same on every core of ours at once (a thread each, started together, 16 MB
 * at a time), 2 s after this starts, so that all the cores are up: the sum of what they get is what
 * the memory gives at the clock it has been left at.
 */
#define BENCH_THREADS   8
static struct {
	volatile uint32_t ready, go, done;
	uint64_t ns[BENCH_THREADS][3];
	uint32_t core[BENCH_THREADS];
} bench;

static void
bench_thread(void *arg, wait_result_t wr __unused)
{
	const vm_size_t size = 16u << 20;
	uintptr_t index = (uintptr_t)arg;
	vm_offset_t a = 0, b = 0;
	volatile uint64_t sum = 0;

	if (kmem_alloc(kernel_map, &a, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &b, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS) {
		os_atomic_inc(&bench.ready, relaxed);
		os_atomic_inc(&bench.done, relaxed);
		return;
	}
	memset((void *)a, 1, size);
	memset((void *)b, 2, size);
	os_atomic_inc(&bench.ready, relaxed);
	while (!os_atomic_load(&bench.go, acquire)) {
	}
	bench.core[index] = (uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff;
	for (int round = 0; round < 4; round++) {
		uint64_t began, t;

		began = mach_absolute_time();
		memset((void *)a, round, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][0] += t;
		began = mach_absolute_time();
		for (const uint64_t *p = (const uint64_t *)b, *end = (const uint64_t *)(b + size); p < end; p += 8) {
			sum += p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6] + p[7];
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][1] += t;
		began = mach_absolute_time();
		memcpy((void *)b, (const void *)a, size);
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
		bench.ns[index][2] += t;
	}
	os_atomic_inc(&bench.done, release);
	kmem_free(kernel_map, a, size);
	kmem_free(kernel_map, b, size);
}

static void
bench_all(void *arg __unused, wait_result_t wr __unused)
{
	const uint32_t threads = MIN(ml_get_topology_info()->num_cpus, BENCH_THREADS);
	const uint64_t mb = 4 * 16;                     /* per thread and test */
	uint64_t total[3] = { 0, 0, 0 };

	delay_for_interval(2000, NSEC_PER_MSEC);
	for (uintptr_t i = 0; i < threads; i++) {
		thread_t thread;

		if (kernel_thread_start(bench_thread, (void *)i, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else {
			os_atomic_inc(&bench.ready, relaxed);
			os_atomic_inc(&bench.done, relaxed);
		}
	}
	while (os_atomic_load(&bench.ready, relaxed) < threads) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	os_atomic_store(&bench.go, 1, release);
	while (os_atomic_load(&bench.done, acquire) < threads) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	for (uint32_t i = 0; i < threads; i++) {
		tell("membench: all at once: core %u: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n", bench.core[i],
		    bench.ns[i][0] ? mb * 1000000000ull / bench.ns[i][0] : 0, bench.ns[i][1] ? mb * 1000000000ull / bench.ns[i][1] : 0,
		    bench.ns[i][2] ? mb * 1000000000ull / bench.ns[i][2] : 0);
		for (int k = 0; k < 3; k++) {
			total[k] += bench.ns[i][k] ? mb * 1000000000ull / bench.ns[i][k] : 0;
		}
	}
	tell("membench: all %u at once, together: writing %llu MB/s, reading %llu MB/s, copying %llu MB/s\n", threads, total[0],
	    total[1], total[2]);
}

/*
 * Boot-arg cpuload=MS: every MS milliseconds, how busy each of our cores was meanwhile, in
 * percent, to the loader's log (tools/frames.py shows it per gesture):
 *   tl: u at US 7:NN 6:NN ... 1:NN      the core's number (as in its MPIDR), then its share
 * of the time it was not idle (interrupts included).
 */
static uint32_t load_every_ms;

static void
load_thread(void *arg __unused, wait_result_t wr __unused)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint64_t idle_before[MAX_CPUS] = { 0 }, then = mach_absolute_time();

	for (;;) {
		char line[192];
		int at;
		uint64_t now, us;

		delay_for_interval(load_every_ms, NSEC_PER_MSEC);
		now = mach_absolute_time();
		absolutetime_to_nanoseconds(now, &us);
		at = snprintf(line, sizeof(line), "tl: u at %llu", us / 1000);
		for (unsigned int i = 0; i < topology->num_cpus && i < MAX_CPUS; i++) {
			uint64_t idle = 0, busy;

			if (!ml_cpu_idle_time((int)i, &idle)) {
				continue;
			}
			busy = (now - then) > (idle - idle_before[i]) ? (now - then) - (idle - idle_before[i]) : 0;
			idle_before[i] = idle;
			if (at < (int)sizeof(line) - 12) {
				at += snprintf(line + at, sizeof(line) - at, " %u:%llu", (topology->cpus[i].phys_id >> 8) & 0xff,
				    100 * busy / (now - then));
			}
		}
		then = now;
		hakios_tl("%s\n", line);
	}
}

static void
load_start(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("cpuload", &load_every_ms, sizeof(load_every_ms)) || load_every_ms == 0) {
		return;
	}
	if (kernel_thread_start(load_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/*
 * Boot-arg ddr=1: the memory's bus clock managers ("BCM") in the command database the boot loader
 * left, with what is needed to vote for bandwidth on them -- only read. (membench=2 says the cores
 * together get no more from memory than one alone: 12 GB/s; nobody here votes for more.)
 */
#define CMD_DB_PHYS             0x80860000UL
#define CMD_DB_SIZE             0x20000UL
#define CMD_DB_BCM              5               /* the kind of resource in a slave's id: bus clock managers */

struct cmd_db_slave {
	uint16_t id, header_offset, data_offset, count, version, reserved[3];
};
struct cmd_db_header {
	uint32_t version;
	uint8_t magic[4];
	struct cmd_db_slave slave[8];
	uint32_t checksum, reserved;
	uint8_t data[];
};
struct cmd_db_entry {
	char id[8];
	uint32_t priority[2];
	uint32_t address;
	uint16_t length, offset;
};
struct cmd_db_bcm {                             /* a BCM's auxiliary data (Linux: struct bcm_db) */
	uint32_t unit;
	uint16_t width;
	uint8_t vcd, reserved;
};

/* (the same condition as the cores' clocks: the addresses are this phone's) */
static bool
cpufreq_wanted(void)
{
	uint32_t on = 0;

	return PE_parse_boot_argn("cpufreq", &on, sizeof(on)) && on != 0;
}

static void
ddr_look(void)
{
	/* (memory, not registers: mapped so that reads of any size and alignment are allowed) */
	const struct cmd_db_header *db = (const struct cmd_db_header *)ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);

	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		tell("ddr: no command database\n");
		return;
	}
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id != CMD_DB_BCM || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			struct cmd_db_bcm aux = { 0 };
			char name[9] = { 0 };

			memcpy(name, entry[i].id, 8);
			/* (the data starts after the header, so the header counts: this keeps the read inside the mapped database) */
			if (entry[i].length >= sizeof(aux) &&
			    sizeof(*db) + slave->data_offset + entry[i].offset + sizeof(aux) <= CMD_DB_SIZE) {
				memcpy(&aux, db->data + slave->data_offset + entry[i].offset, sizeof(aux));
			}
			tell("ddr: BCM %-8s at %#x: unit %u, width %u, vcd %u (aux %u bytes)\n", name, entry[i].address, aux.unit,
			    aux.width, aux.vcd, entry[i].length);
		}
	}
}

/*
 * ... and what the boot loader's firmware left in the application processor's RPMh command slots
 * ("DRV 2"; Linux: rpmh-rsc.c): 2 active, 3 sleep, 3 wake slot sets and a control one, of 16 commands
 * each (sc7280's qcom,tcs-config): every command with an address, and which of them go to the BCMs
 * above -- the bandwidth it asked for, and that is in force whenever the processors are awake.
 */
#define RSC_PHYS                0x18220000UL
#define RSC_SIZE                0x10000UL
#define RSC_TCS(n, reg)         (0xd00 + 0x2a0 * (n) + (reg))
#define RSC_TCS_COUNT           9
#define RSC_CMDS                16

static void
ddr_slots(void)
{
	vm_offset_t rsc = ml_io_map(RSC_PHYS, RSC_SIZE);

	for (unsigned t = 0; t < RSC_TCS_COUNT; t++) {
		uint32_t enabled = *(volatile uint32_t *)(rsc + RSC_TCS(t, 0x1c));

		for (unsigned c = 0; c < RSC_CMDS; c++) {
			uint32_t msgid = *(volatile uint32_t *)(rsc + RSC_TCS(t, 0x30 + 20 * c));
			uint32_t address = *(volatile uint32_t *)(rsc + RSC_TCS(t, 0x34 + 20 * c));
			uint32_t data = *(volatile uint32_t *)(rsc + RSC_TCS(t, 0x38 + 20 * c));

			if (address == 0 && data == 0) {
				continue;
			}
			tell("ddr: slot set %u (%s) command %u%s: message %#x, address %#x, data %#x%s\n", t,
			    t < 2 ? "active" : t < 5 ? "sleep" : t < 8 ? "wake" : "control", c, enabled & (1u << c) ? " (on)" : "",
			    msgid, address, data, (address >> 16 & 0xf) == CMD_DB_BCM ? " <- a BCM" : "");
		}
	}
}

/*
 * The memory's bandwidth (on by default; boot-arg ddr=0: not): a vote through RPMh -- the most there
 * is -- on the bus clock managers of the memory controller (MC0: the memory's clock) and of the
 * shared hub in front of it with the system cache (SH0), as Linux's interconnect driver casts for
 * a busy GPU (icc-bcm-voter.c: a BCM command is commit, valid, the average and the peak, 14 bits each,
 * in the BCM's units; the BCM takes the highest of its levels the vote reaches), and the memory kept
 * on for this processor (ACV, bit 3, which the boot loader's firmware had set already, the same).
 * All cores together got 12.4 GB/s writing without it (membench=2: what one core gets alone), 14.8
 * with it; frames over 16.7 ms 28% instead of 34-36%. ddr_vote=N: N instead of the most (16383).
 * When the kernel goes back to the loader (hakios_ddr_quiesce(), on every way back, a panic's too)
 * the vote goes down to ddr_rest=N (default 1024). What the firmware had voted cannot be read back,
 * but what the cores get from memory can be measured (membench=2, writing): with any vote from 4
 * to 4096 12.0 to 12.4 GB/s, as before the first vote (12.4); with the most, 15.4; with none at all
 * ("no request", valid clear: what Linux sends for nothing) 0.2 -- the memory at its floor, and the
 * loader's USB transfers at 8 MB/s instead of 30. So the firmware had a vote of its own in our name,
 * of that middle range, and one from the middle of it is left.
 */
#define BCM_COMMIT              (1u << 30)
#define BCM_VALID               (1u << 29)
#define BCM_VOTE(x, y)          (BCM_COMMIT | BCM_VALID | ((uint32_t)(x) & 0x3fff) << 14 | ((uint32_t)(y) & 0x3fff))
#define TCS_REG(reg)            (ddr_rsc + 0xd00 + (reg))       /* command slot set 0, an "active" one */
#define BCM_ACV_APPS            8
#define DDR_REST                1024            /* the vote left for the loader (ddr_rest=N); see hakios_ddr_quiesce() */

static vm_offset_t ddr_rsc;
static uint32_t ddr_mc0, ddr_sh0, ddr_acv;
static bool ddr_voted;
static uint32_t ddr_on_vote;
/* A timed-out low vote may have reached RPMh. Restore the on vote before waking either way. */
static bool ddr_restore_needed, ddr_off_confirmed;
static bool ddr_sleep_tcs_armed;
static _Atomic bool ddr_display_off;
static bool ddr_restore_full, ddr_boot_voted;
#define DDR_HOLD_MS             2000            /* ddr_hold_ms=N: how long a busy moment holds the full vote */
#define DDR_HOLD_MS_LEAST       250
#define DDR_HOLD_MS_MOST        60000
#define DDR_CPU_PCT             70              /* ddr_cpu_pct=N: a group's busiest core from this share on is busy */
#define DDR_SWITCH_LINES        40              /* a line for each of the first switches, then the minute's line */
static LCK_GRP_DECLARE(ddr_lck_grp, "hakios.ddr");
static LCK_MTX_DECLARE(ddr_mtx, &ddr_lck_grp);  /* the books below, ddr_demand's votes (taken before hakios_rsc_lock) */
static uint32_t ddr_low_vote = DDR_REST, ddr_cpu_pct = DDR_CPU_PCT;
static uint64_t ddr_hold;                       /* (mach time) */
static bool ddr_gov;                            /* the CPU governor runs: its looks lower the vote */
static volatile uint64_t ddr_busy_until;        /* (mach time) the full vote is wanted until then */
static volatile uint32_t ddr_current;           /* the vote in force as far as the books know; 0: not known */
static unsigned ddr_failures, ddr_switch_lines;
static uint64_t ddr_full_from, ddr_full_abs, ddr_report_from;
static uint32_t ddr_raises, ddr_lowers;
static volatile uint32_t ddr_busy_gpu, ddr_busy_cpu, ddr_busy_touch;
static void ddr_books(uint32_t vote, uint64_t now);

static uint32_t
cmd_db_address(const char *name)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);
	char id[8] = { 0 };

	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		return 0;
	}
	strlcpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id != CMD_DB_BCM || slave->header_offset >= CMD_DB_SIZE - 0x1000 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			if (memcmp(entry[i].id, id, sizeof(id)) == 0) {
				return entry[i].address;
			}
		}
	}
	return 0;
}

/* Up to three writes through command slot set 0, and the wait until RPMh has done them (as drivers/input/hakios.goodix.c) */
static bool
ddr_rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	uint32_t irq_enable = *(volatile uint32_t *)TCS_REG(0x00);
	bool done = false;

	for (int i = 0; *(volatile uint32_t *)TCS_REG(0x18) == 0; i++) {
		if (i > 2000) {
			tell("ddr: RPMh: the command slots stay busy\n");
			return false;
		}
		delay_for_interval(100, NSEC_PER_USEC);
	}
	*(volatile uint32_t *)TCS_REG(0x14) &= ~(1u << 24);
	*(volatile uint32_t *)TCS_REG(0x14) &= ~(1u << 16);
	*(volatile uint32_t *)TCS_REG(0x08) = 1;
	for (unsigned i = 0; i < count; i++) {
		*(volatile uint32_t *)TCS_REG(0x30 + 20 * i) = 0x10008 | 0x100;        /* a 4-byte write, with a response */
		*(volatile uint32_t *)TCS_REG(0x34 + 20 * i) = address[i];
		*(volatile uint32_t *)TCS_REG(0x38 + 20 * i) = data[i];
	}
	*(volatile uint32_t *)TCS_REG(0x10) = (1u << count) - 1;
	*(volatile uint32_t *)TCS_REG(0x1c) = (1u << count) - 1;
	*(volatile uint32_t *)TCS_REG(0x00) = irq_enable | 1;
	*(volatile uint32_t *)TCS_REG(0x14) = 1u << 16;
	*(volatile uint32_t *)TCS_REG(0x14) = 1u << 16 | 1u << 24;
	for (int i = 0; i < 2000 && !done; i++) {
		done = (*(volatile uint32_t *)TCS_REG(0x04) & 1) != 0;
		if (!done) {
			delay_for_interval(100, NSEC_PER_USEC);
		}
	}
	*(volatile uint32_t *)TCS_REG(0x14) &= ~(1u << 24);
	*(volatile uint32_t *)TCS_REG(0x14) &= ~(1u << 16);
	*(volatile uint32_t *)TCS_REG(0x1c) = 0;
	*(volatile uint32_t *)TCS_REG(0x10) = 0;
	*(volatile uint32_t *)TCS_REG(0x08) = 1;
	*(volatile uint32_t *)TCS_REG(0x00) = irq_enable;
	if (!done) {
		tell("ddr: RPMh: no answer to the vote\n");
	}
	return done;
}

static bool
ddr_vote(uint32_t vote)
{
	uint32_t address[3] = { ddr_mc0, ddr_sh0, ddr_acv };
	uint32_t data[3] = { BCM_VOTE(vote, vote), BCM_VOTE(vote, vote), BCM_VOTE(0, BCM_ACV_APPS) };

	return ddr_rpmh_write(address, data, 3);
}

static void
ddr_raise(void)
{
	uint32_t vote = 0x3fff;

	PE_parse_boot_argn("ddr_vote", &vote, sizeof(vote));
	ddr_mc0 = cmd_db_address("MC0");
	ddr_sh0 = cmd_db_address("SH0");
	ddr_acv = cmd_db_address("ACV");
	if (ddr_mc0 == 0 || ddr_sh0 == 0 || ddr_acv == 0 || vote == 0 || vote > 0x3fff) {
		tell("ddr: no vote (MC0 %#x, SH0 %#x, ACV %#x, vote %u)\n", ddr_mc0, ddr_sh0, ddr_acv, vote);
		return;
	}
	ddr_rsc = ml_io_map(RSC_PHYS, RSC_SIZE);
	if (ddr_rsc == 0) {
		tell("ddr: could not map the command slots\n");
		return;
	}
	lck_mtx_lock(&hakios_rsc_lock);
	ddr_boot_voted = ddr_voted = ddr_vote(vote);
	if (ddr_voted) {
		ddr_on_vote = vote;
	}
	lck_mtx_unlock(&hakios_rsc_lock);
	tell("ddr: memory bandwidth vote %u on MC0 (%#x) and SH0 (%#x)%s\n", vote, ddr_mc0, ddr_sh0, ddr_voted ? "" : ": FAILED");
}

/*
 * Boot-arg ddr=3 (munch): what each vote gives the memory, before a governor for it can be written (E404 lowers the
 * memory's clock with the load; here nobody knows yet which vote is which clock). 20 s after the start, each vote of
 * the list on MC0 and SH0 in turn, 300 ms to settle, then one core writing and reading 16 MB four times: a line each.
 * Then DDR_REST (ddr_rest=N), the middle of the range the firmware had voted in our name (see ddr_raise()), which the
 * way back to the loader leaves too.
 */
static void
ddr_sweep(void *arg __unused, wait_result_t wr __unused)
{
	static const uint32_t votes[] = { 0x3fff, 8192, 4096, 2048, 1024, 512, 256, 128, 64, 16, 4 };
	const vm_size_t size = 16u << 20;
	vm_offset_t a = 0, b = 0;
	uint32_t rest = DDR_REST;
	volatile uint64_t sum = 0;

	delay_for_interval(20, NSEC_PER_SEC);
	ddr_mc0 = cmd_db_address("MC0");
	ddr_sh0 = cmd_db_address("SH0");
	ddr_acv = cmd_db_address("ACV");
	if (ddr_mc0 == 0 || ddr_sh0 == 0 || ddr_acv == 0 ||
	    kmem_alloc(kernel_map, &a, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &b, size, KMA_KOBJECT | KMA_DATA, VM_KERN_MEMORY_DIAG) != KERN_SUCCESS) {
		tell("ddr: sweep: not done (MC0 %#x, SH0 %#x, ACV %#x, or no memory)\n", ddr_mc0, ddr_sh0, ddr_acv);
		return;
	}
	ddr_rsc = ml_io_map(RSC_PHYS, RSC_SIZE);
	memset((void *)a, 1, size);
	memset((void *)b, 2, size);
	tell("ddr: sweep: each vote on MC0 (%#x) and SH0 (%#x), then one core writing and reading 16 MB four times\n", ddr_mc0, ddr_sh0);
	for (unsigned v = 0; v < sizeof(votes) / sizeof(votes[0]); v++) {
		uint64_t ns[2] = { 0, 0 };
		bool voted;

		lck_mtx_lock(&hakios_rsc_lock);
		voted = ddr_vote(votes[v]);
		lck_mtx_unlock(&hakios_rsc_lock);

		ddr_voted |= voted;
		delay_for_interval(300, NSEC_PER_MSEC);
		for (int round = 0; round < 4; round++) {
			uint64_t began = mach_absolute_time(), t;

			memset((void *)a, round, size);
			absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
			ns[0] += t;
			began = mach_absolute_time();
			for (const uint64_t *p = (const uint64_t *)b, *end = (const uint64_t *)(b + size); p < end; p += 8) {
				sum += p[0] + p[1] + p[2] + p[3] + p[4] + p[5] + p[6] + p[7];
			}
			absolutetime_to_nanoseconds(mach_absolute_time() - began, &t);
			ns[1] += t;
		}
		tell("ddr: sweep: vote %5u%s: writing %llu MB/s, reading %llu MB/s (on core %llu)\n", votes[v], voted ? "" : " (NOT TAKEN)",
		    ns[0] ? 4ull * (size >> 20) * 1000000000ull / ns[0] : 0, ns[1] ? 4ull * (size >> 20) * 1000000000ull / ns[1] : 0,
		    (__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff);
	}
	PE_parse_boot_argn("ddr_rest", &rest, sizeof(rest));
	rest = MIN(rest, 0x3fff);
	lck_mtx_lock(&hakios_rsc_lock);
	bool left = ddr_vote(rest);
	lck_mtx_unlock(&hakios_rsc_lock);
	tell("ddr: sweep: done; the vote left at %u: %s\n", rest, left ? "taken" : "NOT TAKEN");
	kmem_free(kernel_map, a, size);
	kmem_free(kernel_map, b, size);
}

/* On the way back to the loader (osfmk/arm64/loader_return.c: loader_return(), whatever the reason; the other processors are stopped) */
void hakios_ddr_quiesce(void);

void
hakios_ddr_quiesce(void)
{
	uint32_t address[2] = { ddr_mc0, ddr_sh0 };
	uint32_t rest = DDR_REST, data[2];
	bool done;

	if (ddr_sleep_tcs_armed) {
		(void)hakios_munch_rpmh_sleep_wake_locked(false, 0);
		ddr_sleep_tcs_armed = false;
	}
	if (!ddr_voted) {
		return;
	}
	ddr_voted = false;
	PE_parse_boot_argn("ddr_rest", &rest, sizeof(rest));
	rest = MIN(rest, 0x3fff);
	data[0] = data[1] = rest != 0 ? BCM_VOTE(rest, rest) : BCM_COMMIT;     /* 0: no request */
	done = ddr_rpmh_write(address, data, 2);
	tell("ddr: memory bandwidth vote %u for the loader: %s\n", rest, done ? "done" : "FAILED");
}

/* The framebuffer also takes this path when panel power coordination is disabled. */
static bool ddr_switch(uint32_t want, uint64_t now, const char *why);
void hakios_ddr_display(bool on);
void
hakios_ddr_display(bool on)
{
	lck_mtx_lock(&ddr_mtx);
	if (on && ((ddr_display_off && ddr_on_demand) || ddr_restore_full)) {
		uint64_t now = mach_absolute_time();

		os_atomic_store(&ddr_busy_until, now + ddr_hold, relaxed);
		if (ddr_current != ddr_on_vote && ddr_voted) {
			ddr_restore_full = !ddr_switch(ddr_on_vote, now, "display wake") && ddr_failures < 10;
		} else {
			ddr_restore_full = false;
		}
	}
	ddr_display_off = !on;
	lck_mtx_unlock(&ddr_mtx);
}

/*
 * With ddr_demand=1 the running CPU governor lowers the MC0 and SH0 votes after
 * ddr_hold_ms of inactivity. A busy CPU group, GPU sample, hardware input or display
 * wake extends the full vote. The panel owns the votes while the display is off.
 * Both paths take ddr_mtx before hakios_rsc_lock. Only the panel path programs
 * sleep and wake TCS slots. The first 40 demand switches and a minute summary are logged.
 */
static uint32_t ddr_hold_ms = DDR_HOLD_MS;

/* (ddr_mtx held) the vote now in force, for the books: the time at the full vote */
static void
ddr_books(uint32_t vote, uint64_t now)
{
	if (ddr_full_from != 0) {
		ddr_full_abs += now - ddr_full_from;
	}
	ddr_full_from = vote == ddr_on_vote ? now : 0;
	os_atomic_store(&ddr_current, vote, relaxed);
}

/* (ddr_mtx held) MC0 and SH0 to `want`, as ddr_raise() voted them; false: RPMh did not take it */
static bool
ddr_switch(uint32_t want, uint64_t now, const char *why)
{
	uint32_t address[2] = { ddr_mc0, ddr_sh0 }, data[2] = { BCM_VOTE(want, want), BCM_VOTE(want, want) };
	uint32_t was = ddr_current;
	bool done;

	lck_mtx_lock(&hakios_rsc_lock);
	done = ddr_voted && ddr_rpmh_write(address, data, 2);
	lck_mtx_unlock(&hakios_rsc_lock);
	if (!done) {
		ddr_failures++;
		if (ddr_failures <= 3) {
			tell("ddr_demand: memory vote %u (%s): FAILED%s\n", want, why,
			    ddr_failures == 3 ? "; no more lowering (the full vote is still put back)" : "");
		} else if (ddr_failures == 10 && ddr_on_demand) {
			ddr_on_demand = 0;
			tell("ddr_demand: ten votes FAILED: off for this boot\n");
		}
		return false;
	}
	if (want == ddr_on_vote) {
		ddr_raises++;
	} else {
		ddr_lowers++;
	}
	if (ddr_switch_lines < DDR_SWITCH_LINES) {
		ddr_switch_lines++;
		tell("ddr_demand: memory vote %u -> %u (%s)%s\n", was, want, why,
		    ddr_switch_lines == DDR_SWITCH_LINES ? "; from here on a line a minute" : "");
	}
	ddr_books(want, now);
	return true;
}

/* the vote wanted now (the display on): the full one until ddr_busy_until, ddr_low after it; written if it differs */
static void
ddr_update(void)
{
	uint64_t now;
	uint32_t want;

	if (!ddr_on_demand || ddr_display_off || !ddr_voted) {
		return;
	}
	want = mach_absolute_time() < os_atomic_load(&ddr_busy_until, relaxed) ? ddr_on_vote : ddr_low_vote;
	if (want == os_atomic_load(&ddr_current, relaxed)) {
		return;                         /* (the usual look: nothing to change, no lock) */
	}
	lck_mtx_lock(&ddr_mtx);
	/* (again under the lock: the display's power, the switch or the other governor may have voted meanwhile) */
	now = mach_absolute_time();
	want = now < os_atomic_load(&ddr_busy_until, relaxed) ? ddr_on_vote : ddr_low_vote;
	if (ddr_on_demand && !ddr_display_off && ddr_voted && want != ddr_current &&
	    (want == ddr_on_vote || ddr_failures < 3)) {
		(void)ddr_switch(want, now, want == ddr_on_vote ? "busy" : "idle");
	}
	lck_mtx_unlock(&ddr_mtx);
}

/* busy now: the full vote wanted for ddr_hold_ms from here (a later wish is never shortened) */
static void
ddr_busy_mark(void)
{
	uint64_t until = mach_absolute_time() + ddr_hold;

	uint64_t previous = os_atomic_load(&ddr_busy_until, relaxed);
	while (until > previous && !os_atomic_cmpxchg(&ddr_busy_until, previous, until, relaxed)) {
		previous = os_atomic_load(&ddr_busy_until, relaxed);
	}
}

/* (hakios.adreno.c, the GPU governor's look that finds the GPU at work) the full vote now and for ddr_hold_ms */
void hakios_ddr_busy(void);

void
hakios_ddr_busy(void)
{
	if (!ddr_on_demand || ddr_display_off) {
		return;
	}
	ddr_busy_mark();
	os_atomic_inc(&ddr_busy_gpu, relaxed);
	if (os_atomic_load(&ddr_current, relaxed) != ddr_on_vote) {
		ddr_update();                   /* (raised now, not at the CPU governor's next look) */
	}
}

/* (the CPU governor's thread, every look) a group's busiest core at ddr_cpu_pct or more, or a touch: busy; then the vote */
static void
ddr_cpu_look(const uint32_t busy_pct[EPSS_DOMAINS], bool touched)
{
	bool busy = false;

	for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
		busy = busy || (gov_base[d] != 0 && busy_pct[d] >= ddr_cpu_pct);
	}
	if (!ddr_display_off && (busy || touched)) {
		ddr_busy_mark();
		if (busy) {
			os_atomic_inc(&ddr_busy_cpu, relaxed);
		} else {
			os_atomic_inc(&ddr_busy_touch, relaxed);
		}
	}
	ddr_update();
}

/* (the CPU governor's minute line) the time at the full vote, the switches, what was busy */
static void
ddr_report(void)
{
	uint64_t now, window_ns, full_ns;
	uint32_t raises, lowers, current;

	lck_mtx_lock(&ddr_mtx);
	now = mach_absolute_time();
	if (ddr_full_from != 0) {
		ddr_full_abs += now - ddr_full_from;
		ddr_full_from = now;
	}
	absolutetime_to_nanoseconds(now - ddr_report_from, &window_ns);
	absolutetime_to_nanoseconds(ddr_full_abs, &full_ns);
	raises = ddr_raises;
	lowers = ddr_lowers;
	current = ddr_current;
	ddr_full_abs = 0;
	ddr_raises = ddr_lowers = 0;
	ddr_report_from = now;
	lck_mtx_unlock(&ddr_mtx);
	tell("ddr_demand: the last %llu s: the full vote (%u) %llu%% of the time, %u raises, %u lowerings; busy looks: GPU %u, "
	    "CPU %u, touch %u; now %u%s\n", (unsigned long long)(window_ns / NSEC_PER_SEC), ddr_on_vote,
	    (unsigned long long)(window_ns != 0 ? 100 * full_ns / window_ns : 0), raises, lowers,
	    os_atomic_xchg(&ddr_busy_gpu, 0, relaxed), os_atomic_xchg(&ddr_busy_cpu, 0, relaxed),
	    os_atomic_xchg(&ddr_busy_touch, 0, relaxed), current, ddr_display_off ? " (the display off: its own vote)" : "");
}

/*
 * ddr_demand on or off: the boot-arg (ddr_demand_start()) or kern.hakios.ddr_demand. On needs the memory's vote (ddr=2
 * and cpufreq=1, and ddr_raise()'s vote done), the CPU governor's looks (cpugov=1) and a ddr_low under the
 * full vote; the full vote is then wanted for ddr_hold_ms. Off puts the full vote back while the display is on: as
 * before, the full vote whenever it is on. 0, or why not: ENODEV (no vote of ours), ENOTSUP (no governor), EINVAL.
 */
static int
ddr_demand_switch(bool on, bool at_boot)
{
	const char *by = at_boot ? "boot-arg" : "kern.hakios.ddr_demand";
	uint64_t now;
	bool was;
	int error = 0;

	lck_mtx_lock(&ddr_mtx);
	now = mach_absolute_time();
	was = ddr_on_demand != 0;
	if (on && !was) {
		if (!ddr_boot_voted || !ddr_voted) {
			error = ENODEV;
		} else if (ddr_failures >= 10) {
			error = EIO;
		} else if (!ddr_gov) {
			error = ENOTSUP;
		} else if (ddr_low_vote == 0 || ddr_low_vote >= ddr_on_vote) {
			error = EINVAL;
		} else {
			os_atomic_store(&ddr_busy_until, now + ddr_hold, relaxed);
			ddr_full_from = 0;
			ddr_full_abs = 0;
			ddr_raises = ddr_lowers = 0;
			ddr_report_from = now;
			/* (at boot ddr_raise()'s vote is the last one; later, what the display's power left is not known here) */
			ddr_books(at_boot && !ddr_display_off ? ddr_on_vote : 0, now);
			ddr_on_demand = 1;
		}
	} else if (!on && was) {
		ddr_restore_full = ddr_display_off && ddr_current != ddr_on_vote;
		if (!ddr_display_off && ddr_voted && ddr_current != ddr_on_vote) {
			if (!ddr_switch(ddr_on_vote, now, "ddr_demand off")) {
				error = EIO;
			}
		}
		if (error == 0) {
			ddr_on_demand = 0;
		}
	}
	lck_mtx_unlock(&ddr_mtx);
	if (on && !was && error == 0) {
		tell("ddr_demand: on (%s): with the display on, the memory vote %u while the GPU or the CPU was busy in the last "
		    "%u ms, else %u (after lingchenma/hackios-xnu-kernel-umi 32ca205)\n", by, ddr_on_vote, ddr_hold_ms, ddr_low_vote);
		tell("ddr_demand: busy: the GPU above its lowest speed or from 15%%, a group's busiest core from %u%%, a touch, the "
		    "display coming on\n", ddr_cpu_pct);
	} else if (on && !was) {
		tell("ddr_demand: not taken (%s): %s\n", by, error == ENODEV ? "no memory vote of ours (ddr=2 and cpufreq=1, and "
		    "the vote at boot done)" : error == ENOTSUP ? "the CPU governor does not run (cpugov=1)" :
		    error == EIO ? "ten failed votes this boot" : "ddr_low must be 1 .. the full vote - 1");
	} else if (!on && was && error == 0) {
		tell("ddr_demand: off (%s): the full vote whenever the display is on, as before\n", by);
	}
	return error;
}

static int
ddr_demand_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int value = ddr_on_demand ? 1 : 0, error = sysctl_handle_int(oidp, &value, 0, req);

	if (error != 0 || req->newptr == 0) {
		return error;
	}
	if (value != 0 && value != 1) {
		return EINVAL;
	}
	return ddr_demand_switch(value == 1, false);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, ddr_demand, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, NULL, 0, ddr_demand_sysctl,
    "I", "1: the memory's full vote only while the GPU or the CPU is busy (display on); 0: whenever it is on");

static int
ddr_vote_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(arg1, arg2)
	int value = ddr_on_demand ? (int)os_atomic_load(&ddr_current, relaxed) : 0;

	return sysctl_handle_int(oidp, &value, 0, req);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, ddr_vote, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, ddr_vote_sysctl, "I",
    "with ddr_demand on, the memory vote in force (0: not known, or ddr_demand off)");

/* (hakios_cpufreq_init(), after the governor) ddr_demand's numbers, and ddr_demand=1 */
static void
ddr_demand_start(bool governor_running)
{
	uint32_t on = 0, hold_ms = DDR_HOLD_MS, pct = DDR_CPU_PCT, low = DDR_REST;

	PE_parse_boot_argn("ddr_low", &low, sizeof(low));
	PE_parse_boot_argn("ddr_hold_ms", &hold_ms, sizeof(hold_ms));
	PE_parse_boot_argn("ddr_cpu_pct", &pct, sizeof(pct));
	lck_mtx_lock(&ddr_mtx);
	ddr_low_vote = MIN(low, 0x3fff);
	ddr_hold_ms = MIN(MAX(hold_ms, DDR_HOLD_MS_LEAST), DDR_HOLD_MS_MOST);
	nanoseconds_to_absolutetime((uint64_t)ddr_hold_ms * NSEC_PER_MSEC, &ddr_hold);
	ddr_cpu_pct = pct >= 10 && pct <= 100 ? pct : DDR_CPU_PCT;
	ddr_gov = governor_running;
	lck_mtx_unlock(&ddr_mtx);
	if (PE_parse_boot_argn("ddr_demand", &on, sizeof(on)) && on != 0) {
		(void)ddr_demand_switch(true, true);
	}
}

/* The MDP startup can establish the on vote even when ddr=2 was not requested. */
void
hakios_screen_note_ddr_vote(uint32_t vote)
{
	if (vote == 0 || vote > 0x3fff) {
		return;
	}
	lck_mtx_lock(&ddr_mtx);
	lck_mtx_lock(&hakios_rsc_lock);
	ddr_on_vote = vote;
	lck_mtx_unlock(&hakios_rsc_lock);
	if (ddr_on_demand) {
		/* MDP submitted its two commands before notifying us. Reconcile on the next sample. */
		ddr_books(0, mach_absolute_time());
	}
	lck_mtx_unlock(&ddr_mtx);
}

/* Also called by the panel's loader-return path, which bypasses the framebuffer. */
bool
hakios_screen_restore_ddr(void)
{
	uint32_t vote = 0;
	int error = 0;

	if (!__atomic_load_n(&ddr_restore_needed, __ATOMIC_ACQUIRE)) {
		return true;
	}
	lck_mtx_lock(&ddr_mtx);
	lck_mtx_lock(&hakios_rsc_lock);
	if (ddr_sleep_tcs_armed) {
		(void)hakios_munch_rpmh_sleep_wake_locked(false, 0);
		ddr_sleep_tcs_armed = false;
	}
	if (__atomic_load_n(&ddr_restore_needed, __ATOMIC_RELAXED)) {
		vote = ddr_on_vote;
		error = hakios_munch_rpmh_ddr_vote_locked(vote, NULL);
		if (ddr_on_demand || ddr_restore_full) {
			uint64_t now = mach_absolute_time();
			ddr_books(error == 0 ? vote : 0, now);
			if (error == 0) {
				ddr_restore_full = false;
			}
		}
		if (error == 0) {
			ddr_off_confirmed = false;
			__atomic_store_n(&ddr_restore_needed, false, __ATOMIC_RELEASE);
		}
	}
	lck_mtx_unlock(&hakios_rsc_lock);
	lck_mtx_unlock(&ddr_mtx);
	if (vote != 0) {
		tell("power: display wake DDR vote %u (error %d)\n", vote, error);
	}
	return error == 0;
}

/* Called with the panel lock held after successful sleep. */
void
hakios_screen_ddr_off(void)
{
	uint32_t off_vote = DDR_REST, sleep_tcs = 0;
	int error;

	hakios_ddr_display(false);
	PE_parse_boot_argn("ddr_off", &off_vote, sizeof(off_vote));
	if (off_vote == 0 || hakios_munch_rpmh_ddr_vote_locked == NULL) {
		return;
	}
	lck_mtx_lock(&ddr_mtx);
	lck_mtx_lock(&hakios_rsc_lock);
	if (off_vote >= ddr_on_vote || ddr_off_confirmed) {
		lck_mtx_unlock(&hakios_rsc_lock);
		lck_mtx_unlock(&ddr_mtx);
		return;
	}
	bool triggered;

	error = hakios_munch_rpmh_ddr_vote_locked(off_vote, &triggered);
	if (triggered) {
		__atomic_store_n(&ddr_restore_needed, true, __ATOMIC_RELEASE);
	}
	ddr_off_confirmed = error == 0;
	if (ddr_on_demand) {
		ddr_books(error == 0 ? off_vote : 0, mach_absolute_time());
	}
	PE_parse_boot_argn("ddr_sleep_tcs", &sleep_tcs, sizeof(sleep_tcs));
	if (ddr_off_confirmed && sleep_tcs == 1 && hakios_munch_rpmh_sleep_wake_locked != NULL) {
		int tcs_error = hakios_munch_rpmh_sleep_wake_locked(true, off_vote);

		ddr_sleep_tcs_armed = tcs_error == 0;
		if (tcs_error != 0) {
			tell("ddr: APPS RSC sleep/wake skipped (%d)\n", tcs_error);
		}
	}
	lck_mtx_unlock(&hakios_rsc_lock);
	lck_mtx_unlock(&ddr_mtx);
	tell("power: display off DDR vote %u (error %d)\n", off_vote, error);
}

/*
 * (alioth fb23c36) Told of every display power request, before anything here: bsd/dev/hakios.sleep_census.c
 * (sleep_census=1) sets it to schedule a look at the SoC's sleep counters; NULL otherwise. It must not block.
 */
extern void (*hakios_screen_power_hook)(bool on);
void (*hakios_screen_power_hook)(bool on);

/* Called with the framebuffer's display-power lock held. */
bool
hakios_screen_power(bool on)
{
	uint32_t mhz = 1000;
	int rows[EPSS_DOMAINS] = { -1, -1, -1 };
	uint32_t khz[EPSS_DOMAINS] = { 0 };
	bool changed;

	if (hakios_screen_power_hook != NULL) {
		hakios_screen_power_hook(on);
	}
	if (on && !hakios_screen_restore_ddr()) {
		return false;
	}
	hakios_ddr_display(on);
	PE_parse_boot_argn("screen_off_mhz", &mhz, sizeof(mhz));
	lck_spin_lock(&cpufreq_lock);
	changed = screen_policy_off != !on;
	screen_policy_active = true;
	screen_policy_off = !on;
	screen_off_khz = MIN(mhz, UINT32_MAX / 1000) * 1000;
	for (uint32_t d = 0; d < EPSS_DOMAINS; d++) {
		if (gov_base[d] != 0) {
			rows[d] = (int)gov_apply_locked(d);
			khz[d] = gov_khz[d][rows[d]];
		}
	}
	lck_spin_unlock(&cpufreq_lock);
	if (changed) {
		tell("power: display %s, CPU rows %d %d %d (%u %u %u MHz)\n", on ? "on" : "off",
		    rows[0], rows[1], rows[2], khz[0] / 1000, khz[1] / 1000, khz[2] / 1000);
	}
	return true;
}

void
hakios_cpufreq_init(void)
{
	const ml_topology_info_t *topology = ml_get_topology_info();
	uint32_t enabled = 0, membench = 0, cores[EPSS_DOMAINS] = { 0 }, before, here;

	load_start();
	enabled = 2;
	if (hakios_soc_is("sm8250")) {
		uint32_t prime_mhz = 2800;

#if defined(GENERIC_PSCI_SMP)
		psci_idle_start();
#endif

		PE_parse_boot_argn("cpufreq_prime_mhz", &prime_mhz, sizeof(prime_mhz));
		domain_cap_khz[PRIME_DOMAIN] = MIN(prime_mhz, UINT32_MAX / 1000) * 1000;
		enabled = 0;                            /* (no memory bandwidth vote unless ddr=2) */
	} else if (!hakios_soc_is("sc7280")) {
		return;                                 /* another device's clocks are elsewhere */
	}
	PE_parse_boot_argn("ddr", &enabled, sizeof(enabled));
	if (enabled == 1) {
		ddr_look();
		ddr_slots();
	} else if (enabled == 2 && cpufreq_wanted()) {
		ddr_raise();
	} else if (enabled == 3) {
		thread_t thread;

		if (kernel_thread_start(ddr_sweep, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
	enabled = 0;
	if (!PE_parse_boot_argn("cpufreq", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	for (unsigned int i = 0; i < topology->num_cpus; i++) {
		cores[domain_of(topology->cpus[i].phys_id)]++;
	}
	/* (whichever core this thread happens to be on, and stays on or not: it only goes to the log) */
	here = (uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") >> 8) & 0xff;
	before = loop_speed();
	for (uint32_t domain = 0; domain < EPSS_DOMAINS; domain++) {
		if (cores[domain] != 0) {
			raise_domain(domain, cores[domain]);
		}
	}
	printf("cpufreq: on core %u a loop ran at %u, now at %u\n", here, before, loop_speed());

	{
		uint32_t sleep_on = 0, clock_on = 1;

		PE_parse_boot_argn("syssleep", &sleep_on, sizeof(sleep_on));
		PE_parse_boot_argn("sleep_clock", &clock_on, sizeof(clock_on));
		if (sleep_on && clock_on) {
			psci_sleep_clock_hook = sleep_clock;
			printf("cpufreq: sleep_clock=1: save the boot group's votes and use its lowest permitted row in sleep\n");
		}
	}

	{
		uint32_t gov = hakios_soc_is("sm8250") ? 1 : 0;
		thread_t thread;

		bool explicit = PE_parse_boot_argn("cpugov", &gov, sizeof(gov));

		gov_input_policy = explicit && gov != 0 && hakios_soc_is("sm8250");
		lck_spin_lock(&cpufreq_lock);
		gov_on = gov != 0;
		lck_spin_unlock(&cpufreq_lock);
		if (gov != 0 && kernel_thread_start(gov_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_set_thread_name(thread, "cpufreq:gov_thread");
			thread_deallocate(thread);
		} else {
			lck_spin_lock(&cpufreq_lock);
			gov_on = false;
			lck_spin_unlock(&cpufreq_lock);
		}
	}
	ddr_demand_start(gov_on);
	/* membench has its own variable: when the boot-arg is absent, the cpufreq value (2 means on) must not start the benchmark */
	PE_parse_boot_argn("membench", &membench, sizeof(membench));
	if (membench == 1) {
		memory_bench();
	} else if (membench == 2) {
		thread_t thread;

		if (kernel_thread_start(bench_all, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
	}
}
