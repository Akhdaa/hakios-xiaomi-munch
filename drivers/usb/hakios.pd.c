/* SPDX-License-Identifier: APSL-2.0 */
/*
 * Based on xiongnemo/hakios-alioth 4572ed8.
 *
 * hakios.pd.c (2026-12-04): USB Power Delivery on Munch's PD PHY (PM8150B, SPMI peripheral 0x217 at 0x1700),
 * boot-arg usb_pd=1 (off by default; with usb=2/3's automatic roles only: hakios.otg.c starts this). What for: a
 * USB-C hub with a charger on it is the port's SOURCE (Rp), so the phone is its sink and, by Type-C's default, a USB
 * device -- its keyboard, its disk are not this phone's. With PD the phone takes a 5 V contract from the hub
 * (charging) and swaps the DATA role (DR_Swap) to become the host (hakios.pd_pe.c, the policy engine, tested on the
 * computer by devices/munch/hosttests/pd_pe_test.c); hakios.otg.c's role_step then switches the controller to host
 * mode as for an OTG adapter. The hub remains the source and keeps powering the port and its devices.
 *
 * The PHY (registers as Linux's qcom_pmic_typec_pdphy.c has them): MSG_CONFIG 0x40 ([3] data role DFP, [2] power
 * role source, [1:0] the revision: 1 = 2.0), TX_SIZE 0x42 (bytes - 1), TX_CONTROL 0x44 ([0] send a message, [1] a
 * signal, [4:2] frame type, [6:5] retries), EN_CONTROL 0x46, RX_SIZE 0x48 (bytes - 1), RX_STATUS 0x4a, RX_ACKNOWLEDGE
 * 0x4b (0: the receive buffer given back to the PHY), FRAME_FILTER 0x4c (0x21: SOP and hard reset), the transmit
 * buffer 0x60 (header) / 0x62 (data), the receive buffer 0x80. GoodCRC is the PHY's own. Its events (the device tree's
 * order: sig-tx, sig-rx, msg-tx, msg-rx, msg-tx-failed, msg-tx-discarded, msg-rx-discarded, fr-swap) are polled in
 * the latched status 0x18 and cleared at 0x14 -- never enabled as interrupts (INT_EN untouched).
 *
 * Timing: a sink answers Source_Capabilities with its Request within tSenderResponse (24 ms) and a DR_Swap within
 * tReceiverResponse (15 ms) -- the PHY is looked at every millisecond while this phone is attached as a sink (and
 * every 100 ms otherwise, the PHY off). Only after the port has been free once (the loader's computer cable out:
 * hakios_otg_dual_role), so a run on the loader's cable never talks PD to the computer.
 *
 * Log the first latched events and RX buffer ownership for each attachment. Treat missing TX completion as failure.
 */
#include <stdarg.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <sys/systm.h>
#include <stdbool.h>

#include "hakios.pd_pe.h"

/* (as hakios.otg.c declares them: not in the headers a bsd/dev file sees) */
extern kern_return_t thread_terminate(thread_t thread);
extern void loader_log_line(const char *line);
extern void thread_set_thread_name(thread_t thread, const char *name);

extern bool hakios_otg_pdphy_read(uint8_t reg, uint8_t *bytes, uint32_t count);
extern bool hakios_otg_pdphy_write(uint8_t reg, uint8_t value);
extern int hakios_otg_typec_sink(void);
extern bool hakios_otg_dual_role(void);
extern bool hakios_munch_vreg(const char *, uint32_t, bool, uint32_t) __attribute__((weak_import));

bool hakios_pd_host(void);
unsigned hakios_pd_current_ma(void);
void hakios_pd_start(void);
void hakios_pd_stop(void);

#define PDPHY_INT_SET_TYPE      0x11
#define PDPHY_INT_POL_HIGH      0x12
#define PDPHY_INT_POL_LOW       0x13
#define PDPHY_INT_LATCHED_CLR   0x14
#define PDPHY_INT_LATCHED_STS   0x18
#define PDPHY_MSG_CONFIG        0x40
#define PDPHY_TX_SIZE           0x42
#define PDPHY_TX_CONTROL        0x44
#define PDPHY_EN_CONTROL        0x46
#define PDPHY_RX_SIZE           0x48
#define PDPHY_RX_STATUS         0x4a
#define PDPHY_RX_ACK            0x4b
#define PDPHY_FRAME_FILTER      0x4c
#define PDPHY_TX_BUF_HDR        0x60
#define PDPHY_TX_BUF_DATA       0x62
#define PDPHY_RX_BUF            0x80
#define RX_BUFFER_TOKEN         0x01

#define MSG_CONFIG_DATA_DFP     0x08
#define MSG_CONFIG_POWER_SRC    0x04
#define MSG_CONFIG_REV_MASK     0x03
#define TX_SEND_MSG             0x01
#define TX_RETRIES_3            0x60    /* (PD 2.0: nRetryCount 3) */
#define FRAME_FILTER_SOP_HR     0x21
#define RX_FRAME_TYPE_MASK      0x07
#define VRM_MODE_LDO_HPM        7

#define IRQ_SIG_RX              0x02    /* a hard reset signalled to us */
#define IRQ_MSG_TX              0x04    /* sent: GoodCRC in */
#define IRQ_MSG_RX              0x08
#define IRQ_MSG_TX_FAILED       0x10
#define IRQ_MSG_TX_DISCARDED    0x20
#define IRQ_MSG_RX_DISCARDED    0x40

static bool pd_wanted, pd_stopping, phy_on, phy_touched, ldo_voted;
static uint8_t saved_irq[3];
static bool irq_saved;
static unsigned contract_ma;
static bool pd_dfp;            /* the policy engine made this phone the data host */
static struct pd_pe pe;
static unsigned said_raw;               /* (the first few raw polling values said) */
static uint64_t rx_count, tx_count, polls;

static uint64_t
now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static void pd_log(const char *format, ...) __printflike(1, 2);

static void
pd_log(const char *format, ...)
{
	char line[240];
	va_list args;

	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	loader_log_line(line);
	if (!__atomic_load_n(&pd_stopping, __ATOMIC_ACQUIRE)) {
		printf("%s", line);
	}
}

static void
phy_say(void *ctx, const char *line)
{
	(void)ctx;
	pd_log("pd: %s\n", line);
}

static bool
w(uint8_t reg, uint8_t value)
{
	return hakios_otg_pdphy_write(reg, value);
}

static uint8_t
r(uint8_t reg)
{
	uint8_t v = 0xff;

	(void)hakios_otg_pdphy_read(reg, &v, 1);
	return v;
}

static int
phy_set_roles(void *ctx, int data_dfp, int power_source)
{
	uint8_t cfg = r(PDPHY_MSG_CONFIG);

	(void)ctx;
	if (cfg == 0xff) {
		pd_log("pd: MSG_CONFIG unread: the roles not set\n");
		return 0;
	}
	if (power_source) {
		return 0;
	}
	cfg = (uint8_t)((cfg & ~(MSG_CONFIG_DATA_DFP | MSG_CONFIG_POWER_SRC)) | (data_dfp ? MSG_CONFIG_DATA_DFP : 0));
	return w(PDPHY_MSG_CONFIG, cfg) && r(PDPHY_MSG_CONFIG) == cfg;
}

static void
phy_data_role(void *ctx, int dfp)
{
	(void)ctx;
	__atomic_store_n(&pd_dfp, dfp != 0, __ATOMIC_RELEASE);
}

/* 0: handed to the PHY; 2: a received message is waiting in the PHY (ours discarded, as the PHY would) */
static int
phy_tx(void *ctx, const struct pd_msg *m)
{
	unsigned count = PD_HDR_COUNT(m->header), size = 2 + 4 * count;
	uint8_t ack;

	(void)ctx;
	if (hakios_otg_typec_sink() != 1 || !hakios_otg_dual_role()) {
		return 1;
	}
	ack = r(PDPHY_RX_ACK);
	if (ack == 0xff) {
		return 1;
	}
	if ((ack & RX_BUFFER_TOKEN) != 0) {
		return 2;
	}
	if (!w(PDPHY_TX_CONTROL, 0) || r(PDPHY_TX_CONTROL) != 0 ||
	    !w(PDPHY_TX_BUF_HDR, (uint8_t)m->header) ||
	    !w(PDPHY_TX_BUF_HDR + 1, (uint8_t)(m->header >> 8))) {
		return 1;
	}
	for (unsigned i = 0; i < 4 * count; i++) {
		if (!w((uint8_t)(PDPHY_TX_BUF_DATA + i), (uint8_t)(m->obj[i / 4] >> (8 * (i % 4))))) {
			return 1;
		}
	}
	if (!w(PDPHY_TX_SIZE, (uint8_t)(size - 1)) || !w(PDPHY_TX_CONTROL, TX_RETRIES_3 | TX_SEND_MSG)) {
		return 1;
	}
	tx_count++;
	return 0;
}

static const struct pd_pe_ops ops = { phy_tx, phy_set_roles, phy_data_role, phy_say };

static bool
phy_stop(void)
{
	bool ok = true;

	phy_touched = true;
	ok &= w(PDPHY_TX_CONTROL, 0);
	ok &= w(PDPHY_FRAME_FILTER, 0);
	ok &= w(PDPHY_EN_CONTROL, 0);
	phy_on = false;
	if (irq_saved) {
		ok &= w(PDPHY_INT_LATCHED_CLR, 0xff);
		ok &= w(PDPHY_INT_SET_TYPE, saved_irq[0]);
		ok &= w(PDPHY_INT_POL_HIGH, saved_irq[1]);
		ok &= w(PDPHY_INT_POL_LOW, saved_irq[2]);
	}
	if (ok) {
		phy_touched = false;
		irq_saved = false;
	}
	return ok;
}

static bool
phy_start(void)
{
	if (!ldo_voted) {
		/* Reuse Munch's AP RPMh VRM vote for PM8150 L2, held until reset. */
		ldo_voted = hakios_munch_vreg != NULL && hakios_munch_vreg("ldoa2", 3072, true, VRM_MODE_LDO_HPM);
		pd_log("pd: PM8150 L2 3.072 V vote %s\n", ldo_voted ? "OK" : "failed");
		if (!ldo_voted) {
			return false;
		}
	}
	if (hakios_otg_typec_sink() != 1 || !hakios_otg_dual_role() || !phy_stop()) {
		return false;
	}
	delay(500);
	uint8_t cfg = r(PDPHY_MSG_CONFIG);

	if (cfg == 0xff || !hakios_otg_pdphy_read(PDPHY_INT_SET_TYPE, saved_irq, sizeof(saved_irq))) {
		pd_log("pd: PD PHY setup registers unreadable\n");
		return false;
	}
	phy_touched = irq_saved = true;
	/* Edge, rising, for the polled latch. Leave the interrupt enables untouched. */
	if (!w(PDPHY_INT_SET_TYPE, 0xff) || !w(PDPHY_INT_POL_HIGH, 0xff) ||
	    !w(PDPHY_INT_POL_LOW, 0) || !w(PDPHY_INT_LATCHED_CLR, 0xff) ||
	    !w(PDPHY_MSG_CONFIG, (uint8_t)((cfg & ~(MSG_CONFIG_REV_MASK | MSG_CONFIG_DATA_DFP | MSG_CONFIG_POWER_SRC)) | PD_REV20)) ||
	    !w(PDPHY_EN_CONTROL, 1) || !w(PDPHY_FRAME_FILTER, FRAME_FILTER_SOP_HR) || !w(PDPHY_RX_ACK, 0)) {
		pd_log("pd: PD PHY setup failed\n");
		(void)phy_stop();
		return false;
	}
	phy_on = true;
	pd_log("pd: PD PHY on (MSG_CONFIG %#04x, EN_CONTROL %#04x, FRAME_FILTER %#04x)\n",
	    r(PDPHY_MSG_CONFIG), r(PDPHY_EN_CONTROL), r(PDPHY_FRAME_FILTER));
	return true;
}

/* a received message: its size, the buffer, given back; false if there was none */
static bool
phy_rx(struct pd_msg *m)
{
	uint8_t buf[30], size_reg = r(PDPHY_RX_SIZE), status = r(PDPHY_RX_STATUS);
	unsigned size = (unsigned)size_reg + 1;
	bool ok = size >= 2 && size <= sizeof(buf) && (status & RX_FRAME_TYPE_MASK) == 0;

	for (unsigned at = 0; ok && at < size; at += 8) {
		unsigned n = size - at < 8 ? size - at : 8;

		ok = hakios_otg_pdphy_read((uint8_t)(PDPHY_RX_BUF + at), buf + at, n);
	}
	if (!w(PDPHY_RX_ACK, 0) || !ok) {
		return false;
	}
	if (!pd_msg_decode(m, buf, size)) {
		return false;
	}
	rx_count++;
	return true;
}

static void
pd_thread(__unused void *parameter, __unused wait_result_t result)
{
	bool said_waiting = false, wait_detach = false;

	pd_pe_init(&pe, &ops, NULL);
	pd_log("pd: usb_pd=1: a charging USB-C hub on the port is asked for 5 V and the host role (PD 2.0, the PM8150B PD "
	    "PHY); only after the port has been free once\n");
	while (!__atomic_load_n(&pd_stopping, __ATOMIC_ACQUIRE)) {
		int sink = hakios_otg_typec_sink();

		if (sink != 1 || !hakios_otg_dual_role()) {
			if (phy_on) {
				pd_pe_detach(&pe);
				__atomic_store_n(&contract_ma, 0, __ATOMIC_RELEASE);
				pd_log("pd: detached: PD PHY %s (%llu messages in, %llu out)\n",
				    phy_stop() ? "off" : "shutdown failed", (unsigned long long)rx_count,
				    (unsigned long long)tx_count);
			}
			if (sink == 0) {
				wait_detach = false;
			}
			if (sink == 1 && !said_waiting) {
				said_waiting = true;
				pd_log("pd: a source on the port, but the port has not been free yet (the loader's cable?): no PD\n");
			}
			delay_for_interval(100, NSEC_PER_MSEC);
			continue;
		}
		if (wait_detach) {
			delay_for_interval(100, NSEC_PER_MSEC);
			continue;
		}
		if (!phy_on) {
			said_raw = 0;
			if (!phy_start()) {
				wait_detach = true;
				continue;
			}
			pd_pe_attach(&pe, now_ms());
		}
		polls++;
		uint8_t latched = r(PDPHY_INT_LATCHED_STS), ack = r(PDPHY_RX_ACK);

		if (latched != 0 && latched != 0xff && !w(PDPHY_INT_LATCHED_CLR, latched)) {
			pd_pe_detach(&pe);
			__atomic_store_n(&contract_ma, 0, __ATOMIC_RELEASE);
			(void)phy_stop();
			wait_detach = true;
			continue;
		}
		if (said_raw < 8 && ((latched != 0 && latched != 0xff) || ack != 0)) {
			said_raw++;
			pd_log("pd: poll %llu: latched %#04x, RX_ACK %#04x\n", (unsigned long long)polls, latched, ack);
		}
		if (latched != 0xff) {
			if (latched & IRQ_SIG_RX) {
				/* (as Linux's reset work: transmit off, the filter off and on again) */
				(void)w(PDPHY_TX_CONTROL, 0);
				(void)w(PDPHY_FRAME_FILTER, 0);
				(void)w(PDPHY_FRAME_FILTER, FRAME_FILTER_SOP_HR);
				pd_pe_hard_reset_rx(&pe, now_ms());
			} else if (latched & IRQ_MSG_TX) {
				pd_pe_tx_done(&pe, PD_TX_OK, now_ms());
			} else if (latched & IRQ_MSG_TX_FAILED) {
				pd_pe_tx_done(&pe, PD_TX_FAILED, now_ms());
			} else if (latched & IRQ_MSG_TX_DISCARDED) {
				pd_pe_tx_done(&pe, PD_TX_DISCARDED, now_ms());
			}
			if (latched & IRQ_MSG_RX_DISCARDED) {
				pd_log("pd: the PHY discarded a received message (the buffer was not given back in time)\n");
			}
		}
		if ((ack != 0xff && (ack & RX_BUFFER_TOKEN) != 0) ||
		    (latched != 0xff && (latched & IRQ_MSG_RX))) {
			struct pd_msg m = { 0 };

			if (phy_rx(&m)) {
				pd_pe_rx(&pe, &m, now_ms());
			}
		}
		pd_pe_tick(&pe, now_ms());
		if (pe.state == PE_STOPPED) {
			pd_pe_detach(&pe);
			(void)phy_stop();
			wait_detach = true;
		}
		__atomic_store_n(&contract_ma, pe.contract_ma, __ATOMIC_RELEASE);
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	thread_terminate(current_thread());
}

bool
hakios_pd_host(void)
{
	return __atomic_load_n(&pd_dfp, __ATOMIC_ACQUIRE);
}

unsigned
hakios_pd_current_ma(void)
{
	unsigned ma = __atomic_load_n(&contract_ma, __ATOMIC_ACQUIRE);

	return ma != 0 ? ma : 500;
}

/* (hakios.otg.c, usb_pd=1 with the PD PHY's channel ours to write) */
void
hakios_pd_start(void)
{
	thread_t thread;

	if (pd_wanted) {
		return;
	}
	if (kernel_thread_start(pd_thread, NULL, &thread) == KERN_SUCCESS) {
		pd_wanted = true;
		thread_set_thread_name(thread, "pd:pd_thread");
		thread_deallocate(thread);
	} else {
		pd_log("pd: could not start the policy worker\n");
	}
}

/* Loader return runs with interrupts disabled and the other CPUs stopped. Use bounded SPMI transfers. */
void
hakios_pd_stop(void)
{
	__atomic_store_n(&pd_stopping, true, __ATOMIC_RELEASE);
	if (pd_wanted || phy_touched) {
		bool ok = !phy_touched || phy_stop();

		pd_log("pd: at the run's end: PD PHY %s (%llu messages in, %llu out, %u caps, %u requests, %u hard resets)\n",
		    ok ? "quiesced" : "shutdown failed", (unsigned long long)rx_count,
		    (unsigned long long)tx_count, pe.caps_seen, pe.requests, pe.hard_resets_seen);
	}
}
