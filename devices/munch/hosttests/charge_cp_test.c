// SPDX-License-Identifier: GPL-2.0-only
/* Compile the production PPS state machine with an in-memory PD PHY and pump. */
#include "fakekernel.h"
#include <assert.h>

#define MUNCH_CHARGE_HOST_TEST
#define MUNCH_PD_STATE_HOST_TEST
#include "devices/munch/drivers/power/hakios.munch_cp.c"
#include "devices/munch/drivers/power/hakios.munch_pd.c"

static uint8_t phy[0x100];
static uint32_t request;
static unsigned requests, hard_resets, source_id, prepares, fixed_mv, input_mv;
static bool isolated, pump, tx_ok = true, pump_stop_ok = true, sample_ok = true;
static int pressure;
static struct munch_cp_battery battery = { .mv = 4000, .soc = 55, .temp_dc = 250 };
static struct munch_cp_sample adc = {
	.vbus_mv = 8320, .vbat_mv = 4000, .ibus_ma = 1800, .ibat_ma = 3600, .die_dc = 400,
};

bool
hakios_munch_spmi_open(uint8_t peripheral, bool write)
{
	return peripheral == 0x17 && write;
}

bool
hakios_munch_spmi_read(uint16_t reg, uint8_t *bytes, unsigned count)
{
	assert(reg >= 0x1700 && reg + count <= 0x1800);
	memcpy(bytes, phy + reg - 0x1700, count);
	return true;
}

bool
hakios_munch_spmi_write(uint16_t reg, const uint8_t *bytes, unsigned count)
{
	assert(reg >= 0x1700 && reg + count <= 0x1800);
	memcpy(phy + reg - 0x1700, bytes, count);
	if (reg == PHY_IRQ_CLR) {
		phy[PHY_IRQ_STATUS - 0x1700] &= ~bytes[0];
	}
	if (reg == PHY_TX_CTRL && bytes[0] == PHY_SEND_RESET) {
		assert(!pump || !pump_stop_ok);
		hard_resets++;
		phy[PHY_IRQ_STATUS - 0x1700] |= PHY_SIG_TX;
		input_mv = 5000;
	}
	if (reg == PHY_TX_CTRL && (bytes[0] == PHY_SEND_MSG || bytes[0] == PHY_SEND_PD3)) {
		uint8_t *frame = phy + PHY_TX_BUFFER - 0x1700;

		phy[PHY_IRQ_STATUS - 0x1700] |= PHY_MSG_TX;
		if ((frame[0] & 0x1f) == PD_REQUEST) {
			requests++;
			request = pd_load_le(frame + 2, 4);
			if (requests > 1 && (request >> 28) == 1) {
				assert(!pump && isolated);
			}
		}
	}
	return true;
}

bool
hakios_munch_vreg(const char *name, uint32_t mv, bool on, uint32_t mode)
{
	return strcmp(name, "ldoa2") == 0 && mv == (on ? 3072 : 0) && mode == 0;
}

bool
hakios_munch_charge_pd_transition(unsigned mv, unsigned ma)
{
	assert(!pump && ma >= 250);
	fixed_mv = mv;
	isolated = false;
	return true;
}

bool
hakios_munch_charge_pd_vbus(unsigned mv)
{
	return input_mv == mv;
}

bool
hakios_munch_charge_pps_transition(unsigned mv)
{
	assert(mv >= 5000 && mv <= 9800);
	isolated = true;
	return true;
}

bool
hakios_munch_charge_pps_tx_ok(void)
{
	return tx_ok;
}

bool
hakios_munch_charge_pps_vbus(unsigned mv)
{
	return isolated && input_mv == mv;
}

int
hakios_thermal_charge_pressure(void)
{
	return pressure;
}

bool
hakios_munch_cp_prepare(void)
{
	prepares++;
	assert(!pump);
	return true;
}

bool
hakios_munch_cp_enable(unsigned ma)
{
	assert(isolated && !pump && ma <= 1850);
	pump = true;
	return true;
}

bool
hakios_munch_cp_stop(void)
{
	if (pump_stop_ok) {
		pump = false;
	}
	return pump_stop_ok;
}

bool
hakios_munch_cp_sample(struct munch_cp_sample *sample)
{
	*sample = adc;
	sample->switching = pump;
	return sample_ok;
}

static const uint32_t caps[] = {
	(100u << 10) | 300, (180u << 10) | 300, 0xc0000000u | (110u << 17) | (33u << 8) | 60,
};

static void
store_le(uint8_t *dst, uint32_t value, unsigned count)
{
	for (unsigned i = 0; i < count; i++) {
		dst[i] = value >> (i * 8);
	}
}

static int
poll(bool vbus)
{
	unsigned mv = 0, ma = 0;

	return hakios_munch_pd_poll(true, vbus, &battery, &mv, &ma);
}

static void
receive(unsigned type, unsigned count, unsigned rev)
{
	uint8_t *frame = phy + PHY_RX_BUFFER - 0x1700;

	store_le(frame, munch_pd_header(type, count, source_id++ & 7, rev) | 0x100, 2);
	for (unsigned i = 0; i < count; i++) {
		store_le(frame + 2 + 4 * i, caps[i], 4);
	}
	phy[PHY_RX_STATUS - 0x1700] = 0;
	phy[PHY_RX_ACK - 0x1700] = 1;
	phy[PHY_RX_SIZE - 0x1700] = 1 + 4 * count;
	phy[PHY_IRQ_STATUS - 0x1700] |= PHY_MSG_RX;
	assert(poll(true) == 1);
}

static void
fixed_contract(unsigned count, unsigned rev)
{
	assert(poll(true) == 1);
	receive(PD_SOURCE_CAP, count, rev);
	assert(request >> 28 == 2 && requests == 1 && pd.mv == 9000 && pd.ma == 2000);
	receive(PD_ACCEPT, 0, rev);
	input_mv = 9000;
	receive(PD_PS_RDY, 0, rev);
}

static void
activate(void)
{
	hakios_munch_pd_cp_limit(20000);
	fixed_contract(3, PD_REV30);
	assert(pd.rev == PD_REV30 && prepares == 1 && requests == 2 && !pump && isolated);
	assert(request >> 28 == 3 && pd.mv == 8320 && pd.ma == 1850);
	receive(PD_ACCEPT, 0, PD_REV30);
	assert(!pump);
	input_mv = 8320;
	receive(PD_PS_RDY, 0, PD_REV30);
	assert(hakios_munch_pd_pump_active() && pump && isolated);
}

static void
sample_after(unsigned ms)
{
	fake_now_ns += ms * NSEC_PER_MSEC;
	assert(poll(true) == 1);
}

static void
expect_fixed_exit(void)
{
	assert(!pump && !hakios_munch_pd_pump_active());
	assert(pd.pps_returning && isolated && request == ((1u << 28) | (1u << 24) | (50u << 10) | 50u));
	receive(PD_ACCEPT, 0, PD_REV30);
	assert(isolated);
	input_mv = 5000;
	receive(PD_PS_RDY, 0, PD_REV30);
	assert(!isolated && !hakios_munch_pd_holds_charger() && fixed_mv == 5000);
	sample_after(500);
	assert(prepares == 1);
}

static void
test_apdo(void)
{
	uint8_t objects[16];
	struct munch_pps_apdo apdo;
	uint32_t rdo;

	for (unsigned i = 0; i < 3; i++) {
		store_le(objects + i * 4, caps[i], 4);
	}
	assert(munch_pd_pps_apdo(objects, 3, 8320, 20000, &apdo));
	assert(apdo.position == 3 && apdo.min_mv == 3300 && apdo.max_mv == 11000 && apdo.max_ma == 3000);
	assert(munch_pd_pps_rdo(&apdo, 8320, 1850, &rdo));
	assert(rdo == 0x31034025u);
	assert(!munch_pd_pps_rdo(&apdo, 8321, 1850, &rdo));
	assert(!munch_pd_pps_rdo(&apdo, 8320, 1851, &rdo));
	assert(!munch_pd_pps_rdo(&apdo, 8320, 3050, &rdo));
	assert(!munch_pd_pps_rdo(&apdo, 12000, 1850, &rdo));
	assert(!munch_pd_pps_apdo(objects, 0, 8320, 20000, &apdo));
	assert(!munch_pd_pps_apdo(objects, 8, 8320, 20000, &apdo));
	assert(!munch_pd_pps_apdo(objects, 2, 8320, 20000, &apdo));
	assert(!munch_pd_pps_apdo(objects, 3, 12000, 20000, &apdo));
	store_le(objects + 8, caps[2] | (1u << 28), 4);
	assert(!munch_pd_pps_apdo(objects, 3, 8320, 20000, &apdo));
	store_le(objects + 8, caps[2] | (1u << 7), 4);
	assert(!munch_pd_pps_apdo(objects, 3, 8320, 20000, &apdo));
	store_le(objects + 8, caps[2] | (1u << 27), 4);
	store_le(objects + 12, (caps[2] & ~(0xffu << 17)) | (120u << 17), 4);
	assert(munch_pd_pps_apdo(objects, 4, 8320, 20000, &apdo) && apdo.position == 4);
	store_le(objects, 0, 4);
	assert(!munch_pd_pps_apdo(objects, 4, 8320, 20000, &apdo));
}

static void
test_cap(void)
{
	assert(munch_cp_power_limit("20000") == 20000);
	assert(munch_cp_power_limit("25000") == 0);
	assert(munch_cp_power_limit("18446744073709551616") == 0);
	assert(munch_cp_power_limit("4999") == 5000);
	assert(munch_cp_power_limit("0") == 5000);
	assert(munch_cp_power_limit("-1") == 0);
	assert(munch_cp_power_limit("5k") == 0);
	assert(munch_cp_power_limit("") == 0);
	assert(munch_cp_start_mv(4000) == 8320);
	assert(munch_cp_request_ma(25000, 8320, 3000) == 0);
	assert(munch_cp_request_ma(20000, 8320, 1320) == 1300);
	for (unsigned mw = 5000; mw <= 20000; mw += 100) {
		for (unsigned mv = 5000; mv <= 9800; mv += 20) {
			unsigned ma = munch_cp_request_ma(mw, mv, 3000);

			assert(!ma || (ma >= 500 && ma % 50 == 0));
			assert(ma * 2 <= 4000 && mv * ma <= mw * 1000);
			assert(!ma || (mv + 250) * (ma + 150) <= mw * 1000);
		}
	}
}

static const char *const scenarios[] = {
	"apdo", "cap", "off", "plain", "pd2", "refused_cap", "entry_gates",
	"fault", "unplug", "vbus", "over_power", "cold", "hot", "soc", "thermal",
	"thermal_stop", "battery_cv", "battery_hold", "gauge_ibat", "pump_ibat", "die",
	"i2c_failure", "stop_failure", "reject", "wait", "source_reset", "refresh", "missed",
	"tx_blocked", "step", "no_fresh_telemetry", "thermal_before_enable",
};

int
main(int argc, char **argv)
{
	if (argc == 1) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(*scenarios); i++) {
			puts(scenarios[i]);
		}
		return 0;
	}
	const char *name = argv[1];
#define IS(s) (strcmp(name, s) == 0)
	if (IS("apdo")) {
		test_apdo();
		return 0;
	}
	if (IS("cap")) {
		test_cap();
		return 0;
	}
	if (IS("off") || IS("plain") || IS("pd2") || IS("refused_cap")) {
		hakios_munch_pd_cp_limit(munch_cp_power_limit(IS("refused_cap") ? "25000" : "20000"));
		if (IS("off")) {
			hakios_munch_pd_cp_limit(0);
		}
		fixed_contract(IS("plain") ? 2 : 3, IS("pd2") ? PD_REV20 : PD_REV30);
		assert(pd.rev == PD_REV20 && requests == 1 && prepares == 0 && fixed_mv == 9000 && !isolated);
		return 0;
	}
	if (IS("entry_gates")) {
		hakios_munch_pd_cp_limit(20000);
		battery.temp_dc = 149;
		fixed_contract(3, PD_REV30);
		assert(!prepares && !isolated);
		battery.temp_dc = 150;
		pressure = -1;
		sample_after(500);
		assert(!prepares && !isolated);
		pressure = 0;
		battery.soc = 90;
		sample_after(500);
		assert(!prepares && !isolated);
		battery.soc = 89;
		battery.temp_dc = 450;
		sample_after(500);
		assert(prepares == 1 && isolated && pd.pps);
		return 0;
	}

	if (IS("thermal_before_enable")) {
		hakios_munch_pd_cp_limit(20000);
		fixed_contract(3, PD_REV30);
		receive(PD_ACCEPT, 0, PD_REV30);
		pressure = 2;
		input_mv = 8320;
		receive(PD_PS_RDY, 0, PD_REV30);
		assert(!pump && isolated && hard_resets == 1 && pd.phase == PD_RECOVER);
		return 0;
	}
	activate();
	if (IS("unplug")) {
		assert(hakios_munch_pd_stop(true));
		assert(!pump && hard_resets == 0 && !hakios_munch_pd_tracking());
		assert(pd.phase == PD_OFF && !pd.pps_blocked);
		return 0;
	}
	if (IS("source_reset")) {
		phy[PHY_IRQ_STATUS - 0x1700] |= PHY_SIG_RX;
		assert(poll(true) == 1);
		assert(!pump && isolated && hard_resets == 0 && pd.phase == PD_RECOVER);
		input_mv = 5000;
		fake_now_ns += 100 * NSEC_PER_MSEC;
		assert(poll(true) == 0 && !isolated && fixed_mv == 5000);
		return 0;
	}
	if (IS("stop_failure")) {
		pump_stop_ok = false;
		adc.fault = true;
		fake_now_ns += 500 * NSEC_PER_MSEC;
		assert(poll(true) == -1 && hard_resets == 1 && pump && isolated);
		pump_stop_ok = true;
		assert(hakios_munch_pd_stop(false) && !pump);
		return 0;
	}
	if (IS("refresh") || IS("step") || IS("reject") || IS("wait")) {
		if (IS("step")) {
			adc.ibus_ma = 1600;
			sample_after(500);
			assert(requests == 3 && pd.mv == 8340 && pump);
			return 0;
		}
		assert(munch_cp_keepalive(pd.pps_sent + 7999, pd.pps_sent) == MUNCH_CP_WAIT);
		assert(munch_cp_keepalive(pd.pps_sent + 8000, pd.pps_sent) == MUNCH_CP_REFRESH);
		assert(munch_cp_keepalive(pd.pps_sent + 9999, pd.pps_sent) == MUNCH_CP_REFRESH);
		assert(munch_cp_keepalive(pd.pps_sent + 10000, pd.pps_sent) == MUNCH_CP_MISSED);
		fake_now_ns = (pd.pps_sent + 7999) * NSEC_PER_MSEC;
		assert(poll(true) == 1 && requests == 2);
		sample_after(500);
		assert(requests == 3 && request >> 28 == 3 && pump);
		if (IS("refresh")) {
			receive(PD_ACCEPT, 0, PD_REV30);
			receive(PD_PS_RDY, 0, PD_REV30);
			assert(pd.phase == PD_ON && pump);
		} else {
			receive(IS("reject") ? PD_REJECT : PD_WAIT, 0, PD_REV30);
			expect_fixed_exit();
		}
		return 0;
	}
	if (IS("missed") || IS("tx_blocked")) {
		if (IS("tx_blocked")) {
			tx_ok = false;
			sample_after(8500);
			assert(requests == 2 && pump);
		}
		fake_now_ns = (pd.pps_sent + 10000) * NSEC_PER_MSEC;
		assert(poll(true) == 1 && !pump);
		if (IS("tx_blocked")) {
			assert(hard_resets == 1 && isolated && pd.phase == PD_RECOVER);
		} else {
			expect_fixed_exit();
		}
		return 0;
	}
	if (IS("no_fresh_telemetry")) {
		sample_after(499);
		assert(pump);
		sample_ok = false;
		assert(poll(true) == 1 && pump);
		sample_after(1);
		expect_fixed_exit();
		return 0;
	}
	if (IS("over_power")) {
		adc.ibus_ma = 2500;
		sample_after(500);
		assert(pump && pd.over_samples == 1);
		adc.ibus_ma = 1850;
		sample_after(500);
		assert(pump && pd.over_samples == 0);
		adc.ibus_ma = 2500;
		sample_after(500);
		assert(pump && pd.over_samples == 1);
	} else if (IS("fault")) {
		adc.fault = true;
	} else if (IS("vbus")) {
		adc.vbus_mv = 9000;
	} else if (IS("cold")) {
		battery.temp_dc = 149;
	} else if (IS("hot")) {
		battery.temp_dc = 451;
	} else if (IS("soc")) {
		battery.soc = 90;
	} else if (IS("thermal")) {
		pressure = 2;
	} else if (IS("thermal_stop")) {
		pressure = 4;
	} else if (IS("battery_cv")) {
		battery.mv = 4450;
	} else if (IS("battery_hold")) {
		battery.hold = true;
	} else if (IS("gauge_ibat")) {
		battery.ma = 4001;
	} else if (IS("pump_ibat")) {
		adc.ibat_ma = 4001;
	} else if (IS("die")) {
		adc.die_dc = 1000;
	} else if (IS("i2c_failure")) {
		sample_ok = false;
	} else {
		return 2;
	}
	sample_after(500);
	expect_fixed_exit();
	return 0;
}
