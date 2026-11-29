#ifndef _SYS_HAKIOS_SMS_H_
#define _SYS_HAKIOS_SMS_H_

#include <stdint.h>

#define HAKIOS_SMS_MAX_PDU 200

/* A complete 3GPP PDU, including its SMSC length byte. */
struct hakios_sms_pdu {
	uint16_t length;
	uint8_t bytes[HAKIOS_SMS_MAX_PDU];
};

#endif
