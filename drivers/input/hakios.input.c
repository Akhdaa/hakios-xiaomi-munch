/* Based on xiongnemo/hakios-alioth a26de6c devices/redmi-k40/overlays/xnu/files/bsd/dev/hakios.input.c. */
/*
 * OTG support from xiongnemo/hakios-alioth 086d6e3 and d16cafe.
 * /dev/hakios-touch: a queue of touch samples (see sys/hakios.input.h).
 * Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/xnu/files/bsd/dev/hakios.input.c), APSL 2.0.
 * Screen capture and orderly manual return adapted from xiongnemo/hakios-alioth b7f7206 and 4733a1d.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/sysctl.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <vm/memory_types.h>

extern void hakios_otg_init(void);

#define TOUCH_QUEUE     512             /* records; a power of two */

/*
 * Boot-arg touch_lat=1: for measuring how long a touch takes to reach the panel, a line for every
 * sample posted ("tl: p TYPE FINGER X Y at US", the time in microseconds of mach_absolute_time),
 * to be matched with the window server's lines about reading it (userland/src/inject.c), drawing
 * (eagl.c) and the display driver's about the frame (MiniIOMobileFramebuffer.cpp): see
 * tools/latency.py.
 */
static uint32_t touch_lat = 2;          /* 2: not yet looked up */

extern void loader_log_line(const char *line);

/*
 * A "tl:" line, for the kernel's drivers: into the loader's log as it is written -- the kernel's own
 * log keeps only the last of a run, and a live look at the loader's (XL_FOLLOW) then misses nothing.
 */
void hakios_tl(const char *format, ...) __printflike(1, 2);

void
hakios_tl(const char *format, ...)
{
	char line[192];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
}

static bool
latency_lines(void)
{
	if (touch_lat == 2) {
		uint32_t on = 0;

		touch_lat = PE_parse_boot_argn("touch_lat", &on, sizeof(on)) && on != 0;
	}
	return touch_lat != 0;
}

static LCK_GRP_DECLARE(touch_lck_grp, "hakios-touch");
static LCK_MTX_DECLARE(touch_lock, &touch_lck_grp);
static struct hakios_touch touch_queue[TOUCH_QUEUE];
/* xiongnemo/hakios-alioth: hardware input time for GPU boost and idle refresh. */
/* xiongnemo/hakios-alioth 78a91a4: event for the GPU governor idle wait. */
bool hakios_gpu_gov_napping;
static uint64_t input_activity;

uint64_t
hakios_input_activity(void)
{
	return __atomic_load_n(&input_activity, __ATOMIC_RELAXED);
}

static uint32_t touch_head, touch_tail;        /* read from head, add at tail */

/*
 * The way out when nothing else is at hand: five fingers held on the screen for a second and a
 * half end the run -- control goes back to the loader, as when loader_return_after expires. Only with touch_exit=1.
 * Only a driver's fingers count, not samples a program writes to the device.
 */
#define EXIT_FINGERS    5
#define EXIT_HOLD_MS    1500

extern void loader_return_manual(void);

static thread_call_t exit_call;
static uint32_t fingers_down;           /* one bit for each finger a driver says is down */

static void
exit_hold_elapsed(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	hakios_tl("\n--- %d fingers held on the screen for %d ms: back to the loader ---\n", EXIT_FINGERS, EXIT_HOLD_MS);
	loader_return_manual();
}

/* With touch_lock held. */
static void
count_fingers(uint32_t type, uint32_t finger)
{
	int before = __builtin_popcount(fingers_down), now;
	uint64_t deadline;

	if (finger >= 32 || exit_call == NULL || (type != HAKIOS_TOUCH_DOWN && type != HAKIOS_TOUCH_UP)) {
		return;
	}
	if (type == HAKIOS_TOUCH_DOWN) {
		fingers_down |= 1u << finger;
	} else {
		fingers_down &= ~(1u << finger);
	}
	now = __builtin_popcount(fingers_down);
	if (now >= EXIT_FINGERS && before < EXIT_FINGERS) {
		clock_interval_to_deadline(EXIT_HOLD_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(exit_call, deadline);
	} else if (now < EXIT_FINGERS && before >= EXIT_FINGERS) {
		thread_call_cancel(exit_call);
	}
}

/*
 * What the fingers' samples were like, said every 8 strokes: the lines of touch_lat=1 are many, and a long run's log keeps only its
 * beginning and its end. From the first move after a finger came down, between moves, and from the last move to its lift.
 */
static struct {
	uint64_t last;
	uint32_t strokes, moves, firsts, slow_moves, longest_move, first_sum, first_longest, lift_sum, lift_longest;
	uint32_t finger;
	bool down, moved;
} touch_feel;

static void
touch_feel_add(uint32_t type, uint32_t finger, uint64_t now)
{
	uint64_t nanos;
	uint32_t ms;

	if (type == HAKIOS_TOUCH_DOWN && !touch_feel.down) {
		touch_feel.down = true;
		touch_feel.moved = false;
		touch_feel.finger = finger;
		touch_feel.last = now;
		return;
	}
	if (!touch_feel.down || finger != touch_feel.finger) {
		return;
	}
	absolutetime_to_nanoseconds(now - touch_feel.last, &nanos);
	ms = (uint32_t)(nanos / 1000000);
	touch_feel.last = now;
	if (type == HAKIOS_TOUCH_UP) {
		touch_feel.down = false;
		touch_feel.strokes++;
		touch_feel.lift_sum += ms;
		touch_feel.lift_longest = ms > touch_feel.lift_longest ? ms : touch_feel.lift_longest;
		if (touch_feel.strokes % 8 == 0) {
			printf("touch: %u strokes: first move after %u ms on average, %u at most; %u moves, %u of them over 13 ms apart, %u at most; "
			    "the lift %u ms after the last move on average, %u at most\n", touch_feel.strokes,
			    touch_feel.firsts != 0 ? touch_feel.first_sum / touch_feel.firsts : 0, touch_feel.first_longest, touch_feel.moves,
			    touch_feel.slow_moves, touch_feel.longest_move, touch_feel.lift_sum / touch_feel.strokes, touch_feel.lift_longest);
		}
	} else if (!touch_feel.moved) {
		touch_feel.moved = true;
		touch_feel.firsts++;
		touch_feel.first_sum += ms;
		touch_feel.first_longest = ms > touch_feel.first_longest ? ms : touch_feel.first_longest;
	} else {
		touch_feel.moves++;
		touch_feel.slow_moves += ms > 13;
		touch_feel.longest_move = ms > touch_feel.longest_move ? ms : touch_feel.longest_move;
	}
}

/*
 * Auto-Lock, done here (9 November: SpringBoard's own never fires on this phone -- its timeouts are to come from the
 * AttentionAwareness service in backboardd, which is connected to and never sends them). SpringBoard's library
 * (userland/src/inject_sb.c) writes the timeout its idle timer has now into kern.hakios.autolock: the setting's, the
 * lock screen's shorter one, 0 while something holds the screen on (a video) or Auto-Lock is Never. When no touch and
 * no key has come from a driver for that long and the screen is on, the power key is pressed as the lock button's own
 * press is posted -- what a hand would do. The screen's state is the display driver's (hakios_input_screen()).
 */
static uint64_t last_activity;          /* mach_absolute_time() of the last touch or key from a driver */
/* Activity for the CPU governor, adapted from xiongnemo/hakios-alioth. */
/* xiongnemo/hakios-alioth 86bf981: event for the CPU governor idle wait. */
bool hakios_gov_napping;
static uint64_t boost_activity;
static volatile bool screen_on = true;
static int autolock_seconds;
static thread_call_t autolock_call;

SYSCTL_DECL(_kern_hakios);
SYSCTL_INT(_kern_hakios, OID_AUTO, autolock, CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, &autolock_seconds, 0,
    "lock the screen after this many seconds without a touch or a key (0: never); SpringBoard's library keeps it");

static void touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, bool from_driver);

uint64_t
hakios_input_last_activity(void)
{
	return __atomic_load_n(&boost_activity, __ATOMIC_ACQUIRE);
}

void
hakios_input_screen(bool on)
{
	if (on && !screen_on) {
		last_activity = mach_absolute_time();   /* (a screen just woken is not idle) */
	}
	screen_on = on;
}

static void
autolock_check(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	static bool pressed;
	uint64_t now = mach_absolute_time(), idle_ns, deadline;
	int seconds = autolock_seconds;

	absolutetime_to_nanoseconds(now - last_activity, &idle_ns);
	if (!screen_on) {
		pressed = false;
	} else if (seconds > 0 && !pressed && idle_ns >= (uint64_t)seconds * NSEC_PER_SEC) {
		pressed = true;                 /* (once: until the screen has been off) */
		char line[128];

		snprintf(line, sizeof(line), "hakios: autolock: %llu s without a touch or a key (Auto-Lock %d s): the power key is pressed\n",
		    idle_ns / NSEC_PER_SEC, seconds);
		loader_log_line(line);          /* (the loader's log: a thread call's printf did not reach it, run 211052) */
		printf("%s", line);
		touch_post(HAKIOS_BUTTON_DOWN, HAKIOS_BUTTON_LOCK, 0, 0, false);
		delay_for_interval(120, NSEC_PER_MSEC);
		touch_post(HAKIOS_BUTTON_UP, HAKIOS_BUTTON_LOCK, 0, 0, false);
	}
	clock_interval_to_deadline(2, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(autolock_call, deadline);
}

/* Queue a sample at delivery time. The caller holds touch_lock. */
static void
touch_enqueue(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	struct hakios_touch *t;

	if (touch_tail - touch_head == TOUCH_QUEUE) {
		touch_head++;                   /* nobody reads: drop the oldest */
	}
	t = &touch_queue[touch_tail++ % TOUCH_QUEUE];
	t->time = mach_absolute_time();
	if ((finger & HAKIOS_USB_INPUT_MASK) == 0 && latency_lines()) {
		uint64_t ns;

		absolutetime_to_nanoseconds(t->time, &ns);
		hakios_tl("tl: p %u %u %u %u at %llu\n", type, finger, x, y, ns / 1000);
	}
	t->type = type;
	t->finger = finger;
	t->x = x > 65535 ? 65535 : x;
	t->y = y > 65535 ? 65535 : y;
}

/*
 * touch_sync=1 keeps the latest move for each finger until touch_sync_lead
 * microseconds before the next TE. Down and up deliver any held move first.
 */
#define TOUCH_FINGERS   10
static uint32_t touch_sync_lead = 2500;
static struct { bool held; uint32_t x, y; } touch_held[TOUCH_FINGERS];
static thread_call_t touch_sync_call;
static uint64_t touch_sync_deadline;

extern uint64_t hakios_display_next_te(uint64_t now, uint64_t *period) __attribute__((weak));
extern void hakios_display_touch_activity(void) __attribute__((weak));
void hakios_touch_sync_reset(void);

/* The caller holds touch_lock. TOUCH_FINGERS selects all contacts. */
static bool
touch_release(uint32_t finger)
{
	bool any = false;

	for (uint32_t f = 0; f < TOUCH_FINGERS; f++) {
		if (touch_held[f].held && (f == finger || finger == TOUCH_FINGERS)) {
			touch_held[f].held = false;
			touch_enqueue(HAKIOS_TOUCH_MOVE, f, touch_held[f].x, touch_held[f].y);
			any = true;
		}
	}
	return any;
}

static void
touch_sync_elapsed(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	bool any = false;

	lck_mtx_lock(&touch_lock);
	/* A cancelled callback can still be returning when a new deadline is armed. */
	if (touch_sync_deadline != 0 && mach_absolute_time() >= touch_sync_deadline) {
		touch_sync_deadline = 0;
		any = touch_release(TOUCH_FINGERS);
	} else if (touch_sync_deadline != 0) {
		/*
		 * Called before the deadline (timer leeway or a racing re-arm): arm it again. Doing nothing here left the
		 * deadline set, so touch_hold() never armed another one and held moves waited for the next touch -- the
		 * slider sat still for 230-350 ms, then jumped (run9).
		 */
		thread_call_enter_delayed_with_leeway(touch_sync_call, NULL, touch_sync_deadline, 0,
		    THREAD_CALL_DELAY_LEEWAY | THREAD_CALL_DELAY_USER_CRITICAL);
	}
	lck_mtx_unlock(&touch_lock);
	if (any) {
		wakeup(&touch_queue);
	}
}

void
hakios_touch_sync_reset(void)
{
	bool any;

	lck_mtx_lock(&touch_lock);
	if (touch_sync_deadline != 0) {
		thread_call_cancel(touch_sync_call);
		touch_sync_deadline = 0;
	}
	any = touch_release(TOUCH_FINGERS);
	lck_mtx_unlock(&touch_lock);
	if (any) {
		wakeup(&touch_queue);
	}
}

/* The caller holds touch_lock. Without a current TE, deliver the move immediately. */
static bool
touch_hold(uint32_t finger, uint32_t x, uint32_t y, uint64_t now)
{
	uint64_t te, period, lead, deadline;

	if (touch_sync_call == NULL || finger >= TOUCH_FINGERS ||
	    (te = hakios_display_next_te(now, &period)) == 0) {
		return false;
	}
	/*
	 * A deadline more than a frame in the past means its call was lost: deliver what is held, and this move
	 * too (the caller queues it and wakes the reader), instead of holding more behind a call that never comes.
	 */
	if (touch_sync_deadline != 0 && now > touch_sync_deadline + period) {
		thread_call_cancel(touch_sync_call);
		touch_sync_deadline = 0;
		touch_release(TOUCH_FINGERS);
		return false;
	}
	touch_held[finger].held = true;
	touch_held[finger].x = x;
	touch_held[finger].y = y;
	if (touch_sync_deadline == 0) {
		nanoseconds_to_absolutetime((uint64_t)touch_sync_lead * NSEC_PER_USEC, &lead);
		deadline = te - MIN(lead, period - 1);
		if (deadline <= now) {
			deadline += period;
		}
		touch_sync_deadline = deadline;
		thread_call_enter_delayed_with_leeway(touch_sync_call, NULL, deadline, 0,
		    THREAD_CALL_DELAY_LEEWAY | THREAD_CALL_DELAY_USER_CRITICAL);
	}
	return true;
}

static void
touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y, bool from_driver)
{
	lck_mtx_lock(&touch_lock);
	uint64_t now = mach_absolute_time();

	if (from_driver) {
		__atomic_store_n(&input_activity, now, __ATOMIC_RELAXED);
		touch_feel_add(type, finger, now);
		last_activity = now;
		if (type == HAKIOS_TOUCH_DOWN || type == HAKIOS_TOUCH_MOVE || type == HAKIOS_BUTTON_DOWN) {
			__atomic_store_n(&boost_activity, now, __ATOMIC_RELEASE);
		}
		/* Paired with the CPU governor's arm, publish and recheck sequence. */
		__atomic_thread_fence(__ATOMIC_SEQ_CST);
		if (__atomic_load_n(&hakios_gov_napping, __ATOMIC_RELAXED)) {
			wakeup(&hakios_gov_napping);
		}
		count_fingers(type, finger);
		if (touch_sync_call != NULL && hakios_display_touch_activity != NULL &&
		    (type == HAKIOS_TOUCH_DOWN || type == HAKIOS_TOUCH_MOVE)) {
			hakios_display_touch_activity();
		}
	}
	if (type == HAKIOS_TOUCH_MOVE && touch_hold(finger, x, y, now)) {
		lck_mtx_unlock(&touch_lock);
		return;
	}
	if (touch_sync_call != NULL && finger < TOUCH_FINGERS &&
	    (type == HAKIOS_TOUCH_MOVE || type == HAKIOS_TOUCH_DOWN || type == HAKIOS_TOUCH_UP)) {
		touch_release(finger);
	}
	touch_enqueue(type, finger, x, y);
	lck_mtx_unlock(&touch_lock);
	wakeup(&touch_queue);
}

/* Ported from xiongnemo/hakios-alioth 6578686 overlays/xnu/files/bsd/dev/hakios.input.c. */
extern bool hakios_munch_panel_dark(void) __attribute__((weak));
static uint32_t touch_wake = 1;
static struct { bool swallowed; uint64_t down_at; uint32_t x, y; } wake_finger[TOUCH_FINGERS];
static uint64_t wake_tap_at;                    /* the last short tap's end, while the panel slept (0: none) */
static uint32_t wake_tap_x, wake_tap_y;
static uint32_t wake_swallowed;                 /* touches kept from iOS since the last double tap */
#define WAKE_PASS       0
#define WAKE_SWALLOW    1
#define WAKE_TAP        2                       /* the double tap's second tap: a down and an up to iOS */

static uint32_t
wake_dist(uint32_t a, uint32_t b)
{
	return a > b ? a - b : b - a;
}

static int
touch_wake_gate(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	uint64_t now, ns;
	bool tap;

	if (type > HAKIOS_TOUCH_UP || touch_wake == 1 || touch_wake == 3 || finger >= TOUCH_FINGERS) {
		return WAKE_PASS;
	}
	if (type == HAKIOS_TOUCH_DOWN) {
		wake_finger[finger].swallowed = hakios_munch_panel_dark != NULL && hakios_munch_panel_dark();
		if (!wake_finger[finger].swallowed) {
			return WAKE_PASS;
		}
		wake_finger[finger].down_at = mach_absolute_time();
		wake_finger[finger].x = x;
		wake_finger[finger].y = y;
		wake_swallowed++;
		return WAKE_SWALLOW;
	}
	if (!wake_finger[finger].swallowed) {
		return WAKE_PASS;                       /* (down before the panel slept, or while it was on) */
	}
	if (type != HAKIOS_TOUCH_UP) {
		return WAKE_SWALLOW;
	}
	wake_finger[finger].swallowed = false;
	if (touch_wake != 2) {
		return WAKE_SWALLOW;
	}
	now = mach_absolute_time();
	absolutetime_to_nanoseconds(now - wake_finger[finger].down_at, &ns);
	tap = ns <= 300ull * NSEC_PER_MSEC && wake_dist(x, wake_finger[finger].x) < 65535 * 3 / 100 &&
	    wake_dist(y, wake_finger[finger].y) < 65535 * 3 / 100;
	if (!tap) {
		wake_tap_at = 0;
		return WAKE_SWALLOW;
	}
	if (wake_tap_at != 0) {
		absolutetime_to_nanoseconds(now - wake_tap_at, &ns);
		if (ns <= 500ull * NSEC_PER_MSEC && wake_dist(x, wake_tap_x) < 65535 * 8 / 100 &&
		    wake_dist(y, wake_tap_y) < 65535 * 8 / 100) {
			printf("hakios-touch: a double tap while the panel slept: on to iOS, to wake it (touch_wake=2; %u touches "
			    "kept from it since the last one)\n", wake_swallowed);
			wake_tap_at = 0;
			wake_swallowed = 0;
			return WAKE_TAP;
		}
	}
	wake_tap_at = now;
	wake_tap_x = x;
	wake_tap_y = y;
	return WAKE_SWALLOW;
}

void
hakios_touch_post(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	switch (touch_wake_gate(type, finger, x, y)) {
	case WAKE_SWALLOW:
		return;
	case WAKE_TAP:
		touch_post(HAKIOS_TOUCH_DOWN, finger, x, y, true);
		touch_post(HAKIOS_TOUCH_UP, finger, x, y, true);
		break;
	default:
		touch_post(type, finger, x, y, true);
	}
	/* Paired with the GPU governor's arm, publish and recheck sequence. */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (__atomic_load_n(&hakios_gpu_gov_napping, __ATOMIC_RELAXED)) {
		wakeup(&hakios_gpu_gov_napping);
	}
}

/*
 * (2026-12-06, W8) Boot-arg touch_guard=1 (default 0): who may use /dev/hakios-touch. The node is 0666 because the
 * window server reading it is not root -- yet what goes through it is every touch on the screen, a passcode's among
 * them, and what is written to it is taken for touches. Who opens it in this port (2026-12-06):
 *   reads    backboardd (mobile; libhakios.dylib, userland inject.c input_thread), from its start; rwtouch read (root)
 *   writes   rwtouch (root: run jobs, usbsh, netsh); backboardd (mobile; inject.c: the USB keyboards' lock lights,
 *            HAKIOS_OUTPUT); bluetoothd (mobile; bt_hid=1, inject_bthid.c: Bluetooth keyboards and mice);
 *            assistivetouchd (mobile; at_home=1, inject_at.c: AssistiveTouch's Home)
 * With the switch:
 *   - one program reads, the first to open the node for reading (backboardd, at its start): a second gets EBUSY while
 *     the first lives. Two readers share the queue, each taking samples from the other (touches lost to the screen),
 *     and a second could be any application watching the passcode typed. Root is let through (rwtouch read, knowing
 *     that it takes them).
 *   - writes are root's, and those of the three daemons above -- each only as launchd's job (parent 1) run from its
 *     own file on the system volume, the path checked (they are mobile, as every application is: the user ID alone
 *     cannot tell them apart; upstream let root alone write, which here would end Bluetooth keyboards, AssistiveTouch's
 *     Home and the lock lights). Any other program's samples would be taps on whatever the screen shows -- an "Allow",
 *     a purchase: EPERM, at the open and at each write (a descriptor handed on).
 * from oosexgang/hakios-xnu-kernel common cc73dc8c: input: only root writes to /dev/hakios-touch, and one program
 * reads it (the first to open it for reading, while it lives; root aside)
 */
extern struct proc *current_proc(void);        /* (sys/vm.h's) */
static uint32_t touch_guard;            /* boot-arg touch_guard */
static int touch_reader;                /* the program reading the queue (its process ID), 0: none; touch_lock */
static uint64_t touch_reader_id;        /* ... and its proc_uniqueid() (a process ID may be used again) */
#define TOUCH_WRITERS   8
static struct {
	uint64_t id;
	int version;
} touch_writers[TOUCH_WRITERS];          /* authorised process images; touch_lock */
static unsigned touch_writers_next;

static const char *const touch_daemon_paths[] = {
	"/usr/libexec/backboardd",                                              /* the lock lights (inject.c) */
	"/usr/sbin/bluetoothd",                                                 /* bt_hid=1 (inject_bthid.c) */
	"/System/Library/CoreServices/AssistiveTouch.app/assistivetouchd",      /* at_home=1 (inject_at.c) */
};

static bool
touch_root(void)
{
	return kauth_cred_issuser(kauth_cred_get()) != 0;
}

/* One of the daemons above, as launchd started it: parent 1 and its own file. path: what it runs, for the log. */
static bool
touch_daemon(proc_t p, char *path, int size)
{
	vnode_t vp;
	int len = size;
	bool ok = false;

	path[0] = 0;
	vp = proc_getexecutablevnode(p);
	if (vp == NULLVP) {
		return false;
	}
	if (vn_getpath(vp, path, &len) != 0) {
		path[0] = 0;
	}
	vnode_put(vp);
	if (proc_ppid(p) != 1) {
		return false;
	}
	for (size_t i = 0; i < sizeof(touch_daemon_paths) / sizeof(touch_daemon_paths[0]) && !ok; i++) {
		ok = strcmp(path, touch_daemon_paths[i]) == 0;
	}
	return ok;
}

/* May this process write samples (root's credential aside)? Remembered by its unique ID once the path was checked. */
static bool
touch_writer(proc_t p)
{
	static unsigned said;
	uint64_t id = proc_uniqueid(p);
	int version = proc_pidversion(p);
	char path[128];

	lck_mtx_lock(&touch_lock);
	for (unsigned i = 0; i < TOUCH_WRITERS; i++) {
		if (id != 0 && touch_writers[i].id == id && touch_writers[i].version == version) {
			lck_mtx_unlock(&touch_lock);
			return true;
		}
	}
	lck_mtx_unlock(&touch_lock);
	if (touch_daemon(p, path, sizeof(path))) {
		lck_mtx_lock(&touch_lock);
		touch_writers[touch_writers_next++ % TOUCH_WRITERS] = (typeof(touch_writers[0])){ id, version };
		lck_mtx_unlock(&touch_lock);
		printf("hakios-touch: pid %d (%s) may write samples (touch_guard=1)\n", proc_pid(p), path);
		return true;
	}
	if (said++ < 16) {
		printf("hakios-touch: pid %d (parent %d) may not write samples: root's and three daemons' only "
		    "(touch_guard=1)\n", proc_pid(p), proc_ppid(p));
	}
	return false;
}

static int
touch_open(__unused dev_t dev, int flags, __unused int devtype, struct proc *p)
{
	int me = proc_pid(p), held = 0, error = 0;
	uint64_t my_id = proc_uniqueid(p);

	if (!touch_guard || touch_root()) {
		return 0;
	}
	if ((flags & FWRITE) != 0 && !touch_writer(p)) {
		return EPERM;
	}
	if ((flags & FREAD) == 0) {
		return 0;
	}
	lck_mtx_lock(&touch_lock);
	if (touch_reader != 0 && touch_reader_id != my_id) {
		proc_t reader = proc_find(touch_reader);

		if (reader != PROC_NULL) {
			if (proc_uniqueid(reader) == touch_reader_id) {
				held = touch_reader;
				error = EBUSY;
			}
			proc_rele(reader);
		}
	}
	if (error == 0) {
		/* (the one before gone: its process ended without the node's last close -- a writer may hold it open) */
		touch_reader = me;
		touch_reader_id = my_id;
	}
	lck_mtx_unlock(&touch_lock);
	if (error != 0) {
		printf("hakios-touch: pid %d may not read the touches: pid %d does (touch_guard=1)\n", me, held);
	} else {
		printf("hakios-touch: pid %d reads the touches (touch_guard=1)\n", me);
	}
	return error;
}

/* (the node's last close: nobody has it open any more) */
static int
touch_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	lck_mtx_lock(&touch_lock);
	touch_reader = 0;
	touch_reader_id = 0;
	lck_mtx_unlock(&touch_lock);
	return 0;
}

static int
touch_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_touch t;
	int error = 0, moved = 0;

	/* a buffer smaller than one record can never be served: say so, instead of blocking for data and then returning 0 (end of file) */
	if (uio_resid(uio) == 0) {
		return 0;
	}
	if (uio_resid(uio) < (user_ssize_t)sizeof(t)) {
		return EINVAL;
	}
	lck_mtx_lock(&touch_lock);
	while (touch_head == touch_tail) {
		error = msleep(&touch_queue, &touch_lock, PZERO | PCATCH, "hakios-touch", NULL);
		if (error) {
			lck_mtx_unlock(&touch_lock);
			return error;
		}
	}
	while (touch_head != touch_tail && uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		t = touch_queue[touch_head++ % TOUCH_QUEUE];
		lck_mtx_unlock(&touch_lock);
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		lck_mtx_lock(&touch_lock);
		if (error) {
			/* the copy-out failed: put the record back at the head so a lost DOWN or UP does not leave a finger stuck (only if the ring still has room for it) */
			if (touch_tail - touch_head < TOUCH_QUEUE) {
				touch_queue[--touch_head % TOUCH_QUEUE] = t;
			}
			break;
		}
		moved++;
	}
	lck_mtx_unlock(&touch_lock);
	return moved ? 0 : error;
}

static int
touch_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_touch t;
	int error = 0;

	if (touch_guard && !touch_root() && !touch_writer(current_proc())) {
		return EPERM;           /* (touch_guard=1; also for a descriptor root or a daemon opened and handed on) */
	}
	while (uio_resid(uio) >= (user_ssize_t)sizeof(t)) {
		error = uiomove((caddr_t)&t, sizeof(t), uio);
		if (error) {
			break;
		}
		if (t.type == HAKIOS_OUTPUT) {
			if (t.finger != HAKIOS_OUTPUT_USB_LEDS) {
				return EINVAL;
			}
			hakios_usbhid_set_leds(t.x);
			continue;
		}
		if (t.type < HAKIOS_TOUCH_DOWN || t.type > HAKIOS_BUTTON_UP) {
			return EINVAL;
		}
		touch_post(t.type, t.finger, t.x, t.y, false);
	}
	return error;
}

static const struct cdevsw touch_cdevsw = {
	.d_open = touch_open, .d_close = touch_close, .d_read = touch_read, .d_write = touch_write,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

/*
 * screen_capture=1  Enable read-only /dev/hakios-screen for root on Munch (default off).
 * loader_leave=1  Let root write 1 to kern.hakios.leave to return to the loader (default off).
 *
 * The capture format is HKSCREEN followed by six little-endian words: version 1,
 * width, height, byte stride, two zeros. The scan-out follows as stride * height bytes.
 */
#define SCREEN_DISPLAY_LO   0x9c000000ULL
#define SCREEN_DISPLAY_HI   0x9e400000ULL
#define SCREEN_SLOT_BYTES   0xc80000ULL
#define SCREEN_SLOT_LIMIT   0xc0000000ULL
#define SCREEN_HEADER_BYTES 32

extern bool hakios_munch_screen_source(uint64_t *, uint32_t *, uint32_t *, uint32_t *) __attribute__((weak));
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern unsigned long gPhysBase, gPhysSize;

static vm_offset_t screen_display, screen_slots;
static uint64_t screen_slot_base, screen_slot_count;
static LCK_MTX_DECLARE(screen_lock, &touch_lck_grp);
static struct {
	vm_offset_t frame;
	uint32_t width, height, stride;
} shot;

static bool
screen_span(uint64_t phys, uint64_t bytes, uint64_t base, uint64_t span)
{
	return phys >= base && bytes <= span && phys - base <= span - bytes;
}

static vm_offset_t
screen_frame(uint32_t *width, uint32_t *height, uint32_t *stride)
{
	uint64_t phys;

	if (!hakios_munch_screen_source(&phys, width, height, stride) || (phys & 3) != 0 ||
	    *width == 0 || *height == 0 || (*stride & 3) != 0 || (uint64_t)*stride < (uint64_t)*width * 4) {
		return 0;
	}
	uint64_t bytes = (uint64_t)*stride * *height;
	if (screen_display != 0 && screen_span(phys, bytes, SCREEN_DISPLAY_LO, SCREEN_DISPLAY_HI - SCREEN_DISPLAY_LO)) {
		return screen_display + (vm_offset_t)(phys - SCREEN_DISPLAY_LO);
	}
	if (screen_slots != 0 && phys >= screen_slot_base) {
		uint64_t slot = (phys - screen_slot_base) / SCREEN_SLOT_BYTES;
		if (slot < screen_slot_count && screen_span(phys, bytes,
		    screen_slot_base + slot * SCREEN_SLOT_BYTES, SCREEN_SLOT_BYTES)) {
			return screen_slots + (vm_offset_t)(phys - screen_slot_base);
		}
	}
	return 0;
}

static int
screen_open(__unused dev_t dev, int flags, __unused int type, struct proc *p)
{
	int error = proc_suser(p);

	if (error != 0 || (flags & FWRITE) != 0) {
		return error != 0 ? error : EACCES;
	}
	lck_mtx_lock(&screen_lock);
	if (shot.frame != 0) {
		error = EBUSY;
	} else if ((shot.frame = screen_frame(&shot.width, &shot.height, &shot.stride)) == 0) {
		error = ENXIO;
	}
	lck_mtx_unlock(&screen_lock);
	return error;
}

static int
screen_close(__unused dev_t dev, __unused int flags, __unused int mode, __unused struct proc *p)
{
	lck_mtx_lock(&screen_lock);
	shot.frame = 0;
	lck_mtx_unlock(&screen_lock);
	return 0;
}

static int
screen_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int error = 0;

	lck_mtx_lock(&screen_lock);
	if (shot.frame == 0 || uio_offset(uio) < 0) {
		lck_mtx_unlock(&screen_lock);
		return EINVAL;
	}
	uint32_t header[SCREEN_HEADER_BYTES / 4] = { 0, 0, 1, shot.width, shot.height, shot.stride, 0, 0 };
	uint64_t total = sizeof(header) + (uint64_t)shot.stride * shot.height;

	memcpy(header, "HKSCREEN", 8);
	while (error == 0 && uio_resid(uio) > 0 && (uint64_t)uio_offset(uio) < total) {
		uint64_t offset = (uint64_t)uio_offset(uio);
		if (offset < sizeof(header)) {
			error = uiomove((char *)header + offset, (int)MIN((uint64_t)uio_resid(uio), sizeof(header) - offset), uio);
		} else {
			uint64_t count = MIN((uint64_t)uio_resid(uio), MIN(total - offset, 65536));
			error = uiomove((char *)(shot.frame + (vm_offset_t)(offset - sizeof(header))), (int)count, uio);
		}
	}
	lck_mtx_unlock(&screen_lock);
	return error;
}

static const struct cdevsw screen_cdevsw = {
	.d_open = screen_open, .d_close = screen_close, .d_read = screen_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
screen_init(void)
{
	uint32_t enabled = 0;
	PE_parse_boot_argn("screen_capture", &enabled, sizeof(enabled));
	if (enabled != 1 || hakios_munch_screen_source == NULL) {
		return;
	}

	screen_display = ml_io_map_unmappable(SCREEN_DISPLAY_LO, SCREEN_DISPLAY_HI - SCREEN_DISPLAY_LO, VM_WIMG_WCOMB);
	DTEntry chosen;
	const void *property;
	unsigned int size;
	uint64_t range[2];

	/* Only the loader's EFI reservation is eligible. Bare fb_slots_pa overrides are ignored. */
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    SecureDTGetProperty(chosen, "hakios-screen-slots", &property, &size) == kSuccess && size == sizeof(range)) {
		memcpy(range, property, sizeof(range));
		uint64_t base = range[0], count = range[1];
		if (base != 0 && (base & 0xffff) == 0 && count > 0 && count <= 2 && base <= SCREEN_SLOT_LIMIT - count * SCREEN_SLOT_BYTES) {
			uint64_t bytes = count * SCREEN_SLOT_BYTES, end = base + bytes;
			if (!(base < SCREEN_DISPLAY_HI && end > SCREEN_DISPLAY_LO) &&
			    !(base < (uint64_t)gPhysBase + gPhysSize && end > gPhysBase)) {
				screen_slots = ml_io_map_unmappable((vm_offset_t)base, (vm_size_t)bytes, VM_WIMG_WCOMB);
				screen_slot_base = base;
				screen_slot_count = count;
			}
		}
	}
	if (screen_display == 0 && screen_slots == 0) {
		hakios_tl("hakios-screen: scan-out ranges could not be mapped\n");
		return;
	}
	int major = cdevsw_add(-1, &screen_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "hakios-screen") == NULL) {
		hakios_tl("hakios-screen: cannot create the device\n");
		return;
	}
	hakios_tl("hakios-screen: capture available (loader slots %u)\n", screen_slots != 0 ? (unsigned)screen_slot_count : 0);
}

static thread_call_t leave_call;

static void
leave_elapsed(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	hakios_tl("\n--- sysctl kern.hakios.leave=1: back to the loader ---\n");
	loader_return_manual();
}

static int
leave_sysctl(struct sysctl_oid *oidp, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	int value = 0;

	if (leave_call == NULL) {
		return ENOTSUP;
	}
	int error = sysctl_handle_int(oidp, &value, 0, req);
	if (error != 0 || req->newptr == USER_ADDR_NULL) {
		return error;
	}
	if (value != 1) {
		return EINVAL;
	}
	(void)thread_call_enter(leave_call);
	return 0;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, leave, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, leave_sysctl, "I", "Write 1 to return to the loader (loader_leave=1)");


/* Ported from xiongnemo/hakios-alioth b2bd9d7 overlays/xnu/files/bsd/dev/hakios.input.c. */
uint32_t hakios_touch_dark_idle;
static int
touch_dark_idle_sysctl SYSCTL_HANDLER_ARGS
{
	int value = __atomic_load_n(&hakios_touch_dark_idle, __ATOMIC_RELAXED);
	int error = sysctl_handle_int(oidp, &value, 0, req);

	if (error == 0 && req->newptr != USER_ADDR_NULL) {
		__atomic_store_n(&hakios_touch_dark_idle, value == 1, __ATOMIC_RELEASE);
		wakeup(&hakios_touch_dark_idle);
	}
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, touch_dark_idle, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, touch_dark_idle_sysctl, "I", "1: backboardd has requested no touch");

extern void hakios_nfc_init(void) __attribute__((weak));

void
hakios_input_init(void)
{
	int major = cdevsw_add(-1, &touch_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-touch") == NULL) {
		printf("hakios-touch: cannot create the device\n");
	}
	PE_parse_boot_argn("touch_guard", &touch_guard, sizeof(touch_guard));
	if (touch_guard) {
		printf("hakios-touch: touch_guard=1: one reader; writes root's, backboardd's, bluetoothd's and "
		    "assistivetouchd's only\n");
	}
	{
		if (hakios_munch_panel_dark != NULL) {
			touch_wake = 3;
		}
		PE_parse_boot_argn("touch_wake", &touch_wake, sizeof(touch_wake));
		if (touch_wake > 3) {
			touch_wake = hakios_munch_panel_dark != NULL ? 3 : 1;
		}
		printf("hakios-touch: touch_wake=%u\n", touch_wake);
		/* the five-finger way out: off unless touch_exit=1 (in daily use a five-finger grab ended iOS; 20 November) */
		uint32_t touch_exit = 0;

		PE_parse_boot_argn("touch_exit", &touch_exit, sizeof(touch_exit));
		exit_call = touch_exit != 0 ? thread_call_allocate(exit_hold_elapsed, NULL) : NULL;
	}
	uint32_t loader_leave = 0;
	if (PE_parse_boot_argn("loader_leave", &loader_leave, sizeof(loader_leave)) && loader_leave != 0) {
		leave_call = thread_call_allocate_with_options(leave_elapsed, NULL, THREAD_CALL_PRIORITY_USER, THREAD_CALL_OPTIONS_ONCE);
	}
	screen_init();
	uint32_t sync = 0;

	PE_parse_boot_argn("touch_sync", &sync, sizeof(sync));
	if (sync != 0 && hakios_display_next_te != NULL) {
		PE_parse_boot_argn("touch_sync_lead", &touch_sync_lead, sizeof(touch_sync_lead));
		touch_sync_call = thread_call_allocate_with_options(touch_sync_elapsed, NULL,
		    THREAD_CALL_PRIORITY_USER, THREAD_CALL_OPTIONS_ONCE);
	}
	last_activity = mach_absolute_time();
	autolock_call = thread_call_allocate(autolock_check, NULL);
	autolock_check(NULL, NULL);
	hakios_cpufreq_init();
	hakios_virtio_input_init();
	hakios_goodix_init();
	if (hakios_nfc_init != NULL) {
		hakios_nfc_init();
	}
	hakios_buttons_init();
	hakios_otg_init();
	hakios_battery_init();
	hakios_ufs_init();
	hakios_net_init();
	hakios_adreno_init();
	hakios_wifi_init();
	hakios_adsp_init();
	if (hakios_slpi_init != NULL) {
		hakios_slpi_init();     /* (slpi=1: the POCO F4's sensor DSP, devices/munch/drivers/sensors) */
	}
	hakios_mpss_init();
}
