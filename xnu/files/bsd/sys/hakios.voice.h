#ifndef _SYS_HAKIOS_VOICE_H_
#define _SYS_HAKIOS_VOICE_H_

#include <stdint.h>

#define HAKIOS_VOICE_NUMBER_MAX 32
enum {
	HAKIOS_VOICE_DIAL = 1,
	HAKIOS_VOICE_ANSWER,
	HAKIOS_VOICE_END,
};
enum {
	HAKIOS_VOICE_IDLE = 0,
	HAKIOS_VOICE_DIALING,
	HAKIOS_VOICE_RINGING,
	HAKIOS_VOICE_CONNECTED,
};

struct hakios_voice_request {
	uint8_t operation, id, length;
	char number[HAKIOS_VOICE_NUMBER_MAX];
};

struct hakios_voice_status {
	uint8_t ready, id, state, incoming;
};

#endif
