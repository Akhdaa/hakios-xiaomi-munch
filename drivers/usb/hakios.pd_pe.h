/* SPDX-License-Identifier: APSL-2.0 */
/*
 * Based on xiongnemo/hakios-alioth 4572ed8.
 *
 * hakios.pd_pe.h (2026-12-04): a USB Power Delivery policy engine for one role only -- this phone as the SINK of a
 * USB-C hub with a charger on it (the hub the source, Rp on CC), that then swaps the DATA role to become the USB HOST
 * (DFP) while it is charged: what a phone needs to use the devices on such a hub. Boot-arg usb_pd=1 (hakios.pd.c,
 * the PM8150B PD PHY over SPMI); off by default.
 *
 * Plain C with no kernel headers, so the same file builds into the kernel and into a test program on the computer
 * (devices/munch/hosttests/pd_pe_test.c): everything it does goes out through `struct pd_pe_ops`, time comes in as milliseconds.
 *
 * What it speaks: USB PD revision 2.0 only (a 3.0 source answered by a 2.0 sink talks 2.0 from then on, by the
 * specification) -- so no extended messages and no SinkTxOk. GoodCRC is the PHY's own (sent and checked by the
 * hardware): it never comes through here. The power contract is always the first PDO (validated as fixed 5 V), at the
 * source's current up to 3 A.
 */
#ifndef HAKIOS_PD_PE_H
#define HAKIOS_PD_PE_H

#include <stdint.h>

/* the message header (USB PD 2.0, 6.2.1.1) */
#define PD_HDR_TYPE(h)          ((h) & 0x1f)
#define PD_HDR_DATA_ROLE(h)     (((h) >> 5) & 1)        /* 1: DFP */
#define PD_HDR_REV(h)           (((h) >> 6) & 3)        /* 0: 1.0, 1: 2.0, 2: 3.0 */
#define PD_HDR_POWER_ROLE(h)    (((h) >> 8) & 1)        /* 1: source */
#define PD_HDR_ID(h)            (((h) >> 9) & 7)
#define PD_HDR_COUNT(h)         (((h) >> 12) & 7)       /* data objects; 0: a control message */
#define PD_HDR_EXTENDED(h)      (((h) >> 15) & 1)
#define PD_REV20                1

/* control messages */
enum {
	PD_CTRL_GOODCRC = 1, PD_CTRL_GOTOMIN = 2, PD_CTRL_ACCEPT = 3, PD_CTRL_REJECT = 4, PD_CTRL_PING = 5, PD_CTRL_PS_RDY = 6,
	PD_CTRL_GET_SOURCE_CAP = 7, PD_CTRL_GET_SINK_CAP = 8, PD_CTRL_DR_SWAP = 9, PD_CTRL_PR_SWAP = 10,
	PD_CTRL_VCONN_SWAP = 11, PD_CTRL_WAIT = 12, PD_CTRL_SOFT_RESET = 13,
};
/* data messages */
enum {
	PD_DATA_SOURCE_CAP = 1, PD_DATA_REQUEST = 2, PD_DATA_BIST = 3, PD_DATA_SINK_CAP = 4, PD_DATA_VENDOR = 15,
};

/* a fixed supply PDO (6.4.1.2.2/3) and a fixed request (6.4.2) */
#define PD_PDO_TYPE(p)          ((p) >> 30)             /* 0: fixed supply */
#define PD_PDO_DUAL_ROLE_DATA   (1u << 25)
#define PD_PDO_USB_COMM         (1u << 26)
#define PD_PDO_MV(p)            ((((p) >> 10) & 0x3ff) * 50)
#define PD_PDO_MA(p)            (((p) & 0x3ff) * 10)
#define PD_RDO_POSITION(n)      ((uint32_t)(n) << 28)
#define PD_RDO_USB_COMM         (1u << 25)
#define PD_RDO_NO_SUSPEND       (1u << 24)

/* timers (milliseconds; USB PD 2.0 table 6-30, the middle of each range) */
#define PD_T_SINK_WAIT_CAP      500
#define PD_T_SENDER_RESPONSE    27
#define PD_T_PS_TRANSITION      500
#define PD_T_TX_DONE            20      /* maximum wait for explicit TX completion */
#define PD_T_OWN_DR_SWAP        200     /* in READY this long without the hub's DR_Swap: ours */
#define PD_T_DR_SWAP_RETRY      1000
#define PD_DR_SWAP_TRIES        3

struct pd_msg {
	uint16_t header;
	uint32_t obj[7];
};

enum pd_tx_result { PD_TX_OK = 0, PD_TX_FAILED = 1, PD_TX_DISCARDED = 2 };

struct pd_pe_ops {
	int  (*tx)(void *ctx, const struct pd_msg *m);         /* 0: handed to the PHY (its result: pd_pe_tx_done);
	                                                        * 2: not, a received message waits; else: not sent */
	int  (*set_roles)(void *ctx, int data_dfp, int power_source);   /* 1 if the PHY's role bits took effect */
	void (*data_role)(void *ctx, int dfp);                 /* the data role changed: 1 = the host now */
	void (*say)(void *ctx, const char *line);              /* one line, no newline */
};

enum pd_pe_state {
	PE_DETACHED, PE_WAIT_CAPS, PE_WAIT_ACCEPT, PE_WAIT_PS_RDY, PE_READY, PE_WAIT_SOFT_RESET_ACCEPT,
	PE_WAIT_DR_SWAP_ANSWER, PE_STOPPED,
};

struct pd_pe {
	const struct pd_pe_ops *ops;
	void *ctx;
	enum pd_pe_state state;
	uint64_t now;
	uint64_t timer_at;              /* 0: none */
	int timer_what;                 /* which state's timer */
	int data_dfp;                   /* our data role: 0 UFP (a device), 1 DFP (the host) */
	unsigned tx_id;                 /* MessageIDCounter (6.6.1) */
	int rx_id;                      /* the last MessageID received (-1: none yet) */
	int tx_busy;                    /* a message handed to the PHY, its result not in yet */
	uint8_t tx_type;                /* (its type, and whether it is a data message) */
	uint8_t tx_data;
	uint64_t tx_since;
	struct pd_msg queued;           /* one more to send once the PHY is free */
	int queued_valid;
	int peer_drd;                   /* the source's first PDO says dual-role data */
	uint32_t request_ma;
	uint32_t contract_ma;
	int own_swap_tries;
	uint64_t next_swap_at;          /* when our own DR_Swap may go (0: not planned) */
	int accept_for;                 /* what the Accept being sent answers: 1 DR_Swap, 2 Soft_Reset */
	int caps_timeout_said;
	unsigned caps_seen, requests, hard_resets_seen;
};

void pd_pe_init(struct pd_pe *pe, const struct pd_pe_ops *ops, void *ctx);
void pd_pe_attach(struct pd_pe *pe, uint64_t now_ms);          /* attached as the sink: wait for the source's caps */
void pd_pe_detach(struct pd_pe *pe);                            /* the cable is out: all forgotten, a device again */
void pd_pe_rx(struct pd_pe *pe, const struct pd_msg *m, uint64_t now_ms);
void pd_pe_tx_done(struct pd_pe *pe, enum pd_tx_result result, uint64_t now_ms);
void pd_pe_hard_reset_rx(struct pd_pe *pe, uint64_t now_ms);   /* the source signalled a hard reset */
void pd_pe_tick(struct pd_pe *pe, uint64_t now_ms);
const char *pd_msg_name(uint16_t header);
int pd_msg_decode(struct pd_msg *msg, const uint8_t *bytes, unsigned size);

/* a header as this sink sends it */
uint16_t pd_header(const struct pd_pe *pe, unsigned type, unsigned count);

#endif
