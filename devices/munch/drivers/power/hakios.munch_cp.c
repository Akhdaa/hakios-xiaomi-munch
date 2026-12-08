// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2017 Texas Instruments *
 * Copyright (C) 2021 Lion Semiconductor Inc.
 *
 * Ported from the e404 munch kernel dcc735af9320:
 * drivers/power/supply/{ti/bq2597x_charger_munch.c,ti/pd_policy_manager_munch.c,
 * lionsemi/ln8000_charger_munch.c} and the munch and Kona device trees.
 */
#include <sys/hakios.munch_cp.h>

unsigned
munch_cp_power_limit(const char *arg)
{
	unsigned mw = 0;

	if (*arg == '\0') {
		return 0;
	}
	for (; *arg != '\0'; arg++) {
		if (*arg < '0' || *arg > '9') {
			return 0;
		}
		mw = mw * 10 + (*arg - '0');
		if (mw > MUNCH_CP_MAX_MW) {
			return 0;
		}
	}
	return mw < 5000 ? 5000 : mw;
}

unsigned
munch_cp_start_mv(unsigned vbat_mv)
{
	/* 2.05 x VBAT + 120 mV, rounded up to a PPS voltage step. */
	return (vbat_mv * 205 / 100 + 120 + 19) / 20 * 20;
}

unsigned
munch_cp_request_ma(unsigned mw, unsigned mv, unsigned source_ma)
{
	if (mw == 0 || mw > MUNCH_CP_MAX_MW || mv < 5000 || mv > 10000) {
		return 0;
	}
	/* Leave headroom for source voltage and current tolerance. */
	unsigned ma = mw * 1000 / (mv + 250);
	if (ma <= 150) {
		return 0;
	}
	ma -= 150;
	if (ma > source_ma) {
		ma = source_ma;
	}
	/* A 2:1 converter can deliver roughly twice its input current. */
	if (ma > 1850) {
		ma = 1850;
	}
	ma = ma / 50 * 50;
	return ma >= 500 ? ma : 0;
}

const char *
munch_cp_battery_exit(const struct munch_cp_battery *b, int pressure)
{
	if (b->temp_dc < 150 || b->temp_dc > 450) {
		return "battery temperature";
	}
	if (b->soc >= 90) {
		return "battery SOC";
	}
	if (b->mv < 3500 || b->mv >= MUNCH_CP_CV_MV) {
		return "battery voltage";
	}
	if (b->ma > MUNCH_CP_MAX_IBAT) {
		return "battery current";
	}
	if (pressure < 0 || pressure >= 2) {
		return "thermal pressure or stop";
	}
	return b->hold ? "battery hold" : NULL;
}

const char *
munch_cp_sample_exit(const struct munch_cp_sample *s, unsigned requested_mv,
    unsigned mw, unsigned *over_samples)
{
	if (s->fault || !s->switching || s->die_dc >= 1000) {
		return "pump fault or alarm";
	}
	if (s->vbat_mv < 3500 || s->vbat_mv >= MUNCH_CP_CV_MV) {
		return "pump battery voltage";
	}
	if (s->ibat_ma > MUNCH_CP_MAX_IBAT) {
		return "pump battery current";
	}
	if (s->vbus_error || s->vbus_mv < s->vbat_mv * 2 || s->vbus_mv > s->vbat_mv * 2 + 800 ||
	    s->vbus_mv + 450 < requested_mv || s->vbus_mv > requested_mv + 250) {
		return "VBUS outside window";
	}
	if ((uint64_t)s->vbus_mv * s->ibus_ma <= (uint64_t)mw * 1000) {
		*over_samples = 0;
		return NULL;
	}
	return ++*over_samples >= 2 ? "input power above cap" : NULL;
}

unsigned
munch_cp_next_mv(const struct munch_cp_sample *s, unsigned mv, unsigned ma,
    const struct munch_pps_apdo *apdo)
{
	const unsigned step = MUNCH_CP_STEP_MV;
	unsigned upper = s->vbat_mv * 2 + 650;
	unsigned lower = s->vbat_mv * 2 + 120;

	if ((s->ibus_ma > ma || s->ibat_ma > 3800 || mv > upper) &&
	    mv >= apdo->min_mv + step && mv >= lower + step) {
		return mv - step;
	}
	if (s->ibus_ma + 100 < ma && s->ibat_ma < 3800 &&
	    mv + step <= upper && mv + step <= apdo->max_mv && mv + step <= 9800) {
		return mv + step;
	}
	return mv;
}

enum munch_cp_keepalive
munch_cp_keepalive(uint64_t now, uint64_t sent_at)
{
	uint64_t elapsed = now - sent_at;

	return elapsed >= 10000 ? MUNCH_CP_MISSED : elapsed >= 8000 ? MUNCH_CP_REFRESH : MUNCH_CP_WAIT;
}

#ifndef MUNCH_CHARGE_HOST_TEST
#include <kern/clock.h>
#include <kern/locks.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

enum {
	SDA = 44, SCL = 45, PULL_UP = 3, OUTPUT = 1 << 9,
	BQ_ADDR = 0x66, LN_ADDR = 0x51,
	BQ_ID = 0x13, BQ_ID_VALUE = 0x10, BQ_CONTROL = 0x0c, BQ_ENABLE = 0x80,
	LN_ID = 0x00, LN_ID_VALUE = 0x42, LN_CONTROL = 0x1e,
	LN_MODE_MASK = 0x09, LN_STANDBY = 0x08,
};

static LCK_GRP_DECLARE(se15_group, "munch-se15");
static LCK_MTX_DECLARE(se15_lock, &se15_group);
static vm_offset_t tlmm;
static uint8_t chip;
static bool may_be_on;

void
hakios_munch_se15_lock(void)
{
	lck_mtx_lock(&se15_lock);
}

void
hakios_munch_se15_unlock(void)
{
	lck_mtx_unlock(&se15_lock);
}

static volatile uint32_t *
gpio(unsigned pin, unsigned reg)
{
	return (volatile uint32_t *)(tlmm + pin * 0x1000 + reg);
}

static void
cp_delay(void)
{
	uint64_t until;

	clock_interval_to_deadline(5, NSEC_PER_USEC, &until);
	while (mach_absolute_time() < until) {
	}
}

static void
line(unsigned pin, bool release)
{
	*gpio(pin, 4) = 0;
	*gpio(pin, 0) = PULL_UP | (release ? 0 : OUTPUT);
}

static bool
high(unsigned pin)
{
	return (*gpio(pin, 4) & 1) != 0;
}

static bool
clock_high(void)
{
	line(SCL, true);
	for (unsigned i = 0; i < 20; i++) {
		cp_delay();
		if (high(SCL)) {
			return true;
		}
	}
	return false;
}

static bool
start(void)
{
	line(SDA, true);
	cp_delay();
	if (!clock_high() || !high(SDA)) {
		return false;
	}
	line(SDA, false);
	cp_delay();
	line(SCL, false);
	return true;
}

static bool
stop(void)
{
	line(SDA, false);
	cp_delay();
	bool ok = clock_high();

	line(SDA, true);
	cp_delay();
	return ok && high(SDA);
}

static bool
bit(bool release, bool *in)
{
	line(SDA, release);
	cp_delay();
	bool ok = clock_high();

	*in = high(SDA);
	line(SCL, false);
	return ok;
}

static bool
send_byte(uint8_t data)
{
	bool in;

	for (unsigned i = 0; i < 8; i++, data <<= 1) {
		bool one = (data & 0x80) != 0;

		if (!bit(one, &in) || in != one) {
			return false;
		}
	}
	return bit(true, &in) && !in;
}

static bool
read_byte(uint8_t *data, bool last)
{
	bool in;
	uint8_t value = 0;

	for (unsigned i = 0; i < 8; i++) {
		if (!bit(true, &in)) {
			return false;
		}
		value = (uint8_t)((value << 1) | in);
	}
	*data = value;
	return bit(last, &in);
}

/* GPIO 44/45 on Kona's SE15. Share the transaction lock with the AW86927. */
static bool
transfer(uint8_t address, uint8_t reg, uint8_t *data, unsigned count, bool read)
{
	hakios_munch_se15_lock();
	uint32_t sda_cfg = *gpio(SDA, 0), scl_cfg = *gpio(SCL, 0);
	uint32_t sda_out = *gpio(SDA, 4) & 2, scl_out = *gpio(SCL, 4) & 2;

	line(SDA, true);
	line(SCL, true);
	cp_delay();
	bool idle = high(SDA) && high(SCL);
	bool ok = idle && start() && send_byte(address << 1) && send_byte(reg);

	if (ok && read) {
		ok = start() && send_byte((address << 1) | 1);
	}
	for (unsigned i = 0; ok && i < count; i++) {
		ok = read ? read_byte(&data[i], i + 1 == count) : send_byte(data[i]);
	}
	if (idle) {
		ok = stop() && ok;
	}
	*gpio(SDA, 4) = sda_out;
	*gpio(SCL, 4) = scl_out;
	*gpio(SDA, 0) = sda_cfg;
	*gpio(SCL, 0) = scl_cfg;
	hakios_munch_se15_unlock();
	return ok;
}

static bool
cp_read(uint8_t reg, uint8_t *data, unsigned count)
{
	return transfer(chip, reg, data, count, true);
}

static bool
cp_put(uint8_t reg, uint8_t mask, uint8_t value)
{
	uint8_t data;

	if (!cp_read(reg, &data, 1)) {
		return false;
	}
	data = (data & ~mask) | value;
	return transfer(chip, reg, &data, 1, false) && cp_read(reg, &data, 1) &&
	       (data & mask) == value;
}

struct cp_setting {
	uint8_t reg, mask, value;
};

/* munch-sm8250.dtsi bq25970-master@66: OVP and OCP trip and alarm limits. */
static const struct cp_setting bq_settings[] = {
	{ 0x00, 0xbf, (4550 - 3475) / 25 },       /* battery OVP */
	{ 0x01, 0xbf, 0x80 | (4525 - 3500) / 25 }, /* battery OVP alarm, disabled in DTS */
	{ 0x02, 0x80, 0x80 },                    /* unused battery OCP / UCP */
	{ 0x03, 0x80, 0x80 },
	{ 0x04, 0x80, 0x80 },
	{ 0x05, 0x07, 14 - 11 },                 /* VAC OVP */
	{ 0x06, 0x7f, (12000 - 5950) / 50 },     /* bus OVP */
	{ 0x07, 0xff, (11000 - 6000) / 50 },     /* bus OVP alarm */
	{ 0x08, 0x8f, (3750 - 1000) / 250 },     /* bus OCP */
	{ 0x09, 0xff, (3500 - 1000) / 50 },     /* bus OCP alarm */
	{ 0x0b, 0x84, 0x04 },                    /* e404: watchdog disabled */
	{ 0x0c, 0x07, 0x06 },                    /* external NTC trips disabled in DTS */
	{ 0x14, 0xed, 0x80 },                    /* continuous ADC, 15-bit, IBUS enabled */
	{ 0x15, 0xff, 0x62 },                    /* VBUS, VBAT, IBAT, TBUS, TDIE */
	{ 0x28, 0xff, 0x15 },                    /* TBUS NTC threshold */
	{ 0x29, 0xff, 0x15 },                    /* TBAT NTC threshold */
	{ 0x2a, 0xff, (145 - 30) * 2 },          /* TDIE alarm, 0.5 C/code */
};

/* munch-sm8250.dtsi ln8000@51: standalone master; VAC OVP tops out at 13 V. */
static const struct cp_setting ln_settings[] = {
	{ 0x28, 0xff, (4710000 * 100 / 102 - 3725000) / 5000 }, /* VBAT OVP via VFLOAT */
	{ 0x1b, 0x7f, (3750 - 700) / 50 },       /* e404 IIN/OCP offset; lowered on entry */
	{ 0x20, 0x0c, 0x0c },                   /* VAC OVP 13 V */
	{ 0x21, 0x74, 0x00 },                   /* IIN OCP, VBAT/VAC/VIN OVP enabled */
	{ 0x1c, 0x36, 0x04 },                   /* enable regulation and die protection */
	{ 0x1e, 0x04, 0x04 },                   /* reverse-current protection */
	{ 0x25, 0xf3, 0x00 },                   /* no automatic fault recovery */
	{ 0x26, 0x82, 0x00 },                   /* e404: watchdog off, ADC running */
	{ 0x23, 0xe0, 0x40 },                   /* stop ADC while configuring it */
	{ 0x22, 0xff, 226 },                    /* NTC alarm code */
	{ 0x24, 0xff, 0xbf },                   /* ADC channels; external NTC trips off */
	{ 0x23, 0xe3, 0xc0 },                   /* continuous ADC (no hibernation) */
	{ 0x27, 0xff, 0x0e },                   /* e404 threshold defaults */
};

static bool
cp_set_mode(bool on)
{
	return chip == BQ_ADDR ? cp_put(BQ_CONTROL, BQ_ENABLE, on ? BQ_ENABLE : 0) :
	       cp_put(LN_CONTROL, LN_MODE_MASK, on ? 0 : LN_STANDBY);
}

bool
hakios_munch_cp_stop(void)
{
	if (!may_be_on) {
		return true;
	}
	if (!cp_set_mode(false)) {
		return false;
	}
	for (unsigned i = 0; i < 3; i++) {
		uint8_t status;
		bool bq = chip == BQ_ADDR;

		if (cp_read(bq ? 0x0a : 0x03, &status, 1) &&
		    (bq ? !(status & 4) : ((status & 3) != 0 && !(status & 0x0c)))) {
			may_be_on = false;
			return true;
		}
	}
	return false;
}

bool
hakios_munch_cp_prepare(void)
{
	uint8_t bq_id, ln_id;
	uint8_t mode;
	const struct cp_setting *settings;
	unsigned count;

	if (tlmm == 0) {
		tlmm = ml_io_map(0x0f500000UL, 0x83000UL);
		if (tlmm == 0) {
			return false;
		}
	}
	bool bq = transfer(BQ_ADDR, BQ_ID, &bq_id, 1, true) && bq_id == BQ_ID_VALUE;
	bool ln = transfer(LN_ADDR, LN_ID, &ln_id, 1, true) && ln_id == LN_ID_VALUE;

	if (bq == ln) {
		return false;
	}
	chip = bq ? BQ_ADDR : LN_ADDR;
	if (bq && (!cp_read(BQ_CONTROL, &mode, 1) ||
	    ((mode & 0x60) != 0x40 && (mode & 0x60) != 0))) {
		return false;
	}
	/* This also makes cleanup retry a failed or ambiguous disable. */
	may_be_on = true;
	if (!hakios_munch_cp_stop()) {
		return false;
	}
	settings = bq ? bq_settings : ln_settings;
	count = bq ? sizeof(bq_settings) / sizeof(*settings) : sizeof(ln_settings) / sizeof(*settings);
	for (unsigned i = 0; i < count; i++) {
		if (!cp_put(settings[i].reg, settings[i].mask, settings[i].value)) {
			return false;
		}
	}
	printf("munch-cp: %s master protections verified\n", bq ? "BQ25970" : "LN8000");
	return true;
}

bool
hakios_munch_cp_enable(unsigned ma)
{
	/* LN8000 IIN hardware regulation follows the initial PPS request. */
	if (chip == LN_ADDR && !cp_put(0x1b, 0x7f, ma / 50)) {
		return false;
	}
	may_be_on = true;
	return cp_set_mode(true);
}

static unsigned
be16(const uint8_t *data)
{
	return (data[0] & 0x7f) * 256 + data[1];
}

/* bq2597x_check_alarm_status(), bq2597x_check_fault_status(), bq2597x_get_adc_data(). */
static bool
bq_sample(struct munch_cp_sample *s)
{
	uint8_t status[13], adc[18];

	if (!cp_read(0x05, status, sizeof(status)) || !cp_read(0x16, adc, sizeof(adc))) {
		return false;
	}
	s->switching = (status[5] & 0x04) != 0;
	s->vbus_error = (status[5] & 0x30) != 0;
	s->fault = (status[0] & 0xc0) || (status[5] & 0x0a) ||
	    (status[6] & 0x08) || ((status[8] | status[9]) & 0xf8) ||
	    status[11] || status[12];
	s->ibus_ma = be16(adc);
	s->vbus_mv = be16(adc + 2);
	s->vbat_mv = be16(adc + 8);
	s->ibat_ma = (adc[10] & 0x80) ? -(int)be16(adc + 10) : (int)be16(adc + 10);
	s->bus_ntc_raw = be16(adc + 12);
	s->die_dc = (adc[16] & 0x80) ? -(int)be16(adc + 16) * 5 : (int)be16(adc + 16) * 5;
	return true;
}

/* ln8000_check_status(), ln8000_get_adc_data(), ln8000_convert_adc_code(). */
static bool
ln_sample(struct munch_cp_sample *s)
{
	uint8_t status[4], adc[10];

	if (!cp_read(0x03, status, sizeof(status))) {
		return false;
	}
	bool paused = cp_put(0x26, 0x02, 0x02);
	bool read = paused && cp_read(0x09, adc, sizeof(adc));
	bool resumed = cp_put(0x26, 0x02, 0);

	if (!read || !resumed) {
		return false;
	}
	s->switching = (status[0] & 0x0f) == 0x04;
	s->vbus_error = false;
	s->ibus_ma = (((adc[1] & 3) << 8) | adc[0]) * 4890 / 1000;
	s->vbus_mv = (((adc[3] & 0x3f) << 4) | (adc[2] >> 4)) * 16;
	s->vbat_mv = (((adc[6] & 3) << 8) | adc[5]) * 5;
	s->die_dc = (935 - (((adc[7] & 0x0f) << 6) | (adc[6] >> 2))) * 1000 / 2300;
	s->bus_ntc_raw = ((unsigned)adc[9] << 2) | (adc[8] >> 6);
	s->ibat_ma = (int)s->ibus_ma * 2; /* LN8000 has no battery current ADC. */
	s->fault = (status[1] & 0x7c) || status[2] || (status[3] & 0xa0) ||
	    s->vbus_mv >= 11000 || s->vbat_mv >= 4675 || s->ibus_ma >= 3500;
	return true;
}

bool
hakios_munch_cp_sample(struct munch_cp_sample *sample)
{
	return chip == BQ_ADDR ? bq_sample(sample) : ln_sample(sample);
}
#endif
