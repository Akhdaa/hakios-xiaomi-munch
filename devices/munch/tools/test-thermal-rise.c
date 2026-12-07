/* Host cases adapted from printlndarling/hakios-thyme c58155b, 0dbb5e9 and f9f560b. */
#include <assert.h>
#include <sys/hakios.thermal_rise.h>

static void
test_rise(void)
{
	struct thermal_rise_guard g = {0};
	int32_t samples[] = {505, 600};

	assert(thermal_rise_step(&g, samples, 2, 0) == -1);
	samples[0] = 520;
	assert(thermal_rise_step(&g, samples, 2, 500) == -1);
	samples[0] = 535;
	assert(thermal_rise_step(&g, samples, 2, 1000) == -1);
	samples[0] = 550;
	assert(thermal_rise_step(&g, samples, 2, 1500) == 0);
	assert(g.trip.earlier == 520 && g.trip.previous == 535);
	assert(g.trip.earlier_window_ms == 500 && g.trip.latest_window_ms == 500);
}

static void
test_sample_gaps(void)
{
	struct thermal_rise_guard g = {0};
	int32_t samples[] = {720, 710};

	assert(thermal_rise_step(&g, samples, 2, 200) == -1);
	samples[0] = 758;
	assert(thermal_rise_step(&g, samples, 2, 700) == -1);
	samples[0] = THERMAL_RISE_INVALID;
	assert(thermal_rise_step(&g, samples, 2, 950) == -1);
	samples[0] = 776;
	samples[1] = 767;
	assert(thermal_rise_step(&g, samples, 2, 1200) == -1);
	samples[1] = 790;
	assert(thermal_rise_step(&g, samples, 2, 2700) == -1);
	samples[1] = 810;
	assert(thermal_rise_step(&g, samples, 2, 3200) == -1);
	samples[1] = 830;
	assert(thermal_rise_step(&g, samples, 2, 3700) == 1);
}

static void
test_managed_response(void)
{
	struct thermal_rise_response r = {0};

	assert(thermal_rise_response_step(&r, 500, 1, 0, 570) == THERMAL_MANAGED_CONTINUE);
	assert(r.stage == 1 && r.zone == 1);
	assert(thermal_rise_response_step(&r, 2400, -1, 0, 560) == THERMAL_MANAGED_CONTINUE);
	assert(r.stage == 1);
	assert(thermal_rise_response_step(&r, 2500, -1, 0, 560) == THERMAL_MANAGED_CONTINUE);
	assert(r.stage == 0);
	assert(thermal_rise_response_step(&r, 3000, -1, 0, 600) == THERMAL_MANAGED_CONTINUE);
	assert(r.stage == 2 && r.zone == 0);
	assert(thermal_rise_response_step(&r, 6999, -1, 0, 650) == THERMAL_MANAGED_CONTINUE);
	assert(thermal_rise_response_step(&r, 7000, -1, 0, 650) == THERMAL_MANAGED_HOT_EXIT);
	assert(thermal_rise_response_step(&r, 7500, -1, 0, 700) == THERMAL_MANAGED_HARD_EXIT);
	r = (struct thermal_rise_response){0};
	for (uint64_t ms = 1000; ms < 3000; ms += 500) {
		assert(thermal_rise_response_step(&r, ms, 1, 1, 570) == THERMAL_MANAGED_CONTINUE);
	}
	assert(thermal_rise_response_step(&r, 3000, 1, 1, 590) == THERMAL_MANAGED_RISE_EXIT);
}

int
main(void)
{
	test_rise();
	test_sample_gaps();
	test_managed_response();
	return 0;
}
