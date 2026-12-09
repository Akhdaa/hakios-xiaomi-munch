// SPDX-License-Identifier: APSL-2.0
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "drivers/usb/hakios.pd_pe.c"

static struct pd_pe policy;
static struct pd_msg last;
static unsigned sent;
static int host, phy_dfp, role_fails;

static int
tx(void *ctx, const struct pd_msg *msg)
{
	(void)ctx;
	assert(PD_HDR_POWER_ROLE(msg->header) == 0);
	assert(PD_HDR_DATA_ROLE(msg->header) == phy_dfp);
	assert(PD_HDR_REV(msg->header) == PD_REV20);
	last = *msg;
	sent++;
	return 0;
}

static int
set_roles(void *ctx, int dfp, int source)
{
	(void)ctx;
	assert(source == 0);
	if (role_fails) {
		return 0;
	}
	phy_dfp = dfp;
	return 1;
}

static void
data_role(void *ctx, int dfp)
{
	(void)ctx;
	host = dfp;
}

static const struct pd_pe_ops ops = {
	.tx = tx, .set_roles = set_roles, .data_role = data_role,
};

static struct pd_msg
source_msg(unsigned type, unsigned id, unsigned count, uint32_t first)
{
	return (struct pd_msg){
		.header = type | (PD_REV20 << 6) | (1u << 8) | (id << 9) | (count << 12),
		.obj = { first },
	};
}

static void
receive(unsigned type, unsigned id, unsigned count, uint32_t first, uint64_t ms)
{
	struct pd_msg msg = source_msg(type, id, count, first);

	pd_pe_rx(&policy, &msg, ms);
}

static void
expect_control(unsigned type)
{
	assert(PD_HDR_COUNT(last.header) == 0 && PD_HDR_TYPE(last.header) == type);
}

static uint32_t
pdo(unsigned mv, unsigned ma)
{
	return (mv / 50 << 10) | (ma / 10);
}

static void
attach(void)
{
	pd_pe_init(&policy, &ops, NULL);
	pd_pe_attach(&policy, 0);
	assert(policy.state == PE_WAIT_CAPS && host == 0);
}

static void
contract(int dual_role)
{
	attach();
	receive(PD_DATA_SOURCE_CAP, 0, 2,
	    pdo(5000, 1500) | (dual_role ? PD_PDO_DUAL_ROLE_DATA : 0), 1);
	assert(policy.state == PE_WAIT_ACCEPT && policy.contract_ma == 0);
	pd_pe_tx_done(&policy, PD_TX_OK, 2);
	receive(PD_CTRL_ACCEPT, 1, 0, 0, 3);
	receive(PD_CTRL_PS_RDY, 2, 0, 0, 4);
	assert(policy.state == PE_READY && policy.contract_ma == 1500);
}

static void
header_wire(void)
{
	const uint8_t buffer[] = { 0x61, 0x1b, 0x96, 0x90, 0x01, 0x06 };
	struct pd_msg msg;

	assert(pd_msg_decode(&msg, buffer, sizeof(buffer)));
	assert(PD_HDR_COUNT(msg.header) == 1 && PD_HDR_TYPE(msg.header) == PD_DATA_SOURCE_CAP);
	assert(PD_HDR_ID(msg.header) == 5 && PD_HDR_REV(msg.header) == PD_REV20);
	assert(PD_HDR_DATA_ROLE(msg.header) == 1 && PD_HDR_POWER_ROLE(msg.header) == 1);
	assert(msg.obj[0] == (pdo(5000, 1500) | PD_PDO_DUAL_ROLE_DATA | PD_PDO_USB_COMM));
	assert(msg.obj[1] == 0);
	for (unsigned size = 0; size < sizeof(buffer); size++) {
		assert(!pd_msg_decode(&msg, buffer, size));
	}
	attach();
	policy.tx_id = 7;
	policy.data_dfp = 1;
	assert(pd_header(&policy, PD_CTRL_DR_SWAP, 0) == 0x0e69);
}

static void
fixed_5v(void)
{
	attach();
	struct pd_msg caps = source_msg(PD_DATA_SOURCE_CAP, 0, 2, pdo(5000, 5000));

	caps.obj[1] = pdo(9000, 2000);
	pd_pe_rx(&policy, &caps, 1);
	assert(PD_HDR_TYPE(last.header) == PD_DATA_REQUEST && PD_HDR_COUNT(last.header) == 1);
	assert(last.obj[0] == (PD_RDO_POSITION(1) | PD_RDO_USB_COMM | PD_RDO_NO_SUSPEND | (300u << 10) | 300u));
	assert(last.obj[1] == 0 && policy.contract_ma == 0);
	pd_pe_tx_done(&policy, PD_TX_OK, 2);
	assert(policy.tx_id == 1 && policy.timer_at == 2 + PD_T_SENDER_RESPONSE);
	receive(PD_CTRL_ACCEPT, 1, 0, 0, 3);
	assert(policy.state == PE_WAIT_PS_RDY && policy.contract_ma == 0);
	receive(PD_CTRL_PS_RDY, 2, 0, 0, 4);
	assert(policy.state == PE_READY && policy.contract_ma == 3000 && policy.next_swap_at == 0);
}

static void
bad_caps(void)
{
	attach();
	receive(PD_DATA_SOURCE_CAP, 0, 1, pdo(9000, 1000), 1);
	receive(PD_DATA_SOURCE_CAP, 1, 1, pdo(5000, 1000) | (3u << 30), 2);
	receive(PD_DATA_SOURCE_CAP, 2, 1, pdo(5000, 400), 3);
	struct pd_msg sink_caps = source_msg(PD_DATA_SOURCE_CAP, 3, 1, pdo(5000, 1000));

	sink_caps.header &= ~(1u << 8);
	pd_pe_rx(&policy, &sink_caps, 4);
	assert(sent == 0 && policy.state == PE_WAIT_CAPS && policy.contract_ma == 0);
	receive(PD_DATA_SOURCE_CAP, 3, 1, pdo(5000, 500), 5);
	assert(sent == 1 && policy.request_ma == 500);
}

static void
partner_swap(void)
{
	contract(0);
	receive(PD_CTRL_DR_SWAP, 3, 0, 0, 5);
	expect_control(PD_CTRL_ACCEPT);
	assert(!host && !phy_dfp);
	pd_pe_tx_done(&policy, PD_TX_OK, 6);
	assert(host && phy_dfp && policy.contract_ma == 1500);
	unsigned before = sent;

	receive(PD_CTRL_DR_SWAP, 3, 0, 0, 7);
	assert(sent == before && host);
	receive(PD_CTRL_DR_SWAP, 4, 0, 0, 8);
	expect_control(PD_CTRL_ACCEPT);
	assert(PD_HDR_DATA_ROLE(last.header) == 1);
	pd_pe_tx_done(&policy, PD_TX_OK, 9);
	assert(!host && !phy_dfp && policy.contract_ma == 1500);
}

static void
own_swap(void)
{
	contract(1);
	pd_pe_tick(&policy, 4 + PD_T_OWN_DR_SWAP - 1);
	assert(sent == 1);
	pd_pe_tick(&policy, 4 + PD_T_OWN_DR_SWAP);
	expect_control(PD_CTRL_DR_SWAP);
	assert(policy.state == PE_WAIT_DR_SWAP_ANSWER && !host);
	pd_pe_tx_done(&policy, PD_TX_OK, 205);
	receive(PD_CTRL_ACCEPT, 3, 0, 0, 206);
	assert(host && phy_dfp && policy.state == PE_READY && policy.contract_ma == 1500);
}

static void
swap_retry_limit(void)
{
	contract(1);
	uint64_t ask = 4 + PD_T_OWN_DR_SWAP;

	for (unsigned try = 0; try < PD_DR_SWAP_TRIES; try++) {
		pd_pe_tick(&policy, ask);
		expect_control(PD_CTRL_DR_SWAP);
		pd_pe_tx_done(&policy, PD_TX_OK, ask + 1);
		receive(try == 0 ? PD_CTRL_WAIT : PD_CTRL_REJECT, 3 + try, 0, 0, ask + 2);
		ask += PD_T_DR_SWAP_RETRY + 2;
	}
	pd_pe_tick(&policy, ask);
	assert(!host && sent == 1 + PD_DR_SWAP_TRIES && policy.state == PE_READY);
}

static void
unconfirmed_swap(void)
{
	contract(1);
	receive(PD_CTRL_DR_SWAP, 3, 0, 0, 5);
	expect_control(PD_CTRL_ACCEPT);
	pd_pe_tick(&policy, 5 + PD_T_TX_DONE);
	assert(!host && !phy_dfp && policy.tx_id == 1);
	receive(PD_CTRL_DR_SWAP, 4, 0, 0, 30);
	pd_pe_tx_done(&policy, PD_TX_DISCARDED, 31);
	assert(!host && !phy_dfp);
}

static void
role_failure(void)
{
	contract(0);
	role_fails = 1;
	receive(PD_CTRL_DR_SWAP, 3, 0, 0, 5);
	pd_pe_tx_done(&policy, PD_TX_OK, 6);
	assert(!host && !phy_dfp && policy.state == PE_STOPPED);
}

static void
reset_detach(void)
{
	contract(0);
	receive(PD_CTRL_DR_SWAP, 3, 0, 0, 5);
	pd_pe_tx_done(&policy, PD_TX_OK, 6);
	assert(host);
	pd_pe_hard_reset_rx(&policy, 7);
	assert(!host && !phy_dfp && policy.tx_id == 0 && policy.rx_id == -1);
	assert(policy.state == PE_WAIT_CAPS && policy.contract_ma == 0);
	receive(PD_DATA_SOURCE_CAP, 0, 1, pdo(5000, 1500), 8);
	pd_pe_detach(&policy);
	assert(policy.state == PE_DETACHED && !policy.tx_busy && !host);
	pd_pe_attach(&policy, 20);
	receive(PD_DATA_SOURCE_CAP, 0, 1, pdo(5000, 500), 21);
	assert(policy.state == PE_WAIT_ACCEPT && policy.request_ma == 500);
}

static void
power_swap_rejected(void)
{
	contract(1);
	receive(PD_CTRL_PR_SWAP, 3, 0, 0, 5);
	expect_control(PD_CTRL_REJECT);
	pd_pe_tx_done(&policy, PD_TX_OK, 6);
	receive(PD_CTRL_VCONN_SWAP, 4, 0, 0, 7);
	expect_control(PD_CTRL_REJECT);
	assert(!host && !phy_dfp && policy.contract_ma == 1500);
}

int
main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*run)(void);
	} tests[] = {
		{ "header_wire", header_wire },
		{ "fixed_5v", fixed_5v },
		{ "bad_caps", bad_caps },
		{ "partner_swap", partner_swap },
		{ "own_swap", own_swap },
		{ "swap_retry_limit", swap_retry_limit },
		{ "unconfirmed_swap", unconfirmed_swap },
		{ "role_failure", role_failure },
		{ "reset_detach", reset_detach },
		{ "power_swap_rejected", power_swap_rejected },
	};

	for (unsigned i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		if (argc == 1) {
			puts(tests[i].name);
		} else if (strcmp(argv[1], tests[i].name) == 0) {
			tests[i].run();
			return 0;
		}
	}
	return argc != 1;
}
