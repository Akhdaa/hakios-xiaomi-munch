/* A sustained TSENS rise guard and staged response, in tenths of a degree. */
/* Adapted from printlndarling/hakios-thyme c58155b, 0dbb5e9 and f9f560b. */
#ifndef _SYS_HAKIOS_THERMAL_RISE_H_
#define _SYS_HAKIOS_THERMAL_RISE_H_

#include <stdbool.h>
#include <stdint.h>

#define THERMAL_RISE_MAX_SENSORS 27
#define THERMAL_RISE_INVALID INT32_MIN
#define THERMAL_RISE_FLOOR_DECI_C 550
#define THERMAL_RISE_DECI_C_PER_S 30
#define THERMAL_RISE_MIN_WINDOW_MS 500
#define THERMAL_RISE_MAX_WINDOW_MS 1000
#define THERMAL_RISE_WINDOWS 2

struct thermal_rise_observation {
	int32_t earlier, previous;
	uint32_t earlier_window_ms, latest_window_ms;
};

struct thermal_rise_guard {
	bool have_previous;
	uint64_t previous_ms;
	uint32_t previous_window_ms;
	int32_t earlier[THERMAL_RISE_MAX_SENSORS];
	int32_t previous[THERMAL_RISE_MAX_SENSORS];
	uint8_t streak[THERMAL_RISE_MAX_SENSORS];
	struct thermal_rise_observation trip;  /* available when thermal_rise_step returns a zone */
};

/* Return the hottest qualifying sensor, or -1. A changing hottest zone
 * must never manufacture a rising trend. */
static inline int
thermal_rise_step(struct thermal_rise_guard *g, const int32_t *temperatures, unsigned count, uint64_t now_ms)
{
	uint64_t elapsed = now_ms - g->previous_ms;
	bool reset = !g->have_previous || now_ms < g->previous_ms || elapsed > THERMAL_RISE_MAX_WINDOW_MS;
	int zone = -1;

	if (!reset && elapsed < THERMAL_RISE_MIN_WINDOW_MS) {
		for (unsigned z = 0; z < count; z++) {
			if (temperatures[z] == THERMAL_RISE_INVALID) {
				g->previous[z] = THERMAL_RISE_INVALID;
				g->streak[z] = 0;
			}
		}
		return -1;
	}

	for (unsigned z = 0; z < count; z++) {
		int32_t current = temperatures[z];
		int32_t previous = g->previous[z];

		if (reset || current == THERMAL_RISE_INVALID || previous == THERMAL_RISE_INVALID ||
		    (current - previous) * 1000 < THERMAL_RISE_DECI_C_PER_S * (int32_t)elapsed) {
			g->streak[z] = 0;
		} else if (g->streak[z] < THERMAL_RISE_WINDOWS) {
			g->streak[z]++;
		}
		if (g->streak[z] >= THERMAL_RISE_WINDOWS && current >= THERMAL_RISE_FLOOR_DECI_C &&
		    (zone < 0 || current > temperatures[zone])) {
			zone = (int)z;
			g->trip.earlier = g->earlier[z];
			g->trip.previous = g->previous[z];
			g->trip.earlier_window_ms = g->previous_window_ms;
			g->trip.latest_window_ms = (uint32_t)elapsed;
		}
		g->earlier[z] = g->previous[z];
		g->previous[z] = current;
	}
	g->previous_window_ms = reset ? 0 : (uint32_t)elapsed;
	g->previous_ms = now_ms;
	g->have_previous = true;
	return zone;
}

/* Experimental passive response. Temperatures are raw TSENS tenths of a
 * degree; these are project limits, independent of hardware critical trips. */
#define THERMAL_MANAGED_STOP_C   60u
#define THERMAL_MANAGED_HOT      600
#define THERMAL_MANAGED_HARD     700
#define THERMAL_MANAGED_HOT_MS   4000
#define THERMAL_MANAGED_RISE_MS  2000
#define THERMAL_MANAGED_HOLD_MS  2000

enum thermal_managed_exit {
	THERMAL_MANAGED_CONTINUE,
	THERMAL_MANAGED_HOT_EXIT,
	THERMAL_MANAGED_HARD_EXIT,
	THERMAL_MANAGED_RISE_EXIT,
};

struct thermal_rise_response {
	bool rising, hot;
	uint64_t first_rise_ms, last_rise_ms, hot_since_ms;
	int rise_zone, stage, zone;
};

static inline enum thermal_managed_exit
thermal_rise_response_step(struct thermal_rise_response *r, uint64_t now_ms, int rising_zone,
    int hottest_zone, int hottest_temp)
{
	if (rising_zone >= 0) {
		if (!r->rising || now_ms - r->last_rise_ms > THERMAL_RISE_MAX_WINDOW_MS) {
			r->first_rise_ms = now_ms;
		}
		r->rising = true;
		r->last_rise_ms = now_ms;
		r->rise_zone = rising_zone;
	} else if (r->rising && now_ms - r->last_rise_ms >= THERMAL_MANAGED_HOLD_MS) {
		r->rising = false;
	}
	if (hottest_temp >= THERMAL_MANAGED_HOT) {
		if (!r->hot || now_ms < r->hot_since_ms) {
			r->hot_since_ms = now_ms;
		}
		r->hot = true;
	} else {
		r->hot = false;
	}

	r->zone = r->hot ? hottest_zone : r->rising ? r->rise_zone : -1;
	r->stage = r->hot ? 2 : r->rising ? 1 : 0;
	if (hottest_temp >= THERMAL_MANAGED_HARD) {
		return THERMAL_MANAGED_HARD_EXIT;
	}
	if (r->hot && now_ms - r->hot_since_ms >= THERMAL_MANAGED_HOT_MS) {
		return THERMAL_MANAGED_HOT_EXIT;
	}
	if (rising_zone >= 0 && now_ms - r->first_rise_ms >= THERMAL_MANAGED_RISE_MS) {
		return THERMAL_MANAGED_RISE_EXIT;
	}
	return THERMAL_MANAGED_CONTINUE;
}

#endif /* _SYS_HAKIOS_THERMAL_RISE_H_ */
