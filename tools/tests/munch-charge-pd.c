#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

bool munch_pd_decode(const uint8_t *, size_t, unsigned *, unsigned *, unsigned *, unsigned *);
uint16_t munch_pd_header(unsigned, unsigned, unsigned, unsigned);
bool munch_pd_fixed_request(const uint8_t *, unsigned, unsigned *, unsigned *, uint32_t *);

int
main(void)
{
	unsigned type, count, id, rev, mv, ma;
	uint32_t rdo;
	const uint8_t caps[] = {
		0xa1, 0x37,                 /* Source_Cap, three objects, ID 3, PD 3.0 */
		0x2c, 0x91, 0x01, 0x00,     /* 5 V 3 A */
		0x2c, 0xd1, 0x02, 0x00,     /* 9 V 3 A */
		0x2c, 0xb1, 0x04, 0x00,     /* 15 V 3 A */
	};
	const uint8_t extended[] = { 0xa1, 0x97, 0, 0, 0, 0 };
	const uint8_t accept[] = { 0x63, 0x05 };
	const uint8_t ready[] = { 0x66, 0x07 };
	const uint8_t apdo[] = { 0x2c, 0x91, 0x01, 0, 0x2c, 0xd1, 0x02, 0xc0 };
	const uint8_t lower[] = { 0x2c, 0x91, 0x01, 0, 0x96, 0xd0, 0x02, 0 };
	const uint8_t invalid_first[] = { 0x2c, 0xd1, 0x02, 0 };

	assert(munch_pd_decode(caps, sizeof(caps), &type, &count, &id, &rev));
	assert(type == 1 && count == 3 && id == 3 && rev == 2);
	assert(munch_pd_header(2, 1, 0, 1) == 0x1042);
	assert(munch_pd_decode(accept, sizeof(accept), &type, &count, &id, &rev));
	assert(type == 3 && count == 0 && id == 2 && rev == 1);
	assert(munch_pd_decode(ready, sizeof(ready), &type, &count, &id, &rev));
	assert(type == 6 && count == 0 && id == 3);
	assert(!munch_pd_decode(caps, sizeof(caps) - 1, &type, &count, &id, &rev));
	assert(!munch_pd_decode(extended, sizeof(extended), &type, &count, &id, &rev));
	assert(munch_pd_fixed_request(caps + 2, 3, &mv, &ma, &rdo));
	assert(mv == 9000 && ma == 2000 && rdo == 0x210320c8);
	assert(munch_pd_fixed_request(lower, 2, &mv, &ma, &rdo));
	assert(mv == 9000 && ma == 1500 && rdo == 0x21025896);
	assert(munch_pd_fixed_request(apdo, 2, &mv, &ma, &rdo));
	assert(mv == 5000 && ma == 3000 && rdo == 0x1104b12c);
	assert(!munch_pd_fixed_request(invalid_first, 1, &mv, &ma, &rdo));
	assert(!munch_pd_fixed_request(invalid_first, 0, &mv, &ma, &rdo));
	puts("munch PD header, framing and fixed-PDO/RDO cases passed");
	return 0;
}
