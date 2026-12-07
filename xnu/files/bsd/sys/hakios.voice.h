/* CS and IMS call control follows JopangJovan/hackios-xnu-kernel-umi and dekefake/hackios-op8pro. */
#ifndef _SYS_HAKIOS_VOICE_H_
#define _SYS_HAKIOS_VOICE_H_

#include <stdint.h>

#define HAKIOS_VOICE_NUMBER_MAX 32
enum {
	HAKIOS_VOICE_DIAL = 1,
	HAKIOS_VOICE_ANSWER,
	HAKIOS_VOICE_END,
	HAKIOS_VOICE_MUTE,
};
enum {
	HAKIOS_VOICE_IDLE = 0,
	HAKIOS_VOICE_DIALING,
	HAKIOS_VOICE_RINGING,
	HAKIOS_VOICE_CONNECTED,
	HAKIOS_VOICE_ENDING,
};

struct hakios_voice_request {
	uint8_t operation, id, length;
	char number[HAKIOS_VOICE_NUMBER_MAX];
};

struct hakios_voice_status {
	uint8_t ready, id, state, incoming;
	uint8_t type, mode, ims_registration, ims_voice;
};

#endif
