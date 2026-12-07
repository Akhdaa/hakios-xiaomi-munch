/*
 * SPDX-License-Identifier: APSL-2.0
 * Adapted from JopangJovan/hackios-xnu-kernel-umi, umi_sdx55_voice_cal.inc.
 * Tables and column descriptors are optional private Munch input files.
 */
#define VOICE_CAL_PAGE 4096u
#define VOICE_CAL_COLUMNS 88u

static const struct {
	const char *file, *columns;
	uint8_t service;
	uint32_t register_op, deregister_op;
} voice_cal_tables[] = {
	{ "munch-voice-cvs-static.bin", "munch-voice-columns-7.bin", VOICE_CVS, 0x1307d, 0x1307e },
	{ "munch-voice-cvp-device.bin", NULL, VOICE_CVP, 0x11371, 0x11372 },
	{ "munch-voice-cvp-static.bin", "munch-voice-columns-8.bin", VOICE_CVP, 0x13079, 0x1307a },
	{ "munch-voice-cvp-dynamic.bin", "munch-voice-columns-9.bin", VOICE_CVP, 0x1307b, 0x1307c },
};

static uint32_t voice_cal_handle, voice_cal_registered, voice_cal_reply, voice_cal_token;
static bool voice_cal_poisoned;

static bool
voice_cal_event(uint8_t service, __unused uint16_t port, uint32_t opcode, uint32_t token,
    const uint32_t *words, uint32_t length)
{
	if (service != VOICE_MVM || token == 0 || token != os_atomic_load(&voice_cal_token, acquire)) return false;
	if (opcode == 0x11336 && length >= 4) {
		os_atomic_store(&voice_cal_reply, words[0] ? words[0] : UINT32_MAX, release);
	} else if (opcode == 0x110e8 && length >= 8 && words[1]) {
		os_atomic_store(&voice_cal_reply, UINT32_MAX, release);
	}
	return true;
}

static void
voice_cal_stop(uint16_t mvm, uint16_t cvs, uint16_t cvp)
{
	for (unsigned i = sizeof(voice_cal_tables) / sizeof(voice_cal_tables[0]); i-- > 0;) {
		if (!(voice_cal_registered & (1u << i))) continue;
		uint8_t service = voice_cal_tables[i].service;
		(void)voice_apr(service, service == VOICE_CVS ? cvs : cvp, voice_cal_tables[i].deregister_op, NULL, 0, NULL);
	}
	voice_cal_registered = 0;
	if (voice_cal_handle != 0) {
		voice_cal_poisoned = !voice_apr(VOICE_MVM, mvm, 0x11337, &voice_cal_handle, sizeof(voice_cal_handle), NULL);
		voice_cal_handle = 0;
	}
}

static bool
voice_cal_start(uint16_t mvm, uint16_t cvs, uint16_t cvp)
{
	uintptr_t memory;
	uint64_t address;
	if (voice_cal_poisoned || !hakios_audio_voice_work_memory(&memory, &address)) return false;
	memory += HAKIOS_VOICE_PCM_BYTES;
	address += HAKIOS_VOICE_PCM_BYTES;
	struct {
		uint32_t handle, low, high, bytes;
		uint8_t columns[VOICE_CAL_COLUMNS];
	} payload[sizeof(voice_cal_tables) / sizeof(voice_cal_tables[0])] = {0};
	unsigned column_sizes[sizeof(payload) / sizeof(payload[0])] = {0};
	uint32_t offset = VOICE_CAL_PAGE;

	for (unsigned i = 0; i < sizeof(payload) / sizeof(payload[0]); i++) {
		uint64_t bytes = 0;
		const uint8_t *table = hakios_image_file("fw", voice_cal_tables[i].file, &bytes, NULL);

		if (i == 0 && table == NULL) {
			x55_say("munch-x55: voice calibration absent, using DSP defaults\n");
			return true;
		}
		if (table == NULL || bytes == 0 || bytes > HAKIOS_VOICE_CAL_BYTES - offset) return false;
		uint64_t table_address = address + offset;
		payload[i].low = (uint32_t)table_address;
		payload[i].high = (uint32_t)(table_address >> 32);
		payload[i].bytes = (uint32_t)bytes;
		memcpy((void *)(memory + offset), table, bytes);
		offset += ((uint32_t)bytes + 127u) & ~127u;
		if (voice_cal_tables[i].columns != NULL) {
			const uint8_t *columns = hakios_image_file("fw", voice_cal_tables[i].columns, &bytes, NULL);

			if (columns == NULL || bytes == 0 || bytes > VOICE_CAL_COLUMNS) return false;
			memcpy(payload[i].columns, columns, bytes);
			column_sizes[i] = (unsigned)bytes;
		}
	}
	uint64_t block = address + VOICE_CAL_PAGE;
	const uint32_t table[] = { 0, 0, 0, (uint32_t)block, (uint32_t)(block >> 32), offset - VOICE_CAL_PAGE };
	memcpy((void *)memory, table, sizeof(table));
	for (uintptr_t line = memory; line < memory + offset; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line) : "memory");
	}
	__asm__ volatile ("dsb osh" ::: "memory");
	const struct {
		uint64_t address;
		uint32_t bytes;
		uint8_t cached;
		uint16_t line;
		uint32_t access, align;
		uint8_t min_bits, max_bits;
	} __attribute__((packed)) map = { address, sizeof(table), 1, 128, 3, VOICE_CAL_PAGE, 8, 64 };
	uint32_t token = 0x30000000u | (++voice_pcm_serial & 0x0fffffffu);
	os_atomic_store(&voice_cal_reply, 0, relaxed);
	os_atomic_store(&voice_cal_token, token, release);
	hakios_adsp_apr_events_voice(voice_cal_event);
	bool sent = hakios_adsp_apr_ports(VOICE_MVM, voice_source, mvm, token, 0x11334, &map, sizeof(map), 0, NULL);
	uint32_t handle = 0;
	for (unsigned wait = 0; sent && handle == 0 && wait < 200; wait++) {
		delay_for_interval(2, NSEC_PER_MSEC);
		handle = os_atomic_load(&voice_cal_reply, acquire);
	}
	os_atomic_store(&voice_cal_token, 0, release);
	hakios_adsp_apr_events_voice(NULL);
	if (handle == 0 || handle == UINT32_MAX) {
		voice_cal_poisoned = sent && handle == 0;
		return false;
	}
	voice_cal_handle = handle;
	for (unsigned i = 0; i < sizeof(payload) / sizeof(payload[0]); i++) {
		payload[i].handle = handle;
		uint8_t service = voice_cal_tables[i].service;
		if (!voice_apr(service, service == VOICE_CVS ? cvs : cvp, voice_cal_tables[i].register_op,
		    &payload[i], 16u + column_sizes[i], NULL)) return false;
		voice_cal_registered |= 1u << i;
	}
	x55_say("munch-x55: voice Munch calibration registered mask %#x\n", voice_cal_registered);
	return true;
}
