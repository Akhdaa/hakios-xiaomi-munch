/*
 * SPDX-License-Identifier: APSL-2.0
 * Adapted from JopangJovan/hackios-xnu-kernel-umi, umi_sdx55_cell.h
 * (APSL 2.0). NAS client binding follows printlndarling/hakios-thyme
 * 6ea87ad (MIT for devices/thyme), also implemented in UMI.
 * Field layouts follow the QMI UIM and NAS service definitions.
 * Signal Info accepts the TLV prefixes used by Thyme e5506d1. The alternate
 * NAS Signal Strength query is also exercised by dekefake/hackios-op8pro.
 * The Munch standby reply supplies only its mandatory RSSI TLV.
 * The original device-layer MIT notice is retained below.
 *
 * Copyright (c) 2025-2026 the HakiOS authors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
#ifndef _SYS_HAKIOS_MUNCH_SIM_WIRE_H_
#define _SYS_HAKIOS_MUNCH_SIM_WIRE_H_

#include <stdbool.h>
#include <stddef.h>
#include <sys/errno.h>
#include <sys/hakios.munch_sim.h>

#define SDX55_UIM_GET_CARD_STATUS    0x002fu
#define SDX55_UIM_PROVISION           0x0038u
#define SDX55_NAS_GET_SIGNAL_STRENGTH 0x0020u
#define SDX55_NAS_REGISTER_AUTO       0x0022u
#define SDX55_NAS_GET_SERVING_SYSTEM  0x0024u
#define SDX55_NAS_GET_HOME_NETWORK    0x0025u
#define SDX55_NAS_GET_PLMN_NAME       0x0044u
#define SDX55_NAS_BIND_SUBSCRIPTION   0x0045u
#define SDX55_NAS_GET_SYSTEM_INFO     0x004du
#define SDX55_NAS_SYSTEM_INFO_IND     0x004eu
#define SDX55_NAS_GET_SIGNAL_INFO     0x004fu
#define SDX55_DSD_SERVICE             0x2au
#define SDX55_DSD_GET_SYSTEM_STATUS   0x0024u
#define SDX55_DSD_BIND_SUBSCRIPTION   0x0027u

struct sdx55_gw_app {
	uint8_t slot, card_state, app_type, app_state, app_index;
};

struct sdx55_uim_app {
	uint8_t type, state, upin_replaces, pin1_state;
	uint8_t aid_length, aid[32];
};

struct sdx55_cell_status {
	uint8_t cards, present_cards;
	/* AIDs stay in the modem worker; public status includes only counts and states. */
	struct {
		uint8_t card_state, applications, upin_state;
		struct sdx55_uim_app app[8];
	} slots[2];
	struct sdx55_gw_app gw[2];
};

static inline uint16_t
sdx55_cell_le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

/* A serving-system or system-info indication is a refresh hint. Its TLVs
 * can be partial, so merge state only from a solicited snapshot. */
static inline bool
sdx55_nas_network_indication(const uint8_t *packet, size_t length)
{
	if (!packet || length < 7 || packet[0] != 4 ||
	    sdx55_cell_le16(packet + 5) != length - 7) return false;
	uint16_t message = sdx55_cell_le16(packet + 3);
	return message == SDX55_NAS_GET_SERVING_SYSTEM || message == SDX55_NAS_SYSTEM_INFO_IND;
}

static inline int
sdx55_cell_empty_request(uint16_t message, uint16_t txn, uint8_t *out, size_t capacity)
{
	if (!out || capacity < 7) return 0;
	out[0] = 0; /* QMI_REQUEST */
	out[1] = (uint8_t)txn;
	out[2] = (uint8_t)(txn >> 8);
	out[3] = (uint8_t)message;
	out[4] = (uint8_t)(message >> 8);
	out[5] = out[6] = 0;
	return 7;
}

static inline size_t
x55_sim_strength_request(uint16_t txn, uint8_t *out, size_t capacity)
{
	/* Optional request mask, with RSRQ, LTE SNR and LTE RSRP selected. */
	const uint8_t fields[] = {0x10, 2, 0, 0xe0, 0};

	if (capacity < 7 + sizeof(fields) || !sdx55_cell_empty_request(SDX55_NAS_GET_SIGNAL_STRENGTH, txn,
	    out, capacity)) return 0;
	out[5] = sizeof(fields);
	for (unsigned i = 0; i < sizeof(fields); i++) {
		out[7 + i] = fields[i];
	}
	return 7 + sizeof(fields);
}

/* NAS 0x45 binds a QRTR client to a zero-based one-byte subscription. */
static inline size_t
sdx55_cell_bind_request(uint16_t message, uint16_t txn, uint32_t subscription,
    uint8_t *out, size_t capacity)
{
	if (message != SDX55_NAS_BIND_SUBSCRIPTION || (subscription != 1 && subscription != 2) ||
	    capacity < 11 || !sdx55_cell_empty_request(message, txn, out, capacity)) return 0;
	out[5] = 4;
	out[7] = 1;
	out[8] = 1;
	out[9] = 0;
	out[10] = (uint8_t)(subscription - 1);
	return 11;
}

/* Thyme's qcrild capture: DSD Bind Subscription uses a one-based u32.
 * A DSD binding scopes data-system queries and does not change the DDS. */
static inline size_t
sdx55_dsd_bind_request(uint16_t txn, unsigned subscription, uint8_t *out, size_t capacity)
{
	if (subscription < 1 || subscription > X55_SIM_LINES || capacity < 14 ||
	    !sdx55_cell_empty_request(SDX55_DSD_BIND_SUBSCRIPTION, txn, out, capacity)) return 0;
	out[5] = 7;
	out[7] = 1; out[8] = 4; out[9] = 0;
	out[10] = (uint8_t)subscription;
	out[11] = out[12] = out[13] = 0;
	return 14;
}

/* A successful return validates the complete TLV framing for the caller.
 * A modem error may omit all service-specific fields. */
static inline int
sdx55_cell_body(uint16_t message, uint16_t txn, const uint8_t *packet, size_t size,
    uint16_t *service_error)
{
	if (!packet || !service_error || size < 7 || packet[0] != 2 ||
	    sdx55_cell_le16(packet + 1) != txn || sdx55_cell_le16(packet + 3) != message ||
	    sdx55_cell_le16(packet + 5) != size - 7)
		return EINVAL;

	const uint8_t *result = NULL;
	for (size_t off = 7; off < size; ) {
		if (size - off < 3) return EINVAL;
		uint8_t tag = packet[off];
		size_t n = sdx55_cell_le16(packet + off + 1);
		off += 3;
		if (n > size - off) return EINVAL;
		if (tag == 2) {
			if (result || n != 4) return EINVAL;
			result = packet + off;
		}
		off += n;
	}
	if (!result) return EINVAL;
	uint16_t code = sdx55_cell_le16(result);
	uint16_t error = sdx55_cell_le16(result + 2);
	if (code > 1 || (code == 0) != (error == 0)) return EINVAL;
	*service_error = error;
	return code == 0 ? 0 : EIO;
}

static inline int
sdx55_cell_cards(const uint8_t *p, size_t n, struct sdx55_cell_status *out)
{
	if (n < 9) return EINVAL;
	/* Each 3GPP index encodes (logical slot << 8) | application. */
	uint16_t indices[] = {sdx55_cell_le16(p), sdx55_cell_le16(p + 4)};
	out->cards = p[8];
	p += 9;
	n -= 9;
	for (unsigned slot = 0; slot < out->cards; slot++) {
		if (n < 6 || p[0] > 2) return EINVAL;
		uint8_t state = p[0], apps = p[5];
		out->present_cards += state == 1;
		if (slot < 2) {
			out->slots[slot].card_state = state;
			out->slots[slot].upin_state = p[1];
			out->slots[slot].applications = apps;
		}
		p += 6;
		n -= 6;
		for (unsigned app = 0; app < apps; app++) {
			/* Six attributes, AID length + bytes, then seven PIN fields. */
			if (n < 14) return EINVAL;
			size_t app_size = 14u + p[6];
			if (app_size > n) return EINVAL;
			if (slot < 2 && app < sizeof(out->slots[0].app) / sizeof(out->slots[0].app[0])) {
				const uint8_t *pin = p + 7u + p[6];
				out->slots[slot].app[app].type = p[0];
				out->slots[slot].app[app].state = p[1];
				out->slots[slot].app[app].upin_replaces = pin[0];
				out->slots[slot].app[app].pin1_state = pin[1];
				struct sdx55_uim_app *a = &out->slots[slot].app[app];
				if (p[6] <= sizeof(a->aid)) {
					a->aid_length = p[6];
					for (unsigned i = 0; i < a->aid_length; i++) a->aid[i] = p[7 + i];
				}
			}
			for (unsigned i = 0; i < 2; i++) {
				if (indices[i] == ((slot << 8) | app))
					out->gw[i] = (struct sdx55_gw_app){(uint8_t)slot, state, p[0], p[1], (uint8_t)app};
			}
			p += app_size;
			n -= app_size;
		}
	}
	for (unsigned i = 0; i < 2; i++)
		if (indices[i] != UINT16_MAX && out->gw[i].slot == UINT8_MAX) return EINVAL;
	return n ? EINVAL : 0;
}

/* A cold UMI modem can enumerate one USIM without an active GW session.
 * Use the stock slot-to-subscription mapping only for this unambiguous case. */
static inline unsigned
sdx55_uim_provision_slot(const struct sdx55_cell_status *c)
{
	if (c->present_cards != 1 || c->cards > 2 ||
	    c->gw[0].slot != UINT8_MAX || c->gw[1].slot != UINT8_MAX) return 0;
	for (unsigned slot = 0; slot < c->cards; slot++) {
		if (c->slots[slot].card_state != 1 || c->slots[slot].applications != 1) continue;
		const struct sdx55_uim_app *a = &c->slots[slot].app[0];
		/* Detected USIM, before PIN initialization. The modem enforces SIM PIN. */
		if (a->type == 2 && a->state == 1 && a->aid_length && !a->pin1_state &&
		    !c->slots[slot].upin_state) return slot + 1;
	}
	return 0;
}

static inline size_t
sdx55_uim_activate_gw(uint16_t txn, unsigned session, unsigned slot,
    const struct sdx55_uim_app *app, uint8_t *out, size_t capacity)
{
	if (!app || (session != 0 && session != 2) || slot < 1 || slot > X55_SIM_LINES ||
	    app->aid_length > sizeof(app->aid)) return 0;
	unsigned len = 17u + app->aid_length;
	if (capacity < len || !sdx55_cell_empty_request(SDX55_UIM_PROVISION, txn, out, capacity)) return 0;
	out[5] = (uint8_t)(len - 7);
	out[7] = 1; out[8] = 2; out[9] = 0;
	out[10] = (uint8_t)session; /* primary GW = 0, secondary GW = 2 */
	out[11] = 1;
	out[12] = 0x10; out[13] = (uint8_t)(2 + app->aid_length); out[14] = 0;
	out[15] = (uint8_t)slot;
	out[16] = app->aid_length;
	for (unsigned i = 0; i < app->aid_length; i++) out[17 + i] = app->aid[i];
	return len;
}

static inline size_t
sdx55_uim_provision_request(uint16_t txn, unsigned slot, const struct sdx55_cell_status *c,
    uint8_t *out, size_t capacity)
{
	if (slot < 1 || slot > 2 || sdx55_uim_provision_slot(c) != slot) return 0;
	return sdx55_uim_activate_gw(txn, (slot - 1) * 2, slot, &c->slots[slot - 1].app[0], out, capacity);
}

/* The first byte of either NAS list is its byte count. Ignore unknown IDs
 * outside the mask's range; an unknown radio must not alias a known RAT. */
static inline int
sdx55_cell_enum_mask(const uint8_t *p, size_t n, uint32_t *mask)
{
	if (n < 1 || p[0] != n - 1) return EINVAL;
	for (size_t i = 1; i < n; i++)
		if (p[i] < 32) *mask |= 1u << p[i];
	return 0;
}

static inline void
sdx55_cell_plmn(char out[7], unsigned mcc, unsigned mnc, unsigned digits)
{
	if (mcc > 999 || mnc > 999 || (digits == 2 && mnc > 99)) return;
	out[0] = '0' + mcc / 100;
	out[1] = '0' + mcc / 10 % 10;
	out[2] = '0' + mcc % 10;
	unsigned first = 3;
	if (digits == 3) out[first++] = '0' + mnc / 100;
	out[first++] = '0' + mnc / 10 % 10;
	out[first++] = '0' + mnc % 10;
	out[first] = 0;
}

static inline void
sdx55_cell_system_plmn(char out[7], const uint8_t *p)
{
	if (p[19] != 1) return;
	unsigned digits = p[25] == 0xff || !p[25] ? 5 : 6;
	for (unsigned i = 0; i < digits; i++)
		if (p[20+i] < '0' || p[20+i] > '9') return;
	for (unsigned i = 0; i < digits; i++) out[i] = p[20+i];
}

/* libqmi NAS Get PLMN Name: PLMN, MNC PCS digit, always return a name. */
static inline size_t
sdx55_cell_plmn_request(uint16_t txn, uint32_t plmn, uint8_t *out, size_t capacity)
{
	/* Bits 0-9 MCC, 10-19 MNC, 20 PCS digit, 21 static table. TLV 0x13 makes
	 * the modem name the PLMN from its own table instead of SIM EONS files. */
	if (capacity < 26 || !sdx55_cell_empty_request(SDX55_NAS_GET_PLMN_NAME, txn, out, capacity)) return 0;
	uint8_t tlvs[] = {1,4,0,plmn, (plmn>>8)&3, plmn>>10, (plmn>>18)&3,
	    0x11,1,0,(plmn>>20)&1, 0x12,1,0,1, 0x13,1,0,1};
	size_t length = (plmn >> 21) & 1 ? sizeof(tlvs) : sizeof(tlvs) - 4;
	out[5] = (uint8_t)length;
	for (unsigned i = 0; i < length; i++) out[7+i] = tlvs[i];
	return 7 + length;
}

static inline bool
sdx55_cell_name(char name[64], unsigned encoding, unsigned spare, const uint8_t *data, size_t size)
{
	if (!size || (encoding == 4 && (size & 1)) || (encoding == 9 && spare > 7)) return false;
	unsigned used = 0;
	if (encoding == 0 || encoding == 1) {
		if (size >= 64) return false;
		for (; used < size && data[used]; used++) {
			if (data[used] < 0x20 || data[used] > 0x7e) return false;
			name[used] = data[used];
		}
	} else if (encoding == 4) {
		for (size_t i = 0; i < size; i += 2) {
			unsigned c = sdx55_cell_le16(data+i);
			if (!c) break;
			if (c < 0x20 || (c >= 0x7f && c <= 0x9f) || (c >= 0xd800 && c <= 0xdfff) || used + 3 >= 64) return false;
			if (c >= 0x800) name[used++] = 0xe0 | c >> 12;
			if (c >= 0x80) name[used++] = (c >= 0x800 ? 0x80 : 0xc0) | ((c >> 6) & 0x3f);
			name[used++] = c < 0x80 ? c : 0x80 | (c & 0x3f);
		}
	} else if (encoding == 9) {
		/* Decode ASCII-compatible GSM-7 names. Use the numeric PLMN if
		 * a name needs characters outside this subset. */
		size_t bits = size * 8 - spare;
		for (size_t bit = 0; bit + 7 <= bits; bit += 7) {
			unsigned c = data[bit/8] >> (bit%8);
			if (bit%8 > 1) c |= (unsigned)data[bit/8+1] << (8-bit%8);
			c &= 0x7f;
			if (!c && !spare && bit + 14 > bits) break;
			if (used == 63 || !((c >= ' ' && c <= '?') || (c >= 'A' && c <= 'Z') ||
			    (c >= 'a' && c <= 'z'))) return false;
			name[used++] = c;
		}
	}
	name[used] = 0;
	return used != 0;
}

static inline void
sdx55_cell_eons(char name[64], const uint8_t *data, size_t size)
{
	if (size < 2 || data[1] > size - 2) return;
	size_t offset = 2 + data[1]; /* Skip the SIM provider name, which can differ when roaming. */
	char candidate[64];
	for (unsigned i = 0; i < 2; i++) { /* Short and then long serving network name. */
		if (size - offset < 4 || data[offset+3] > size-offset-4) return;
		size_t length = data[offset+3];
		if (sdx55_cell_name(candidate, data[offset], data[offset+2], data+offset+4, length))
			for (unsigned j = 0; j < sizeof(candidate); j++) {
				name[j] = candidate[j];
				if (!candidate[j]) break;
			}
		offset += 4 + length;
	}
}

static inline int
x55_sim_decode_cards(const uint8_t *data, size_t length, struct sdx55_cell_status *out)
{
	struct sdx55_cell_status decoded = {
		.slots = {{.card_state = UINT8_MAX}, {.card_state = UINT8_MAX}},
		.gw = {{.slot = UINT8_MAX}, {.slot = UINT8_MAX}},
	};
	int error = sdx55_cell_cards(data, length, &decoded);
	if (!error) *out = decoded;
	return error;
}

static inline enum x55_sim_card
x55_sim_app_state(const struct sdx55_uim_app *app, uint8_t upin)
{
	uint8_t pin = app->upin_replaces ? upin : app->pin1_state;

	if (app->state == 3 || pin == 4) return X55_SIM_PUK;
	if (app->state == 5 || app->state == 6 || pin == 5) return X55_SIM_ERROR;
	if (app->state == 2 || pin == 1) return X55_SIM_PIN;
	if (app->state == 7) return X55_SIM_READY;
	return X55_SIM_INITIALIZING;
}

static inline enum x55_sim_card
x55_sim_slot_state(const struct sdx55_cell_status *cards, unsigned slot)
{
	if (slot >= X55_SIM_LINES || slot >= cards->cards) return X55_SIM_UNKNOWN;
	if (cards->slots[slot].card_state == 0) return X55_SIM_ABSENT;
	if (cards->slots[slot].card_state != 1) return X55_SIM_ERROR;
	for (unsigned line = 0; line < X55_SIM_LINES; line++) {
		if (cards->gw[line].slot == slot && cards->gw[line].app_index <
		    sizeof(cards->slots[slot].app) / sizeof(cards->slots[slot].app[0])) {
			return x55_sim_app_state(&cards->slots[slot].app[cards->gw[line].app_index],
			    cards->slots[slot].upin_state);
		}
	}
	enum x55_sim_card status = X55_SIM_INITIALIZING;
	for (unsigned i = 0; i < cards->slots[slot].applications &&
	    i < sizeof(cards->slots[slot].app) / sizeof(cards->slots[slot].app[0]); i++) {
		const struct sdx55_uim_app *app = &cards->slots[slot].app[i];
		if (app->type != 1 && app->type != 2) continue; /* SIM or USIM */
		enum x55_sim_card candidate = x55_sim_app_state(app, cards->slots[slot].upin_state);
		if (candidate == X55_SIM_READY) return candidate;
		if (candidate > status) status = candidate;
	}
	return status;
}

/* Activate a missing secondary GW session only when primary GW is ready
 * and the other logical slot contains exactly one eligible USIM app. */
static inline const struct sdx55_uim_app *
sdx55_uim_secondary_app(const struct sdx55_cell_status *cards, unsigned *slot)
{
	const struct sdx55_gw_app *primary = &cards->gw[0];
	if (cards->cards != X55_SIM_LINES || cards->present_cards != X55_SIM_LINES ||
	    primary->slot >= X55_SIM_LINES || (primary->app_type != 1 && primary->app_type != 2) ||
	    primary->app_index >= sizeof(cards->slots[0].app) / sizeof(cards->slots[0].app[0]) ||
	    x55_sim_slot_state(cards, primary->slot) != X55_SIM_READY || cards->gw[1].slot != UINT8_MAX) return NULL;

	unsigned other = 1 - primary->slot;
	if (cards->slots[other].card_state != 1 ||
	    cards->slots[other].applications > sizeof(cards->slots[other].app) / sizeof(cards->slots[other].app[0])) return NULL;
	const struct sdx55_uim_app *candidate = NULL;
	for (unsigned i = 0; i < cards->slots[other].applications; i++) {
		const struct sdx55_uim_app *app = &cards->slots[other].app[i];
		if (app->type != 1 && app->type != 2) continue;
		if (candidate || app->type != 2 || !app->aid_length) return NULL;
		candidate = app;
	}
	if (!candidate) return NULL;
	uint8_t upin = cards->slots[other].upin_state;
	bool detected = candidate->state == 1 && !candidate->pin1_state && !upin;
	if (!detected && x55_sim_app_state(candidate, upin) != X55_SIM_READY) return NULL;
	*slot = other + 1;
	return candidate;
}

static inline void
x55_sim_metric(struct x55_sim_signal *signal, unsigned field, int16_t value)
{
	switch (field) {
	case X55_SIM_RSRP:
		if (value < -156 || value > -31) return;
		signal->rsrp = value;
		break;
	case X55_SIM_RSRQ:
		if (value < -43 || value > 0) return;
		signal->rsrq = value;
		break;
	case X55_SIM_SINR:
		if (value < -300 || value > 500) return;
		signal->sinr_tenth = value;
		break;
	default:
		return;
	}
	signal->valid |= field;
}

/* QMI NAS Signal Info LTE (0x14), NR RSRP/SNR (0x17) and NR RSRQ (0x18). */
static inline int
x55_sim_decode_signal(const uint8_t *data, size_t length, struct x55_sim_signal *lte,
    struct x55_sim_signal *nr)
{
	struct x55_sim_signal a = {0}, b = {0};
	unsigned seen = 0;

	while (length != 0) {
		if (length < 3) return EINVAL;
		unsigned type = data[0], n = sdx55_cell_le16(data + 1);
		data += 3;
		length -= 3;
		if (n > length) return EINVAL;
		switch (type) {
		case 0x14:
			if (n < 6 || (seen & 1)) return EINVAL;
			seen |= 1;
			x55_sim_metric(&a, X55_SIM_RSRP, (int16_t)sdx55_cell_le16(data + 2));
			x55_sim_metric(&a, X55_SIM_RSRQ, (int8_t)data[1]);
			x55_sim_metric(&a, X55_SIM_SINR, (int16_t)sdx55_cell_le16(data + 4));
			break;
		case 0x17:
			if (n < 4 || (seen & 2)) return EINVAL;
			seen |= 2;
			x55_sim_metric(&b, X55_SIM_RSRP, (int16_t)sdx55_cell_le16(data));
			x55_sim_metric(&b, X55_SIM_SINR, (int16_t)sdx55_cell_le16(data + 2));
			break;
		case 0x18:
			if (n < 2 || (seen & 4)) return EINVAL;
			seen |= 4;
			x55_sim_metric(&b, X55_SIM_RSRQ, (int16_t)sdx55_cell_le16(data));
			break;
		}
		data += n;
		length -= n;
	}
	*lte = a;
	*nr = b;
	return 0;
}

struct x55_sim_rssi {
	int8_t dbm;
	uint8_t radio; /* Zero means unavailable. */
};

static inline uint8_t
x55_sim_rssi_bars(int8_t dbm)
{
	if (dbm < -100) return 1;
	if (dbm < -90) return 2;
	if (dbm < -80) return 3;
	return 4;
}

/* QMI NAS Get Signal Strength. Keep RSSI separate from LTE RSRP and
 * preserve the measurements already returned by Signal Info. */
static inline int
x55_sim_decode_strength(const uint8_t *data, size_t length, struct x55_sim_signal *lte,
    struct x55_sim_rssi *rssi)
{
	struct x55_sim_signal next = *lte;
	struct x55_sim_rssi sample = {0};
	unsigned seen = 0;
	bool rssi_seen = false;

	while (length != 0) {
		if (length < 3) return EINVAL;
		unsigned tag = data[0], n = sdx55_cell_le16(data + 1);
		data += 3;
		length -= 3;
		if (n > length) return EINVAL;
		if (tag == 0x01) {
			if (n != 2 || rssi_seen) return EINVAL;
			rssi_seen = true;
			int8_t dbm = (int8_t)data[0];
			uint8_t radio = data[1];
			if (dbm >= -125 && dbm <= -20 && (radio == 4 || radio == 5 || radio == 8 || radio == 12)) {
				sample = (struct x55_sim_rssi){.dbm = dbm, .radio = radio};
			}
		} else if (tag >= 0x16 && tag <= 0x18) {
			unsigned field = tag == 0x16 ? X55_SIM_RSRQ : tag == 0x17 ? X55_SIM_SINR : X55_SIM_RSRP;
			if (n != 2 || (seen & field)) return EINVAL;
			seen |= field;
			if (!(next.valid & field) && (tag != 0x16 || data[1] == 8)) {
				int16_t value = tag == 0x16 ? (int8_t)data[0] : (int16_t)sdx55_cell_le16(data);
				x55_sim_metric(&next, field, value);
			}
		}
		data += n;
		length -= n;
	}
	*lte = next;
	*rssi = sample;
	return 0;
}

#endif
