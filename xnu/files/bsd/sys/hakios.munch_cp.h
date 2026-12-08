/* SPDX-License-Identifier: APSL-2.0 */
#ifndef _SYS_HAKIOS_MUNCH_CP_H_
#define _SYS_HAKIOS_MUNCH_CP_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
	MUNCH_CP_MAX_MW = 20000,
	MUNCH_CP_CV_MV = 4450,
	MUNCH_CP_MAX_IBAT = 4000,
	MUNCH_CP_SAMPLE_MS = 500,
	MUNCH_CP_STEP_MV = 20,
};

struct munch_cp_battery {
	unsigned mv, soc;
	int temp_dc, ma;
	bool hold;
};

struct munch_pps_apdo {
	unsigned position, min_mv, max_mv, max_ma;
};

struct munch_cp_sample {
	unsigned vbus_mv, ibus_ma, vbat_mv;
	int ibat_ma, die_dc;
	unsigned bus_ntc_raw;
	bool fault, switching, vbus_error;
};

enum munch_cp_keepalive { MUNCH_CP_WAIT, MUNCH_CP_REFRESH, MUNCH_CP_MISSED };

unsigned munch_cp_power_limit(const char *arg);
unsigned munch_cp_start_mv(unsigned vbat_mv);
unsigned munch_cp_request_ma(unsigned mw, unsigned mv, unsigned source_ma);
const char *munch_cp_battery_exit(const struct munch_cp_battery *b, int pressure);
const char *munch_cp_sample_exit(const struct munch_cp_sample *s, unsigned requested_mv,
    unsigned mw, unsigned *over_samples);
unsigned munch_cp_next_mv(const struct munch_cp_sample *s, unsigned mv, unsigned ma,
    const struct munch_pps_apdo *apdo);
enum munch_cp_keepalive munch_cp_keepalive(uint64_t now, uint64_t sent_at);

bool munch_pd_pps_apdo(const uint8_t *objects, unsigned count, unsigned mv,
    unsigned mw, struct munch_pps_apdo *apdo);
bool munch_pd_pps_rdo(const struct munch_pps_apdo *apdo, unsigned mv, unsigned ma,
    uint32_t *rdo);
bool munch_pd_safe5v_rdo(const uint8_t *objects, unsigned count, uint32_t *rdo);

#ifdef KERNEL
void hakios_munch_se15_lock(void);
void hakios_munch_se15_unlock(void);
bool hakios_munch_cp_prepare(void);
bool hakios_munch_cp_enable(unsigned ma);
bool hakios_munch_cp_stop(void);
bool hakios_munch_cp_sample(struct munch_cp_sample *sample);
void hakios_munch_pd_cp_limit(unsigned mw);
bool hakios_munch_pd_pump_active(void);
bool hakios_munch_pd_holds_charger(void);
bool hakios_munch_charge_pps_transition(unsigned mv);
bool hakios_munch_charge_pps_vbus(unsigned mv);
bool hakios_munch_charge_pps_tx_ok(void);
void hakios_munch_charge_cp_thermal_stop(void);
#endif
#endif
