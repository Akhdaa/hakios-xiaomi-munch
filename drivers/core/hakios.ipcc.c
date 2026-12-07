/* Ported from xiongnemo/hakios-alioth 52284ee (devices/redmi-k40/overlays/xnu/files/bsd/dev/hakios.slpi.c), APSL 2.0. */
#include <sys/hakios.idle.h>
#include <sys/hakios.version.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <os/atomic_private.h>
#include <libkern/libkern.h>

/*
 * (2026-11-26, WEEK-1121 N31) boot-arg glink_irq=1, with glink_idle (idle_set's): IPCC's interrupt -- Munch DT
 * qcom,ipcc@408000, GIC SPI 229 = INTID 261, level, which nobody took -- wakes the audio and sensor DSPs' link threads.
 * One line for every client's rings: its handler masks it and wakes the link whose ring IPCC names; a link that has
 * heard and cleared its own rings unmasks it once IPCC names nobody, or wakes the other link when IPCC names that one's
 * ring. While it is unmasked, and once one has come, a link waits up to GLINK_IRQ_WAIT_MS between looks (a message of
 * ours no longer wakes it then: the answer rings; the interrupt ends the wait); while it is masked, or until the first
 * has come, the looks are glink_idle's as before (the interrupt ends those waits too). Given up for good -- glink_idle's
 * looks -- on: a ring a whole wait found without an interrupt, GLINK_IRQ_MISSES times in a minute; more than
 * GLINK_IRQ_STORM interrupts without a ring in a second (and more than rings); a ring of a client neither link listens
 * to; no interrupt in the first minute though rings came. Masked when both links have stopped (dsp_shutdown()).
 * 0 / absent, the default: not taken, as before.
 */
#define IPCC_RECEIVED           0x10
#define IPCC_NOBODY             0xffffffffu
#define IPCC_SLPI               4u
#define IPCC_IRQ_SPI            261u
#define IPCC_LPASS_CLIENT       3u              /* (hakios.adsp.c's IPCC_LPASS) */
#define GLINK_IRQ_MISSES        3u
#define GLINK_IRQ_STORM         2000u
#define GLINK_IRQ_MINUTES       12u             /* a line a minute for the first ones (the census comes at ~10) */

enum ipcc_mask_state {
	IPCC_MASKED,
	IPCC_ARMING,
	IPCC_ARMED,
	IPCC_MASKING,
};
static struct hakios_ipcc_irq hakios_ipcc_irq;
static LCK_GRP_DECLARE(ipcc_lock_group, "hakios-ipcc");
static LCK_SPIN_DECLARE(ipcc_lock, &ipcc_lock_group);

static uint32_t
ipcc_received(uintptr_t base)
{
	uint32_t value;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (value) : "r" (base + IPCC_RECEIVED) : "memory");
	return value;
}

static uint64_t
now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_USEC;
}

extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid),
    void *context);
extern void gic_v3_spi_mask(uint32_t intid);
extern void gic_v3_spi_unmask(uint32_t intid);

/* the link a word of IPCC_RECEIVED's names (HAKIOS_IPCC_*); 2: neither (nobody, or another client) */
static unsigned
ipcc_link_of(uint32_t received)
{
	return received == IPCC_NOBODY ? 2u : (received >> 16) == IPCC_LPASS_CLIENT ? HAKIOS_IPCC_ADSP :
	       (received >> 16) == IPCC_SLPI ? HAKIOS_IPCC_SLPI : 2u;
}

/*
 * In interrupt context: masked (it is level-triggered, and stays up until each ring is cleared), and the link whose
 * ring IPCC names told -- both when it names neither's or that one's link is down. (11-26 run 124725: telling both
 * woke the sensor link with every one of the audio DSP's 100 rings a second, 91 -> 100 wakes a second.) A link that
 * finds the other's ring behind its own wakes that one (hakios_ipcc_looked()).
 */
static void
ipcc_irq_arrived(__unused void *context, __unused uint32_t intid)
{
	unsigned only = ipcc_link_of(ipcc_received(hakios_ipcc_irq.ipcc));

	/* A forced loader return can park a CPU holding ipcc_lock. */
	os_atomic_store(&hakios_ipcc_irq.armed, IPCC_MASKING, release);
	gic_v3_spi_mask(IPCC_IRQ_SPI);
	os_atomic_inc(&hakios_ipcc_irq.count, relaxed);
	os_atomic_store(&hakios_ipcc_irq.armed, IPCC_MASKED, release);
	if (only < 2u && hakios_ipcc_irq.event[only] == NULL) {
		only = 2u;
	}
	for (unsigned w = 0; w < 2; w++) {
		void *event = hakios_ipcc_irq.event[w];

		if (event != NULL && (only == 2u || only == w)) {
			thread_wakeup((event_t)event);
		}
	}
}

/*
 * A message of ours sent (link_wake()): its thread needs no wake while it waits for the interrupt -- the DSP's answer,
 * and the write-done of a send nobody waits on, ring. (11-26 run 124725: the feeder's 50 sends a second were a third
 * of the audio link's 150 wakes.) 1: wake it, as before.
 */
int
hakios_ipcc_kick_wanted(unsigned who)
{
	return !(hakios_ipcc_irq.state == HAKIOS_IPCC_ON &&
	       os_atomic_load(&hakios_ipcc_irq.armed, acquire) == IPCC_ARMED && hakios_ipcc_irq.count != 0 &&
	       hakios_ipcc_irq.event[who] != NULL);
}

static void
ipcc_give_up(const struct hakios_ipcc_link *l, const char *why, uint32_t what)
{
	bool enabled = ml_set_interrupts_enabled(FALSE);
	lck_spin_lock(&ipcc_lock);
	bool stopped = os_atomic_cmpxchg(&hakios_ipcc_irq.state, HAKIOS_IPCC_ON, 3u, acq_rel);

	if (stopped) {
		gic_v3_spi_mask(IPCC_IRQ_SPI);
		os_atomic_store(&hakios_ipcc_irq.armed, IPCC_MASKED, release);
	}
	lck_spin_unlock(&ipcc_lock);
	ml_set_interrupts_enabled(enabled);
	if (stopped) {
		for (unsigned who = 0; who < 2; who++) {
			void *event = hakios_ipcc_irq.event[who];

			if (event != NULL) {
				thread_wakeup((event_t)event);
			}
		}
		printf("%s: link: glink_irq: %s (%#x; %u interrupts): given up, glink_idle's looks\n", l->name, why, what,
		    hakios_ipcc_irq.count);
	}
}

/* A link's thread starts: with glink_irq=1 the interrupt is taken on the first one's join. 1: it waits for it. */
int
hakios_ipcc_join(struct hakios_ipcc_link *l, void *event, uintptr_t ipcc)
{
	uint32_t want = 0;

	if (!PE_parse_boot_argn("glink_irq", &want, sizeof(want)) || want == 0 || ipcc == 0 || !hakios_soc_is("sm8250")) {
		return 0;
	}
	hakios_ipcc_irq.event[l->who] = event;          /* (before the interrupt is on: an early one wakes it too) */
	if (os_atomic_cmpxchg(&hakios_ipcc_irq.state, 0u, 1u, acq_rel)) {
		kern_return_t kr;

		hakios_ipcc_irq.ipcc = ipcc;            /* (read by the handler) */
		os_atomic_store(&hakios_ipcc_irq.armed, IPCC_ARMED, release);
		kr = gic_v3_spi_attach(IPCC_IRQ_SPI, false, ipcc_irq_arrived, NULL);
		printf("%s: link: glink_irq: INTID %u (IPCC) %s (%d); IPCC names %#x\n", l->name, IPCC_IRQ_SPI,
		    kr == KERN_SUCCESS ? "taken" : "NOT TAKEN: glink_idle's looks", kr, ipcc_received(ipcc));
		hakios_ipcc_irq.state = kr == KERN_SUCCESS ? HAKIOS_IPCC_ON : 3u;
	}
	for (unsigned ms = 0; ms < 1000 && hakios_ipcc_irq.state == 1u; ms++) {
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	if (hakios_ipcc_irq.state != HAKIOS_IPCC_ON) {
		hakios_ipcc_irq.event[l->who] = NULL;
		return 0;
	}
	l->minute_at = l->second_at = now_us();
	l->irqs = l->second_from = hakios_ipcc_irq.count;
	l->second_rings = hakios_ipcc_irq.rings;
	printf("%s: link: waits up to %u ms while IPCC's interrupt is on (glink_irq)\n", l->name, GLINK_IRQ_WAIT_MS);
	return l->on = 1;
}

/* Before a wait: GLINK_IRQ_WAIT_MS while the interrupt is unmasked and once one has come; else 0 (glink_idle's look). */
uint32_t
hakios_ipcc_wait(struct hakios_ipcc_link *l)
{
	if (hakios_ipcc_irq.state != HAKIOS_IPCC_ON) {
		l->on = 0;
	}
	l->long_wait = l->on && os_atomic_load(&hakios_ipcc_irq.armed, acquire) == IPCC_ARMED && hakios_ipcc_irq.count != 0;
	return l->long_wait ? GLINK_IRQ_WAIT_MS : 0;
}

/* Armed for a wait: an interrupt since the last look ends it before it begins. */
int
hakios_ipcc_rang(const struct hakios_ipcc_link *l)
{
	return l->on && hakios_ipcc_irq.count != l->irqs;
}

/* After the wait, before the look. */
void
hakios_ipcc_begin(struct hakios_ipcc_link *l, int timed_out)
{
	uint32_t count = hakios_ipcc_irq.count;

	l->quiet_wait = l->long_wait && timed_out && count == l->irqs;
	l->irqs = count;
	l->looks++;
	l->waits += l->long_wait != 0;
}

/* After its doorbells: `received', what IPCC names now; `rang', its own rings this look; `kicked', a message of ours. */
void
hakios_ipcc_looked(struct hakios_ipcc_link *l, uint32_t received, uint32_t rang, int kicked)
{
	uint64_t now;

	if (!l->on || hakios_ipcc_irq.state != HAKIOS_IPCC_ON) {
		return;
	}
	l->rang += rang != 0;
	if (rang != 0) {
		os_atomic_add(&hakios_ipcc_irq.rings, rang, relaxed);
	}
	/* (a ring that came during the look itself interrupts by now: not a miss) */
	if (rang && l->quiet_wait && !kicked && hakios_ipcc_irq.count == l->irqs && ++l->missed >= GLINK_IRQ_MISSES) {
		ipcc_give_up(l, "rings came in whole waits without an interrupt, in a minute", received);
		return;
	}
	if (os_atomic_load(&hakios_ipcc_irq.armed, acquire) != IPCC_ARMED) {
		unsigned other = ipcc_link_of(received);

		if (received == IPCC_NOBODY) {
			bool enabled = ml_set_interrupts_enabled(FALSE);
			lck_spin_lock(&ipcc_lock);
			if (hakios_ipcc_irq.state == HAKIOS_IPCC_ON &&
			    (hakios_ipcc_irq.event[0] != NULL || hakios_ipcc_irq.event[1] != NULL) &&
			    ipcc_received(hakios_ipcc_irq.ipcc) == IPCC_NOBODY &&
			    os_atomic_cmpxchg(&hakios_ipcc_irq.armed, IPCC_MASKED, IPCC_ARMING, acq_rel)) {
				gic_v3_spi_unmask(IPCC_IRQ_SPI);
				/* A previously acknowledged IRQ can still arrive while rearming. */
				if (!os_atomic_cmpxchg(&hakios_ipcc_irq.armed, IPCC_ARMING, IPCC_ARMED, acq_rel)) {
					gic_v3_spi_mask(IPCC_IRQ_SPI);
				}
			}
			lck_spin_unlock(&ipcc_lock);
			ml_set_interrupts_enabled(enabled);
		} else if (other == 2u) {
			ipcc_give_up(l, "a ring of a client neither link listens to", received);
			return;
		} else if (other != l->who) {
			void *event = hakios_ipcc_irq.event[other];

			if (event != NULL) {
				thread_wakeup((event_t)event);
			}
		}
		/* (else its own, come during the look: the next look soon; or the other DSP's while that link is down -- its
		 * stop, run 124725: masked, glink_idle's looks, until that link is back and has cleared it) */
	}
	now = now_us();
	if (now - l->second_at >= 1000000) {
		/* (11-26 run 122143: the sensor DSP's start answers ~2,350 calls in a second, each with a ring: not a storm) */
		uint32_t irqs = l->irqs - l->second_from, rings = hakios_ipcc_irq.rings - l->second_rings;
		uint32_t empty = irqs > rings ? irqs - rings : 0;

		if (empty > GLINK_IRQ_STORM && empty > rings) {
			ipcc_give_up(l, "an interrupt storm: more interrupts than rings in a second", empty);
			return;
		}
		l->second_at = now;
		l->second_from = l->irqs;
		l->second_rings = hakios_ipcc_irq.rings;
	}
	if (now - l->minute_at >= 60000000) {
		if (l->minutes == 0 && hakios_ipcc_irq.count == 0 && l->rang != 0) {
			ipcc_give_up(l, "no interrupt in the first minute, though rings came", l->rang);
			return;
		}
		if (l->minutes < GLINK_IRQ_MINUTES) {
			printf("%s: link: glink_irq: minute %u: %u looks, %u of them after a long wait, %u with rings; %u interrupts "
			    "and %u rings in all, %u missed this minute\n", l->name, l->minutes + 1, l->looks, l->waits, l->rang,
			    hakios_ipcc_irq.count, hakios_ipcc_irq.rings, l->missed);
		}
		l->minutes++;
		l->minute_at = now;
		l->looks = l->waits = l->rang = l->missed = 0;
	}
}

/* A link stops (dsp_shutdown(), leaving included): no longer woken; masked when neither waits for it. */
void
hakios_ipcc_leave(unsigned who)
{
	if (hakios_ipcc_irq.event[who] == NULL) {
		return;
	}
	bool enabled = ml_set_interrupts_enabled(FALSE);
	lck_spin_lock(&ipcc_lock);
	hakios_ipcc_irq.event[who] = NULL;
	if (hakios_ipcc_irq.event[0] == NULL && hakios_ipcc_irq.event[1] == NULL && hakios_ipcc_irq.state == HAKIOS_IPCC_ON) {
		gic_v3_spi_mask(IPCC_IRQ_SPI);
		os_atomic_store(&hakios_ipcc_irq.armed, IPCC_MASKED, release);
	}
	lck_spin_unlock(&ipcc_lock);
	ml_set_interrupts_enabled(enabled);
}

/* Loader return may have parked a CPU holding ipcc_lock. Only mask our line. */
void
hakios_ipcc_quiesce(void)
{
	if (os_atomic_cmpxchg(&hakios_ipcc_irq.state, HAKIOS_IPCC_ON, 3u, acq_rel)) {
		gic_v3_spi_mask(IPCC_IRQ_SPI);
		os_atomic_store(&hakios_ipcc_irq.armed, IPCC_MASKED, release);
	}
}
