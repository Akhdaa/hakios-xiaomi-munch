/*
 * SPDX-License-Identifier: MIT
 * Status projection follows JopangJovan/hackios-xnu-kernel-umi's
 * umi_commcenter_state.m (MIT).
 */
#ifndef HAKIOS_USERLAND_MUNCH_SIM_STATUS_H
#define HAKIOS_USERLAND_MUNCH_SIM_STATUS_H

#include <stdbool.h>
#include <sys/sysctl.h>
#include "../../xnu/files/bsd/sys/hakios.munch_sim.h"

static inline bool
read_munch_sim_status(struct x55_sim_status *status)
{
	size_t size = sizeof(*status);

	return sysctlbyname(X55_SIM_STATUS_SYSCTL, status, &size, NULL, 0) == 0 &&
	    size == sizeof(*status) && status->version == X55_SIM_STATUS_VERSION && status->active != 0;
}

static inline const struct x55_sim_line *
munch_sim_line_for_slot(const struct x55_sim_status *status, unsigned slot)
{
	if (slot == 0 || slot > X55_SIM_LINES || !(status->present_mask & (1u << (slot - 1)))) {
		return NULL;
	}
	const struct x55_sim_line *line = NULL;
	for (unsigned i = 0; i < X55_SIM_LINES; i++) {
		if (status->line[i].slot != slot || !status->line[i].nas_bound) continue;
		if (line != NULL) return NULL;
		line = &status->line[i];
	}
	return line;
}

static inline const struct x55_sim_line *
munch_sim_selected(const struct x55_sim_status *status)
{
	if (status->selected == 0 || status->selected > X55_SIM_LINES) {
		return NULL;
	}
	const struct x55_sim_line *line = &status->line[status->selected - 1];
	return line->registered ? line : NULL;
}

#endif
