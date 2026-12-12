/*
 * SPDX-License-Identifier: APSL-2.0
 * Mobile data request and state, following JopangJovan/hackios-xnu-kernel-umi.
 */
#ifndef _SYS_HAKIOS_MUNCH_DATA_H_
#define _SYS_HAKIOS_MUNCH_DATA_H_

#define MUNCH_DATA_REQUEST "kern.hakios.munch_data_request"
#define MUNCH_DATA_STATUS "kern.hakios.munch_data_status"
#define MUNCH_DATA_OWNER "kern.hakios.munch_data_owner"

enum munch_data_state {
	MUNCH_DATA_UNAVAILABLE, MUNCH_DATA_OFF, MUNCH_DATA_WAITING,
	MUNCH_DATA_STARTING, MUNCH_DATA_ON, MUNCH_DATA_STOPPING,
};

#endif
