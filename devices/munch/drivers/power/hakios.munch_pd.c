// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2016-2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2016-2018, The Linux Foundation. All rights reserved.
 * Copyright (C) 2021 XiaoMi, Inc.
 * Ported from the e404 munch kernel (drivers/usb/pd/policy_engine_munch.c,
 * qpnp-pdphy.c and usbpd.h).
 */

#ifdef MUNCH_CHARGE_HOST_TEST
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#else
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <sys/systm.h>
#endif

enum {
	PD_SOURCE_CAP = 1, PD_REQUEST = 2, PD_SINK_CAP = 4,
	PD_GOOD_CRC = 1, PD_ACCEPT = 3, PD_REJECT = 4, PD_PING = 5, PD_PS_RDY = 6,
	PD_GET_SOURCE_CAP = 7, PD_GET_SINK_CAP = 8, PD_DR_SWAP = 9, PD_PR_SWAP = 10,
	PD_VCONN_SWAP = 11, PD_WAIT = 12, PD_SOFT_RESET = 13,
	PD_REV20 = 1, PD_REV30 = 2, PD_MAX_OBJECTS = 7,
	PD_HEADER_LEN = 2, PDO_LEN = 4,
};

uint16_t munch_pd_header(unsigned type, unsigned count, unsigned id, unsigned rev);
bool munch_pd_decode(const uint8_t *bytes, size_t len, unsigned *type,
    unsigned *count, unsigned *id, unsigned *rev);
bool munch_pd_fixed_request(const uint8_t *objects, unsigned count, unsigned *mv,
    unsigned *ma, uint32_t *rdo);

static uint32_t
pd_load_le(const uint8_t *p, unsigned count)
{
	uint32_t value = 0;

	for (unsigned i = 0; i < count; i++) {
		value |= (uint32_t)p[i] << (8 * i);
	}
	return value;
}

uint16_t
munch_pd_header(unsigned type, unsigned count, unsigned id, unsigned rev)
{
	/* PD_MSG_HDR(): sink and UFP role fields are both zero. */
	return ((count & 7) << 12) | ((id & 7) << 9) | ((rev & 3) << 6) | (type & 0x1f);
}

/* phy_msg_received(): validate the SOP header and its data-object count. */
bool
munch_pd_decode(const uint8_t *bytes, size_t len, unsigned *type,
    unsigned *count, unsigned *id, unsigned *rev)
{
	if (len < PD_HEADER_LEN) {
		return false;
	}
	unsigned hdr = pd_load_le(bytes, PD_HEADER_LEN);

	*type = hdr & 0x1f;
	*count = (hdr >> 12) & 7;
	*id = (hdr >> 9) & 7;
	*rev = (hdr >> 6) & 3;
	return !(hdr & 0x8000) && (hdr & 0x100) && *rev <= PD_REV30 &&
	       len == PD_HEADER_LEN + PDO_LEN * *count;
}

/* pd_eval_src_caps() and pd_select_pdo(): fixed 9 V preferred, else mandatory vSafe5V. */
bool
munch_pd_fixed_request(const uint8_t *objects, unsigned count, unsigned *mv,
    unsigned *ma, uint32_t *rdo)
{
	unsigned selected = 0, best_mv = 0, best_ma = 0;

	if (count == 0 || count > PD_MAX_OBJECTS) {
		return false;
	}
	uint32_t first = pd_load_le(objects, PDO_LEN);

	if ((first >> 30) != 0 || ((first >> 10) & 0x3ff) != 100 || (first & 0x3ff) == 0) {
		return false;
	}
	for (unsigned i = 0; i < count; i++) {
		uint32_t pdo = pd_load_le(objects + PDO_LEN * i, PDO_LEN);
		unsigned voltage = ((pdo >> 10) & 0x3ff) * 50;
		unsigned current = (pdo & 0x3ff) * 10;

		if ((pdo >> 30) != 0 || (voltage != 5000 && voltage != 9000) || current < 500) {
			continue;
		}
		unsigned cap = voltage == 9000 ? 2000 : 3000;

		if (current > cap) {
			current = cap;
		}
		if (voltage > best_mv || (voltage == best_mv && current > best_ma)) {
			selected = i + 1;
			best_mv = voltage;
			best_ma = current;
		}
	}
	if (selected == 0) {
		return false;
	}
	*mv = best_mv;
	*ma = best_ma;
	/* PD_RDO_FIXED(): no role change, giveback, PPS, or USB suspend. */
	*rdo = (selected << 28) | (1u << 24) | ((best_ma / 10) << 10) | (best_ma / 10);
	return true;
}

#ifndef MUNCH_CHARGE_HOST_TEST
extern bool hakios_munch_spmi_open(uint8_t peripheral, bool write);
extern bool hakios_munch_spmi_read(uint16_t reg, uint8_t *bytes, unsigned count);
extern bool hakios_munch_spmi_write(uint16_t reg, const uint8_t *bytes, unsigned count);
extern bool hakios_munch_vreg(const char *name, uint32_t mv, bool on, uint32_t mode);
extern bool hakios_munch_charge_pd_transition(unsigned mv, unsigned ma);
extern bool hakios_munch_charge_pd_vbus(unsigned mv);

bool hakios_munch_pd_prepare(void);
bool hakios_munch_pd_tracking(void);
bool hakios_munch_pd_stop(bool detach);
int hakios_munch_pd_poll(bool allowed, bool vbus, unsigned *mv, unsigned *ma);

enum {
	PHY_IRQ_TYPE = 0x1711, PHY_IRQ_CLR = 0x1714, PHY_IRQ_ENABLE = 0x1715,
	PHY_IRQ_DISABLE = 0x1716, PHY_IRQ_STATUS = 0x1718,
	PHY_SIG_TX = 0x01, PHY_SIG_RX = 0x02, PHY_MSG_TX = 0x04, PHY_MSG_RX = 0x08,
	PHY_TX_ERROR = 0x30, PHY_RX_ERROR = 0x40, PHY_EVENTS = 0x7f,
	PHY_MSG_CFG = 0x1740, PHY_TX_SIZE = 0x1742, PHY_TX_CTRL = 0x1744,
	PHY_ENABLE = 0x1746, PHY_RX_SIZE = 0x1748, PHY_RX_STATUS = 0x174a,
	PHY_RX_ACK = 0x174b, PHY_FILTER = 0x174c,
	PHY_TX_BUFFER = 0x1760, PHY_RX_BUFFER = 0x1780,
	PHY_SOP_AND_RESET = 0x21, PHY_SEND_MSG = 0x61, PHY_SEND_RESET = 0x02,
	CAPS_MS = 500, ACCEPT_MS = 26, TRANSITION_MS = 450, TX_MS = 30, RESET_MS = 2000,
};

enum pd_phase { PD_OFF, PD_CAPS, PD_ACCEPTING, PD_TRANSITION, PD_ON, PD_RECOVER, PD_DONE };

static struct {
	enum pd_phase phase;
	bool vote, dirty, irq_saved, tx_pending, request_sent;
	uint8_t irq[3], irq_enable;
	unsigned txid, rxid, rev, mv, ma;
	uint64_t deadline, tx_deadline, check_vbus;
} pd;

static uint64_t
pd_now(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static bool
pd_read(uint16_t reg, uint8_t *value)
{
	return hakios_munch_spmi_read(reg, value, 1);
}

static bool
pd_write(uint16_t reg, uint8_t value)
{
	return hakios_munch_spmi_write(reg, &value, 1);
}

static bool
pd_write_check(uint16_t reg, uint8_t mask, uint8_t value)
{
	uint8_t got;

	return pd_write(reg, value) && pd_read(reg, &got) && (got & mask) == value;
}

/* pd_reset_protocol(): TX starts with ID 0 and the first RX ID is always new. */
static void
pd_reset_protocol(void)
{
	pd.txid = 0;
	pd.rxid = 8;
	pd.tx_pending = false;
}

bool
hakios_munch_pd_prepare(void)
{
	return hakios_munch_spmi_open(0x17, true);
}

bool
hakios_munch_pd_tracking(void)
{
	return pd.phase != PD_OFF && pd.phase != PD_DONE;
}

/* pd_phy_open(): power, sink/UFP GoodCRC, reset the PHY, and accept SOP and hard reset. */
static bool
pd_phy_open(void)
{
	uint8_t type[3];

	pd.vote = hakios_munch_vreg("ldoa2", 3072, true, 0);
	if (!pd.vote) {
		return false;
	}
	delay_for_interval(1, NSEC_PER_MSEC);
	if (!hakios_munch_spmi_read(PHY_IRQ_TYPE, pd.irq, sizeof(pd.irq)) ||
	    !pd_read(PHY_IRQ_ENABLE, &pd.irq_enable)) {
		return false;
	}
	pd.irq_saved = true;
	pd.dirty = true;
	/* Poll the peripheral's raw rising-edge latches. Keep its AP IRQ masked. */
	type[0] = pd.irq[0] | PHY_EVENTS;
	type[1] = pd.irq[1] | PHY_EVENTS;
	type[2] = pd.irq[2] & ~PHY_EVENTS;
	return pd_write(PHY_IRQ_DISABLE, PHY_EVENTS) &&
	       hakios_munch_spmi_write(PHY_IRQ_TYPE, type, sizeof(type)) &&
	       pd_write(PHY_IRQ_CLR, PHY_EVENTS) &&
	       pd_write_check(PHY_MSG_CFG, 0x0f, PD_REV20) &&
	       pd_write_check(PHY_ENABLE, 1, 0) &&
	       pd_write_check(PHY_ENABLE, 1, 1) &&
	       pd_write_check(PHY_FILTER, 0x3f, PHY_SOP_AND_RESET) &&
	       pd_write(PHY_RX_ACK, 0);
}

/* pd_phy_signal(): transmit SOP hard reset, with a bounded originator completion wait. */
static bool
pd_send_hard_reset(void)
{
	if (!pd_write(PHY_IRQ_CLR, PHY_SIG_TX) || !pd_write(PHY_TX_CTRL, 0)) {
		return false;
	}
	delay_for_interval(3, NSEC_PER_USEC);
	if (!pd_write(PHY_TX_CTRL, PHY_SEND_RESET)) {
		return false;
	}
	for (unsigned i = 0; i < 5; i++) {
		uint8_t events;

		if (!pd_read(PHY_IRQ_STATUS, &events)) {
			return false;
		}
		if (events & PHY_SIG_TX) {
			return pd_write(PHY_IRQ_CLR, PHY_SIG_TX);
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return false;
}

/* pd_phy_close(): disable the session before dropping its rail vote. */
static bool
pd_phy_close(void)
{
	if (pd.dirty) {
		bool tx = pd_write(PHY_TX_CTRL, 0);
		bool filter = pd_write_check(PHY_FILTER, 0x3f, 0);
		bool off = pd_write_check(PHY_ENABLE, 1, 0);
		bool ack = pd_write(PHY_RX_ACK, 0);
		bool clear = pd_write(PHY_IRQ_CLR, PHY_EVENTS);
		bool restore = !pd.irq_saved ||
		    (hakios_munch_spmi_write(PHY_IRQ_TYPE, pd.irq, sizeof(pd.irq)) &&
		    pd_write(PHY_IRQ_ENABLE, pd.irq_enable & PHY_EVENTS));

		if (!(tx && filter && off && ack && clear && restore)) {
			return false;
		}
		pd.dirty = pd.irq_saved = false;
	}
	if (pd.vote && !hakios_munch_vreg("ldoa2", 0, false, 0)) {
		return false;
	}
	pd.vote = false;
	return true;
}

bool
hakios_munch_pd_stop(bool detach)
{
	bool ok = true;

	if (!detach && pd.dirty && pd.request_sent) {
		ok = pd_send_hard_reset();
		printf("munch-charge: PD hard reset for shutdown %s\n", ok ? "sent" : "unconfirmed");
	}
	pd.request_sent = false;
	ok = pd_phy_close() && ok;
	if (ok) {
		if (detach && pd.phase != PD_OFF) {
			printf("munch-charge: PD detached\n");
		}
		pd.phase = detach ? PD_OFF : PD_DONE;
	}
	return ok;
}

/* pd_phy_write() and pd_send_msg(): little-endian SOP frame, size minus one, three retries for PD 2.0. */
static bool
pd_send(unsigned type, const uint32_t *objects, unsigned count, uint64_t now)
{
	uint8_t token, bytes[PD_HEADER_LEN + PDO_LEN * 2];
	uint16_t hdr = munch_pd_header(type, count, pd.txid, pd.rev);
	unsigned len = PD_HEADER_LEN + PDO_LEN * count;

	if (count > 2 || pd.tx_pending || !pd_read(PHY_RX_ACK, &token) || (token & 1)) {
		return false;
	}
	bytes[0] = hdr;
	bytes[1] = hdr >> 8;
	for (unsigned i = 0; i < count; i++) {
		for (unsigned j = 0; j < PDO_LEN; j++) {
			bytes[PD_HEADER_LEN + PDO_LEN * i + j] = objects[i] >> (8 * j);
		}
	}
	if (!hakios_munch_spmi_write(PHY_TX_BUFFER, bytes, PD_HEADER_LEN) ||
	    (count && !hakios_munch_spmi_write(PHY_TX_BUFFER + PD_HEADER_LEN, bytes + PD_HEADER_LEN, len - PD_HEADER_LEN)) ||
	    !pd_write(PHY_TX_SIZE, len - 1) || !pd_write(PHY_TX_CTRL, 0)) {
		return false;
	}
	delay_for_interval(3, NSEC_PER_USEC);
	if (!pd_write(PHY_TX_CTRL, PHY_SEND_MSG)) {
		return false;
	}
	pd.tx_pending = true;
	pd.tx_deadline = now + TX_MS;
	return true;
}

/* pdphy_msg_rx_irq(): read the owned SOP buffer and relinquish it on every path. */
static int
pd_receive(uint8_t *bytes)
{
	uint8_t token, size, status;
	bool read;

	if (!pd_read(PHY_RX_ACK, &token)) {
		return -1;
	}
	if (!(token & 1)) {
		return 0;
	}
	read = pd_read(PHY_RX_SIZE, &size) && pd_read(PHY_RX_STATUS, &status) && size >= 1 && size <= 31;
	if (read && (status & 7) == 0) {
		for (unsigned offset = 0; offset <= size; offset += 8) {
			unsigned count = MIN(size + 1u - offset, 8u);

			if (!hakios_munch_spmi_read(PHY_RX_BUFFER + offset, bytes + offset, count)) {
				read = false;
				break;
			}
		}
	}
	if (!pd_write(PHY_RX_ACK, 0) || !read) {
		return -1;
	}
	return (status & 7) == 0 ? size + 1 : 0;
}

static bool
pd_fallback(uint64_t now, const char *reason, bool peer_reset)
{
	bool limited = hakios_munch_charge_pd_transition(5000, 500);
	bool reset = !pd.request_sent || peer_reset || pd_send_hard_reset();
	bool closed = pd_phy_close();

	printf("munch-charge: PD fallback (%s), reset %s, PHY %s\n", reason,
	    peer_reset ? "received" : !pd.request_sent ? "unneeded" : reset ? "sent" : "unconfirmed",
	    closed ? "closed" : "close failed");
	pd.request_sent = pd.tx_pending = false;
	pd.phase = PD_RECOVER;
	pd.deadline = now + RESET_MS;
	pd.check_vbus = now + 100;
	return limited && closed;
}

static const char *
pd_message(const uint8_t *bytes, unsigned length, uint64_t now)
{
	unsigned type, count, id, rev;

	if (!munch_pd_decode(bytes, length, &type, &count, &id, &rev)) {
		return "malformed SOP";
	}
	if (!count && (type == PD_GOOD_CRC || type == PD_PING)) {
		return NULL;
	}
	if (id == pd.rxid && (count || type != PD_SOFT_RESET)) {
		return NULL;
	}
	pd.rxid = id;
	/* Use the PD 2.0 subset with PD 2.0 or newer sources. */
	if (rev < PD_REV20) {
		return "unsupported revision";
	}

	if (count && type == PD_SOURCE_CAP) {
		uint32_t rdo;

		if ((pd.phase != PD_CAPS && pd.phase != PD_ON) ||
		    !munch_pd_fixed_request(bytes + PD_HEADER_LEN, count, &pd.mv, &pd.ma, &rdo)) {
			return "invalid Source_Capabilities";
		}
		printf("munch-charge: PD Source_Capabilities, Request PDO %u %u mV %u mA\n",
		    rdo >> 28, pd.mv, pd.ma);
		/* Watch for a reset even if the SPMI result of the send is ambiguous. */
		pd.request_sent = true;
		if (!pd_send(PD_REQUEST, &rdo, 1, now)) {
			return "Request transmit failed";
		}
		pd.phase = PD_ACCEPTING;
		pd.deadline = now + ACCEPT_MS;
		return NULL;
	}
	if (count != 0) {
		return "unexpected data message";
	}

	switch (type) {
	case PD_ACCEPT:
		if (pd.phase != PD_ACCEPTING || !hakios_munch_charge_pd_transition(pd.mv, pd.mv == 9000 ? 250 : 500)) {
			return "unexpected Accept or input transition failed";
		}
		printf("munch-charge: PD Accept, waiting for PS_RDY\n");
		pd.phase = PD_TRANSITION;
		pd.deadline = now + TRANSITION_MS;
		return NULL;
	case PD_PS_RDY:
		if (pd.phase != PD_TRANSITION || !hakios_munch_charge_pd_vbus(pd.mv)) {
			return "unexpected PS_RDY or VBUS unconfirmed";
		}
		printf("munch-charge: PD PS_RDY, %u mV %u mA contract confirmed\n", pd.mv, pd.ma);
		pd.phase = PD_ON;
		pd.check_vbus = now + 1000;
		return NULL;
	case PD_REJECT:
	case PD_WAIT:
		return "Request rejected or deferred";
	case PD_SOFT_RESET:
		if (pd.phase != PD_CAPS) {
			return "Soft_Reset after Request";
		}
		pd_reset_protocol();
		pd.deadline = now + CAPS_MS;
		return pd_send(PD_ACCEPT, NULL, 0, now) ? NULL : "Soft_Reset response failed";
	case PD_GET_SINK_CAP: {
		const uint32_t caps[] = { (100u << 10) | 300, (180u << 10) | 200 };

		return pd_send(PD_SINK_CAP, caps, 2, now) ? NULL : "Sink_Capabilities failed";
	}
	case PD_GET_SOURCE_CAP:
	case PD_DR_SWAP:
	case PD_PR_SWAP:
	case PD_VCONN_SWAP:
		return pd_send(PD_REJECT, NULL, 0, now) ? NULL : "Reject transmit failed";
	default:
		return "unexpected control message";
	}
}

static const char *
pd_events(uint64_t now, bool allowed, bool vbus, bool *peer_reset)
{
	uint8_t events, bytes[32];
	int len;

	if (!pd_read(PHY_IRQ_STATUS, &events) ||
	    ((events & PHY_EVENTS) && !pd_write(PHY_IRQ_CLR, events & PHY_EVENTS))) {
		return "PHY event read/ack failed";
	}
	if (events & PHY_SIG_RX) {
		uint8_t status;

		if (!pd_read(PHY_RX_STATUS, &status) || (status & 7) != 0) {
			return "unexpected PHY signal";
		}
		*peer_reset = true;
		return "source hard reset";
	}
	if (!allowed || !vbus) {
		return allowed ? "VBUS lost" : "battery hold";
	}
	if (events & (PHY_TX_ERROR | PHY_RX_ERROR)) {
		return "PHY packet error";
	}
	if (pd.tx_pending && (events & PHY_MSG_TX)) {
		pd.tx_pending = false;
		pd.txid = (pd.txid + 1) & 7;
	}
	len = pd_receive(bytes);
	if (len < 0) {
		return "PHY RX buffer error";
	}
	if (pd.tx_pending && now >= pd.tx_deadline) {
		return "PHY transmit timeout";
	}
	return len ? pd_message(bytes, len, now) : NULL;
}

/* Sink wait-caps, select, transition and ready from policy_engine_munch.c. */
int
hakios_munch_pd_poll(bool allowed, bool vbus, unsigned *mv, unsigned *ma)
{
	uint64_t now = pd_now();
	bool peer_reset = false;
	const char *error = NULL;

	if (pd.phase == PD_DONE || (pd.phase == PD_OFF && (!allowed || !vbus))) {
		return 0;
	}
	if (pd.phase == PD_OFF) {
		pd.phase = PD_CAPS;
		pd.rev = PD_REV20;
		pd_reset_protocol();
		if (!pd_phy_open()) {
			error = "PHY open failed";
		} else {
			pd.deadline = pd_now() + CAPS_MS;
			printf("munch-charge: PD sink listening for Source_Capabilities\n");
		}
	}
	if (pd.phase != PD_RECOVER && error == NULL) {
		error = pd_events(now, allowed, vbus, &peer_reset);
		if (error == NULL && pd.phase != PD_ON && now >= pd.deadline) {
			error = pd.phase == PD_CAPS ? "Source_Capabilities timeout" :
			    pd.phase == PD_ACCEPTING ? "Accept timeout" : "PS_RDY timeout";
		}
		if (error == NULL && pd.phase == PD_ON && now >= pd.check_vbus) {
			if (!hakios_munch_charge_pd_vbus(pd.mv)) {
				error = "contract voltage lost";
			}
			pd.check_vbus = now + 1000;
		}
	}
	if (error != NULL && !pd_fallback(now, error, peer_reset)) {
		return -1;
	}
	if (pd.phase == PD_RECOVER) {
		if (vbus && now >= pd.check_vbus && hakios_munch_charge_pd_vbus(5000)) {
			pd.phase = PD_DONE;
			printf("munch-charge: PD 5 V confirmed, returning to Type-C limits\n");
			return 0;
		}
		if (now >= pd.deadline) {
			return -1;
		}
		if (now >= pd.check_vbus) {
			pd.check_vbus = now + 100;
		}
	}
	*mv = pd.phase == PD_ON ? pd.mv : 0;
	*ma = pd.phase == PD_ON ? pd.ma / 50 * 50 : pd.phase == PD_TRANSITION && pd.mv == 9000 ? 250 : 500;
	return 1;
}
#endif
