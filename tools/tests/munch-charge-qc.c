#include <assert.h>
#include <stdio.h>

int munch_qc3_next(unsigned pulses, unsigned uv);

int
main(void)
{
	for (unsigned pulses = 0; pulses < 20; pulses++) {
		assert(munch_qc3_next(pulses, 5000000 + 200000 * pulses) == 1);
	}
	assert(munch_qc3_next(20, 9000000) == 0);
	assert(munch_qc3_next(21, 9200000) == -1);
	assert(munch_qc3_next(0, 9000000) == -1);
	assert(munch_qc3_next(4, 5000000) == -1);
	assert(munch_qc3_next(19, 9000000) == -1);
	assert(munch_qc3_next(20, 9510000) == -1);
	puts("munch QC3 20-pulse plan and measured-voltage guards passed");
	return 0;
}
