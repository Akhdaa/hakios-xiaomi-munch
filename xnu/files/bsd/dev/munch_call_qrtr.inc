/* SPDX-License-Identifier: BSD-2-Clause
 * Based on xiongnemo/hakios-alioth c370eeb and 0cdc7a6, call audio by @otaviomorais (issue #7).
 * The link threads alone send on their transports. Each queues copied datagrams for the other.
 */
#include "coachz_bb_data.h"

/* QRTR protocol values shared by both transports. */
enum { FWD_DATA = 1, FWD_HELLO = 2, FWD_BYE = 3, FWD_NEW = 4, FWD_DEL = 5,
	FWD_DEL_CLIENT = 6, FWD_RESUME = 7, FWD_LOOKUP = 10 };
#define FWD_CONTROL 0xfffffffeu
#define FWD_SERVREG 64u
#define FWD_REG_PORT 0x3002u
#define FWD_BYTES 2048u
#define FWD_SLOTS 32u
#define FWD_SERVERS 64u

struct fwd_header {
	uint32_t version, type, source, sport, confirm, size, destination, dport;
};
static LCK_MTX_DECLARE(voice_fwd_lock, &x55_lck_grp);
static struct fwd_link {
	uint32_t node;
	unsigned head, tail, announced;
	struct fwd_datagram {
		unsigned length;
		uint8_t data[sizeof(struct fwd_header) + FWD_BYTES];
	} queue[FWD_SLOTS];
	uint32_t server[FWD_SERVERS][5];
} voice_links[2];

static void
fwd_queue(struct fwd_link *link, const struct fwd_header *header, const void *payload)
{
	if (link->head - link->tail == FWD_SLOTS || header->size > FWD_BYTES) return;
	struct fwd_datagram *slot = &link->queue[link->head++ % FWD_SLOTS];
	memcpy(slot->data, header, sizeof(*header));
	memcpy(slot->data + sizeof(*header), payload, header->size);
	slot->length = (unsigned)sizeof(*header) + ((header->size + 3) & ~3u);
	memset(slot->data + sizeof(*header) + header->size, 0, slot->length - sizeof(*header) - header->size);
}

static void
fwd_server(struct fwd_link *link, uint32_t destination, const uint32_t words[5])
{
	const struct fwd_header header = {1, words[0], words[3], FWD_CONTROL, 0, 20, destination, FWD_CONTROL};
	fwd_queue(link, &header, words);
}

static void
fwd_announce(struct fwd_link *target, const struct fwd_link *peer, uint32_t destination, uint32_t service)
{
	for (unsigned i = 0; i < FWD_SERVERS; i++) {
		const uint32_t *entry = peer->server[i];
		if (entry[0] && (!service || service == entry[1])) fwd_server(target, destination, entry);
	}
}

static bool
fwd_is_registry(const struct fwd_link *link, uint32_t node, uint32_t port)
{
	for (unsigned i = 0; i < FWD_SERVERS; i++) {
		const uint32_t *entry = link->server[i];
		if (entry[0] && entry[1] == FWD_SERVREG && entry[3] == node && entry[4] == port) return true;
	}
	return false;
}

bool
munch_call_qrtr_input(bool dsp, const uint8_t *frame, unsigned length)
{
	unsigned mode = munch_call_qrtr_mode(), at;
	struct fwd_header h = { .version = 1 };
	if (!mode) return false;
	if (length >= sizeof(h) && frame[0] == 1) {
		memcpy(&h, frame, sizeof(h));
		at = sizeof(h);
	} else if (length >= 16 && frame[0] == 3) {
		h.type = frame[1]; h.confirm = frame[2] & 1; h.size = cbd_rd32(frame + 4);
		h.source = cbd_rd16(frame + 8); h.sport = cbd_rd16(frame + 10);
		h.destination = cbd_rd16(frame + 12); h.dport = cbd_rd16(frame + 14);
		if (h.sport == 0xfffe) h.sport = FWD_CONTROL;
		if (h.dport == 0xfffe) h.dport = FWD_CONTROL;
		at = 16u + frame[3];
	} else return false;
	if (at > length || h.size > length - at || h.size == 0) return false;

	const uint8_t *body = frame + at;
	bool consume = false;
	struct fwd_link *origin = &voice_links[dsp], *peer = &voice_links[!dsp];
	lck_mtx_lock(&voice_fwd_lock);
	if (h.type == FWD_HELLO) {
		if (origin->node != h.source || !origin->announced) {
			origin->node = h.source;
			fwd_announce(origin, peer, h.source, 0);
			origin->announced = 1;
		}
	} else if (h.type == FWD_LOOKUP && h.size >= 20) {
		fwd_announce(origin, peer, h.source, cbd_rd32(body + 4));
	} else if ((h.type == FWD_NEW || h.type == FWD_DEL) && h.size >= 20) {
		uint32_t words[5];
		memcpy(words, body, sizeof(words));
		if (words[0] == h.type && words[1] && (mode == 2 || words[1] == FWD_SERVREG)) {
			uint32_t *slot = NULL;
			for (unsigned i = 0; i < FWD_SERVERS; i++) {
				uint32_t *entry = origin->server[i];
				if (entry[0] && entry[3] == words[3] && entry[4] == words[4]) {
					slot = entry;
					break;
				}
				if (!entry[0] && !slot) slot = entry;
			}
			if (slot && (h.type == FWD_NEW || slot[0])) {
				if (h.type == FWD_NEW) memcpy(slot, words, sizeof(words));
				else slot[0] = 0;
				if (peer->node) {
					if (dsp) {
						fwd_server(peer, 2, words);
						fwd_server(peer, 3, words);
					} else fwd_server(peer, peer->node, words);
				}
			}
		}
	} else if (h.type == FWD_BYE) {
		for (unsigned i = 0; i < FWD_SERVERS; i++) {
			uint32_t *entry = origin->server[i];
			if (!entry[0] || entry[3] != h.source) continue;
			entry[0] = FWD_DEL;
			if (peer->node) fwd_server(peer, peer->node, entry);
			entry[0] = 0;
		}
		if (origin->node == h.source) origin->node = origin->announced = 0;
	} else if (peer->node && h.destination != 1 && h.destination != h.source &&
	    (dsp ? (h.destination == 2 || h.destination == 3 || h.destination == peer->node) :
	       h.destination == peer->node) &&
	    (h.type == FWD_DATA || h.type == FWD_RESUME || h.type == FWD_DEL_CLIENT)) {
		if (mode == 2 || fwd_is_registry(peer, h.destination, h.dport) ||
		    fwd_is_registry(origin, h.source, h.sport)) {
			fwd_queue(peer, &h, body);
			consume = true;
		}
	}
	lck_mtx_unlock(&voice_fwd_lock);
	return consume;
}

bool
munch_call_qrtr_drain(bool dsp, int (*send)(const void *, unsigned))
{
	if (!munch_call_qrtr_mode()) return false;
	struct fwd_link *link = &voice_links[dsp];
	bool did = false;
	for (unsigned i = 0; i < FWD_SLOTS; i++) {
		struct fwd_datagram packet;
		lck_mtx_lock(&voice_fwd_lock);
		if (link->tail == link->head) {
			lck_mtx_unlock(&voice_fwd_lock);
			break;
		}
		const struct fwd_datagram *slot = &link->queue[link->tail++ % FWD_SLOTS];
		packet.length = slot->length;
		memcpy(packet.data, slot->data, packet.length);
		lck_mtx_unlock(&voice_fwd_lock);
		if (send(packet.data, packet.length) != 0) break;
		did = true;
	}
	return did;
}

void
munch_call_qrtr_down(bool dsp)
{
	if (!munch_call_qrtr_mode()) return;
	struct fwd_link *link = &voice_links[dsp], *peer = &voice_links[!dsp];
	lck_mtx_lock(&voice_fwd_lock);
	for (unsigned i = 0; i < FWD_SERVERS; i++) {
		uint32_t *entry = link->server[i];
		if (!entry[0]) continue;
		entry[0] = FWD_DEL;
		if (peer->node) fwd_server(peer, peer->node, entry);
		entry[0] = 0;
	}
	link->node = link->announced = link->head = link->tail = 0;
	lck_mtx_unlock(&voice_fwd_lock);
}
