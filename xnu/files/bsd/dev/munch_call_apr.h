/* SPDX-License-Identifier: BSD-2-Clause
 * Based on xiongnemo/hakios-alioth c370eeb and 0cdc7a6, call audio by @otaviomorais (issue #7).
 * Included after the APR header declaration. Voice clients match the reply's AP port.
 */
static bool
munch_call_apr_matches(const struct apr_header *h, uint8_t service, uint16_t source,
    uint16_t destination, uint32_t command, const uint8_t *payload, unsigned length)
{
	if (h->from_domain != APR_DOMAIN_ADSP || h->to_domain != APR_DOMAIN_APPS ||
	    h->from_service != service || h->to_service != service || h->to_port != source) {
		return false;
	}
	bool create = command == 0x110ff || command == 0x11140 || command == 0x112bf || command == 0x13169;
	if (!create && h->from_port != destination) {
		return false;
	}
	if (h->opcode == APR_BASIC_RSP_RESULT) {
		uint32_t result[2];
		if (length != sizeof(result)) return false;
		memcpy(result, payload, sizeof(result));
		return result[0] == command && (command != 0x11378 || result[1] != 0);
	}
	return command == 0x11378 && h->opcode == 0x11379 && length >= 4 && length <= 31 &&
	    payload[length - 1] == 0;
}
