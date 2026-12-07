/* WMS delivery disposition and subscription binding follow
 * JopangJovan/hackios-xnu-kernel-umi (APSL 2.0). */
#ifndef _SYS_HAKIOS_SMS_H_
#define _SYS_HAKIOS_SMS_H_

#include <stdint.h>

#define HAKIOS_SMS_MAX_PDU 200

/* A complete 3GPP PDU, including its SMSC length byte. */
struct hakios_sms_pdu {
	uint16_t length;
	uint8_t bytes[HAKIOS_SMS_MAX_PDU];
};

/* Claim the current delivery, then commit its disposition after the
 * Messages receiver accepts or rejects it. The cookie is local to XNU. */
struct hakios_sms_delivery {
	uint32_t cookie;
	struct hakios_sms_pdu pdu;
	uint8_t subscription; /* Reuses trailing padding in the original wire layout. */
};

struct hakios_sms_submit_on {
	uint16_t subscription;
	struct hakios_sms_pdu pdu;
};

enum { HAKIOS_SMS_DELIVERED = 1, HAKIOS_SMS_REJECTED };
struct hakios_sms_disposition {
	uint32_t cookie, result;
};

#endif
