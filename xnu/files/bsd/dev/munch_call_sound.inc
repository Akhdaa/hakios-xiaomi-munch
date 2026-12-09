/* SPDX-License-Identifier: BSD-2-Clause
 * Based on xiongnemo/hakios-alioth c370eeb, call audio by @otaviomorais (issue #7).
 */
#include <sys/hakios.munch_call.h>

static bool call_media_closed, call_mic, call_switch_taken, call_output;
static uint32_t call_switch_cfg, call_switch_io;

static void
call_receiver_switch(bool receiver)
{
	const unsigned pin = 127; /* munch-sm8250.dtsi: the upper TFA9874's spk-sw-gpio */
	if (!call_switch_taken) {
		call_switch_cfg = rd(tlmm.base + GPIO_CFG(pin));
		call_switch_io = rd(tlmm.base + GPIO_IO(pin)) & 2;
		call_switch_taken = true;
	}
	put(&tlmm, "receiver switch", GPIO_IO(pin), receiver ? 2 : 0);
	put(&tlmm, "receiver switch", GPIO_CFG(pin), CFG_OUTPUT);
}

int
munch_call_route_take(void)
{
	if (board != &board_munch || level != 4 || !watcher_runs || !feeder_runs || stopping) {
		return ENXIO;
	}
	__atomic_store_n(&call_claimed, true, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&last_sound_us);
	thread_wakeup((event_t)&returned);
	for (unsigned ms = 0; ms < 3000; ms++) {
		if (__atomic_load_n(&call_feeder_parked, __ATOMIC_ACQUIRE) &&
		    __atomic_load_n(&call_watcher_parked, __ATOMIC_ACQUIRE)) {
			goto parked;
		}
		if (stopping) break;
		sleep_ms(1);
	}
	return ETIMEDOUT;

parked:
	lck_mtx_lock(&sound_lock);
	bool ready = !stopping && amp_stop() && (port_on || afe_on());
	if (ready) {
		call_media_closed = true;
		ready = stream_off(true);
	}
	lck_mtx_unlock(&sound_lock);
	if (!ready) return EIO;

	if (call_mic_enabled()) {
		for (unsigned ms = 0; ms < 4000 && !stopping; ms += 20) {
			if (hakios_mic_voice_hold(true)) {
				call_mic = true;
				break;
			}
			sleep_ms(20);
		}
		if (!call_mic) {
			hakios_mic_voice_hold(false);
			return ETIMEDOUT;
		}
	}
	say("voice-audio: owner media->voice mic=%u\n", call_mic);
	return 0;
}

bool
munch_call_route_mic(void)
{
	return call_mic;
}

int
munch_call_route_set(enum munch_call_route route, uint32_t percent)
{
	int error = EIO;
	bool receiver = route == MUNCH_CALL_RECEIVER;

	lck_mtx_lock(&sound_lock);
	if (call_media_closed && !stopping) {
		/* Switch GPIO with the amps powered down. The CVP session stays up. */
		if (amp_stop()) {
			call_receiver_switch(receiver);
			call_output = percent != 0 && hakios_munch_amp_route(receiver);
			error = call_output || percent == 0 ? 0 : EIO;
		}
	}
	lck_mtx_unlock(&sound_lock);
	say("voice-audio: route=%s rc=%d\n", receiver ? "receiver" : "speaker", error);
	return error;
}

bool
munch_call_route_healthy(void)
{
	lck_mtx_lock(&sound_lock);
	bool ok = !stopping && (!call_output || amp_healthy());
	lck_mtx_unlock(&sound_lock);
	return ok;
}

void
munch_call_route_quiet(void)
{
	lck_mtx_lock(&sound_lock);
	if (call_media_closed && !stopping) {
		amp_stop();
		call_output = false;
	}
	lck_mtx_unlock(&sound_lock);
}

int
munch_call_route_release(void)
{
	if (!__atomic_load_n(&call_claimed, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	lck_mtx_lock(&sound_lock);
	if (call_media_closed && !stopping && !amp_stop()) {
		lck_mtx_unlock(&sound_lock);
		return EIO;
	}
	call_output = false;
	if (call_switch_taken) {
		put(&tlmm, "receiver switch", GPIO_IO(127), call_switch_io);
		put(&tlmm, "receiver switch", GPIO_CFG(127), call_switch_cfg);
		call_switch_taken = false;
	}
	if (call_mic) {
		hakios_mic_voice_hold(false);
		call_mic = false;
	}
	int error = 0;
	if (call_media_closed && !stopping) {
		if (!stream_off(true)) {
			lck_mtx_unlock(&sound_lock);
			return EIO;
		}
		if (!stream_on()) {
			stream_off(false);
			error = EIO;
		}
		__atomic_store_n(&ring_tail, __atomic_load_n(&ring_head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
		__atomic_store_n(&last_sound_us, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&sound_paused, false, __ATOMIC_RELEASE);
		__atomic_store_n(&hold_started_us, 0, __ATOMIC_RELEASE);
		__atomic_add_fetch(&call_stream_epoch, 1, __ATOMIC_RELEASE);
	}
	call_media_closed = false;
	__atomic_store_n(&call_claimed, false, __ATOMIC_RELEASE);
	lck_mtx_unlock(&sound_lock);
	say("voice-audio: owner voice->media rc=%d\n", error);
	return error;
}
