/* Versioned X55 GNSS ABI, based on xiongnemo/hakios-alioth. */
/* Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/xnu/files/bsd/dev/alioth_mdm.c), APSL 2.0. */
#ifndef _SYS_HAKIOS_GNSS_H_
#define _SYS_HAKIOS_GNSS_H_

#include <stdint.h>

#define MUNCH_GNSS_VERSION 1
#define GNSS_SATS 64

enum munch_gnss_state {
	GNSS_OFF, GNSS_WAITING, GNSS_STARTING, GNSS_RUNNING, GNSS_ENDED
};

enum munch_gnss_valid {
	GNSS_V_POSITION = 1u << 0,
	GNSS_V_ACCURACY = 1u << 1,
	GNSS_V_ALTITUDE_ELL = 1u << 2,
	GNSS_V_ALTITUDE_MSL = 1u << 3,
	GNSS_V_SPEED = 1u << 4,
	GNSS_V_HEADING = 1u << 5,
	GNSS_V_VERTICAL = 1u << 6,
	GNSS_V_UTC = 1u << 7,
};

struct munch_gnss_sat {
	uint32_t system;
	uint16_t prn;
	uint8_t status, used;
	uint32_t elevation_bits, azimuth_bits, snr_bits;
};

struct munch_gnss {
	uint32_t version, size;
	uint64_t updated_ms;            /* monotonic time of the last position report */
	uint32_t state, engine_state, session_status, opmode;
	uint32_t reports, fixes, sv_reports, valid;
	uint64_t latitude_bits, longitude_bits;                 /* IEEE doubles */
	uint32_t accuracy_bits, altitude_ellipsoid_bits, altitude_msl_bits, speed_bits, heading_bits, vertical_bits;
	uint64_t utc_ms;
	uint32_t sat_count;
	struct munch_gnss_sat sat[GNSS_SATS];
};

struct munch_gnss_seed {
	uint64_t latitude_bits, longitude_bits, utc_ms;
	uint32_t accuracy_bits;
	uint32_t reserved;
};

enum munch_gnss_xtra_state {
	GNSS_XTRA_OFF, GNSS_XTRA_WAITING, GNSS_XTRA_UPLOADING, GNSS_XTRA_GIVEN, GNSS_XTRA_FAILED
};

#define GNSS_XTRA_MAX (256u * 1024)
#define GNSS_TIME_MIN_MS 1735689600000ull  /* 2025-01-01 */
#define GNSS_TIME_MAX_MS 4102444800000ull  /* 2100-01-01 */

struct munch_gnss_time {
	uint64_t utc_ms;
	uint32_t uncertainty_ms, reserved;
};

#endif
