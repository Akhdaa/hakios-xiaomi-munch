/* Ported from xiongnemo/hakios-alioth 52284ee (devices/redmi-k40/overlays/xnu/files/bsd/sys/hakios.idle.h), APSL 2.0. */
/*
 * Idle preset and measured intervals adapted from xiongnemo/hakios-alioth.
 * Ported from xiongnemo/hakios-alioth 3680df1 (devices/redmi-k40/overlays/xnu/files/bsd/sys/hakios.idle.h), APSL 2.0.
 */
#ifndef _SYS_HAKIOS_IDLE_H_
#define _SYS_HAKIOS_IDLE_H_

#include <stdint.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>
#include <sys/hakios.version.h>

/* Intervals in milliseconds. Each driver's existing limits still apply. */
#define HAKIOS_IDLE_GLINK       10
#define HAKIOS_IDLE_WIFI        4
#define HAKIOS_IDLE_SOUND       100
#define HAKIOS_IDLE_BT          10
#define HAKIOS_IDLE_MDM         10
#define HAKIOS_IDLE_WIFI_WQ     1000
#define HAKIOS_IDLE_HAPTIC      100
#define HAKIOS_IDLE_FEED        20
#define HAKIOS_IDLE_NET         1000
#define HAKIOS_IDLE_MIC         100
#define HAKIOS_IDLE_TORCH       100

#define HAKIOS_IDLE_FOLLOW      2       /* Quick polls after audio DSP traffic. */

/*
 * (2026-11-26, WEEK-1121 N31) boot-arg glink_irq=1, with glink_idle (idle_set's): IPCC's interrupt wakes the audio and
 * sensor DSPs' link threads (hakios.adsp.c, hakios.slpi.c; the shared part in hakios.ipcc.c).
 */
#define HAKIOS_IPCC_ADSP                0u
#define HAKIOS_IPCC_SLPI                1u
#define HAKIOS_IPCC_ON                  2u      /* hakios_ipcc_irq.state: taken (0 not tried, 1 being taken, 3 not / given up) */
#define GLINK_IRQ_WAIT_MS               1000u   /* a link's longest wait while the interrupt is unmasked */
struct hakios_ipcc_irq {
	volatile uint32_t state;
	volatile uint32_t armed;                /* mask/rearm state */
	volatile uint32_t count;                /* interrupts so far */
	volatile uint32_t rings;                /* the rings both links heard and cleared so far */
	void *volatile event[2];                /* what each link waits on (HAKIOS_IPCC_*); NULL: none */
	uintptr_t ipcc;                         /* IPCC's registers, as the first link mapped them (never unmapped) */
};
struct hakios_ipcc_link {                /* a link thread's own view of it */
	const char *name;
	unsigned who;
	int on;                                 /* joined: it waits for the interrupt */
	int long_wait, quiet_wait;              /* this wait GLINK_IRQ_WAIT_MS; and no interrupt ended it */
	uint32_t irqs, missed, looks, waits, rang, minutes, second_from, second_rings;
	uint64_t minute_at, second_at;
};
int hakios_ipcc_join(struct hakios_ipcc_link *l, void *event, uintptr_t ipcc);
int hakios_ipcc_kick_wanted(unsigned who);
uint32_t hakios_ipcc_wait(struct hakios_ipcc_link *l);
int hakios_ipcc_rang(const struct hakios_ipcc_link *l);
void hakios_ipcc_begin(struct hakios_ipcc_link *l, int timed_out);
void hakios_ipcc_looked(struct hakios_ipcc_link *l, uint32_t received, uint32_t rang, int kicked);
void hakios_ipcc_leave(unsigned who);
void hakios_ipcc_quiesce(void);

/* An explicit argument, including zero, takes precedence. */
static inline int
hakios_idle_arg(const char *name, uint32_t *value, uint32_t measured)
{
	uint32_t set = 0;

	if (PE_parse_boot_argn(name, value, sizeof(*value))) {
		return 1;
	}
	/* b0b440c makes the measured preset default on for the ported set. */
	if (hakios_soc_is("sm8250") &&
	    (strcmp(name, "glink_idle") == 0 || strcmp(name, "glink_follow") == 0 ||
	    strcmp(name, "wifi_idle") == 0 || strcmp(name, "wifi_wq_idle") == 0 ||
	    strcmp(name, "bt_idle") == 0 || strcmp(name, "mdm_idle") == 0 ||
	    strcmp(name, "sound_idle") == 0 || strcmp(name, "sound_feed_wait") == 0)) {
		set = 1;
		(void)PE_parse_boot_argn("idle_set", &set, sizeof(set));
	} else {
		set = PE_parse_boot_argn("idle_set", &set, sizeof(set)) && set == 1;
	}
	if (set != 0) {
		*value = measured;
		return 1;
	}
	return 0;
}

#endif
