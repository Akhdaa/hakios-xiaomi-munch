// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2014-2015, 2017-2019, The Linux Foundation. All rights reserved.
 * Copyright (C) 2021 XiaoMi, Inc.
 * Ported from the e404 munch kernel (drivers/esoc/esoc-mdm-4x.c)
 * Ported from the e404 munch kernel (drivers/esoc/esoc-mdm-pon.c)
 * Ported from the e404 munch kernel (drivers/esoc/esoc-mdm.h)
 */

#include <kern/clock.h>
#include <mach/mach_types.h>

extern int hakios_munch_modem_inputs(void);
extern void hakios_munch_modem_progress(const char *format, ...) __printflike(1, 2);

void munch_esoc_power_on(vm_offset_t tlmm);
bool munch_esoc_shutdown(bool leaving);
bool munch_esoc_cold_reset(vm_offset_t tlmm);

#define AP2MDM_STATUS   56u
#define AP2MDM_ERRFATAL 57u
#define MDM_MODEM_TIMEOUT_MS 3000u

/* The modem thread and terminal loader return run on the boot CPU. Publish
 * the mapping before driving either pin so return can interrupt any step. */
static vm_offset_t active_tlmm;

static void
esoc_log(const char *event, int pins)
{
	hakios_munch_modem_progress("eSoC %s; MDM2AP status=%d errfatal=%d", event,
	    pins < 0 ? -1 : (pins >> 1) & 1, pins < 0 ? -1 : pins & 1);
}

static void
esoc_drive(vm_offset_t tlmm, unsigned pin, bool high)
{
	volatile uint32_t *cfg = (volatile uint32_t *)(tlmm + 0x1000u * pin);
	volatile uint32_t *io = cfg + 1;

	/* Preload the latch before enabling output. Kona mdm_active selects
	 * function 0, 16 mA drive and no pull on both AP outputs. */
	*io = high ? 2u : 0u;
	__asm__ volatile("dsb sy" ::: "memory");
	*cfg = (*cfg & ~0x3ffu) | (1u << 9) | (7u << 6);
	__asm__ volatile("dsb sy" ::: "memory");
	esoc_log(pin == AP2MDM_ERRFATAL ? "AP2MDM ERRFATAL=0" :
	    (high ? "AP2MDM STATUS=1" : "AP2MDM STATUS=0"), hakios_munch_modem_inputs());
}

bool
munch_esoc_shutdown(bool leaving)
{
	uint64_t deadline;
	vm_offset_t tlmm = __atomic_load_n(&active_tlmm, __ATOMIC_ACQUIRE);
	if (!tlmm) {
		return true;
	}
	int previous = hakios_munch_modem_inputs();
	bool low = false;

	esoc_log("shutdown request", previous);
	esoc_drive(tlmm, AP2MDM_STATUS, false);
	clock_interval_to_deadline(MDM_MODEM_TIMEOUT_MS, NSEC_PER_MSEC, &deadline);
	for (;;) {
		int pins = hakios_munch_modem_inputs();
		if (pins != previous) {
			esoc_log("input change", pins);
			previous = pins;
		}
		if (pins < 0) {
			esoc_log("shutdown inputs unavailable", pins);
			break;
		}
		if (!(pins & 2)) {
			esoc_log("shutdown status low", pins);
			low = true;
			break;
		}
		if (mach_absolute_time() >= deadline) {
			esoc_log("shutdown timeout (3000 ms)", pins);
			break;
		}
		/* Loader return can have interrupts masked and other CPUs stopped. */
		if (!leaving) {
			delay_for_interval(1, NSEC_PER_MSEC);
		}
	}
	__atomic_store_n(&active_tlmm, 0, __ATOMIC_RELEASE);
	return low;
}

void
munch_esoc_power_on(vm_offset_t tlmm)
{
	__atomic_store_n(&active_tlmm, tlmm, __ATOMIC_RELEASE);
	esoc_drive(tlmm, AP2MDM_ERRFATAL, false);
	/* The PMX55 PON channel is unavailable. Retain the first-PON delay. */
	delay_for_interval(150, NSEC_PER_MSEC);
	esoc_drive(tlmm, AP2MDM_STATUS, true);
	/* Munch has no PBLRDY. Preserve the existing local PCIe settling time. */
	delay_for_interval(200, NSEC_PER_MSEC);
	esoc_log("power-on settle complete", hakios_munch_modem_inputs());
}

bool
munch_esoc_cold_reset(vm_offset_t tlmm)
{
	__atomic_store_n(&active_tlmm, tlmm, __ATOMIC_RELEASE);
	esoc_log("GPIO cycle (PMX55 reset unavailable)", hakios_munch_modem_inputs());
	if (!munch_esoc_shutdown(false)) {
		return false;
	}
	munch_esoc_power_on(tlmm);
	return true;
}
