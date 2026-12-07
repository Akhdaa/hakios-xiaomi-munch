#include "ndef.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
	struct ndef_record rec[2];
	const uint8_t msg[] = { 0xd1, 1, 2, 'T', 'o', 'k' };
	const uint8_t chunked[] = { 0xb1, 1, 1, 'T', 'o', 0x56, 0, 1, 'k' };
	const uint8_t cc[] = { 0xe1, 0x10, 6, 0x0f };
	const uint8_t data[] = { 0x02, 3, 0x62, 1, 2, 0x00, 0x03, 6, 0xd1, 1, 0xee, 2, 'T', 'o', 'k' };
	const uint8_t type4[] = { 0, 15, 0x20, 0, 59, 0, 52, 4, 6, 0xe1, 4, 0, 64, 0, 0xff };
	uint8_t type3[16] = { 0x10, 1, 1, 0, 4, 0, 0, 0, 0, 0, 1, 0, 0, 6, 0, 29 };
	const uint8_t nlen[] = { 0, 6 };
	struct ndef_t3t_attr attr;
	struct ndef_t4t_cc cc4;
	uint8_t rebuilt[32];
	size_t length, need;
	uint32_t n;
	bool read, write;

	assert(ndef_parse(msg, sizeof(msg), rec, 2) == 1 && rec[0].payload_len == 2);
	assert(ndef_parse(msg, sizeof(msg), rec, 0) == NDEF_TOO_MANY);
	assert(ndef_parse(chunked, sizeof(chunked), rec, 2) == 2 && rec[1].tnf == NDEF_TNF_UNCHANGED);
	for (size_t i = 0; i < sizeof(msg); i++) {
		assert(ndef_parse(msg, i, rec, 2) == NDEF_BAD);
	}
	assert(ndef_t2t_cc(cc, &length, &read, &write) == NDEF_OK && length == 48 && read && !write);
	assert(ndef_t2t_message(data, sizeof(data), rebuilt, sizeof(rebuilt), &length, &need) == NDEF_OK);
	assert(length == sizeof(msg) && memcmp(msg, rebuilt, length) == 0);
	assert(ndef_t2t_message(data, sizeof(data)-1, rebuilt, sizeof(rebuilt), &length, &need) == NDEF_SHORT);
	assert(need == sizeof(data));
	assert(ndef_t2t_message(data, sizeof(data), rebuilt, 2, &length, &need) == NDEF_BAD);
	assert(ndef_t3t_attr(type3, &attr) == NDEF_OK && attr.ln == sizeof(msg));
	type3[3]++;
	assert(ndef_t3t_attr(type3, &attr) == NDEF_BAD);
	assert(ndef_t4t_cc(type4, sizeof(type4), &cc4) == NDEF_OK && cc4.max_size == 64 && !cc4.writable);
	assert(ndef_t4t_cc(type4, sizeof(type4)-1, &cc4) == NDEF_BAD);
	assert(ndef_t4t_nlen(nlen, sizeof(nlen), false, 64, &n) == NDEF_OK && n == sizeof(msg));
	assert(ndef_t4t_nlen(nlen, sizeof(nlen), false, 6, &n) == NDEF_BAD);
	puts("NDEF record and Type 2/3/4 tests passed");
	return 0;
}
