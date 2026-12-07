/*
 * Darwin-on-hakios: what stands between the two sides of the station boundary
 * (sys/hakios.sta.h).
 * Settings association and scan handling adapted from xiongnemo/hakios-alioth 3870751.
 *
 * Whoever wants a network asks from wherever it happens to be: an ioctl of wifid's, the thread
 * that brings the radio up. The station side wants to be called by one thread, one call at a
 * time, and a scan or a join takes seconds. So what is asked for is noted here and done by a
 * thread of this file's; the asker returns at once and hears the outcome as an event. One
 * request of each kind can wait: a second scan asked for while the first has not begun
 * replaces it, as does a second join.
 *
 * What the last scan heard is kept here, so that it can be read without entering the station
 * side, and so is the list of channels.
 *
 * A standing network rejoins after turning Wi-Fi on or losing the link. With wifi_settings=1
 * a successful Settings selection replaces the file's network for this boot. A failed
 * selection reconnects the last working network, and an explicit leave clears it.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/hakios.input.h>
#include <sys/hakios.sta.h>
#include <sys/hakios.version.h>
#include <sys/systm.h>

extern void thread_set_thread_name(thread_t thread, const char *name);

#define HEARD_MOST      128
#define CHANNELS_MOST   96

static LCK_GRP_DECLARE(sta_lock_group, "hakios-sta");
static LCK_MTX_DECLARE(sta_lock, &sta_lock_group);

static const struct hakios_sta_ops *sta_ops;   /* the station side, while there is one */
static bool sta_thread_made;
static bool sta_calls;                          /* the thread is in a call of the station side's */
static unsigned sta_reads;                      /* ... and so many others are in its state() */
static bool sta_on;                             /* the radio's power, as last asked for */

/* what has been asked for and not begun */
static bool asked_power, asked_power_on, asked_scan, asked_join, asked_leave;
static bool asked_power_off;                   /* finish an accepted off even if an on follows it */
static bool asked_join_report;                  /* a caller is waiting for this association */
static uint64_t intent, active_join_intent;
static struct hakios_sta_scan asked_scan_what;
static struct hakios_sta_join asked_join_what;
static struct hakios_sta_join standing;        /* the network joined whenever the radio comes on (ssid_length 0: none) */
static struct hakios_sta_join fallback;        /* ... as it was before a join that has not come through yet */
/* (11-20) the file's networks in order (hakios_sta_ask_join_standing_list()); `standing` is number standing_index */
static struct hakios_sta_join standings[HAKIOS_STA_STANDING_MOST];
static unsigned standing_count, standing_index;

static struct hakios_sta_bss *heard;           /* by the last scan that came to an end */
static struct hakios_sta_bss *scanned;         /* the station thread fills this outside the lock */
static unsigned heard_count, scanned_count, heard_next;
static struct hakios_sta_channel channels[CHANNELS_MOST];
static unsigned channel_count;

/*
 * Standing-network retries from xiongnemo/hakios-alioth. Retry after a link loss,
 * and back off after failed joins. A manual leave pauses retries. Set wifi_retry=0
 * to disable them or wifi_test_fail=N to fail the first N joins for diagnostics.
 */
static uint64_t retry_at;                       /* mach time of the next try (0: none) */
static unsigned retry_count;
static bool retry_blocked, retry_checked, retry_off;
static uint32_t test_fail_left;

bool
hakios_sta_settings(void)
{
	uint32_t enabled = hakios_soc_is("sm8250");

	/* wifi_settings=1: keep successful Settings selections in RAM and use complete scans (Munch default; 0: legacy). */
	PE_parse_boot_argn("wifi_settings", &enabled, sizeof(enabled));
	return enabled != 0;
}

static void
join_intent_changed(bool report)                 /* sta_lock held */
{
	hakios_apple80211_join_intent(++intent, report);
}

static void
retry_args(void)                                /* (sta_lock held) */
{
	uint32_t on = 1;

	if (retry_checked) {
		return;
	}
	retry_checked = true;
	PE_parse_boot_argn("wifi_retry", &on, sizeof(on));
	retry_off = on == 0;
	PE_parse_boot_argn("wifi_test_fail", &test_fail_left, sizeof(test_fail_left));
}

static void
retry_later(uint64_t after_ms)                  /* (sta_lock held) */
{
	uint64_t interval;

	retry_args();
	if (retry_off || retry_blocked || standing.ssid_length == 0 || !sta_on) {
		return;
	}
	nanoseconds_to_absolutetime(after_ms * NSEC_PER_MSEC, &interval);
	retry_at = mach_absolute_time() + interval;
}

/* Whether the standing network is to be tried again by itself (for what hakios.wifi.c says after the first join). */
bool
hakios_sta_retrying(void)
{
	bool retrying;

	lck_mtx_lock(&sta_lock);
	retrying = retry_at != 0;
	lck_mtx_unlock(&sta_lock);
	return retrying;
}

static void
heard_one(const struct hakios_sta_bss *bss, __unused void *context)
{
	/* (only the thread writes the list, and it reads the count without the lock) */
	if (heard_count < HEARD_MOST) {
		lck_mtx_lock(&sta_lock);
		heard[heard_count++] = *bss;
		lck_mtx_unlock(&sta_lock);
	}
}

static void
scanned_one(const struct hakios_sta_bss *bss, __unused void *context)
{
	if (scanned_count < HEARD_MOST) {
		scanned[scanned_count++] = *bss;
	}
}

static void
scan_results(const struct hakios_sta_ops *ops, bool settings, bool success)
{
	if (!settings) {
		lck_mtx_lock(&sta_lock);
		heard_count = 0;
		lck_mtx_unlock(&sta_lock);
		ops->heard(heard_one, NULL);
	} else if (success) {
		scanned_count = 0;
		ops->heard(scanned_one, NULL);
		lck_mtx_lock(&sta_lock);
		struct hakios_sta_bss *old = heard;
		heard = scanned;
		scanned = old;
		heard_count = scanned_count;
		heard_next = 0;
		lck_mtx_unlock(&sta_lock);
	} else {
		lck_mtx_lock(&sta_lock);
		heard_next = 0;
		lck_mtx_unlock(&sta_lock);
	}
}

static void
leave_before_switch(const struct hakios_sta_ops *ops)
{
	struct hakios_sta_state *state = kalloc_data(sizeof(*state), Z_WAITOK | Z_ZERO);

	if (state != NULL) {
		ops->state(state);
		if (state->phase == HAKIOS_STA_JOINED && ops->leave() == 0) {
			hakios_apple80211_event(HAKIOS_STA_LINK, 0, 0);
		}
		kfree_data(state, sizeof(*state));
	}
}

static void
sta_runs(__unused void *parameter, __unused wait_result_t result)
{
	static struct hakios_sta_scan scan;
	static struct hakios_sta_join join;

	for (;;) {
		const struct hakios_sta_ops *ops;
		bool power = false, power_on = false, leave = false, do_join = false, do_scan = false, was_standing = false;
		bool report_join = false, settings = hakios_sta_settings();
		uint64_t this_intent;
		int error = 0;

		lck_mtx_lock(&sta_lock);
		while (sta_ops == NULL || !(asked_power || asked_leave || asked_join || asked_scan)) {
			if (retry_at != 0 && sta_ops != NULL) {
				if (mach_absolute_time() >= retry_at) {
					/* (the standing network again: nobody has asked for anything meanwhile) */
					retry_at = 0;
					if (!retry_blocked && standing.ssid_length != 0 && sta_on) {
						asked_join_what = standing;
						asked_join = true;
						asked_join_report = false;
					}
					continue;
				}
				lck_mtx_sleep_deadline(&sta_lock, LCK_SLEEP_DEFAULT, (event_t)&sta_ops, THREAD_UNINT, retry_at);
			} else {
				lck_mtx_sleep(&sta_lock, LCK_SLEEP_DEFAULT, (event_t)&sta_ops, THREAD_UNINT);
			}
		}
		ops = sta_ops;
		this_intent = intent;
		/* one thing at a time, in the order that makes sense when several wait */
		if (asked_power) {
			power = true;
			power_on = asked_power_on && !asked_power_off;
			asked_power = asked_power_off && asked_power_on;
			asked_power_off = false;
		} else if (asked_leave) {
			leave = true;
			asked_leave = false;
		} else if (asked_join) {
			do_join = true;
			report_join = asked_join_report;
			asked_join_report = false;
			active_join_intent = this_intent;
			join = asked_join_what;
			was_standing = standing.ssid_length != 0;
			memset_s(&asked_join_what, sizeof(asked_join_what), 0, sizeof(asked_join_what));
			asked_join = false;
			retry_at = 0;
		} else {
			do_scan = true;
			scan = asked_scan_what;
			asked_scan = false;
		}
		sta_calls = true;
		lck_mtx_unlock(&sta_lock);

		if (power) {
			struct hakios_sta_state *state = kalloc_data(sizeof(*state), Z_WAITOK | Z_ZERO);
			bool was_joined = false;

			if (state != NULL) {
				ops->state(state);
				was_joined = state->phase == HAKIOS_STA_JOINED;
				kfree_data(state, sizeof(*state));
			}
			error = ops->power(power_on);
			if (!power_on && was_joined) {
				hakios_apple80211_event(HAKIOS_STA_LINK, 0, 0);
			}
			if (!settings) {
				hakios_apple80211_event(HAKIOS_STA_POWER, error == 0 ? power_on : !power_on, 0);
			}
			lck_mtx_lock(&sta_lock);
			if (settings && error != 0) {
				hakios_wifi_tell("wifi: power %s failed (%d)\n", power_on ? "on" : "off", error);
				if (!asked_power) {
					sta_on = !power_on;
				}
			}
			if (error == 0 && power_on && standing.ssid_length != 0 && !asked_join &&
			    (!settings || (sta_on && this_intent == intent))) {
				asked_join_what = standing;
				asked_join = true;
				asked_join_report = false;
				if (settings) {
					hakios_wifi_tell("wifi: power on queued a reconnect to the standing network\n");
				}
			}
			lck_mtx_unlock(&sta_lock);
			if (settings) {
				hakios_apple80211_event(HAKIOS_STA_POWER, error == 0 ? power_on : !power_on, 0);
			}
		} else if (leave) {
			/*
			 * (2026-12-06, an 802.1X test run on alioth) A leave with no network joined told wifid "link down" all the same,
			 * and wifid sends one or two leaves before EVERY join (Apple80211DisassociateExt, reason 8). After "Forget
			 * This Network" nothing is joined: the two link-downs reached wifid 10 ms into the next join of the
			 * 802.1X network, which took them for that join's link lost and gave up (-3905) before the join ever
			 * reached us -- the re-join failing within ~40 ms of 11-20 and 12-06. A first join after another network
			 * worked because there the link-down was true and came before the join. wifi_leave_quiet=1: the link-down
			 * only when there was a link (joined, or an 802.1X join associated); wifi_leave_quiet=0: as before.
			 */
			static int quiet = -1;
			bool had_link = true;

			if (quiet < 0) {
				uint32_t on = 0;

				PE_parse_boot_argn("wifi_leave_quiet", &on, sizeof(on));
				quiet = on != 0;
			}
			if (quiet) {
				struct hakios_sta_state *state = kalloc_data(sizeof(*state), Z_WAITOK | Z_ZERO);

				if (state != NULL) {
					ops->state(state);
					had_link = state->phase == HAKIOS_STA_JOINED ||
					    (state->phase == HAKIOS_STA_JOINING && state->authenticating);
					kfree_data(state, sizeof(*state));
				}
			}
			ops->leave();
			if (had_link) {
				hakios_apple80211_event(HAKIOS_STA_LINK, 0, 0);
			} else {
				static unsigned said;

				if (said++ < 20) {
					hakios_wifi_tell("wifi: a leave with no network joined: no link-down told to wifid (wifi_leave_quiet=1)\n");
				}
			}

		} else if (do_join) {
			bool test_fail = false;
			uint32_t test_left = 0;

			lck_mtx_lock(&sta_lock);
			retry_args();
			if (test_fail_left > 0) {
				test_left = --test_fail_left;
				test_fail = true;
			}
			lck_mtx_unlock(&sta_lock);
			if (test_fail) {
				error = ETIMEDOUT;
				hakios_wifi_tell("wifi: TEST: this join fails without being tried (wifi_test_fail; %u more)\n", test_left);
			} else {
				if (settings) {
					leave_before_switch(ops);
				}
				error = ops->join(&join);
			}
			if (!settings) {
				hakios_apple80211_event(HAKIOS_STA_JOIN_DONE, error, 0);
				if (error == 0) {
					hakios_apple80211_event(HAKIOS_STA_LINK, 1, 0);
				}
			}
			lck_mtx_lock(&sta_lock);
			active_join_intent = 0;
			if (settings && (this_intent != intent || !sta_on)) {
				memset_s(&join, sizeof(join), 0, sizeof(join));
				lck_mtx_unlock(&sta_lock);
				if (error == 0) {
					ops->leave();
				}
				goto operation_done;
			}
			if (settings && report_join && error == 0) {
				standing = join;
				memset_s(standings, sizeof(standings), 0, sizeof(standings));
				standing_count = standing_index = 0;
				hakios_wifi_tell("wifi: Settings association saved as the standing network for this boot\n");
			}
			was_standing = was_standing && standing.ssid_length == join.ssid_length &&
			    memcmp(join.ssid, standing.ssid, join.ssid_length) == 0 && (!settings || !report_join);
			memset_s(&join, sizeof(join), 0, sizeof(join));
			/* a join that did not come through (a wrong passphrase) leaves things as they were: the standing network again */
			if (settings && error != 0 && report_join && standing.ssid_length != 0 &&
			    !asked_join && !asked_leave && !asked_power) {
				asked_join_what = standing;
				asked_join = true;
				asked_join_report = false;
			} else if (!settings && error != 0 && fallback.ssid_length != 0 &&
			    !asked_join && !asked_leave && !asked_power) {
				standing = asked_join_what = fallback;
				asked_join = true;
			}
			if (!asked_join || was_standing) {
				memset_s(&fallback, sizeof(fallback), 0, sizeof(fallback));
			}
			if (error == 0) {
				if (was_standing && retry_count != 0) {
					hakios_wifi_tell("wifi: the standing network is joined, at try %u\n", retry_count + 1);
				}
				retry_count = 0;
				if (!was_standing && !asked_join && standing.ssid_length == 0) {
					memset_s(standings, sizeof(standings), 0, sizeof(standings));
					standing_count = standing_index = 0;
				}
			} else if (was_standing && !asked_join && !asked_leave && !asked_power && !retry_off &&
			    standing_index + 1 < standing_count) {
				/* (11-20) the file's next network, a moment later: one that is not here is not waited for */
				standing_index++;
				standing = standings[standing_index];
				retry_later(2000);
				if (retry_at != 0) {
					hakios_wifi_tell("wifi: the standing network did not join (%d): the file's network %u of %u in 2 s\n",
					    error, standing_index + 1, standing_count);
				}
			} else if (was_standing && !asked_join && !asked_leave && !asked_power) {
				static const uint32_t backoff_s[] = { 5, 10, 20, 40, 60 };
				uint32_t s = backoff_s[retry_count < 5 ? retry_count : 4];

				if (standing_count > 1) {
					/* (all of the file's networks tried: from the first again, after the wait) */
					standing_index = 0;
					standing = standings[0];
				}
				retry_later((uint64_t)s * 1000);
				if (retry_at != 0) {
					retry_count++;
					hakios_wifi_tell("wifi: the standing network did not join (%d): again in %u s (try %u)%s\n", error, s,
					    retry_count + 1, standing_count > 1 ? ", the file's first network" : "");
				}
			}
			lck_mtx_unlock(&sta_lock);
			if (settings) {
				hakios_apple80211_event(HAKIOS_STA_JOIN_DONE, error, this_intent);
				if (error == 0) {
					hakios_apple80211_event(HAKIOS_STA_LINK, 1, this_intent);
				}
			}
		} else if (do_scan) {
			error = ops->scan(&scan);
			scan_results(ops, settings, error == 0);
			hakios_apple80211_event(HAKIOS_STA_SCAN_DONE, error, 0);
		}

operation_done:
		lck_mtx_lock(&sta_lock);
		sta_calls = false;
		lck_mtx_unlock(&sta_lock);
		thread_wakeup((event_t)&sta_calls);
	}
}

/* ---- the station side ---------------------------------------------------------------------------------- */

void
hakios_sta_attach(const struct hakios_sta_ops *ops)
{
	thread_t thread;

	if (ops == NULL) {
		lck_mtx_lock(&sta_lock);
		sta_ops = NULL;
		asked_power = asked_scan = asked_join = asked_leave = false;
		asked_power_off = asked_join_report = false;
		if (hakios_sta_settings()) {
			join_intent_changed(false);
			memset_s(&standing, sizeof(standing), 0, sizeof(standing));
			memset_s(standings, sizeof(standings), 0, sizeof(standings));
			standing_count = standing_index = 0;
		}
		retry_at = 0;
		memset_s(&asked_join_what, sizeof(asked_join_what), 0, sizeof(asked_join_what));
		memset_s(&fallback, sizeof(fallback), 0, sizeof(fallback));
		while (sta_calls || sta_reads != 0) {
			lck_mtx_sleep(&sta_lock, LCK_SLEEP_DEFAULT, (event_t)&sta_calls, THREAD_UNINT);
		}
		heard_count = heard_next = channel_count = 0;
		lck_mtx_unlock(&sta_lock);
		return;
	}
	if (heard == NULL) {
		heard = kalloc_data(HEARD_MOST * sizeof(*heard), Z_WAITOK | Z_ZERO);
	}
	if (scanned == NULL && hakios_sta_settings()) {
		scanned = kalloc_data(HEARD_MOST * sizeof(*scanned), Z_WAITOK | Z_ZERO);
	}
	if (heard == NULL || (scanned == NULL && hakios_sta_settings())) {
		hakios_wifi_tell("wifi: no memory for what a scan hears: nobody can ask the radio for a network\n");
		return;
	}
	if (!sta_thread_made) {
		if (kernel_thread_start(sta_runs, NULL, &thread) != KERN_SUCCESS) {
			hakios_wifi_tell("wifi: no thread for the station: nobody can ask the radio for a network\n");
			return;
		}
		thread_set_thread_name(thread, "wifi-station");
		thread_deallocate(thread);
		sta_thread_made = true;
	}
	channel_count = ops->channels(channels, CHANNELS_MOST);
	lck_mtx_lock(&sta_lock);
	sta_ops = ops;
	sta_on = true;
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	hakios_apple80211_event(HAKIOS_STA_POWER, 1, 0);
}

void
hakios_sta_lost(int error)
{
	hakios_apple80211_event(HAKIOS_STA_LINK, error != 0 ? error : ECONNRESET, 0);
	/* the standing network, if that is what was lost, is joined again by itself (unless a try is already due) */
	lck_mtx_lock(&sta_lock);
	if (retry_at == 0 && !asked_join && !asked_leave && !asked_power) {
		retry_later(2000);
		if (retry_at != 0) {
			hakios_wifi_tell("wifi: the standing network is lost (%d): again in 2 s\n", error);
		}
	}
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
}

/* (on the station's join, from the thread here: the listener is told at once, as of a join that is over) */
void
hakios_sta_associated(void)
{
	/* Called by the station during ops->join(), on sta_runs' own thread. */
	hakios_apple80211_event(HAKIOS_STA_ASSOCIATED, 0, active_join_intent);
}

/* (for a join that waits long -- an 802.1X network's -- to give up when somebody wants something else; not a scan) */
bool
hakios_sta_asked(void)
{
	bool asked;

	lck_mtx_lock(&sta_lock);
	asked = sta_ops == NULL || asked_power || asked_leave || asked_join ||
	    (active_join_intent != 0 && active_join_intent != intent);
	lck_mtx_unlock(&sta_lock);
	return asked;
}

/* ---- who wants a network ------------------------------------------------------------------------------- */

/*
 * The 802.1X client's key, while this file's thread is in the station's join waiting for it: so straight to the
 * station side, not through the thread (as state() is).
 */
int
hakios_sta_session_key(const uint8_t *key, unsigned length, const uint8_t *bssid)
{
	const struct hakios_sta_ops *ops;
	int error;

	lck_mtx_lock(&sta_lock);
	if ((ops = sta_ops) != NULL && ops->session_key != NULL) {
		sta_reads++;
	}
	lck_mtx_unlock(&sta_lock);
	if (ops == NULL || ops->session_key == NULL) {
		return ops == NULL ? ENXIO : EOPNOTSUPP;
	}
	error = ops->session_key(key, length, bssid);
	lck_mtx_lock(&sta_lock);
	sta_reads--;
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_calls);
	return error;
}

bool
hakios_sta_present(void)
{
	return sta_ops != NULL;
}

bool
hakios_sta_powered(void)
{
	return sta_ops != NULL && sta_on;
}

bool
hakios_sta_busy(void)
{
	bool busy;

	lck_mtx_lock(&sta_lock);
	busy = sta_ops != NULL && (sta_calls || asked_power || asked_leave || asked_join || asked_scan);
	lck_mtx_unlock(&sta_lock);
	return busy;
}

int
hakios_sta_ask_power(bool on)
{
	bool settings = hakios_sta_settings();

	lck_mtx_lock(&sta_lock);
	if (sta_ops == NULL) {
		lck_mtx_unlock(&sta_lock);
		return ENXIO;
	}
	if (settings && on && sta_on) {
		lck_mtx_unlock(&sta_lock);
		return 0;
	}
	sta_on = on;
	asked_power = true;
	asked_power_on = on;
	retry_blocked = false;
	if (!on) {
		asked_scan = asked_join = asked_leave = false;
		if (settings) {
			asked_power_off = true;
			asked_join_report = false;
			join_intent_changed(false);
			memset_s(&asked_join_what, sizeof(asked_join_what), 0, sizeof(asked_join_what));
		}
		retry_at = 0;
	}
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	return 0;
}

int
hakios_sta_ask_scan(const struct hakios_sta_scan *what)
{
	lck_mtx_lock(&sta_lock);
	if (sta_ops == NULL || !sta_on) {
		lck_mtx_unlock(&sta_lock);
		return sta_ops == NULL ? ENXIO : ENETDOWN;
	}
	asked_scan_what = *what;
	asked_scan = true;
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	return 0;
}

int
hakios_sta_ask_join_standing_list(const struct hakios_sta_join *list, unsigned count)
{
	bool settings = hakios_sta_settings();

	if (list == NULL || count == 0 || count > HAKIOS_STA_STANDING_MOST) {
		return EINVAL;
	}
	lck_mtx_lock(&sta_lock);
	if (sta_ops == NULL || !sta_on) {
		int error = sta_ops == NULL ? ENXIO : ENETDOWN;

		lck_mtx_unlock(&sta_lock);
		return error;
	}
	if (settings && (asked_join_report || active_join_intent != 0 || retry_blocked || standing.ssid_length != 0)) {
		lck_mtx_unlock(&sta_lock);
		return EBUSY;
	}
	memset_s(standings, sizeof(standings), 0, sizeof(standings));
	memset_s(&fallback, sizeof(fallback), 0, sizeof(fallback));
	memcpy(standings, list, count * sizeof(standings[0]));
	standing_count = count;
	standing_index = 0;
	standing = asked_join_what = standings[0];
	if (settings) {
		join_intent_changed(false);
	}
	asked_join = true;
	asked_join_report = false;
	asked_leave = false;
	retry_blocked = false;
	retry_at = 0;
	retry_count = 0;
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	return 0;
}

int
hakios_sta_ask_join_standing(const struct hakios_sta_join *what)
{
	return hakios_sta_ask_join_standing_list(what, 1);
}

int
hakios_sta_ask_join(const struct hakios_sta_join *what)
{
	bool settings = hakios_sta_settings();

	lck_mtx_lock(&sta_lock);
	if (sta_ops == NULL || !sta_on) {
		int error = sta_ops == NULL ? ENXIO : ENETDOWN;

		lck_mtx_unlock(&sta_lock);
		return error;
	}
	if (settings) {
		/* Keep the previous network until the new selection actually succeeds. */
		join_intent_changed(true);
	} else {
		if (standing.ssid_length != 0) {
			fallback = standing;
		}
		bzero(&standing, sizeof(standing));
	}
	asked_join_what = *what;
	asked_join = true;
	asked_join_report = settings;
	asked_leave = false;
	retry_blocked = false;
	retry_at = 0;
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	return 0;
}

int
hakios_sta_ask_leave(void)
{
	lck_mtx_lock(&sta_lock);
	if (sta_ops == NULL) {
		lck_mtx_unlock(&sta_lock);
		return ENXIO;
	}
	asked_leave = true;
	asked_join = false;
	asked_join_report = false;
	memset_s(&asked_join_what, sizeof(asked_join_what), 0, sizeof(asked_join_what));
	memset_s(&fallback, sizeof(fallback), 0, sizeof(fallback));
	if (hakios_sta_settings()) {
		join_intent_changed(false);
		memset_s(&standing, sizeof(standing), 0, sizeof(standing));
		memset_s(standings, sizeof(standings), 0, sizeof(standings));
		standing_count = standing_index = retry_count = 0;
	}
	retry_blocked = true;                   /* (left on purpose: not joined again until asked) */
	retry_at = 0;
	lck_mtx_unlock(&sta_lock);
	thread_wakeup((event_t)&sta_ops);
	return 0;
}

bool
hakios_sta_heard(unsigned index, struct hakios_sta_bss *bss)
{
	bool there;

	lck_mtx_lock(&sta_lock);
	if ((there = index < heard_count)) {
		*bss = heard[index];
	}
	lck_mtx_unlock(&sta_lock);
	return there;
}

bool
hakios_sta_heard_next(struct hakios_sta_bss *bss)
{
	bool there;

	lck_mtx_lock(&sta_lock);
	if ((there = heard_next < heard_count)) {
		*bss = heard[heard_next++];
	}
	lck_mtx_unlock(&sta_lock);
	return there;
}

void
hakios_sta_state(struct hakios_sta_state *state)
{
	const struct hakios_sta_ops *ops;

	bzero(state, sizeof(*state));
	lck_mtx_lock(&sta_lock);
	if ((ops = sta_ops) != NULL) {
		sta_reads++;
	}
	lck_mtx_unlock(&sta_lock);
	if (ops != NULL) {
		ops->state(state);
		lck_mtx_lock(&sta_lock);
		sta_reads--;
		lck_mtx_unlock(&sta_lock);
		thread_wakeup((event_t)&sta_calls);
	}
}

unsigned
hakios_sta_channels(struct hakios_sta_channel *out, unsigned most)
{
	unsigned count;

	lck_mtx_lock(&sta_lock);
	count = channel_count < most ? channel_count : most;
	memcpy(out, channels, count * sizeof(*out));
	lck_mtx_unlock(&sta_lock);
	return count;
}

bool
hakios_sta_address(uint8_t *address)
{
	const struct hakios_sta_ops *ops = sta_ops;

	if (ops != NULL) {
		memcpy(address, ops->address, 6);
	}
	return ops != NULL;
}
