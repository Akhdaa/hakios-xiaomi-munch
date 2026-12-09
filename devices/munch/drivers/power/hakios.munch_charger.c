// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2018-2020 The Linux Foundation. All rights reserved.
 * Copyright (c) 2017-2019 The Linux Foundation. All rights reserved.
 * Copyright (c) 2018-2019 The Linux Foundation. All rights reserved.
 * Copyright (C) 2021 XiaoMi, Inc.
 * Copyright (c) 2018-2019, The Linux Foundation. All rights reserved.
 * Copyright (c) 2012-2020, The Linux Foundation. All rights reserved.
 * OTG coordination for xiongnemo/hakios-alioth b146ebc.
 * Ported from the e404 munch kernel (drivers/power/supply/qcom/smb5-lib-munch.c,
 * smb5-lib-munch.h, qpnp-smb5-munch.c, smb5-reg.h, step-chg-jeita-munch.c,
 * drivers/iio/adc/
 * qcom-spmi-adc5.c, qcom-vadc-common.c, and arch/arm64/boot/dts/vendor/qcom/
 * munch-sm8250.dtsi, jeita-step-cfg-munch.dtsi, pm8150b.dtsi).
 */

enum {
	PORT_SDP = 0x01, PORT_CDP = 0x04, PORT_DCP = 0x08, PORT_FLOAT = 0x10,
	PORT_QC2 = 0x20, PORT_QC3 = 0x40,
};

unsigned munch_typec_icl(unsigned port, unsigned rp);
unsigned munch_charge_fcc(int temp, int mv, unsigned ceiling);
unsigned munch_charge_fv(int temp);

unsigned
munch_typec_icl(unsigned port, unsigned rp)
{
	switch (port) {
	case PORT_SDP:
		return 500;
	case PORT_CDP:
		return 1500;
	case PORT_DCP:
	case PORT_DCP | PORT_QC2:
	case PORT_DCP | PORT_QC3:
	case PORT_DCP | PORT_QC2 | PORT_QC3:
		return rp == 3000 ? 3000 : 1500;
	case 0:
	case PORT_FLOAT:
		return rp == 3000 || rp == 1500 ? rp : 500;
	default:
		return 500;
	}
}

struct range {
	int low, high;
	unsigned ma;
};

/* Adapted from get_val(). The gauge has whole-millivolt resolution. */
static unsigned
charge_range(const struct range *table, unsigned count, int threshold)
{
	for (unsigned i = 0; i < count; i++) {
		if (threshold < table[i].low) {
			return 0;
		}
		if (threshold <= table[i].high) {
			return table[i].ma;
		}
	}
	return 0;
}

unsigned
munch_charge_fcc(int temp, int mv, unsigned ceiling)
{
	static const struct range jeita[] = {
		{ -100, 0, 1000 }, { 1, 50, 2200 }, { 51, 100, 3080 },
		{ 101, 150, 5280 }, { 151, 480, 12400 }, { 481, 580, 2200 },
	};
	static const struct range step[] = {
		{ 3000, 3349, 1000 }, { 3350, 4200, 12400 },
		{ 4201, 4300, 8220 }, { 4301, 4400, 6900 }, { 4401, 4480, 5580 },
	};
	static const struct range cold[] = { { 3000, 4199, 1000 }, { 4200, 4450, 660 } };
	unsigned fcc, limit;

	if (temp < 50 || temp >= 480) {
		return 0;
	}
	fcc = charge_range(jeita, sizeof(jeita) / sizeof(jeita[0]), temp);
	limit = charge_range(step, sizeof(step) / sizeof(step[0]), mv);
	if (limit < fcc) {
		fcc = limit;
	}
	if (temp <= 150) {
		limit = charge_range(cold, sizeof(cold) / sizeof(cold[0]), mv);
		if (limit < fcc) {
			fcc = limit;
		}
	}
	return (fcc < ceiling ? fcc : ceiling) / 50 * 50;
}

unsigned
munch_charge_fv(int temp)
{
	return temp > 480 ? 4100 : temp <= 150 ? 4450 : 4480;
}

int munch_qc3_next(unsigned pulses, unsigned uv);

int
munch_qc3_next(unsigned pulses, unsigned uv)
{
	if (pulses > 20) {
		return -1;
	}
	unsigned expected = 5000000 + 200000 * pulses;

	if (uv < expected - 350000 || uv > expected + 350000) {
		return -1;
	}
	if (pulses == 20) {
		return 0;
	}
	/* Allow ADC tolerance at the 8.8 V step, with a 20-command nominal ceiling. */
	return uv <= 8850000 ? 1 : -1;
}

#ifndef MUNCH_CHARGE_HOST_TEST
#include <sys/hakios.munch_cp.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <sys/systm.h>

extern lck_mtx_t hakios_munch_usb_power_lock;
extern bool hakios_munch_otg_local_vbus(void);
extern bool hakios_pd_enabled(void);
extern unsigned hakios_pd_current_ma(void);

bool hakios_munch_charge_port_idle(void);
bool hakios_munch_charge_sink_allowed(void);

extern bool hakios_munch_spmi_open(uint8_t peripheral, bool write);
extern bool hakios_munch_spmi_read(uint16_t reg, uint8_t *bytes, unsigned count);
extern bool hakios_munch_spmi_write(uint16_t reg, const uint8_t *bytes, unsigned count);
extern bool hakios_munch_pd_prepare(void);
extern bool hakios_munch_pd_tracking(void);
extern bool hakios_munch_pd_stop(bool detach);
extern int hakios_munch_pd_poll(bool allowed, bool vbus, const struct munch_cp_battery *battery,
    unsigned *mv, unsigned *ma);

unsigned hakios_munch_charge_poll(const struct munch_cp_battery *battery);
void hakios_munch_charge_stop(void);
void hakios_munch_charge_enable_qc(void);
void hakios_munch_charge_enable_pd(void);
bool hakios_munch_charge_pd_connected(void);
bool hakios_munch_charge_pd_transition(unsigned mv, unsigned ma);
bool hakios_munch_charge_pd_vbus(unsigned mv);

enum {
	CHGR_ENABLE = 0x1042, CHGR_FCC = 0x1061, CHGR_FV = 0x1070,
	POWER_PATH = 0x110b, DCDC_FSW = 0x1150,
	APSD_STATUS = 0x1307, USB_STATUS = 0x1310,
	USB_SUSPEND = 0x1340, APSD_CMD = 0x1341, ICL_OVERRIDE = 0x1342,
	HVDCP_CMD = 0x1343, ADAPTER_ALLOW = 0x1344, QC_MAX = 0x135b,
	DETECT_CFG = 0x1362, LOAD_CFG = 0x1365,
	ICL_OPTIONS = 0x1366, USB_ICL = 0x1370, AICL_OPTIONS = 0x1380,
	TYPEC_SINK = 0x1506, TYPEC_MISC = 0x150b, TYPEC_LEGACY = 0x150d,
	WDOG_PET = 0x1643, AICL_CMD = 0x1644, WDOG_CTL = 0x1651, WDOG_CFG = 0x1653,
	ADC_STATUS = 0x3108, ADC_DIG = 0x3142, ADC_CHAN = 0x3144, ADC_EN = 0x3146,
	ADC_REQ = 0x3147, ADC_DATA = 0x3150, ADC_CAL_DELAY = 0x3744,
	USB_PLUGIN = 0x10, USB_FAULT = 0x0c, APSD_DONE = 1,
	ADC_USB_CURRENT = 7, ADC_USB_VOLTAGE = 8,
	QC_AUTH_DONE = 0x04, QC_CHARGER = 0x02, FORCE_5V = 0x08, FORCE_9V = 0x10,
};

static struct {
	bool ready, active, resume, have_enable, configured, fault, adc, adc_cal;
	bool apsd_retried, apsd_timed_out, measured, petting, vbus_5v, pd_enabled, pd_ready;
	uint8_t port;
	unsigned rp, icl, fcc, fv, bus_mv;
	struct munch_cp_battery battery;
	uint64_t attach_ms, measure_ms, pet_ms, cleanup_ms, check_5v_ms;
} charge;

static uint64_t
charge_now(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static bool
read_byte(uint16_t reg, uint8_t *value)
{
	return hakios_munch_spmi_read(reg, value, 1);
}

static bool
command(uint16_t reg, uint8_t value)
{
	return hakios_munch_spmi_write(reg, &value, 1);
}

static bool
put(uint16_t reg, uint8_t mask, uint8_t value)
{
	uint8_t old, back;

	if (!read_byte(reg, &old)) {
		return false;
	}
	value = (old & ~mask) | (value & mask);
	return value == old ||
	       (command(reg, value) && read_byte(reg, &back) && (back & mask) == (value & mask));
}

/* Adapted from smblib_set_charge_param(), restricted to linear PM8150B parameters. */
static bool
set_param(uint16_t reg, unsigned value, unsigned min, unsigned max, unsigned step)
{
	if (value > max) {
		value = max;
	}
	if (value < min) {
		value = min;
	}
	return put(reg, 0xff, (value - min) / step);
}

enum icl_mode { HW_AUTO, USB51, HIGH_CURRENT };

/* smblib_icl_override(): program ICL mode, immediate override, and after-APSD override in that order. */
static bool
set_icl_override(enum icl_mode mode)
{
	return put(ICL_OPTIONS, 1, mode == USB51 ? 0 : 1) &&
	       put(ICL_OVERRIDE, 1, mode == USB51 ? 1 : 0) &&
	       put(LOAD_CFG, 0x10, mode == HIGH_CURRENT ? 0x10 : 0);
}

/* smblib_run_aicl(): rerun only when the input is unsuspended. */
static bool
rerun_aicl(void)
{
	uint8_t path;

	return read_byte(POWER_PATH, &path) && ((path & 0x40) || command(AICL_CMD, 1));
}

/* Adapted from set_sdp_current() and smblib_set_icl_current(). */
static bool
set_icl(unsigned ma)
{
	enum icl_mode mode = ma == 500 ? USB51 : HIGH_CURRENT;

	return set_param(USB_ICL, ma, 0, 5000, 50) &&
	       (mode != USB51 || put(ICL_OPTIONS, 0x06, 0x02)) &&
	       set_icl_override(mode) &&
	       put(USB_SUSPEND, 1, 0) &&
	       (mode == HIGH_CURRENT || rerun_aicl());
}

/* smblib_get_prop_ufp_mode(), with debug accessories and ambiguous Rp limited by the caller. */
static bool
typec_rp(unsigned *rp, bool *sink, bool *legacy, bool *unsafe)
{
	uint8_t status, misc, cable;

	if (!read_byte(TYPEC_MISC, &misc) || !read_byte(TYPEC_SINK, &status) || !read_byte(TYPEC_LEGACY, &cable)) {
		return false;
	}
	*sink = (misc & 0x41) == 1;
	*legacy = (cable & 3) != 0;
	*unsafe = (misc & 0xc0) != 0;
	*rp = 0;
	if (!*sink || *unsafe) {
		return true;
	}
	switch (status & 0x7f) {
	case 0x08:
		*rp = 500;
		break;
	case 0x04:
		*rp = 1500;
		break;
	case 0x02:
		*rp = 3000;
		break;
	}
	return true;
}

/* adc_poll_wait_eoc() and adc_read_voltage_data(), using coherent SPMI reads. */
static bool
adc_wait(void)
{
	for (unsigned i = 0; i < 20; i++) {
		uint8_t status;

		if (!read_byte(ADC_STATUS, &status)) {
			return false;
		}
		if ((status & 3) == 1) {
			return true;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return false;
}

static bool
adc_request(unsigned channel)
{
	if (!put(ADC_CHAN, 0xff, channel) || !put(ADC_EN, 0x80, 0x80) || !command(ADC_REQ, 0x80)) {
		return false;
	}
	delay_for_interval(1, NSEC_PER_MSEC);
	return adc_wait();
}

/* adc_do_conversion(), including PM8150B's USB_IN_V calibration workaround. */
static bool
usb_adc(unsigned channel, unsigned *uv)
{
	uint8_t old[5], data[2], cal;
	bool ok, restored;

	if (!charge.adc || !hakios_munch_spmi_read(ADC_DIG, old, sizeof(old))) {
		return false;
	}
	if (channel == ADC_USB_VOLTAGE) {
		if (!charge.adc_cal || !read_byte(ADC_CAL_DELAY, &cal)) {
			return false;
		}
		ok = put(ADC_CAL_DELAY, 0xff, 0x73);
		if (ok) {
			delay_for_interval(20, NSEC_PER_MSEC);
			ok = adc_request(0);
		}
		ok = ok && put(ADC_DIG, 0xff, 0x28) && adc_request(channel);
	} else {
		ok = put(ADC_DIG, 0x7c, 0x28) && put(ADC_DIG + 1, 7, 0) &&
		    put(ADC_DIG + 3, 0xf, 0) && adc_request(channel);
	}
	ok = ok && hakios_munch_spmi_read(ADC_DATA, data, sizeof(data));
	restored = hakios_munch_spmi_write(ADC_DIG, old, sizeof(old));
	if (channel == ADC_USB_VOLTAGE) {
		restored = put(ADC_CAL_DELAY, 0xff, cal) && restored;
	}
	if (!ok || !restored) {
		return false;
	}
	unsigned code = data[0] | (unsigned)data[1] << 8;

	if (code > 0x7fff) {
		return false;
	}
	/* qcom_vadc_scale_hw_calib_volt(), 1.875 V reference, DT's /16 VBUS channel. */
	*uv = (uint64_t)code * 1875000 / 0x70e4 * (channel == ADC_USB_VOLTAGE ? 16 : 1);
	return true;
}

static bool
usb_still_present(void)
{
	uint8_t status;

	return read_byte(USB_STATUS, &status) && (status & (USB_PLUGIN | USB_FAULT)) == USB_PLUGIN;
}

static bool
bus_is_5v(void)
{
	unsigned uv;

	return usb_adc(ADC_USB_VOLTAGE, &uv) && uv >= 4250000 && uv <= 5500000;
}

/* A port change or expired reading rechecks the base mode before allowing >500 mA. */
static unsigned
limit_5v_icl(unsigned port, unsigned rp, unsigned icl, uint64_t now)
{
	if (icl <= 500) {
		return icl;
	}
	if (now >= charge.check_5v_ms || port != charge.port || rp != charge.rp) {
		charge.vbus_5v = bus_is_5v();
		charge.check_5v_ms = now + 1000;
		if (!charge.vbus_5v && (!charge.configured || charge.icl != 500)) {
			printf("munch-charge: 5 V unconfirmed, limiting input to 500 mA\n");
		}
	}
	return charge.vbus_5v ? icl : 500;
}


enum qc_phase { QC_IDLE, QC_DETECT, QC_WAIT_9V, QC_PULSE, QC_ON, QC_RETURN_5V, QC_DONE };

static struct {
	bool enabled, ready, changed;
	enum qc_phase phase;
	unsigned pulses, limit;
	uint64_t deadline, next;
} qc;

void
hakios_munch_charge_enable_qc(void)
{
	qc.enabled = true;
}

/* smblib_hvdcp_detect_enable(): enable authentication and HVDCP, keep autonomous INOV off. */
static bool
qc_detect(bool enable)
{
	return put(DETECT_CFG, 0x64, enable ? 0x44 : 0);
}

/* smblib_set_chg_freq() and smblib_hvdcp3_raise_fsw(): 600, 800, 1050 kHz. */
static bool
set_switcher(unsigned mv)
{
	return put(DCDC_FSW, 0x0f, mv >= 9000 ? 8 : mv >= 6000 ? 11 : 15);
}

void
hakios_munch_charge_enable_pd(void)
{
	charge.pd_enabled = true;
}

bool
hakios_munch_charge_pd_connected(void)
{
	return charge.pd_ready && hakios_munch_pd_tracking();
}

/* smblib_set_usb_pd_allowed_voltage(): fixed allowance and matching switcher frequency. */
bool
hakios_munch_charge_pd_transition(unsigned mv, unsigned ma)
{
	bool off = put(CHGR_ENABLE, 1, 0);
	bool limit = set_icl(ma);
	bool freq = set_switcher(mv);
	bool allowance = put(ADAPTER_ALLOW, 0x0f, mv == 9000 ? 2 : 1);

	charge.configured = false;
	return off && limit && freq && allowance;
}

bool
hakios_munch_charge_pd_vbus(unsigned mv)
{
	unsigned uv;

	return mv == 5000 ? bus_is_5v() :
	       usb_adc(ADC_USB_VOLTAGE, &uv) && uv >= 8550000 && uv <= 9350000;
}

/* smblib_set_usb_pd_allowed_voltage(): continuous allowance while the buck is suspended. */
bool
hakios_munch_charge_pps_transition(unsigned mv)
{
	bool off = put(CHGR_ENABLE, 1, 0);
	bool suspend = put(USB_SUSPEND, 1, 1);
	bool freq = set_switcher(mv);
	bool allowance = put(ADAPTER_ALLOW, 0x0f, 8);

	charge.configured = false;
	return off && suspend && freq && allowance;
}

bool
hakios_munch_charge_pps_vbus(unsigned mv)
{
	unsigned uv;

	return usb_adc(ADC_USB_VOLTAGE, &uv) && uv + 450000 >= mv * 1000 &&
	       uv <= mv * 1000 + 250000;
}

bool
hakios_munch_charge_pps_tx_ok(void)
{
	unsigned rp;
	bool sink, legacy, unsafe;

	return typec_rp(&rp, &sink, &legacy, &unsafe) && sink && !legacy && !unsafe && rp == 3000;
}

/* smblib_hvdcp_exit_config(): force 5 V before disabling detection and rerunning APSD. */
static bool
qc_stop(void)
{
	if (!qc.changed) {
		return true;
	}
	bool lower = command(HVDCP_CMD, FORCE_5V);
	bool detect = qc_detect(false);
	bool allow = put(ADAPTER_ALLOW, 0x0f, 1);
	bool freq = set_switcher(5000);
	bool apsd = command(APSD_CMD, 1);

	qc.changed = !(lower && detect && allow && freq && apsd);
	printf("munch-charge: QC force 5 V, disable detection and rerun APSD: %s\n",
	    qc.changed ? "incomplete" : "sent");
	return !qc.changed;
}

static bool
qc_fallback(uint64_t now, const char *reason)
{
	bool off = put(CHGR_ENABLE, 1, 0);
	bool reduced = set_icl(500);
	bool stopped = qc_stop();

	printf("munch-charge: QC fallback: %s\n", reason);
	qc.phase = QC_RETURN_5V;
	qc.deadline = now + 1500;
	qc.next = now + 100;
	return off && reduced && stopped;
}

static bool
qc_poll(uint64_t now, unsigned status, unsigned port, unsigned *icl, unsigned *bus_mv)
{
	unsigned uv;

	if (!qc.ready || qc.phase == QC_DONE) {
		return true;
	}
	if (qc.phase == QC_IDLE) {
		if (charge.battery.hold || !(status & APSD_DONE) || !(port & PORT_DCP) ||
		    munch_charge_fcc(charge.battery.temp_dc, charge.battery.mv, 3200) == 0) {
			return true;
		}
		if (!bus_is_5v()) {
			qc.phase = QC_DONE;
			printf("munch-charge: QC skipped, 5 V unconfirmed\n");
			return true;
		}
		qc.changed = true;
		printf("munch-charge: QC enable HVDCP detection and rerun APSD\n");
		if (!put(CHGR_ENABLE, 1, 0) || !set_icl(500) || !put(QC_MAX, 0xc0, 0x40) ||
		    !qc_detect(true) || !command(APSD_CMD, 1)) {
			*icl = 500;
			*bus_mv = 0;
			return qc_fallback(now, "could not start detection");
		}
		qc.phase = QC_DETECT;
		qc.deadline = now + 2000;
		qc.next = now + 100;
	}
	if (qc.phase == QC_ON && !charge.battery.hold &&
	    munch_charge_fcc(charge.battery.temp_dc, charge.battery.mv, 3200) != 0) {
		if (now >= qc.next) {
			if (!usb_adc(ADC_USB_VOLTAGE, &uv) || uv < 8550000 || uv > 9350000) {
				*icl = 500;
				*bus_mv = 0;
				return qc_fallback(now, "9 V lost");
			}
			qc.next = now + 1000;
		}
		*icl = qc.limit;
		*bus_mv = 9000;
		return true;
	}
	*icl = 500;
	*bus_mv = 0;
	if (qc.phase == QC_RETURN_5V) {
		if (now >= qc.next) {
			if (bus_is_5v()) {
				qc.phase = QC_DONE;
				charge.configured = false;
				charge.attach_ms = now;
				charge.apsd_retried = charge.apsd_timed_out = false;
				charge.check_5v_ms = 0;
				printf("munch-charge: QC 5 V confirmed\n");
			} else if (now >= qc.deadline) {
				return false;
			}
			qc.next = now + 100;
		}
		return true;
	}
	if (charge.battery.hold || munch_charge_fcc(charge.battery.temp_dc, charge.battery.mv, 3200) == 0) {
		return qc_fallback(now, "battery hold");
	}
	if (now >= qc.deadline) {
		return qc_fallback(now, "detection or voltage transition timed out");
	}
	if (now < qc.next) {
		return true;
	}
	switch (qc.phase) {
	case QC_DETECT:
		if (!(status & APSD_DONE) || !(status & QC_CHARGER) || !(status & QC_AUTH_DONE)) {
			return true;
		}
		if (!usb_adc(ADC_USB_VOLTAGE, &uv) || uv < 4650000 || uv > 5350000 ||
		    !put(ADAPTER_ALLOW, 0x0f, 0)) {
			return qc_fallback(now, "5 V baseline or adapter allowance unavailable");
		}
		qc.deadline = now + 3000;
		if (port & PORT_QC3) {
			qc.phase = QC_PULSE;
			qc.pulses = 0;
			qc.limit = 2500;
			printf("munch-charge: QC3 authenticated, starting 200 mV steps\n");
		} else {
			qc.phase = QC_WAIT_9V;
			qc.limit = 1300;
			printf("munch-charge: QC2 authenticated, requesting 9 V\n");
			if (!set_switcher(9000) || !usb_still_present() || !command(HVDCP_CMD, FORCE_9V)) {
				return qc_fallback(now, "QC2 request failed");
			}
		}
		qc.next = now + 100;
		return true;
	case QC_WAIT_9V:
		if (!usb_adc(ADC_USB_VOLTAGE, &uv) || uv > 9350000) {
			return qc_fallback(now, "QC2 invalid VBUS");
		}
		if (uv < 8550000) {
			qc.next = now + 100;
			return true;
		}
		break;
	case QC_PULSE: {
		if (!usb_adc(ADC_USB_VOLTAGE, &uv)) {
			return qc_fallback(now, "QC3 VBUS unavailable");
		}
		int step = munch_qc3_next(qc.pulses, uv);

		if (step < 0) {
			return qc_fallback(now, "QC3 voltage differs from pulse plan");
		}
		if (step > 0) {
			unsigned next_mv = 5000 + (qc.pulses + 1) * 200;

			printf("munch-charge: QC3 pulse %u/20, measured %u mV, target %u mV\n",
			    qc.pulses + 1, uv / 1000, next_mv);
			if (!set_switcher(next_mv) || !usb_still_present() || !command(HVDCP_CMD, 1)) {
				return qc_fallback(now, "QC3 increment failed");
			}
			qc.pulses++;
			qc.next = charge_now() + 40;
			return true;
		}
		break;
	}
	default:
		return false;
	}
	qc.phase = QC_ON;
	qc.next = now + 1000;
	*icl = qc.limit;
	*bus_mv = 9000;
	printf("munch-charge: QC 9 V confirmed at %u mV, ICL %u mA\n", uv / 1000, *icl);
	return true;
}

static bool
watchdog(void)
{
	return command(WDOG_PET, 1) &&
	       put(WDOG_CFG, 0x8f, 0x87) && put(WDOG_CTL, 0x82, 0x02);
}

static bool
safe_output(bool detach)
{
	/* Attempt each safety action even if an earlier transaction failed. */
	bool off = put(CHGR_ENABLE, 1, 0);
	bool hv = qc_stop();
	bool pd_freq = !hakios_munch_charge_pd_connected() || set_switcher(5000);
	bool cp_owns_input = hakios_munch_pd_holds_charger();
	bool pd = !charge.pd_ready || hakios_munch_pd_stop(detach);
	bool detect = put(DETECT_CFG, 0x64, 0);
	bool allow = put(ADAPTER_ALLOW, 0x0f, 1);
	bool icl = set_param(USB_ICL, 500, 0, 5000, 50);
	bool mode = set_icl_override(HW_AUTO);
	bool input = put(USB_SUSPEND, 1, !detach || (cp_owns_input && !pd));

	return off && hv && pd_freq && pd && detect && allow && input && icl && mode;
}

void
hakios_munch_charge_stop(void)
{
	lck_mtx_lock(&hakios_munch_usb_power_lock);
	if (charge.active && !safe_output(false)) {
		printf("munch-charge: loader return: PMIC shutdown incomplete\n");
	}
	lck_mtx_unlock(&hakios_munch_usb_power_lock);
}

void
hakios_munch_charge_cp_thermal_stop(void)
{
	lck_mtx_lock(&hakios_munch_usb_power_lock);
	if (hakios_munch_pd_holds_charger()) {
		charge.fault = true;
		charge.cleanup_ms = charge_now() + 1000;
		if (!safe_output(false)) {
			printf("munch-cp: thermal shutdown incomplete\n");
		}
	}
	lck_mtx_unlock(&hakios_munch_usb_power_lock);
}

static void
charge_fault(uint64_t now, const char *why)
{
	charge.fault = true;
	charge.cleanup_ms = now + 1000;
	printf("munch-charge: %s, charging disabled for this attachment, shutdown %s\n",
	    why, safe_output(false) ? "confirmed" : "incomplete");
}

static bool
charge_attach(uint64_t now)
{
	uint8_t enabled;

	charge.active = true;
	charge.attach_ms = now;
	charge.check_5v_ms = 0;
	if (!charge.have_enable) {
		if (!read_byte(CHGR_ENABLE, &enabled)) {
			return false;
		}
		charge.resume = (enabled & 1) != 0;
		charge.have_enable = true;
	}
	return put(CHGR_ENABLE, 1, 0) && put(DETECT_CFG, 0x6c, 0x08) &&
	       put(ADAPTER_ALLOW, 0x0f, 1) && put(AICL_OPTIONS, 0x04, 0x04) &&
	       set_icl(500) && watchdog();
}

static bool
charge_profile(unsigned port, unsigned rp, unsigned icl, unsigned bus_mv, uint64_t now)
{
	/* Keep the standalone PMIC within the board's normal 3.2 A envelope and available input power. */
	unsigned budget = charge.battery.mv > 0 ? (uint64_t)bus_mv * icl * 9 / (10 * charge.battery.mv) : 0;
	unsigned fcc = charge.battery.hold ? 0 : munch_charge_fcc(charge.battery.temp_dc, charge.battery.mv, MIN(budget, 3200U));
	unsigned fv = munch_charge_fv(charge.battery.temp_dc);
	bool changed = !charge.configured || port != charge.port || rp != charge.rp ||
	    icl != charge.icl || bus_mv != charge.bus_mv;
	bool update = changed || fcc != charge.fcc || fv != charge.fv;

	if (!update) {
		return true;
	}
	if (!put(CHGR_ENABLE, 1, 0) || !set_param(CHGR_FV, fv, 3600, 4480, 10) ||
	    !set_param(CHGR_FCC, fcc, 0, 3200, 50) || (changed && !set_icl(icl)) ||
	    (fcc != 0 && charge.resume && !put(CHGR_ENABLE, 1, 1))) {
		return false;
	}
	if (changed) {
		charge.measure_ms = now + 10000;
		charge.measured = false;
	}
	printf("munch-charge: port %#x Rp %u mA ICL %u mA FCC %u mA FV %u mV%s\n",
	    port, rp, icl, fcc, fv, charge.battery.hold ? " held" : "");
	charge.configured = true;
	charge.port = port;
	charge.rp = rp;
	charge.icl = icl;
	charge.fcc = fcc;
	charge.fv = fv;
	charge.bus_mv = bus_mv;
	return true;
}

bool
hakios_munch_charge_port_idle(void)
{
	/* Called by OTG with the port mutex held. */
	return !charge.active && !hakios_munch_charge_pd_connected();
}

bool
hakios_munch_charge_sink_allowed(void)
{
	return !hakios_munch_otg_local_vbus();
}

static unsigned
charge_poll_locked(const struct munch_cp_battery *battery)
{
	static bool tried, hub_pd;
	uint8_t usb, apsd[2];
	unsigned rp = 0, icl, bus_mv = 5000;
	bool sink = false, legacy = false, unsafe = false;
	bool vbus, have_typec, pd_cable;
	uint64_t now = charge_now();

	if (battery != NULL) {
		charge.battery = *battery;
	}
	if (!tried) {
		tried = true;
		hub_pd = hakios_pd_enabled();
		if (hub_pd) {
			printf("munch-charge: usb_pd=1 owns the PHY; fixed PD, PPS and QC charge paths disabled\n");
		}
		charge.ready = hakios_munch_spmi_open(0x10, true) && hakios_munch_spmi_open(0x13, true) &&
		    hakios_munch_spmi_open(0x16, true) && hakios_munch_spmi_open(0x11, false) &&
		    hakios_munch_spmi_open(0x15, false);
		charge.adc = charge.ready && hakios_munch_spmi_open(0x31, true);
		charge.adc_cal = charge.adc && hakios_munch_spmi_open(0x37, true);
		bool switcher = !hub_pd && (qc.enabled || charge.pd_enabled) && charge.adc_cal &&
		    hakios_munch_spmi_open(0x11, true);

		qc.ready = qc.enabled && switcher;
		charge.pd_ready = charge.pd_enabled && switcher && hakios_munch_pd_prepare();
		if (!hub_pd && charge.pd_enabled && !charge.pd_ready) {
			printf("munch-charge: PD unavailable, requires ADC VBUS and DCDC/PDPHY write access\n");
		}
		if (!hub_pd && qc.enabled && !qc.ready) {
			printf("munch-charge: QC unavailable, requires ADC VBUS and DCDC write access\n");
		}
		printf("munch-charge: Type-C %s, ADC current %s, ADC VBUS %s\n",
		    charge.ready ? "ready" : "missing PMIC access",
		    charge.adc ? "available" : "unavailable", charge.adc_cal ? "available" : "unavailable");
	}
	if (!charge.ready) {
		return 1000;
	}
	if (!read_byte(USB_STATUS, &usb)) {
		if (charge.active && (!charge.fault || now >= charge.cleanup_ms)) {
			charge_fault(now, "USB status unavailable");
		}
		return 50;
	}
	bool sink_allowed = hakios_munch_charge_sink_allowed();

	vbus = sink_allowed && (usb & USB_PLUGIN) != 0;
	have_typec = sink_allowed && (vbus || hakios_munch_charge_pd_connected()) && typec_rp(&rp, &sink, &legacy, &unsafe);
	pd_cable = charge.pd_ready && have_typec && sink && !legacy && rp != 0;
	if ((!vbus && !(sink && hakios_munch_charge_pd_connected())) ||
	    (have_typec && !sink && hakios_munch_charge_pd_connected())) {
		if (charge.active && now >= charge.cleanup_ms) {
			if (!safe_output(true)) {
				charge.cleanup_ms = now + 1000;
				printf("munch-charge: detach cleanup incomplete\n");
				return 50;
			}
			printf("munch-charge: detached, charging off and ICL automatic\n");
			charge.active = charge.configured = charge.fault = charge.petting = false;
			charge.apsd_retried = charge.apsd_timed_out = false;
			charge.cleanup_ms = 0;
			qc.phase = QC_IDLE;
		}
		return 50;
	}
	if (charge.fault) {
		if (now >= charge.cleanup_ms) {
			(void)safe_output(false);
			charge.cleanup_ms = now + 1000;
		}
		return 50;
	}
	if (!charge.active && !charge_attach(now)) {
		charge_fault(now, "attach setup failed");
		return 50;
	}
	if (!have_typec || unsafe || (usb & (pd_cable ? 0x08 : USB_FAULT))) {
		charge_fault(now, "unsafe or unreadable input");
		return 50;
	}
	if (!charge.petting || now >= charge.pet_ms) {
		if (!command(WDOG_PET, 1)) {
			charge_fault(now, "watchdog pet failed");
			return 50;
		}
		charge.petting = true;
		charge.pet_ms = now + 4000;
	}
	if (!hakios_munch_spmi_read(APSD_STATUS, apsd, sizeof(apsd))) {
		charge_fault(now, "APSD read failed");
		return 50;
	}
	unsigned port = apsd[1] & 0x7f;

	icl = munch_typec_icl(port, legacy ? 500 : rp);
	if ((!sink || rp == 0) && !legacy) {
		icl = 500;
	}
	if ((pd_cable && qc.phase == QC_IDLE) || hakios_munch_charge_pd_connected()) {
		bool allowed = pd_cable && !charge.battery.hold &&
		    munch_charge_fcc(charge.battery.temp_dc, charge.battery.mv, 3200) != 0;
		struct munch_cp_battery cp_battery = charge.battery;

		/* Respect the enable state inherited from firmware in the direct path too. */
		cp_battery.hold |= !charge.resume;
		int result = hakios_munch_pd_poll(allowed,
		    vbus && (pd_cable || !hakios_munch_pd_holds_charger()), &cp_battery, &bus_mv, &icl);

		if (result < 0) {
			charge_fault(now, "PD recovery failed");
			return 50;
		}
		if (hakios_munch_pd_holds_charger()) {
			return 2;
		}
		if (!vbus && result == 0) {
			return 50;
		}
	} else if ((legacy || (sink && rp != 0 && !charge.pd_ready) || qc.phase != QC_IDLE) &&
	    !qc_poll(now, apsd[0], port, &icl, &bus_mv)) {
		charge_fault(now, "QC recovery failed");
		return 50;
	}
	if (!(apsd[0] & APSD_DONE) && bus_mv == 5000) {
		if (now - charge.attach_ms < 2500) {
			if (!put(CHGR_ENABLE, 1, 0)) {
				charge_fault(now, "could not hold during APSD");
			} else if (!charge.apsd_retried && now - charge.attach_ms >= 500) {
				charge.apsd_retried = true;
				if (!command(APSD_CMD, 1)) {
					charge_fault(now, "APSD rerun failed");
				}
			}
			charge.configured = false;
			return 50;
		}
		if (!charge.apsd_timed_out) {
			printf("munch-charge: APSD timeout, using 500 mA\n");
			charge.apsd_timed_out = true;
		}
		port = 0;
		icl = 500;
	}
	if (!hakios_munch_charge_pd_connected() && bus_mv == 5000) {
		icl = limit_5v_icl(port, rp, icl, now);
	}
	if (hub_pd) {
		icl = MIN(icl, hakios_pd_current_ma());
	}
	if (!charge_profile(port, rp, icl, bus_mv, now)) {
		charge_fault(now, "setting charge limits failed");
		return 50;
	}
	if (bus_mv != 0 && !charge.measured && now >= charge.measure_ms) {
		unsigned uv;

		charge.measured = true;
		if (usb_adc(ADC_USB_CURRENT, &uv)) {
			/* smblib_get_prop_usb_current_now(): PM8150B buck scale is 0.2 V/A. */
			printf("munch-charge: USB input after 10 s %u mA (ICL %u mA)\n", (uv + 100) / 200, charge.icl);
		} else {
			printf("munch-charge: USB input after 10 s unavailable (ICL %u mA)\n", charge.icl);
		}
	}
	return hakios_munch_charge_pd_connected() ? 2 : 50;
}
unsigned
hakios_munch_charge_poll(const struct munch_cp_battery *battery)
{
	lck_mtx_lock(&hakios_munch_usb_power_lock);
	unsigned interval = charge_poll_locked(battery);
	lck_mtx_unlock(&hakios_munch_usb_power_lock);
	return interval;
}

#endif
