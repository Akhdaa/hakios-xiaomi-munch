/*
 * SPDX-License-Identifier: APSL-2.0
 * Adapted from JopangJovan/hackios-xnu-kernel-umi, umi_sdx55_ims.inc and
 * umi_sdx55_ims.h. The IMS PDN has its own QRTR client and mux.
 */
#define IMS_DCM_SERVICE 770u
#define IMS_DCM_ACTIVATE 0x20u
#define IMS_DCM_DEACTIVATE 0x21u
#define IMS_DCM_PDP 1u

struct x55_ims_request {
	uint32_t sequence, instance;
	uint16_t message, transaction;
	uint8_t profile, pdp;
};

static struct {
	struct hakios_qrtr_port *dcm, *wds;
	struct x55_ims_request request, activation;
	uint32_t node, port, handle;
	uint16_t indication;
	uint8_t subscription;
	bool pending, advertised, awaiting_address;
	uint64_t retry_at, deadline;
} x55_ims;

static uint32_t
x55_ims_read32(const uint8_t *p)
{
	return le16(p) | (uint32_t)le16(p + 2) << 16;
}

static void
x55_ims_receive(__unused void *context, uint32_t node, uint32_t port, const void *data, size_t n)
{
	const uint8_t *q = data;

	if (!x55_ims.advertised || x55_ims.pending || node != dms_node || port == 0 ||
	    (x55_ims.handle != 0 && (node != x55_ims.node || port != x55_ims.port)) ||
	    n < 7 || q[0] != 0 || le16(q + 5) != n - 7) {
		return;
	}
	struct x55_ims_request r = { .message = le16(q + 3), .transaction = le16(q + 1) };
	bool activate = r.message == IMS_DCM_ACTIVATE;
	bool params = false, sequence = false, instance = false;

	if (!activate && r.message != IMS_DCM_DEACTIVATE) return;
	for (size_t offset = 7; offset < n;) {
		if (n - offset < 3) return;
		uint8_t tag = q[offset];
		unsigned size = le16(q + offset + 1);
		offset += 3;
		if (size > n - offset) return;
		const uint8_t *p = q + offset;
		offset += size;
		if (tag == 1) {
			if (params) return;
			params = true;
			if (activate) {
				/* The modem supplies its 3GPP IMS profile and IPv6 family. */
				if (size != 20 || p[0] == 0 || p[0] > 11 || x55_ims_read32(p + 12) != 1 ||
				    le16(p + 16) >= UINT8_MAX || le16(p + 18) != UINT16_MAX) return;
				r.profile = p[16];
			} else {
				if (size != 1) return;
				r.pdp = p[0];
			}
		} else if (tag == 0x10) {
			if (sequence || size != 4) return;
			sequence = true;
			r.sequence = x55_ims_read32(p);
		} else if (activate && tag == 0x13) {
			if (instance || size != 4) return;
			instance = true;
			r.instance = x55_ims_read32(p);
		}
	}
	if (!params || !sequence || (activate && !instance)) return;
	x55_ims.request = r;
	x55_ims.node = node;
	x55_ims.port = port;
	x55_ims.pending = true;
}

static void
x55_ims_put32(uint8_t *p, uint32_t value)
{
	for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(value >> (8u * i));
}

static int
x55_ims_reply(const struct x55_ims_request *r, bool indication, uint8_t failure, const uint8_t *address)
{
	uint16_t transaction = indication ? ++x55_ims.indication : r->transaction;
	uint8_t q[80] = { indication ? 4 : 2, (uint8_t)transaction, (uint8_t)(transaction >> 8),
		(uint8_t)r->message, 0, 0, 0, 2, 4, 0, !indication && failure != 0, 0, failure, 0 };
	size_t n = 14;

	if (indication || failure == 0) {
		q[n++] = indication ? 1 : 0x10;
		q[n++] = 1; q[n++] = 0;
		q[n++] = r->message == IMS_DCM_DEACTIVATE ? 0xfa : IMS_DCM_PDP;
		q[n++] = indication ? 0x10 : 0x11;
		q[n++] = 4; q[n++] = 0;
		x55_ims_put32(q + n, r->sequence);
		n += 4;
		if (indication && address != NULL) {
			static const char hex[] = "0123456789abcdef";
			q[n++] = 0x11;
			q[n++] = 44; q[n++] = 0;
			x55_ims_put32(q + n, 1);
			n += 4;
			q[n++] = 39;
			for (unsigned i = 0; i < 16; i++) {
				if (i != 0 && i % 2 == 0) q[n++] = ':';
				q[n++] = hex[address[i] >> 4];
				q[n++] = hex[address[i] & 15];
			}
		}
		if (r->message == IMS_DCM_ACTIVATE) {
			q[n++] = 0x12;
			q[n++] = 4; q[n++] = 0;
			x55_ims_put32(q + n, r->instance);
			n += 4;
		}
	}
	q[5] = (uint8_t)(n - 7);
	int error = x55_qrtr_send(x55_ims.dcm, x55_ims.node, x55_ims.port, q, n);
	bzero(q, sizeof(q));
	return error;
}

static int
x55_ims_wds(uint16_t message, const uint8_t *tlv, uint16_t bytes, uint64_t until)
{
	int error = x55_rpc_call_client(x55_ims.wds, 1, message, tlv, bytes, until, message == 0x20 ? 5000 : 1200);
	x55_say("munch-x55: IMS WDS message %#x status %d\n", message, error);
	return error;
}

static void
x55_ims_stop(bool remote, uint64_t until)
{
	if (remote && x55_ims.handle != 0 && !x55_ims_wds_lost) {
		uint8_t stop[] = { 1, 4, 0, 0, 0, 0, 0 };
		x55_ims_put32(stop + 3, x55_ims.handle);
		(void)x55_ims_wds(0x21, stop, sizeof(stop), until);
	}
	if (x55_ims.wds != NULL) {
		if (remote && dms_node != 0) {
			const uint32_t del[] = { 6, QRTR_US, x55_ims.wds->number, 0, 0 };
			(void)qrtr_out_packet(6, x55_ims.wds->number, dms_node, QRTR_CONTROL, del, sizeof(del));
		}
		x55_qrtr_close(x55_ims.wds);
	}
	x55_ims.wds = NULL;
	x55_ims_wds_node = x55_ims_wds_port = 0;
	x55_ims_wds_lost = false;
	x55_ims.handle = 0;
	x55_ims.awaiting_address = false;
}

static int
x55_ims_start(uint8_t subscription, uint8_t profile, uint64_t until)
{
	const uint8_t mux[] = { 0x10, 8, 0, 3, 0, 0, 0, 4, 0, 0, 0, 0x11, 1, 0, 3 };
	const uint8_t sub[] = { 1, 4, 0, subscription, 0, 0, 0 };
	const uint8_t family[] = { 1, 1, 0, 6 };
	/* Profile selected by the modem, with no APN override. */
	const uint8_t start[] = { 0x19, 1, 0, 6, 0x31, 1, 0, profile, 0x32, 1, 0, 255, 0x35, 1, 0, 1 };

	x55_ims.wds = x55_qrtr_open(x55_rpc_receive, NULL, &x55_ims);
	if (x55_ims.wds == NULL) return ENOMEM;
	int error = x55_ims_wds(0xa2, mux, sizeof(mux), until);
	if (!error) {
		x55_ims_wds_node = x55_rpc.node;
		x55_ims_wds_port = x55_rpc.port;
		error = x55_ims_wds(0xaf, sub, sizeof(sub), until);
	}
	if (!error) error = x55_ims_wds(0x4d, family, sizeof(family), until);
	if (!error) error = x55_ims_wds(0x20, start, sizeof(start), until);
	if (error) return error;
	x55_ims.handle = x55_rpc_uint32(1);
	if (x55_ims.handle == 0 || x55_ims.handle == UINT32_MAX) {
		x55_ims.handle = 0;
		return EPROTO;
	}
	x55_ims.awaiting_address = true;
	x55_ims.retry_at = 0;
	x55_ims.deadline = x55_op_nanoseconds(NULL) + 5 * NSEC_PER_SEC;
	return 0;
}

static void
x55_ims_tick(uint8_t subscription, uint64_t now, uint64_t until)
{
	if (x55_ims_wds_lost) {
		x55_say("munch-x55: IMS WDS disconnected\n");
		x55_ims_stop(true, until);
	}
	if (x55_ims.subscription != subscription) {
		x55_ims_stop(true, until);
		x55_ims.subscription = subscription;
	}
	if (x55_ims.dcm == NULL || subscription == 0 || dms_node == 0 || !x55_data_formatted) return;
	if (!x55_ims.advertised) {
		const uint32_t announce[] = { QRTR_NEW_SERVER, IMS_DCM_SERVICE, 1, QRTR_US, x55_ims.dcm->number };
		x55_ims.advertised = qrtr_out_packet(QRTR_NEW_SERVER, QRTR_CONTROL, dms_node, QRTR_CONTROL,
		    announce, sizeof(announce)) == 0;
		if (x55_ims.advertised) x55_say("munch-x55: IMS DCM advertised\n");
	}
	if (x55_ims.pending) {
		struct x55_ims_request r = x55_ims.request;
		const struct x55_ims_request *last = &x55_ims.activation;
		x55_ims.pending = false;
		if (r.message == IMS_DCM_DEACTIVATE) {
			bool owned = x55_ims.handle != 0 && r.pdp == IMS_DCM_PDP;
			(void)x55_ims_reply(&r, false, owned ? 0 : 48, NULL);
			if (owned) x55_ims_stop(true, until);
			return;
		}
		bool duplicate = x55_ims.handle != 0 && r.sequence == last->sequence && r.instance == last->instance;
		uint8_t reject = r.instance != subscription ? 48 : x55_ims.handle != 0 && !duplicate ? 23 : 0;
		if (x55_ims_reply(&r, false, reject, NULL) != 0 || reject || duplicate) return;
		x55_ims.activation = r;
		if (x55_ims_start(subscription, r.profile, until) != 0) {
			(void)x55_ims_reply(&r, true, 13, NULL);
			x55_ims_stop(true, until);
			return;
		}
	}
	if (x55_ims.awaiting_address && now >= x55_ims.retry_at) {
		const uint8_t settings[] = { 0x10, 4, 0, 0, 1, 0, 0 };
		int error = x55_ims_wds(0x2d, settings, sizeof(settings), until);
		const uint8_t *address = error == 0 ? x55_rpc_tlv(0x25, 17) : NULL;

		if (address != NULL && (address[0] & 0xe0u) == 0x20u) {
			uint8_t copy[16];
			memcpy(copy, address, sizeof(copy));
			error = x55_ims_reply(&x55_ims.activation, true, 0, copy);
			bzero(copy, sizeof(copy));
			x55_say("munch-x55: IMS DCM IPv6 present, indication status %d\n", error);
			x55_ims.awaiting_address = false;
			if (error) x55_ims_stop(true, until);
		} else if (now >= x55_ims.deadline) {
			(void)x55_ims_reply(&x55_ims.activation, true, 13, NULL);
			x55_ims_stop(true, until);
		} else {
			x55_ims.retry_at = now + 500 * NSEC_PER_MSEC;
		}
		bzero(x55_rpc.tlv, sizeof(x55_rpc.tlv));
		x55_rpc.length = 0;
	}
}
