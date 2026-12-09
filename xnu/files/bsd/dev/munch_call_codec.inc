/* SPDX-License-Identifier: BSD-2-Clause
 * Based on xiongnemo/hakios-alioth c370eeb, call audio by @otaviomorais (issue #7).
 * Observe only speech codec metadata on a dedicated QMI VOICE client.
 * The active modem thread owns this client.
 */
#define CALL_CODEC_PORT 0x4206u

static struct {
	uint32_t node, port, tries;
	uint64_t deadline;
	uint16_t transaction;
	bool done;
} call_codec;

void
munch_call_codec_reset(void)
{
	call_codec.node = call_codec.port = call_codec.tries = 0;
	call_codec.deadline = 0;
	call_codec.done = false;
}

void
munch_call_codec_poll(uint32_t node, uint32_t port, uint64_t now,
    int (*send)(uint32_t, uint32_t, uint32_t, const void *, unsigned))
{
	if (!port || !munch_call_codec_enabled()) return;
	if (call_codec.node != node || call_codec.port != port) {
		if (call_codec.port) {
			/* QRTR DEL_CLIENT for our own observer endpoint only. */
			uint32_t del[5] = {6, 1, CALL_CODEC_PORT, 0, 0};
			(void)send(CALL_CODEC_PORT, call_codec.node, 0xfffffffe, del, sizeof(del));
		}
		munch_call_codec_reset();
		call_codec.node = node;
		call_codec.port = port;
	}
	if (call_codec.done || now < call_codec.deadline || call_codec.tries >= 2) return;
	uint8_t registration[15] = {0,0,0, 3,0, 8,0, 0x13,1,0,0, 0x15,1,0,1};
	if (++call_codec.transaction == 0) ++call_codec.transaction;
	cbd_wr16(registration + 1, call_codec.transaction);
	call_codec.tries++;
	call_codec.deadline = now + 5000000;
	int error = send(CALL_CODEC_PORT, node, port, registration, sizeof(registration));
	x55_say("voice-codec: registration attempt=%u rc=%d\n", call_codec.tries, error);
}

static int
call_codec_scalar(const uint8_t *msg, unsigned size, unsigned type)
{
	uint32_t bytes = 0;
	const uint8_t *value = cbd_find(msg, size, type, &bytes);
	return value && bytes == 4 ? (int)cbd_rd32(value) : -1;
}

bool
munch_call_codec_input(uint32_t dst, uint32_t node, uint32_t port, const uint8_t *msg, unsigned size)
{
	if (dst != CALL_CODEC_PORT || !call_codec.port) return false;
	if (call_codec.node != node || call_codec.port != port || !cbd_sdu_ok(msg, size)) return true;
	uint16_t command = cbd_rd16(msg + 3);
	if (msg[0] == 2 && command == 3 && cbd_rd16(msg + 1) == call_codec.transaction) {
		uint32_t len = 0;
		const uint8_t *result = cbd_find(msg, size, 2, &len);
		if (result && len == 4) {
			call_codec.done = true;
			x55_say("voice-codec: register result=%u error=%u\n", cbd_rd16(result), cbd_rd16(result + 2));
		}
	} else if (msg[0] == 4 && command == 0x53) {
		x55_say("voice-codec: network=%d codec=%d encoder-Hz=%d\n",
		    call_codec_scalar(msg, size, 0x10), call_codec_scalar(msg, size, 0x11),
		    call_codec_scalar(msg, size, 0x12));
	}
	return true;
}
