/* SPDX-License-Identifier: APSL-2.0 */
/*
 * Based on xiongnemo/hakios-alioth 4572ed8.
 *
 * hakios.pd_pe.c (2026-12-04): the sink-and-host USB PD policy engine (hakios.pd_pe.h says what and why). Built into
 * the kernel (hakios.pd.c drives it, boot-arg usb_pd=1) and, as it is, into devices/munch/hosttests/pd_pe_test.c on the computer.
 *
 * The flow (USB PD 2.0, 8.3.3.3, the sink's policy engine, cut to what a phone on a charging hub needs):
 *   attached as the sink -> wait for Source_Capabilities (tTypeCSinkWaitCap; a source repeats them, so a late one is
 *   still taken -- no hard reset of ours, ever: the hub resets itself if it must) -> Request the first PDO (5 V, its
 *   current up to 3 A, "USB communications capable", "no USB suspend") -> Accept (tSenderResponse, else Soft_Reset) ->
 *   PS_RDY (tPSTransition) -> READY, an explicit contract.
 *   In READY: the hub's DR_Swap is accepted (the swap is made once our Accept's GoodCRC is in: 6.3.9); a hub that says
 *   "dual-role data" but does not ask in PD_T_OWN_DR_SWAP gets ours (up to PD_DR_SWAP_TRIES, a Reject or Wait waits
 *   PD_T_DR_SWAP_RETRY). Get_Sink_Cap is answered; PR_Swap, VCONN_Swap, Get_Source_Cap and any other control message
 *   are rejected (PD 2.0 has no Not_Supported); Vendor_Defined, BIST and the rest are ignored (a 2.0 sink without
 *   VDMs ignores them, 6.4.4.1).
 *   MessageIDs: ours counted up on each GoodCRC (the PHY's "sent"), the peer's repeated one dropped (6.6.1); both
 *   start again at a Soft_Reset and a hard reset.
 */
#ifdef KERNEL
#include <sys/systm.h>
#include <stdarg.h>
#else
#include <stdarg.h>
#include <stdio.h>
#endif
#include "hakios.pd_pe.h"

#define CONTRACT_MAX_MA 3000

static void
say(struct pd_pe *pe, const char *format, ...)
{
	char line[200];
	va_list arguments;

	va_start(arguments, format);
	vsnprintf(line, sizeof(line), format, arguments);
	va_end(arguments);
	if (pe->ops->say != NULL) {
		pe->ops->say(pe->ctx, line);
	}
}

const char *
pd_msg_name(uint16_t header)
{
	static const char *const control[16] = {
		"control 0", "GoodCRC", "GotoMin", "Accept", "Reject", "Ping", "PS_RDY", "Get_Source_Cap", "Get_Sink_Cap",
		"DR_Swap", "PR_Swap", "VCONN_Swap", "Wait", "Soft_Reset", "control 14", "control 15",
	};
	static const char *const data[16] = {
		"data 0", "Source_Capabilities", "Request", "BIST", "Sink_Capabilities", "Battery_Status", "Alert",
		"Get_Country_Info", "data 8", "data 9", "data 10", "data 11", "data 12", "data 13", "data 14", "Vendor_Defined",
	};
	unsigned type = PD_HDR_TYPE(header);

	if (PD_HDR_EXTENDED(header)) {
		return "an extended message";
	}
	if (PD_HDR_COUNT(header) == 0) {
		return type < 16 ? control[type] : "control (3.0)";
	}
	return type < 16 ? data[type] : "data (3.0)";
}

uint16_t
pd_header(const struct pd_pe *pe, unsigned type, unsigned count)
{
	return (uint16_t)((type & 0x1f) | (unsigned)pe->data_dfp << 5 | PD_REV20 << 6 | 0u << 8 /* a sink */ |
	       (pe->tx_id & 7) << 9 | (count & 7) << 12);
}

int
pd_msg_decode(struct pd_msg *msg, const uint8_t *bytes, unsigned size)
{
	if (size < 2) {
		return 0;
	}
	uint16_t header = (uint16_t)(bytes[0] | bytes[1] << 8);
	unsigned count = PD_HDR_COUNT(header);

	if (size != 2 + 4 * count) {
		return 0;
	}
	*msg = (struct pd_msg){ .header = header };
	for (unsigned i = 0; i < count; i++) {
		unsigned at = 2 + 4 * i;

		msg->obj[i] = (uint32_t)bytes[at] | (uint32_t)bytes[at + 1] << 8 |
		    (uint32_t)bytes[at + 2] << 16 | (uint32_t)bytes[at + 3] << 24;
	}
	return 1;
}

static void
say_msg(struct pd_pe *pe, const char *way, const struct pd_msg *m)
{
	say(pe, "%s %s id %u (rev %u.0, %s, %s, %u objects)", way, pd_msg_name(m->header), PD_HDR_ID(m->header),
	    PD_HDR_REV(m->header) + 1, PD_HDR_POWER_ROLE(m->header) ? "source" : "sink",
	    PD_HDR_DATA_ROLE(m->header) ? "DFP" : "UFP", PD_HDR_COUNT(m->header));
}

static void
timer_set(struct pd_pe *pe, unsigned ms)
{
	pe->timer_at = pe->now + ms;
	pe->timer_what = (int)pe->state;
}

static void
timer_off(struct pd_pe *pe)
{
	pe->timer_at = 0;
}

static void
go(struct pd_pe *pe, enum pd_pe_state state)
{
	pe->state = state;
	timer_off(pe);
}

static void on_tx_done(struct pd_pe *pe, enum pd_tx_result result);

static void
hand_to_phy(struct pd_pe *pe, const struct pd_msg *m)
{
	pe->tx_busy = 1;
	pe->tx_type = (uint8_t)PD_HDR_TYPE(m->header);
	pe->tx_data = PD_HDR_COUNT(m->header) != 0;
	pe->tx_since = pe->now;
	say_msg(pe, "tx", m);
	int taken = pe->ops->tx(pe->ctx, m);

	if (taken != 0) {
		/* (2: a received message was waiting in the PHY -- ours discarded, as the PHY itself would) */
		say(pe, "the PHY did not take it: %s", taken == 2 ? "a message came in first" : "as not sent");
		on_tx_done(pe, taken == 2 ? PD_TX_DISCARDED : PD_TX_FAILED);
	}
}

static void
send(struct pd_pe *pe, unsigned type, unsigned count, const uint32_t *objects)
{
	struct pd_msg m;

	m.header = pd_header(pe, type, count);
	for (unsigned i = 0; i < 7; i++) {
		m.obj[i] = i < count ? objects[i] : 0;
	}
	if (pe->tx_busy) {
		if (pe->queued_valid) {
			say(pe, "%s not sent: two already waiting for the PHY", pd_msg_name(m.header));
			return;
		}
		pe->queued = m;         /* (its MessageID is set again when it goes: ours counts on each GoodCRC) */
		pe->queued_valid = 1;
		return;
	}
	hand_to_phy(pe, &m);
}

static void
send_control(struct pd_pe *pe, unsigned type)
{
	send(pe, type, 0, NULL);
}

static void
set_data_role(struct pd_pe *pe, int dfp)
{
	if (!pe->ops->set_roles(pe->ctx, dfp, 0)) {
		say(pe, "could not set the PHY data role: PD stopped for this attachment");
		go(pe, PE_STOPPED);
		dfp = 0;
	}
	pe->data_dfp = dfp;
	pe->ops->data_role(pe->ctx, dfp);
}

static void
swap_data_role(struct pd_pe *pe, const char *why)
{
	set_data_role(pe, !pe->data_dfp);
	if (pe->state != PE_STOPPED) {
		say(pe, "data role swapped (%s): this phone is the %s now", why, pe->data_dfp ? "USB HOST (DFP)" : "USB device (UFP)");
	}
}

static void
forget(struct pd_pe *pe)
{
	pe->tx_busy = 0;
	pe->queued_valid = 0;
	pe->tx_id = 0;
	pe->rx_id = -1;
	pe->accept_for = 0;
	pe->next_swap_at = 0;
	pe->own_swap_tries = 0;
	pe->caps_timeout_said = 0;
	pe->request_ma = 0;
	pe->contract_ma = 0;
	pe->peer_drd = 0;
}

static void
wait_caps(struct pd_pe *pe, unsigned ms)
{
	go(pe, PE_WAIT_CAPS);
	timer_set(pe, ms);
}

/* the first PDO requested: 5 V at the source's current, 3 A at most */
static void
request(struct pd_pe *pe, const struct pd_msg *caps)
{
	uint32_t pdo = caps->obj[0], ma, rdo;

	pe->caps_seen++;
	ma = PD_PDO_MA(pdo);
	if (PD_PDO_TYPE(pdo) != 0 || PD_PDO_MV(pdo) != 5000 || ma < 500) {
		say(pe, "first PDO must offer fixed 5 V at 500 mA or more: no Request sent");
		return;
	}
	pe->peer_drd = (pdo & PD_PDO_DUAL_ROLE_DATA) != 0;
	if (ma > CONTRACT_MAX_MA) {
		ma = CONTRACT_MAX_MA;
	}
	pe->request_ma = ma;
	pe->contract_ma = 0;
	rdo = PD_RDO_POSITION(1) | PD_RDO_USB_COMM | PD_RDO_NO_SUSPEND | (ma / 10) << 10 | (ma / 10);
	say(pe, "the source offers %u PDO(s), the first %u mV %u mA%s%s: asking for 5 V %u mA", PD_HDR_COUNT(caps->header),
	    PD_PDO_MV(pdo), PD_PDO_MA(pdo), pe->peer_drd ? ", dual-role data" : ", single-role data advertised",
	    (pdo & PD_PDO_USB_COMM) ? ", USB communications" : "", ma);
	pe->requests++;
	go(pe, PE_WAIT_ACCEPT);         /* (the timer starts on the Request's GoodCRC) */
	send(pe, PD_DATA_REQUEST, 1, &rdo);
}

static void
soft_reset(struct pd_pe *pe, const char *why)
{
	say(pe, "%s: Soft_Reset", why);
	pe->tx_busy = 0;                /* (whatever was in flight is over) */
	pe->queued_valid = 0;
	pe->tx_id = 0;
	pe->rx_id = -1;
	go(pe, PE_WAIT_SOFT_RESET_ACCEPT);
	send_control(pe, PD_CTRL_SOFT_RESET);
}

void
pd_pe_init(struct pd_pe *pe, const struct pd_pe_ops *ops, void *ctx)
{
	*pe = (struct pd_pe){ .ops = ops, .ctx = ctx, .state = PE_DETACHED, .rx_id = -1 };
}

void
pd_pe_attach(struct pd_pe *pe, uint64_t now_ms)
{
	pe->now = now_ms;
	forget(pe);
	wait_caps(pe, PD_T_SINK_WAIT_CAP);
	set_data_role(pe, 0);
	if (pe->state != PE_STOPPED) {
		say(pe, "attached as the sink: waiting for the source's capabilities (PD 2.0)");
	}
}

void
pd_pe_detach(struct pd_pe *pe)
{
	int was_host = pe->data_dfp;

	forget(pe);
	go(pe, PE_DETACHED);
	pe->data_dfp = 0;
	if (was_host) {
		say(pe, "detached: a USB device again");
		pe->ops->data_role(pe->ctx, 0);
	}
}

void
pd_pe_hard_reset_rx(struct pd_pe *pe, uint64_t now_ms)
{
	pe->now = now_ms;
	pe->hard_resets_seen++;
	say(pe, "the source signalled a HARD RESET (%u so far): all over again", pe->hard_resets_seen);
	forget(pe);
	/* VBUS cycles before Source_Capabilities. */
	wait_caps(pe, 2000);
	set_data_role(pe, 0);
}

static void
on_tx_done(struct pd_pe *pe, enum pd_tx_result result)
{
	unsigned type = pe->tx_type;
	int data = pe->tx_data;

	if (!pe->tx_busy) {
		return;
	}
	pe->tx_busy = 0;
	if (result == PD_TX_OK) {
		pe->tx_id = (pe->tx_id + 1) & 7;
	} else {
		say(pe, "%s %s: %s", data ? "data" : "control", data ? (type == PD_DATA_REQUEST ? "Request" : "message") :
		    pd_msg_name((uint16_t)type), result == PD_TX_DISCARDED ? "discarded (a message came in first)" :
		    "NOT sent (no GoodCRC)");
	}
	if (data && type == PD_DATA_REQUEST && pe->state == PE_WAIT_ACCEPT) {
		if (result == PD_TX_OK) {
			timer_set(pe, PD_T_SENDER_RESPONSE);
		} else if (result == PD_TX_FAILED) {
			soft_reset(pe, "the Request did not go");
			return;
		} else {
			wait_caps(pe, PD_T_SINK_WAIT_CAP);      /* (what came in is handled; caps again are asked for again) */
		}
	} else if (!data && type == PD_CTRL_SOFT_RESET && pe->state == PE_WAIT_SOFT_RESET_ACCEPT) {
		if (result == PD_TX_OK) {
			timer_set(pe, PD_T_SENDER_RESPONSE);
		} else {
			say(pe, "the Soft_Reset did not go either: no more PD from this phone until the cable is out");
			go(pe, PE_STOPPED);
			return;
		}
	} else if (!data && type == PD_CTRL_ACCEPT) {
		int what = pe->accept_for;

		pe->accept_for = 0;
		if (what == 1 && result == PD_TX_OK) {
			swap_data_role(pe, "the hub asked");
		} else if (what == 2 && result == PD_TX_OK) {
			wait_caps(pe, PD_T_SINK_WAIT_CAP);
		}
	} else if (!data && type == PD_CTRL_DR_SWAP && pe->state == PE_WAIT_DR_SWAP_ANSWER) {
		if (result == PD_TX_OK) {
			timer_set(pe, PD_T_SENDER_RESPONSE);
		} else {
			go(pe, PE_READY);
			pe->next_swap_at = pe->now + PD_T_DR_SWAP_RETRY;
		}
	}
	if (pe->state != PE_STOPPED && pe->queued_valid && !pe->tx_busy) {
		struct pd_msg m = pe->queued;

		pe->queued_valid = 0;
		/* (its header made again: our MessageID and data role are as they are now) */
		m.header = pd_header(pe, PD_HDR_TYPE(m.header), PD_HDR_COUNT(m.header));
		hand_to_phy(pe, &m);
	}
}

void
pd_pe_tx_done(struct pd_pe *pe, enum pd_tx_result result, uint64_t now_ms)
{
	pe->now = now_ms;
	on_tx_done(pe, result);
}

static void
rx_control(struct pd_pe *pe, unsigned type)
{
	switch (type) {
	case PD_CTRL_GOODCRC:
	case PD_CTRL_PING:
	case PD_CTRL_GOTOMIN:
		return;
	case PD_CTRL_ACCEPT:
		if (pe->state == PE_WAIT_ACCEPT) {
			go(pe, PE_WAIT_PS_RDY);
			timer_set(pe, PD_T_PS_TRANSITION);
		} else if (pe->state == PE_WAIT_SOFT_RESET_ACCEPT) {
			wait_caps(pe, PD_T_SINK_WAIT_CAP);
		} else if (pe->state == PE_WAIT_DR_SWAP_ANSWER) {
			go(pe, PE_READY);
			pe->next_swap_at = 0;
			swap_data_role(pe, "our DR_Swap accepted");
		}
		return;
	case PD_CTRL_REJECT:
	case PD_CTRL_WAIT:
		if (pe->state == PE_WAIT_ACCEPT) {
			say(pe, "the source %s our Request: waiting for its capabilities again",
			    type == PD_CTRL_REJECT ? "rejected" : "said Wait to");
			wait_caps(pe, PD_T_SINK_WAIT_CAP);
		} else if (pe->state == PE_WAIT_DR_SWAP_ANSWER) {
			go(pe, PE_READY);
			if (pe->own_swap_tries < PD_DR_SWAP_TRIES) {
				pe->next_swap_at = pe->now + PD_T_DR_SWAP_RETRY;
				say(pe, "the hub %s our DR_Swap: again in %u ms", type == PD_CTRL_REJECT ? "rejected" : "said Wait to",
				    PD_T_DR_SWAP_RETRY);
			} else {
				pe->next_swap_at = 0;
				say(pe, "the hub %s our DR_Swap %u times: this phone stays a USB device on it",
				    type == PD_CTRL_REJECT ? "rejected" : "said Wait to", pe->own_swap_tries);
			}
		}
		return;
	case PD_CTRL_PS_RDY:
		if (pe->state == PE_WAIT_PS_RDY) {
			go(pe, PE_READY);
			pe->contract_ma = pe->request_ma;
			pe->next_swap_at = !pe->data_dfp && pe->peer_drd && pe->own_swap_tries < PD_DR_SWAP_TRIES ?
			    pe->now + PD_T_OWN_DR_SWAP : 0;
			say(pe, "explicit contract: 5 V %u mA from the hub (charging)", pe->contract_ma);
		}
		return;
	case PD_CTRL_GET_SINK_CAP: {
		/* fixed 5 V 3 A, USB communications capable, dual-role data (not dual-role power: no PR_Swap here) */
		uint32_t pdo = PD_PDO_USB_COMM | PD_PDO_DUAL_ROLE_DATA | (5000 / 50) << 10 | (CONTRACT_MAX_MA / 10);

		send(pe, PD_DATA_SINK_CAP, 1, &pdo);
		return;
	}
	case PD_CTRL_DR_SWAP:
		if ((pe->state == PE_READY || pe->state == PE_WAIT_DR_SWAP_ANSWER) && pe->accept_for == 0) {
			if (pe->state == PE_WAIT_DR_SWAP_ANSWER) {
				go(pe, PE_READY);       /* (both asked at once: the hub's is the one answered) */
			}
			pe->next_swap_at = 0;
			pe->accept_for = 1;
			send_control(pe, PD_CTRL_ACCEPT);
		} else {
			send_control(pe, PD_CTRL_REJECT);       /* (no contract yet) */
		}
		return;
	case PD_CTRL_SOFT_RESET:
		say(pe, "the source asked for a Soft_Reset: accepted");
		pe->tx_busy = 0;
		pe->queued_valid = 0;
		pe->tx_id = 0;
		pe->rx_id = -1;
		go(pe, PE_WAIT_CAPS);
		pe->accept_for = 2;
		send_control(pe, PD_CTRL_ACCEPT);
		return;
	default:        /* PR_Swap, VCONN_Swap, Get_Source_Cap and the rest */
		if (pe->state == PE_READY) {
			send_control(pe, PD_CTRL_REJECT);
		}
		return;
	}
}

void
pd_pe_rx(struct pd_pe *pe, const struct pd_msg *m, uint64_t now_ms)
{
	unsigned type = PD_HDR_TYPE(m->header), count = PD_HDR_COUNT(m->header);

	pe->now = now_ms;
	say_msg(pe, "rx", m);
	if (pe->state == PE_DETACHED || pe->state == PE_STOPPED) {
		return;
	}
	if (PD_HDR_EXTENDED(m->header) || !PD_HDR_POWER_ROLE(m->header)) {
		return;                         /* (none in PD 2.0) */
	}
	if (count == 0 && type == PD_CTRL_SOFT_RESET) {
		pe->rx_id = (int)PD_HDR_ID(m->header);
		rx_control(pe, type);
		return;
	}
	if ((int)PD_HDR_ID(m->header) == pe->rx_id) {
		say(pe, "the same MessageID %u again: a repeat, dropped", PD_HDR_ID(m->header));
		return;
	}
	pe->rx_id = (int)PD_HDR_ID(m->header);
	if (count == 0) {
		rx_control(pe, type);
		return;
	}
	if (type == PD_DATA_SOURCE_CAP) {
		request(pe, m);
	}
	/* (Request, Sink_Capabilities, BIST, Vendor_Defined and the rest: ignored, see the top) */
}

void
pd_pe_tick(struct pd_pe *pe, uint64_t now_ms)
{
	pe->now = now_ms;
	if (pe->state == PE_DETACHED || pe->state == PE_STOPPED) {
		return;
	}
	if (pe->tx_busy && pe->now - pe->tx_since >= PD_T_TX_DONE) {
		say(pe, "no TX completion from the PHY within %u ms", PD_T_TX_DONE);
		on_tx_done(pe, PD_TX_FAILED);
	}
	if (pe->timer_at != 0 && pe->now >= pe->timer_at && pe->timer_what == (int)pe->state) {
		pe->timer_at = 0;
		switch (pe->state) {
		case PE_WAIT_CAPS:
			if (!pe->caps_timeout_said) {
				pe->caps_timeout_said = 1;
				say(pe, "no Source_Capabilities in time: 5 V without a contract for now (a later one is still taken)");
			}
			break;
		case PE_WAIT_ACCEPT:
			soft_reset(pe, "no answer to our Request");
			break;
		case PE_WAIT_PS_RDY:
			say(pe, "no PS_RDY in time: waiting for the source's capabilities again");
			wait_caps(pe, PD_T_SINK_WAIT_CAP);
			break;
		case PE_WAIT_SOFT_RESET_ACCEPT:
			say(pe, "no answer to our Soft_Reset: no more PD from this phone until the cable is out");
			go(pe, PE_STOPPED);
			break;
		case PE_WAIT_DR_SWAP_ANSWER:
			go(pe, PE_READY);
			pe->next_swap_at = pe->own_swap_tries < PD_DR_SWAP_TRIES ? pe->now + PD_T_DR_SWAP_RETRY : 0;
			say(pe, "no answer to our DR_Swap%s", pe->next_swap_at ? ": again later" : ": given up");
			break;
		default:
			break;
		}
	}
	if (pe->state == PE_READY && !pe->data_dfp && pe->next_swap_at != 0 && pe->now >= pe->next_swap_at && !pe->tx_busy) {
		pe->own_swap_tries++;
		pe->next_swap_at = 0;
		say(pe, "the hub has not asked for the host role: our DR_Swap (%u of %u)", pe->own_swap_tries, PD_DR_SWAP_TRIES);
		go(pe, PE_WAIT_DR_SWAP_ANSWER);
		send_control(pe, PD_CTRL_DR_SWAP);
	}
}
