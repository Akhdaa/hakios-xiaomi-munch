/*
 * SPDX-License-Identifier: MIT
 * State projection follows JopangJovan/hackios-xnu-kernel-umi's
 * umi_commcenter_state.m and umi_cell_settings.m.
 */
#ifndef HAKIOS_USERLAND_MUNCH_CELL_STATE_H
#define HAKIOS_USERLAND_MUNCH_CELL_STATE_H

#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include "munch_sim_status.h"
#include "../../xnu/files/bsd/sys/hakios.munch_data.h"

struct munch_cell_state {
	struct x55_sim_status sim;
	int data_state;
	bool data_requested;
	bool radio_up;
	bool airplane;
};

@interface RadiosPreferences : NSObject
- (BOOL)airplaneMode;
@end

static inline bool
munch_airplane_mode(void)
{
	/* Same AppSupport preference that Settings and Control Center read. */
	static RadiosPreferences *prefs;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		(void)dlopen("/System/Library/PrivateFrameworks/AppSupport.framework/AppSupport", RTLD_LAZY);
		prefs = [NSClassFromString(@"RadiosPreferences") new];
	});
	return [prefs airplaneMode];
}

static inline int
munch_cell_read_int(const char *name)
{
	int value = 0;
	size_t size = sizeof(value);

	return sysctlbyname(name, &value, &size, NULL, 0) == 0 && size == sizeof(value) ? value : 0;
}

static inline struct munch_cell_state
munch_cell_read(bool data_profile)
{
	struct munch_cell_state state = {0};

	if (!read_munch_sim_status(&state.sim)) {
		state.sim = (struct x55_sim_status){0};
	}
	state.airplane = munch_airplane_mode();
	state.radio_up = state.sim.active && munch_cell_read_int("kern.hakios.cellular_up") != 0;
	if (data_profile) {
		state.data_state = munch_cell_read_int(MUNCH_DATA_STATUS);
		state.data_requested = munch_cell_read_int(MUNCH_DATA_REQUEST) != 0;
	}
	return state;
}

static inline bool
munch_cell_attached(const struct x55_sim_line *line)
{
	return line && line->registered && (line->ps_attach == 1 || line->radio == 12);
}

#endif
