/* Ported from printlndarling/hakios-thyme f5561db8bb58df6254cf0570761bdfd64f24319e. */
#ifndef MUNCH_ALT_NAS_H
#define MUNCH_ALT_NAS_H
/*
 * Small QMI NAS parser. Wire IDs and TLVs follow libqmi's qmi-service-nas.json:
 * Serving System (0x24), Get Signal Info (0x4f), Signal Info indication (0x51).
 * It only consumes reports. It never changes modem registration or radio power.
 */
#include <sys/hakios.nas.h>
#include <sys/systm.h>


static uint16_t
munch_alt_le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static uint8_t
munch_alt_bars_for(int16_t dbm)
{
	if (dbm < -120) return 1;
	if (dbm < -110) return 2;
	if (dbm < -100) return 3;
	return 4;
}

/* The network's description of the PLMN (serving system TLV 0x12) can be
 * UTF-16LE -- China Broadnet's is 2d 4e fd 56 7f 5e 35 75, "中国广电" --
 * while an all-ASCII name arrives as plain bytes.  The former is decoded
 * to UTF-8; the latter is copied as it comes. */
static int
munch_alt_nas_utf16_plausible(const uint8_t *p, unsigned n)
{
	unsigned i, units = n / 2, good = 0;

	if (units == 0) return 0;
	for (i = 0; i < units; i++) {
		uint16_t u = (uint16_t)(p[i * 2] | p[i * 2 + 1] << 8);

		if ((u >= 0x20 && u <= 0x7e) || (u >= 0x4e00 && u <= 0x9fff) ||
		    (u >= 0x3000 && u <= 0x30ff) || (u >= 0xac00 && u <= 0xd7af))
			good++;
	}
	return good * 4 >= units * 3;
}

static unsigned
munch_alt_nas_utf8(char *out, size_t cap, unsigned at, uint32_t cp)
{
	if (cp < 0x80) {
		if (at + 1 < cap) out[at] = (char)cp;
		return at + 1;
	}
	if (cp < 0x800) {
		if (at + 2 < cap) {
			out[at] = (char)(0xc0 | cp >> 6);
			out[at + 1] = (char)(0x80 | (cp & 0x3f));
		}
		return at + 2;
	}
	if (at + 3 < cap) {
		out[at] = (char)(0xe0 | cp >> 12);
		out[at + 1] = (char)(0x80 | ((cp >> 6) & 0x3f));
		out[at + 2] = (char)(0x80 | (cp & 0x3f));
	}
	return at + 3;
}

static inline int
munch_alt_nas_apply(struct hakios_nas_state *state, const void *frame, size_t length)
{
	const uint8_t *data = frame;
	struct hakios_nas_state next;
	uint16_t message, payload_size;
	size_t at;
	bool serving = false, signal = false, success = false, result_seen = false;
	int16_t level = 0;
	uint8_t radio = 0;

	if (state == NULL || data == NULL || length < 7) return -1;
	if (data[0] != 2 && data[0] != 4) return 0;
	message = munch_alt_le16(data + 3);
	if (message != 0x24 && message != 0x4f && message != 0x51) return 0;
	if ((message == 0x4f && data[0] != 2) || (message == 0x51 && data[0] != 4)) return 0;
	payload_size = munch_alt_le16(data + 5);
	if ((size_t)payload_size != length - 7) return -1;
	next = *state;
	for (at = 7; at < length;) {
		uint8_t type;
		uint16_t size;
		const uint8_t *value;
		if (length - at < 3) return -1;
		type = data[at];
		size = munch_alt_le16(data + at + 1);
		at += 3;
		if (size > length - at) return -1;
		value = data + at;
		at += size;
		if (type == 2 && data[0] == 2) {
			if (size != 4) return -1;
			result_seen = true;
			success = munch_alt_le16(value) == 0;
		} else if (message == 0x24 && type == 1) {
			static unsigned shown;

			if (size < 5 || size < (size_t)5 + value[4]) return -1;
			if (shown++ < 4) {
				printf("nas: serving system: registration %u (0 none, 1 registered, 2 searching, 3 denied, 4 unknown), "
				    "CS %u, PS %u, network %u, %u radios%s%u\n", value[0], value[1], value[2], value[3], value[4],
				    value[4] ? ", the first " : "", value[4] ? value[5] : 0);
			}
			/*
			 * The modem answers the serving system and the signal strength in separate messages, and
			 * on this phone the two alternate ("registered, no reading" / "not registered, -86 dBm",
			 * cycles 39 to 41). The last reading is kept across a "not registered" sample, so that
			 * the bars come back with the registration instead of waiting for the next reading:
			 * bars only while registered, from the last reading there is.
			 */
			next.registered = value[0] == 1;
			next.bars = next.registered && next.has_signal ? munch_alt_bars_for(next.dbm) : 0;
			serving = true;
		} else if (message == 0x24 && type == 0x12 && size >= 5 && size >= (size_t)5 + value[4]) {
			/* the current PLMN (TLV 0x12; 0x10 is the roaming
			 * indicator, one byte): MCC, MNC (16 bits each), the
			 * description's length and bytes */
			unsigned n = value[4] < sizeof(next.operator_name) - 1 ? value[4] : sizeof(next.operator_name) - 1;

			next.mcc = munch_alt_le16(value);
			next.mnc = munch_alt_le16(value + 2);
			if (n >= 2 && (n % 2) == 0 && munch_alt_nas_utf16_plausible(value + 5, n)) {
				unsigned at = 0, i;

				for (i = 0; i + 1 < n; i += 2) {
					uint16_t u = (uint16_t)(value[5 + i] | value[6 + i] << 8);

					if (u == 0) break;
					at = munch_alt_nas_utf8(next.operator_name, sizeof(next.operator_name), at, u);
				}
				next.operator_name[at < sizeof(next.operator_name) ? at : sizeof(next.operator_name) - 1] = 0;
			} else {
				memcpy(next.operator_name, value + 5, n);
				next.operator_name[n] = 0;
			}
		} else if (message == 0x4f || message == 0x51) {
			/*
			 * Each TLV is one radio's reading, and the modem fills
			 * the other radios' TLVs with zeros: run 051024's LTE
			 * answer carried TLV 0x14 (RSRP -102 dBm) beside
			 * TLV 0x17 = 00 00 00 00.  The old "0x17 seen, radio
			 * 12" took the zero-valued NR TLV as the reading and
			 * its radio!=12 guard then hid the LTE one, so a real
			 * -102 dBm was dropped.  A value outside the dBm range
			 * is no reading at all.  Priority: NR, LTE, UMTS, GSM.
			 */
			int16_t candidate = 0;
			uint8_t which = 0;

			if (type == 0x17 && size >= 4) {
				candidate = (int16_t)munch_alt_le16(value); which = 12;
			} else if (type == 0x14 && size >= 6) {
				candidate = (int16_t)munch_alt_le16(value + 2); which = 8;
			} else if (type == 0x13 && size >= 3) {
				candidate = (int8_t)value[0]; which = 5;
			} else if (type == 0x12 && size >= 1) {
				candidate = (int8_t)value[0]; which = 4;
			}
			if (which != 0 && candidate >= -150 && candidate <= -30 &&
			    (radio == 0 || which > radio)) {
				level = candidate; radio = which; signal = true;
			}
		}
	}
	if (data[0] == 2 && (!result_seen || !success)) return 0;
	if (signal && level >= -150 && level <= -30) {
		next.has_signal = true;
		next.dbm = level;
		next.radio_interface = radio;
		next.bars = next.registered ? munch_alt_bars_for(level) : 0;
	}
	if (!serving && !signal) return 0;
	if (next.registered == state->registered && next.has_signal == state->has_signal && next.mcc == state->mcc && next.mnc == state->mnc &&
	    strcmp(next.operator_name, state->operator_name) == 0 &&
	    next.radio_interface == state->radio_interface && next.dbm == state->dbm && next.bars == state->bars) return 0;
	*state = next;
	return 1;
}

#endif
