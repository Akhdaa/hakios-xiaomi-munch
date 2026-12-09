/* SPDX-License-Identifier: BSD-2-Clause
 * Based on xiongnemo/hakios-alioth 0cdc7a6, call audio by @otaviomorais (issue #7).
 * Fake DSP for the production APR reply matcher and the passive voice session packets.
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define APR_DOMAIN_ADSP 4
#define APR_DOMAIN_APPS 5
#define APR_BASIC_RSP_RESULT 0x110e8
#define MCA_MAILBOX_PORT 0x103u
#define MCA_LOG(...) ((void)0)

struct apr_header {
	uint16_t field, size;
	uint8_t from_service, from_domain;
	uint16_t from_port;
	uint8_t to_service, to_domain;
	uint16_t to_port;
	uint32_t token, opcode;
};

#include "xnu/files/bsd/sys/hakios.munch_call.h"
#include "xnu/files/bsd/dev/munch_call_apr.h"

struct mca_reply {
	uint16_t port;
	uint32_t bytes;
	uint8_t data[64];
};

static bool claimed, started;
static uint16_t expected_source;
static unsigned creates, destroys, route_writes;
static enum munch_call_route expected_route;

int munch_call_route_take(void)
{
	assert(!claimed);
	claimed = true;
	return 0;
}

int munch_call_route_release(void)
{
	assert(claimed && !started);
	claimed = false;
	return 0;
}

void munch_call_route_quiet(void) { assert(claimed); }
bool munch_call_route_mic(void) { return claimed; }

int munch_call_route_set(enum munch_call_route route, uint32_t percent)
{
	assert(claimed && route == expected_route && percent == 70);
	route_writes++;
	return 0;
}

static int
munch_call_apr(uint8_t service, uint16_t source, uint16_t destination, uint32_t opcode,
    const void *data, uint32_t length, struct mca_reply *reply)
{
	bool create = opcode == 0x110ff || opcode == 0x11140 || opcode == 0x13169;
	bool mailbox = opcode == 0x1333b;
	assert(source == (mailbox ? MCA_MAILBOX_PORT : expected_source));
	if (mailbox) {
		assert(service == 9 && destination == 0 && length == 20);
	}
	if (create) {
		assert(destination == 0);
		creates++;
	}
	if (opcode == 0x13169) {
		const uint8_t *cvp = data;
		assert(length == 44 && cvp[2] == 0x37 && cvp[3] == 0xb0 && cvp[8] == 4 && cvp[9] == 0x10);
	}
	if (opcode == 0x11190) {
		assert(claimed && !started && route_writes);
		started = true;
	}
	if (opcode == 0x11192) {
		assert(started);
		started = false;
	}
	if (opcode == 0x1003c) destroys++;
	uint32_t result[] = {opcode, 0};
	struct apr_header rsp = {
		.from_domain = APR_DOMAIN_ADSP, .to_domain = APR_DOMAIN_APPS,
		.from_service = service, .to_service = service,
		.from_port = create ? (uint16_t)(32 + service) : destination,
		.to_port = source == MCA_MAILBOX_PORT ? 6 : MCA_MAILBOX_PORT,
		.opcode = APR_BASIC_RSP_RESULT,
	};
	assert(!munch_call_apr_matches(&rsp, service, source, destination, opcode, (const uint8_t *)result, sizeof(result)));
	rsp.to_port = source;
	if (opcode == 0x11378) {
		assert(!munch_call_apr_matches(&rsp, service, source, destination, opcode, (const uint8_t *)result, sizeof(result)));
		rsp.opcode = 0x11379;
		assert(munch_call_apr_matches(&rsp, service, source, destination, opcode, (const uint8_t *)"2.4", 4));
		assert(!munch_call_apr_matches(&rsp, service, source, destination, opcode, (const uint8_t *)"2.4", 3));
		memcpy(reply->data, "2.4", 4);
		reply->bytes = 4;
	} else {
		assert(munch_call_apr_matches(&rsp, service, source, destination, opcode, (const uint8_t *)result, sizeof(result)));
	}
	reply->port = rsp.from_port;
	return 0;
}

#include "xnu/files/bsd/dev/munch_call_session.inc"

static void
test_call(uint32_t vsid, uint16_t source, enum munch_call_route route, unsigned stage)
{
	struct mca_config config = { .vsid = vsid, .tx_topology = 0x10f70, .rx_topology = 0x10f77,
	    .cvp_version = 2, .volume_steps = 5, .stage = stage, .rate = 48000, .bits = 16 };
	expected_source = source;
	expected_route = route;
	creates = destroys = route_writes = 0;
	assert(mca_session_start(config, route, 0, 70, 512) == 0);
	assert(claimed == (stage == 3) && started == (stage == 3));
	assert(creates == stage && route_writes == (stage == 3));
	assert(mca_session_stop() == 0 && !claimed && !started && destroys == creates);
}

int
main(int argc, char **argv)
{
	if (argc == 1) {
		puts("mailbox passive two_routes");
		return 0;
	}
	if (strcmp(argv[1], "mailbox") == 0) {
		struct mca_reply reply;
		uint32_t addresses[5] = {0x2000, 1, 0x20004000, 0, 128 * 1024};
		assert(!munch_call_apr(9, MCA_MAILBOX_PORT, 0, 0x1333b, addresses, sizeof(addresses), &reply));
	} else if (strcmp(argv[1], "passive") == 0) {
		test_call(0x11c05000, 6, MUNCH_CALL_SPEAKER, 2);
		test_call(0x11dc5000, 7, MUNCH_CALL_RECEIVER, 2);
	} else if (strcmp(argv[1], "two_routes") == 0) {
		test_call(0x11c05000, 6, MUNCH_CALL_SPEAKER, 3);
		test_call(0x11c05000, 6, MUNCH_CALL_RECEIVER, 3);
		test_call(0x10c01000, 0, MUNCH_CALL_RECEIVER, 3);
		test_call(0x10c02000, 2, MUNCH_CALL_SPEAKER, 3);
		test_call(0x12345678, MCA_MAILBOX_PORT, MUNCH_CALL_SPEAKER, 3);
	} else return 2;
	return 0;
}
