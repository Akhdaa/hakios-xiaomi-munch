/*
 * SPDX-License-Identifier: APSL-2.0
 * Read-only X55 SIM and NAS status for the POCO F4.
 * Follows JopangJovan/hackios-xnu-kernel-umi's status projection and
 * printlndarling/hakios-thyme's per-subscription NAS clients.
 * Standby RSSI projection follows the Munch NAS 0x20 observation.
 */
#ifndef _SYS_HAKIOS_MUNCH_SIM_H_
#define _SYS_HAKIOS_MUNCH_SIM_H_

#include <stdint.h>

#define X55_SIM_STATUS_SYSCTL "kern.hakios.munch_sim_status"
#define X55_SIM_STATUS_VERSION 1
#define X55_SIM_LINES 2
#define X55_SIM_RSRP 1
#define X55_SIM_RSRQ 2
#define X55_SIM_SINR 4

enum x55_sim_card {
	X55_SIM_UNKNOWN, X55_SIM_ABSENT, X55_SIM_INITIALIZING, X55_SIM_READY,
	X55_SIM_PIN, X55_SIM_PUK, X55_SIM_ERROR,
};

enum x55_sim_roaming {
	X55_SIM_ROAM_UNKNOWN, X55_SIM_ROAM_HOME, X55_SIM_ROAM_AWAY,
};

struct x55_sim_signal {
	int16_t rsrp;       /* dBm */
	int16_t rsrq;       /* dB */
	int16_t sinr_tenth; /* 0.1 dB, QMI SNR */
	uint16_t valid;     /* X55_SIM_RSRP, X55_SIM_RSRQ, X55_SIM_SINR */
};

struct x55_sim_line {
	struct x55_sim_signal lte, nr;
	uint8_t slot;       /* 1-based UIM logical slot, zero when unknown */
	uint8_t nas_bound;
	uint8_t registration; /* QMI NAS Serving System, 0xff until sampled */
	uint8_t cs_attach, ps_attach;
	uint8_t registered; /* Serving System or full usable LTE/NR System Info */
	uint8_t radio;      /* QMI NAS interface, 8 LTE and 12 NR */
	uint8_t bars;
	char operator_name[64];
};

struct x55_sim_status {
	uint32_t version;
	uint8_t active, selected; /* selected NAS subscription, 1-based, or zero */
	uint8_t card[X55_SIM_LINES];
	uint8_t present_mask;
	uint8_t roaming[X55_SIM_LINES]; /* Per NAS subscription, zero in older snapshots. */
	uint8_t coarse_mask; /* Per NAS subscription, zero in older snapshots. */
	struct x55_sim_line line[X55_SIM_LINES]; /* primary and secondary GW */
};

#endif
