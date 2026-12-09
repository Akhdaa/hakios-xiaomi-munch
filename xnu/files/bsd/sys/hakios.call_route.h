/* Based on xiongnemo/hakios-alioth c370eeb and 0cdc7a6, call audio by @otaviomorais (issue #7). */
/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef HAKIOS_CALL_ROUTE_H
#define HAKIOS_CALL_ROUTE_H

#include <stdint.h>

#define HAKIOS_CALL_ROUTE_SYSCTL "kern.hakios.call_audio_route"

/* On read: generation 0 means idle, route -1 means hardware not yet ready.
 * On write: the generation of the call being shown, and route 0 or 1. */
struct hakios_call_route {
	uint32_t generation;
	int32_t route;
};

#endif
