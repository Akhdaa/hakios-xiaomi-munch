#include <assert.h>
#include <stdio.h>

unsigned munch_typec_icl(unsigned, unsigned);
unsigned munch_charge_fcc(int, int, unsigned);
unsigned munch_charge_fv(int);

int
main(void)
{
	assert(munch_typec_icl(0x01, 3000) == 500);
	assert(munch_typec_icl(0x04, 3000) == 1500);
	assert(munch_typec_icl(0x08, 3000) == 3000);
	assert(munch_typec_icl(0x08, 1500) == 1500);
	assert(munch_typec_icl(0x08, 500) == 1500);
	assert(munch_typec_icl(0x10, 3000) == 3000);
	assert(munch_typec_icl(0x00, 1500) == 1500);
	assert(munch_typec_icl(0x03, 3000) == 500);
	assert(munch_charge_fcc(49, 3900, 8000) == 0);
	assert(munch_charge_fcc(480, 3900, 8000) == 0);
	assert(munch_charge_fcc(51, 4200, 8000) == 650);
	assert(munch_charge_fcc(120, 3500, 8000) == 1000);
	assert(munch_charge_fcc(200, 3349, 8000) == 1000);
	assert(munch_charge_fcc(200, 4201, 8000) == 8000);
	assert(munch_charge_fcc(200, 4401, 8000) == 5550);
	assert(munch_charge_fcc(200, 3900, 3000) == 3000);
	assert(munch_charge_fv(150) == 4450);
	assert(munch_charge_fv(151) == 4480);
	puts("munch Type-C and JEITA limits passed");
	return 0;
}
