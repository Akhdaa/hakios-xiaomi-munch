/* SPDX-License-Identifier: BSD-2-Clause
 * Based on xiongnemo/hakios-alioth c370eeb and 0cdc7a6, call audio by @otaviomorais (issue #7).
 * Modem threads publish metadata only. One worker owns APR, the AFE claim and amplifier routing.
 */
#include <sys/hakios.call_route.h>
#include <sys/hakios.munch_call.h>

#define MCA_LOG(format, ...) x55_say("voice-audio: " format, ##__VA_ARGS__)
#define MCA_MAILBOX_PORT 0x103u

static LCK_MTX_DECLARE(mca_lock, &x55_lck_grp);
static struct {
	uint32_t next, generation;
	uint8_t id, line;
	int requested, applied;
	bool muted;
} mca_call;
static bool mca_running, mca_stop;
static uintptr_t mca_pinned_memory;
static uint64_t mca_pinned_dsp;

void
munch_call_status(const uint8_t *calls, unsigned count, unsigned line)
{
	if (munch_call_stage() < 2) return;
	line = line == 2 ? 2 : 1;
	lck_mtx_lock(&mca_lock);
	if (mca_call.generation && mca_call.line != line) goto done;
	for (unsigned i = 0; i < count; i++) {
		const uint8_t *c = calls + i * 7u;
		if (c[1] != 3 || c[5] != 0) continue; /* QMI CONVERSATION, normal voice service */
		if (mca_call.generation && mca_call.id == c[0]) goto done;
		if (++mca_call.next == 0) ++mca_call.next;
		mca_call.generation = mca_call.next;
		mca_call.id = c[0];
		mca_call.line = (uint8_t)line;
		mca_call.requested = mca_call.applied = -1;
		mca_call.muted = false;
		goto done;
	}
	mca_call.generation = 0;
	mca_call.applied = -1;
done:
	lck_mtx_unlock(&mca_lock);
}

void
munch_call_mute(bool mute)
{
	lck_mtx_lock(&mca_lock);
	mca_call.muted = mute;
	lck_mtx_unlock(&mca_lock);
}

static int
mca_route_sysctl(__unused struct sysctl_oid *oid, __unused void *arg1, __unused int arg2, struct sysctl_req *req)
{
	if (!mca_route_enabled()) return ENOTSUP;
	lck_mtx_lock(&mca_lock);
	struct hakios_call_route route = {mca_call.generation, mca_call.applied};
	lck_mtx_unlock(&mca_lock);
	if (req->newptr == USER_ADDR_NULL) return SYSCTL_OUT(req, &route, sizeof(route));
	if (req->newlen != sizeof(route)) return EINVAL;
	int error = SYSCTL_IN(req, &route, sizeof(route));
	if (error) return error;
	if (route.route != MUNCH_CALL_RECEIVER && route.route != MUNCH_CALL_SPEAKER) return EINVAL;
	lck_mtx_lock(&mca_lock);
	if (!route.generation || route.generation != mca_call.generation || mca_call.applied < 0) {
		error = EAGAIN;
	} else {
		mca_call.requested = route.route;
	}
	lck_mtx_unlock(&mca_lock);
	return error;
}

SYSCTL_PROC(_kern_hakios, OID_AUTO, call_audio_route,
    CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, 0, 0,
    mca_route_sysctl, "S,hakios_call_route", "Active cellular call output");

struct mca_reply {
	uint16_t port;
	uint32_t bytes;
	uint8_t data[64];
};

static int
munch_call_apr(uint8_t service, uint16_t source, uint16_t destination, uint32_t opcode,
    const void *data, uint32_t length, struct mca_reply *reply)
{
	struct hakios_apr_answer answer = {0};
	if (!hakios_adsp_apr_ports(service, source, destination, 0, opcode, data, length, 600, &answer)) {
		MCA_LOG("APR service=%u opcode=%#x timeout\n", service, opcode);
		return ETIMEDOUT;
	}
	reply->port = answer.port;
	if (opcode == 0x11378 && answer.opcode == 0x11379) {
		reply->bytes = MIN(answer.length, sizeof(reply->data));
		memcpy(reply->data, answer.words, reply->bytes);
		return 0;
	}
	if (answer.opcode != 0x110e8 || answer.length < 8 || answer.words[0] != opcode) return EPROTO;
	if (answer.words[1] != 0) {
		MCA_LOG("APR service=%u opcode=%#x dsp=%u\n", service, opcode, answer.words[1]);
		return EIO;
	}
	return 0;
}

#include "munch_call_session.inc"

static void
mca_worker(__unused void *arg, __unused wait_result_t result)
{
	uint32_t attempted = 0;
	bool fault = false, muted = true;
	const unsigned stage = munch_call_stage();
	const struct mca_options options = mca_options_read();
	const unsigned volume = options.volume;


	/* The mailbox is set up as soon as the link is (alioth's voice_mailbox_early=1, which call audio needs). The DSP may
	 * not answer yet: as alioth's full8, try again about once a second, up to 60 attempts, and once more when a call
	 * starts; a failed attempt no longer leaves the worker idle until reboot. */
	bool mailbox_ready = false;
	unsigned mailbox_attempts = 0;
	uint64_t mailbox_next = 0;
	uint32_t mailbox_call = 0;
	int error = 0;
	while (!__atomic_load_n(&mca_stop, __ATOMIC_ACQUIRE)) {
		lck_mtx_lock(&mca_lock);
		typeof(mca_call) call = mca_call;
		lck_mtx_unlock(&mca_lock);
		error = 0;
		const bool call_try = stage >= 2 && call.generation && call.generation != attempted && call.generation != mailbox_call;
		if (!mailbox_ready && (call_try || (mailbox_attempts < 60 && mach_absolute_time() >= mailbox_next))) {
			if (call_try) mailbox_call = call.generation;
			struct mca_reply mailbox;
			error = munch_call_apr(9, MCA_MAILBOX_PORT, 0, 0x1333b, &voice_mailbox_config,
			    sizeof(voice_mailbox_config), &mailbox);
			mailbox_attempts++;
			mailbox_ready = error == 0;
			if (mailbox_ready || mailbox_attempts <= 3 || mailbox_attempts % 10 == 0 || mailbox_attempts == 60) {
				MCA_LOG("mailbox attempt %u rc=%d stage=%u\n", mailbox_attempts, error, stage);
			}
			nanoseconds_to_absolutetime(NSEC_PER_SEC, &mailbox_next);
			mailbox_next += mach_absolute_time();
			error = 0;
		}
		if (stage >= 2 && !fault && mailbox_ready && call.generation != attempted) {
			if (mca_session.route) munch_call_route_quiet();
			error = mca_session_stop();
			attempted = call.generation;
			if (error) fault = true;
			if (!error && attempted) {
				uint32_t rate = 0;
				uint16_t format = 0;
				if (stage == 3 && !hakios_sound_voice_format(&rate, &format)) {
					delay_for_interval(20, NSEC_PER_MSEC);
					attempted = 0;
					continue;
				}
				struct mca_config cfg = {
					.vsid = options.vsid ? options.vsid : call.line == 2 ? 0x11dc5000 : 0x11c05000,
					.tx_topology = 0x10f70, .rx_topology = 0x10f77,
					.cvp_version = options.cvp, .volume_steps = 5, .stage = stage,
					.rate = rate, .bits = format == 2 ? 16 : 24,
				};
				enum munch_call_route route = options.route == 1 ? MUNCH_CALL_SPEAKER : MUNCH_CALL_RECEIVER;
				muted = call.muted;
				error = mca_session_start(cfg, route, muted, volume, hakios_munch_amp_call_gain(options.below));
				if (error) {
					if (mca_session.route) munch_call_route_quiet();
					fault = mca_session_stop() != 0;
				}
			}
			MCA_LOG("session %u rc=%d\n", attempted, error);
		} else if (mca_session.started && !fault) {
			if (call.requested >= 0 && call.requested != (int)mca_session.output) {
				error = munch_call_route_set((enum munch_call_route)call.requested, volume);
				if (!error) mca_session.output = (enum munch_call_route)call.requested;
			}
			if (!error && call.muted != muted) {
				error = mca_set_mute(call.muted);
				if (!error) muted = call.muted;
			}
			if (error || !munch_call_route_healthy()) {
				munch_call_route_quiet();
				fault = mca_session_stop() != 0;
			}
		}
		lck_mtx_lock(&mca_lock);
		if (mca_call.generation == attempted) {
			mca_call.applied = mca_session.started && !error && !fault && attempted ? (int)mca_session.output : -1;
		}
		lck_mtx_unlock(&mca_lock);
		delay_for_interval(20, NSEC_PER_MSEC);
	}
	if (mca_session.route) munch_call_route_quiet();
	error = mca_session_stop();
	MCA_LOG("link shutdown rc=%d\n", error);
	__atomic_store_n(&mca_running, false, __ATOMIC_RELEASE);
	thread_terminate(current_thread());
}

static uint64_t
mca_impl1_mailbox(uintptr_t memory)
{
	uint64_t modem = voice_mailbox_config.modem;
	if (voice_mailbox_memory != memory || modem == 0) {
		if (!hakios_munch_modem_map(memory, HAKIOS_VOICE_MAILBOX_BYTES, HAKIOS_VOICE_MAILBOX_BYTES, &modem)) return 0;
		voice_mailbox_memory = memory;
	}
	return modem;
}

void
munch_call_link(bool satellite, uint64_t (*map_mailbox)(uintptr_t))
{
	thread_t thread;
	if (!munch_call_stage() || (munch_call_sat_enabled() && !satellite) ||
	    __atomic_load_n(&mca_running, __ATOMIC_ACQUIRE) || mca_session.route || mca_session.unknown ||
	    hakios_adsp_apr_ports == NULL || hakios_audio_voice_mailbox == NULL) {
		return;
	}
	if (!mca_pinned_memory) {
		if (!hakios_audio_voice_mailbox(&mca_pinned_memory, &mca_pinned_dsp)) return;
		/* Firmware can retain this mapping after an APR timeout. Pin it until reboot. */
		for (uintptr_t addr = mca_pinned_memory; addr < mca_pinned_memory + HAKIOS_VOICE_MAILBOX_BYTES; addr += 64) {
			__asm__ volatile ("dc civac, %0" : : "r" (addr) : "memory");
		}
		__asm__ volatile ("dsb sy" ::: "memory");
	}
	uint64_t modem = map_mailbox(mca_pinned_memory);
	if (!modem) return;
	voice_mailbox_config.adsp = mca_pinned_dsp;
	voice_mailbox_config.modem = modem;
	voice_mailbox_config.bytes = HAKIOS_VOICE_MAILBOX_BYTES;
	__atomic_store_n(&mca_stop, false, __ATOMIC_RELEASE);
	__atomic_store_n(&mca_running, true, __ATOMIC_RELEASE);
	if (kernel_thread_start(mca_worker, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		__atomic_store_n(&mca_running, false, __ATOMIC_RELEASE);
	}
}

void
munch_call_link_down(void)
{
	if (!munch_call_stage()) return;
	lck_mtx_lock(&mca_lock);
	mca_call.generation = 0;
	mca_call.applied = -1;
	lck_mtx_unlock(&mca_lock);
	__atomic_store_n(&mca_stop, true, __ATOMIC_RELEASE);
	while (__atomic_load_n(&mca_running, __ATOMIC_ACQUIRE)) {
		delay_for_interval(10, NSEC_PER_MSEC);
	}
}
