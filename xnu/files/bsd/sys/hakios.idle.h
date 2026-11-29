/*
 * Idle preset and measured intervals adapted from xiongnemo/hakios-alioth.
 * Ported from xiongnemo/hakios-alioth 3680df1 (devices/redmi-k40/overlays/xnu/files/bsd/sys/hakios.idle.h), APSL 2.0.
 */
#ifndef _SYS_HAKIOS_IDLE_H_
#define _SYS_HAKIOS_IDLE_H_

#include <stdint.h>
#include <pexpert/pexpert.h>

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

/* An explicit argument, including zero, takes precedence. */
static inline int
hakios_idle_arg(const char *name, uint32_t *value, uint32_t measured)
{
	uint32_t set = 0;

	if (PE_parse_boot_argn(name, value, sizeof(*value))) {
		return 1;
	}
	if (PE_parse_boot_argn("idle_set", &set, sizeof(set)) && set == 1) {
		*value = measured;
		return 1;
	}
	return 0;
}

#endif
