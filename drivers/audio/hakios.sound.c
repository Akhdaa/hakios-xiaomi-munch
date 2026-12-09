/* Voice PCM playback follows JopangJovan/hackios-xnu-kernel-umi (APSL 2.0), on Munch TFA9874. */
/* Ported from xiongnemo/hakios-alioth 32a63cf (devices/redmi-k40/overlays/xnu/files/bsd/dev/hakios.sound.c), APSL 2.0. */
/*
 * Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/xnu/files/bsd/dev/hakios.sound.c), APSL 2.0.
 *
 * The phone's sound, step 3: what the audio DSP's services are told so that the speakers play.
 * Every address and number below belongs to the POCO X5 Pro (redwood), unless said to be the
 * POCO F4's (munch: "the phones" below), and nothing here happens unless boot-arg sound=N asks for
 * it, with adsp=1 (hakios.adsp.c), which starts the DSP and calls hakios_sound_dsp_up() once its
 * audio services are up.
 *
 * Under Android the speakers' sound goes from the audio server through three of the DSP's
 * services: ASM, a stream the samples are written into; ADM, the matrix that routes a stream to
 * a device path ("COPP"); and AFE, the port at the SoC's interface. The two amplifiers
 * (hakios.speaker.c) sit on the primary TDM interface, which the DSP runs: Android's
 * PRI_TDM_RX_0, AFE port 0x9000 in group 0x9100 (with 0x9002, unused). The samples themselves
 * lie in memory of ours that the DSP reads through the application processors' SMMU, as
 * stream 0x1801 (Android: qcom,msm-audio-ion, iommus <&apps_smmu 0x1801 0>, its addresses from
 * 0x10000000, and the stream's low four bits in bits 32 to 35 of every address the DSP is given:
 * qcom,smmu-sid-mask 0xf, msm_audio_ion.c).
 *
 *   sound=1  the port: the TDM pins to the interface, the interface's bit clock, the group, the
 *            port, started; whether the bit clock and the frame sync then toggle at the pins is
 *            looked at; held for sound_secs (default 3), then everything stopped and put back
 *   sound=2  ... and a stream: our memory shown to the DSP through the SMMU, a device path
 *            (ADM) to the port, an ASM stream routed to it, and a test tone -- 1 kHz at -20 dBFS,
 *            both channels -- written into it for sound_secs (at most 3); the DSP's "written"
 *            events say whether it takes the samples at 48 kHz. The amplifiers stay off.
 *   sound=3  ... and the amplifiers, with the tone playing: set up as Android's driver sets them
 *            up, started once the clock runs, faded in to sound_below eighths of a dB under
 *            Android's own level (default 160: 20 dB under, the least it may be is 0), faded
 *            out and powered down at the end. Audible.
 *   sound=4  what Darwin plays (/dev/hakios-audio, hakios.audio.c), until the run ends: the port
 *            and the stream as above, kept running (silence when Darwin writes nothing); the
 *            amplifiers set up once and powered down, started and faded in (the driver's quick
 *            fade) whenever a write is not silence, stopped after amp_hold_ms of silence (default
 *            3000, range 1000..600000). amp_lead_ms sets the minimum time to hold the first sound
 *            (default 0, capped at 200) while the amplifiers start. amp_look_ms controls the
 *            health polling interval while playing (default 200, range 20..5000). Their
 *            level is what is set on the plug-in's volume control (ioctl HAKIOS_AUDIO_SET_VOLUME):
 *            so far under sound_below, which stays the loudest, and at 0 they stay off. (Darwin sets
 *            that control only once, to the top, and applies its volume to the samples itself --
 *            see userland/src/audio_plugin.c --; at its volume 0 it writes silence, and the
 *            amplifiers stay off for that too.) On their way the samples go through the speakers'
 *            guard (hakios.guard.c), in place of the DSP's speaker protection that Android has:
 *            sound_gain eighths of a dB of gain (default and most 96, 12 dB: Darwin's own processing
 *            keeps its top that far under full scale), a high-pass filter, three averages of the
 *            power at the speakers and a peak limiter. sound_guard_as=N, for a test: the guard
 *            reckons the amplifiers N eighths of a dB under Android's level (louder than they are)
 *            and holds back as it would there -- with sound_below=720 (the amplifiers at -90 dB)
 *            what it does at the loudest can be seen in the log and the recording without a sound.
 *
 * The numbers are Android's own, from the phone's live device tree (qcom,msm-dai-tdm-pri-rx and
 * its port, the pins pri_tdm_*_active), its mixer paths (the speaker: PRI_TDM_RX_0 at 48 kHz,
 * two channels, S32_LE) and its kernel (Xiaomi's hakios-s-oss, techpack/audio: asoc/lahaina.c,
 * asoc/msm-dai-q6-v2.c, dsp/q6afe.c, dsp/q6adm.c, dsp/q6asm.c):
 *   - the bit clock: the interface's internal one (clock 0x200, "PRI_TDM_IBIT"), attribute 4
 *     ("invert, couple no", msm-dai-q6-v2.c's default; the tree names none), at 48000 x 32 bits x
 *     2 slots = 3.072 MHz -- the machine driver sets that rate itself (lahaina.c, which on redwood
 *     halves its four slots to two: "Using default tdm max slot: 4" in Android's log), not the
 *     tree's 1.536 MHz
 *   - the group: ports 0x9000 and 0x9002, two 32-bit slots, mask 3, 48 kHz
 *   - the port: two channels of 32 bits at 48 kHz, linear PCM; sync mode 0, sync source 1, data
 *     out 0, inverted sync 1, data delay 1; slot mapping: channels at byte offsets 0 and 4 (slot
 *     0, the amplifier at 0x35; slot 1, the one at 0x34), MSB-aligned
 *   - the pins: GPIO 97 (bit clock) and 100 (frame sync) function mi2s0, 8 mA, no pull, output
 *     high; 98 and 99 (data in and out) function mi2s0, 8 mA, no pull (pinctrl-yupik.c: function
 *     1 for all four)
 *   - the path: ADM's device open (version 5) for playback to port 0x9000 with no processing
 *     (topology 0x10312), two channels, 24 bits, 48 kHz; the stream: ASM session 1, stream 1,
 *     opened for writing linear PCM of 16 bits, no processing (0x10c68), routed to that path
 *
 * What is started is stopped, and what is written is put back, when the time is over -- or, if
 * the DSP is to be shut down earlier (the run's end), before that (hakios_sound_dsp_down()).
 * The amplifiers are powered down on a panic's way out (hakios_sound_quiesce()).
 *
 * Message layouts: the files above, and Linux's sound/soc/qcom/qdsp6/ (q6afe.c, q6adm.c,
 * q6asm.c); the SMMU: hakios.wifi.c, which does the same for the Wi-Fi's stream.
 */
#include <sys/hakios.idle.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/hakios.version.h>
#include <sys/hakios.audio.h>
#include <sys/hakios.input.h>
#include <vm/vm_kern.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern void ml_io_unmap(vm_offset_t addr, vm_size_t size);
extern uint64_t kvtophys(vm_offset_t va);
extern kern_return_t thread_terminate(thread_t thread);
extern void loader_log_putc(char c);

/* The SMMU's match registers and contexts are found free and taken by the Wi-Fi's start as well (hakios.wifi.c). */
extern lck_mtx_t hakios_smmu_lock;

static LCK_GRP_DECLARE(sound_lock_group, "hakios-sound");
static LCK_MTX_DECLARE(sound_lock, &sound_lock_group);  /* the path being set up or taken down */

static uint32_t level, seconds = 3, below = 240, pause_ms = 1000, gain = HAKIOS_GUARD_MAX_GAIN;
static uint32_t guard_as = UINT32_MAX;  /* boot-arg sound_guard_as=N: the guard reckons the amplifiers at most N under (a test) */
static char last_write[96] = "nothing written";

/* ---- what is said: to the loader's log as well, as it happens ---------------------------------------- */

static int say(const char *format, ...) __printflike(1, 2);

static int
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	printf("%s", line);
	return length;
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static uint64_t
now_us(void)
{
	uint64_t nanoseconds;

	absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
	return nanoseconds / 1000;
}

/* The time of day (UTC, as the host gave it: boot-arg epoch) and since the kernel began, for whoever listens. */
static void
say_when(const char *what)
{
	clock_sec_t secs;
	clock_usec_t usecs;
	uint64_t up = now_us();

	clock_get_calendar_microtime(&secs, &usecs);
	say("sound: %s at %02lu:%02lu:%02lu.%01u UTC (%llu.%01llu s after the kernel began)\n", what, (unsigned long)(secs / 3600 % 24),
	    (unsigned long)(secs / 60 % 60), (unsigned long)(secs % 60), (unsigned)(usecs / 100000), up / 1000000, up / 100000 % 10);
}

/* Time for the loader to note what has just been said, before something not yet seen to be harmless. */
static void
announce(const char *what)
{
	say("sound: %s\n", what);
	if (pause_ms) {
		sleep_ms(pause_ms);
	}
}

static uint32_t __attribute__((noinline))
rd(vm_offset_t address)
{
	uint32_t value;

	__asm__ volatile ("ldr %w0, [%1]" : "=r" (value) : "r" (address) : "memory");
	return value;
}

static void __attribute__((noinline))
wr(vm_offset_t address, uint32_t value)
{
	__asm__ volatile ("str %w0, [%1]" : : "r" (value), "r" (address) : "memory");
}

struct block {
	const char *name;
	uint32_t phys, size;
	vm_offset_t base;
};

static uint32_t
get(struct block *b, const char *name, uint32_t offset)
{
	uint32_t value;

	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	value = rd(b->base + offset);
	say("sound: %s %s (%#x) = %#x\n", b->name, name, b->phys + offset, value);
	return value;
}

static void
put(struct block *b, const char *name, uint32_t offset, uint32_t value)
{
	if (b->base == 0) {
		b->base = ml_io_map(b->phys, b->size);
	}
	say("sound: about to write %s %s at %#x: %#x\n", b->name, name, b->phys + offset, value);
	snprintf(last_write, sizeof(last_write), "wrote %#x to %s %s at %#x", value, b->name, name, b->phys + offset);
	wr(b->base + offset, value);
}

/* ---- the phones, and their pins ------------------------------------------------------------------- */

static struct block tlmm = { "pin controller", 0x0f100000, 0x100000 };
#define GPIO_CFG(n)             (0x1000u * (n))         /* [1:0] pull, [5:2] function, [8:6] drive (mA / 2 - 1), [9] output */
#define GPIO_IO(n)              (0x1000u * (n) + 4)     /* bit 0 in, bit 1 out */
#define CFG_FUNCTION(n)         ((n) << 2)
#define CFG_MI2S0               CFG_FUNCTION(1)
#define CFG_8MA                 (3u << 6)
#define CFG_OUTPUT              (1u << 9)

/*
 * The POCO F4 (munch, hw=munch) has its two amplifiers (NXP TFA9874s, hakios_munch_speaker.c) on
 * the third MI2S interface, not on a TDM group: Android's TERT_MI2S_RX, AFE port 0x1004
 * (msm-dai-q6-mi2s.2). Its numbers are its own kernel's (techpack/audio: asoc/kona.c, the
 * interface, two channels, and its clock TER_MI2S_IBIT, 0x104, "couple no". kona.c's default is
 * 48 kHz S16_LE, but Android's mixer paths (mixer_paths_overlay_static.xml) set the port to KHZ_96
 * and S32_LE, and the amplifiers' registers read while it plays are those: 96000 x 2 x 32 = 6.144 MHz.
 * At 48 kHz they said they were operating and nothing at all was heard, the bits on their pin or not;
 * asoc/msm-dai-q6-v2.c, the I2S configuration: the data line the device
 * tree gives the playback, qcom,msm-mi2s-rx-lines = <2>: SD1, stereo, the word select ours) and
 * its live device tree's (tert_mi2s_*_active: GPIO 133 bit clock and 135 word select, function 1;
 * 134 data 0, function 1; 137 data 1, function 3 -- pinctrl-kona.c --; all 8 mA, no pull). The DSP
 * sees our memory there as it does on redwood (qcom,msm-audio-ion: stream 0x1801 of the SMMU at
 * 0x15000000, addresses from 0x10000000). Of munch, the levels up to `levels' are written: its
 * amplifiers are not driven yet.
 */
struct sound_pin {
	unsigned pin;
	const char *name;
	uint32_t cfg, io;               /* Android's active state */
};

static const struct sound_pin hakios_pins[] = {
	{ 97, "gpio97 (bit clock)", CFG_MI2S0 | CFG_8MA | CFG_OUTPUT, 2 },
	{ 100, "gpio100 (frame sync)", CFG_MI2S0 | CFG_8MA | CFG_OUTPUT, 2 },
	{ 98, "gpio98 (data in)", CFG_MI2S0 | CFG_8MA, 0 },
	{ 99, "gpio99 (data out)", CFG_MI2S0 | CFG_8MA, 0 },
};

static const struct sound_pin munch_pins[] = {
	{ 133, "gpio133 (bit clock)", CFG_FUNCTION(1) | CFG_8MA, 0 },
	{ 135, "gpio135 (word select)", CFG_FUNCTION(1) | CFG_8MA, 0 },
	{ 134, "gpio134 (data 0, from the amplifiers)", CFG_FUNCTION(1) | CFG_8MA, 0 },
	{ 137, "gpio137 (data 1, to the amplifiers)", CFG_FUNCTION(3) | CFG_8MA, 0 },
};

struct sound_board {
	const char *name;
	uint32_t levels;                /* the highest sound=N written for this phone */
	bool tdm;                       /* a TDM group and port (redwood), or an I2S port (munch) */
	uint16_t port;
	uint32_t clock, clock_hz;
	uint16_t clock_attribute;
	uint16_t adm_bits;
	const char *what_port, *what_clock, *what_pins;
	const struct sound_pin *pins;   /* the bit clock first, then the frame sync */
	unsigned pin_count;
	bool tfa;                       /* the amplifiers: NXP TFA9874s (hakios_munch_amp.c), or Awinic AW88261s (hakios_speaker.c) */
	const char *amp_file, *amp_file_android;        /* their configuration in /fw, and where Android has it */
};

static const struct sound_board board_redwood = {
	.name = "redwood", .levels = 4, .tdm = true, .port = 0x9000, .clock = 0x200, .clock_hz = 48000 * 32 * 2,
	.clock_attribute = 4, .adm_bits = 24,
	.what_port = "the port 0x9000 (PRI_TDM_RX_0)", .what_clock = "the TDM bit clock (0x200) at 3.072 MHz",
	.what_pins = "the TDM pins (GPIO 97 to 100)", .pins = hakios_pins, .pin_count = 4,
	.tfa = false, .amp_file = "aw882xx_acf.bin", .amp_file_android = "/vendor/etc/aw882xx_acf.bin",
};

static struct sound_board board_munch = {
	.name = "munch", .levels = 4, .tdm = false, .port = 0x1004, .clock = 0x104, .clock_hz = 48000 * 2 * 32,
	.clock_attribute = 1, .adm_bits = 24,
	.what_port = "the port 0x1004 (TERT_MI2S_RX)", .what_clock = "the MI2S bit clock (0x104)",
	.what_pins = "the MI2S pins (GPIO 133, 135, 134, 137)", .pins = munch_pins, .pin_count = 4,
	.tfa = true, .amp_file = "tfa98xx.cnt", .amp_file_android = "/vendor/firmware/tfa98xx.cnt",
};

static const struct sound_board *board = &board_redwood;
static uint32_t i2s_bits = 32;                  /* munch, boot-arg sound_bits=16 or 32: the width of the interface's slots */
static uint32_t port_rate = 48000;              /* the port's and the device path's; the stream stays at RATE, the DSP resamples */

/* The amplifiers, whichever the phone has (sys/hakios.audio.h). */
static bool
amp_prepare(const uint8_t *file, uint64_t size)
{
	return board->tfa ? hakios_munch_amp_prepare(file, size) : hakios_speaker_prepare(file, size);
}

static bool
amp_start(void)
{
	return board->tfa ? hakios_munch_amp_start() : hakios_speaker_start();
}

static bool
amp_volume(uint32_t level_below, uint32_t step_ms)
{
	return board->tfa ? hakios_munch_amp_volume(level_below, step_ms) : hakios_speaker_volume(level_below, step_ms);
}

static bool
amp_healthy(void)
{
	return board->tfa ? hakios_munch_amp_healthy() : hakios_speaker_healthy();
}

static bool
amp_stop(void)
{
	if (board->tfa) {
		return hakios_munch_amp_stop();
	}
	hakios_speaker_stop();
	return true;
}

/* (munch's amplifiers report no temperature to reckon a reduction from: none is asked for) */
static uint32_t
amp_monitor(bool tell)
{
	return board->tfa ? 0 : hakios_speaker_monitor(tell);
}

/* munch's volume is put on the samples (hakios_munch_amp.c): the TFA9874s have none that Android uses. */
static void
amp_scale(int16_t *frames, uint32_t count)
{
	if (board->tfa) {
		hakios_munch_amp_scale(frames, count);
	}
}

#define MAX_PINS                4
static uint32_t found_cfg[MAX_PINS], found_io[MAX_PINS];
static bool pins_taken;

static void
pins_on(void)
{
	const struct sound_pin *pins = board->pins;

	for (unsigned i = 0; i < board->pin_count; i++) {
		found_cfg[i] = get(&tlmm, pins[i].name, GPIO_CFG(pins[i].pin));
		found_io[i] = get(&tlmm, pins[i].name, GPIO_IO(pins[i].pin));
	}
	pins_taken = true;
	for (unsigned i = 0; i < board->pin_count; i++) {
		put(&tlmm, pins[i].name, GPIO_IO(pins[i].pin), pins[i].io);
		put(&tlmm, pins[i].name, GPIO_CFG(pins[i].pin), pins[i].cfg);
	}
}

static void
pins_off(void)
{
	const struct sound_pin *pins = board->pins;

	if (!pins_taken) {
		return;
	}
	for (unsigned i = 0; i < board->pin_count; i++) {
		put(&tlmm, pins[i].name, GPIO_CFG(pins[i].pin), found_cfg[i]);
		put(&tlmm, pins[i].name, GPIO_IO(pins[i].pin), found_io[i] & 2);
		get(&tlmm, pins[i].name, GPIO_CFG(pins[i].pin));
	}
	pins_taken = false;
}

/* Whether a pin toggles: read many times as fast as it goes. */
static void
pin_activity(unsigned pin, const char *name, uint32_t *changes, uint32_t *ones)
{
	uint32_t last = rd(tlmm.base + GPIO_IO(pin)) & 1, reads = 20000;
	uint64_t began = now_us();

	*changes = *ones = 0;
	for (uint32_t i = 0; i < reads; i++) {
		uint32_t now = rd(tlmm.base + GPIO_IO(pin)) & 1;

		*changes += now != last;
		*ones += now;
		last = now;
	}
	say("sound: %s: %u changes and %u ones in %u reads (%llu us)\n", name, *changes, *ones, reads, now_us() - began);
}

/* ---- APR ------------------------------------------------------------------------------------------- */

#define APR_SVC_AFE             4
#define APR_SVC_ASM             7
#define APR_SVC_ADM             8
#define APR_BASIC_RSP_RESULT    0x000110e8u
#define APR_WAIT_MS             1000

static const char *
dsp_error(uint32_t status)
{
	static const char *const names[] = { "ok", "failed", "bad parameter", "unsupported", "version", "unexpected", "panic",
		                             "no resource", "bad handle", "already", "not ready", "pending", "busy", "aborted",
		                             "preempted", "continue", "immediate", "not implemented", "need more", "no memory",
		                             "not there" };

	return status < sizeof(names) / sizeof(names[0]) ? names[status] : "an error this does not know";
}

/*
 * One command, its answer waited for: true if the answer is the basic one with status 0, or the
 * opcode `wanted' (then in *answer).
 */
static bool
command(const char *what, uint8_t service, uint16_t port, uint32_t opcode, const void *payload, uint32_t length, uint32_t wanted,
    struct hakios_apr_answer *answer)
{
	struct hakios_apr_answer local;

	if (answer == NULL) {
		answer = &local;
	}
	snprintf(last_write, sizeof(last_write), "sent %s (opcode %#x)", what, opcode);
	if (!hakios_adsp_apr(service, port, 0, opcode, payload, length, APR_WAIT_MS, answer)) {
		say("sound: %s (opcode %#x to service %u, port %#x): NO ANSWER\n", what, opcode, service, port);
		return false;
	}
	if (answer->opcode == APR_BASIC_RSP_RESULT && answer->words[0] == opcode) {
		say("sound: %s: %s%s\n", what, answer->words[1] == 0 ? "done" : "REFUSED: ", answer->words[1] == 0 ? "" :
		    dsp_error(answer->words[1]));
		return answer->words[1] == 0 && wanted == 0;
	}
	if (wanted != 0 && answer->opcode == wanted) {
		return true;
	}
	say("sound: %s: an answer not expected: opcode %#x, %u bytes: %#x %#x\n", what, answer->opcode, answer->length,
	    answer->words[0], answer->words[1]);
	return false;
}

/* ---- AFE: the port ---------------------------------------------------------------------------------- */

#define AFE_PORT_CMD_DEVICE_START               0x000100e5u
#define AFE_PORT_CMD_DEVICE_STOP                0x000100e6u
#define AFE_PORT_CMD_SET_PARAM_V2               0x000100efu
#define AFE_SVC_CMD_SET_PARAM                   0x000100f3u
#define AFE_MODULE_AUDIO_DEV_INTERFACE          0x0001020cu
#define AFE_PARAM_ID_TDM_CONFIG                 0x0001029du
#define AFE_MODULE_TDM                          0x0001028au
#define AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG   0x00010297u
#define AFE_MODULE_GROUP_DEVICE                 0x00010254u
#define AFE_PARAM_ID_GROUP_DEVICE_ENABLE        0x00010256u
#define AFE_PARAM_ID_GROUP_DEVICE_TDM_CONFIG    0x0001029eu
#define AFE_MODULE_CLOCK_SET                    0x0001028fu
#define AFE_PARAM_ID_CLOCK_SET                  0x00010290u
#define AFE_PARAM_ID_I2S_CONFIG                 0x0001020du

#define GROUP                   0x9100          /* PRI_TDM_RX */
#define GROUP_OTHER_PORT        0x9002
#define PORT_INVALID            0xffff
#define RATE                    48000
#define SLOTS                   2
#define SLOT_BITS               32
#define PORT_BITS               32              /* the mixer path's S32_LE */
#define I2S_BITS                32              /* munch: what its amplifiers are set to while Android plays (20=2890 21=c1f1 22=047c) */
#define I2S_LINE_SD1            2
#define I2S_STEREO              1
#define I2S_WORD_SELECT_OURS    1

struct afe_param {
	uint32_t module, param;
	uint16_t size, reserved;
} __attribute__((packed));

struct afe_clock_set {
	uint32_t version, id, hz;
	uint16_t attribute, root;
	uint32_t enable;
} __attribute__((packed));

struct afe_group_tdm {
	uint32_t version;
	uint16_t group, reserved;
	uint16_t ports[8];
	uint32_t channels, rate, bits;
	uint16_t slots, slot_bits;
	uint32_t slot_mask;
} __attribute__((packed));

struct afe_group_enable {
	uint16_t group, enable;
} __attribute__((packed));

struct afe_tdm {
	uint32_t version, channels, rate, bits;
	uint16_t data_format, sync_mode, sync_source, slots, data_out, invert_sync, data_delay, slot_bits;
	uint32_t slot_mask;
} __attribute__((packed));

struct afe_i2s {
	uint32_t version;
	uint16_t bits, lines, stereo, word_select;
	uint32_t rate;
	uint16_t data_format, reserved;
} __attribute__((packed));

struct afe_slot_mapping {
	uint32_t version;
	uint16_t channels, bits;
	uint32_t align;
	uint16_t offsets[8];
} __attribute__((packed));

/* A parameter for the AFE as a whole (its clocks, its groups): in the packet, not in shared memory. */
static bool
afe_service_param(const char *what, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	uint32_t *head = (uint32_t *)packet;
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	head[0] = (uint32_t)sizeof(*p) + size;          /* payload size; address 0 and handle 0: in band */
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(packet + 16 + sizeof(*p), data, size);
	return command(what, APR_SVC_AFE, 0, AFE_SVC_CMD_SET_PARAM, packet, 16 + (uint32_t)sizeof(*p) + size, 0, NULL);
}

/* A parameter of the port. */
static bool
afe_port_param(const char *what, uint32_t module, uint32_t param, const void *data, uint16_t size)
{
	uint8_t packet[16 + sizeof(struct afe_param) + 64];
	struct afe_param *p = (struct afe_param *)(packet + 16);

	bzero(packet, sizeof(packet));
	*(uint16_t *)packet = board->port;
	*(uint16_t *)(packet + 2) = (uint16_t)(sizeof(*p) + size);
	p->module = module;
	p->param = param;
	p->size = size;
	memcpy(packet + 16 + sizeof(*p), data, size);
	return command(what, APR_SVC_AFE, 0, AFE_PORT_CMD_SET_PARAM_V2, packet, 16 + (uint32_t)sizeof(*p) + size, 0, NULL);
}

static bool clock_on, group_on, port_on;

static bool
afe_clock(bool on)
{
	struct afe_clock_set clock = { 1, board->clock, board->clock_hz, board->clock_attribute, 0, on };
	char what[96];

	snprintf(what, sizeof(what), "%s, %s", board->what_clock, on ? "on" : "off");
	return afe_service_param(what, AFE_MODULE_CLOCK_SET, AFE_PARAM_ID_CLOCK_SET, &clock, sizeof(clock));
}

static bool
afe_on(void)
{
	struct afe_group_tdm group = {
		.version = 1, .group = GROUP, .ports = { board->port, GROUP_OTHER_PORT, PORT_INVALID, PORT_INVALID, PORT_INVALID,
		                                         PORT_INVALID, PORT_INVALID, PORT_INVALID },
		.channels = SLOTS, .rate = RATE, .bits = SLOT_BITS, .slots = SLOTS, .slot_bits = SLOT_BITS, .slot_mask = 3,
	};
	struct afe_group_enable enable = { GROUP, 1 };
	struct afe_tdm tdm = {
		.version = 1, .channels = 2, .rate = RATE, .bits = PORT_BITS, .data_format = 0, .sync_mode = 0, .sync_source = 1,
		.slots = SLOTS, .data_out = 0, .invert_sync = 1, .data_delay = 1, .slot_bits = SLOT_BITS, .slot_mask = 3,
	};
	struct afe_slot_mapping mapping = { .version = 1, .channels = 2, .bits = PORT_BITS, .align = 0,
		                            .offsets = { 0, 4, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff } };
	uint16_t start[2] = { board->port, 0 };

	if (!board->tdm) {
		struct afe_i2s i2s = { 1, (uint16_t)i2s_bits, I2S_LINE_SD1, I2S_STEREO, I2S_WORD_SELECT_OURS, port_rate, 0, 0 };

		announce("the DSP is asked for the MI2S interface's bit clock, the port and its start (AFE)");
		clock_on = afe_clock(true);
		if (!clock_on || !afe_port_param("the port 0x1004: I2S, 2 channels on data line 1 (see the line above for the rate), the word "
		    "select ours", AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_I2S_CONFIG, &i2s, sizeof(i2s))) {
			return false;
		}
		port_on = command("the port 0x1004, started", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0,
		    NULL);
		return port_on;
	}
	announce("the DSP is asked for the TDM interface's bit clock, the group, the port and its start (AFE)");
	clock_on = afe_clock(true);
	if (!clock_on) {
		return false;
	}
	group_on = afe_service_param("the group 0x9100: ports 0x9000 0x9002, 2 slots of 32 bits, 48 kHz", AFE_MODULE_GROUP_DEVICE,
	    AFE_PARAM_ID_GROUP_DEVICE_TDM_CONFIG, &group, sizeof(group)) &&
	    afe_service_param("the group 0x9100, on", AFE_MODULE_GROUP_DEVICE, AFE_PARAM_ID_GROUP_DEVICE_ENABLE, &enable,
	    sizeof(enable));
	if (!group_on) {
		return false;
	}
	if (!afe_port_param("the port 0x9000: 2 channels of 32 bits at 48 kHz in 2 slots, sync 0 1, inverted, delay 1",
	    AFE_MODULE_AUDIO_DEV_INTERFACE, AFE_PARAM_ID_TDM_CONFIG, &tdm, sizeof(tdm)) ||
	    !afe_port_param("the port's slots: channels at bytes 0 and 4", AFE_MODULE_TDM, AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG,
	    &mapping, sizeof(mapping))) {
		return false;
	}
	port_on = command("the port 0x9000, started", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_START, start, sizeof(start), 0, NULL);
	return port_on;
}

static void
afe_off(void)
{
	uint16_t stop[2] = { board->port, 0 };
	struct afe_group_enable disable = { GROUP, 0 };

	if (port_on) {
		command("the port, stopped", APR_SVC_AFE, 0, AFE_PORT_CMD_DEVICE_STOP, stop, sizeof(stop), 0, NULL);
		port_on = false;
	}
	if (group_on) {
		afe_service_param("the group 0x9100, off", AFE_MODULE_GROUP_DEVICE, AFE_PARAM_ID_GROUP_DEVICE_ENABLE, &disable,
		    sizeof(disable));
		group_on = false;
	}
	if (clock_on) {
		afe_clock(false);
		clock_on = false;
	}
}

/* ---- the DSP's view of our memory: stream 0x1801 of the SMMU ------------------------------------------- */

/* sound_reclaim=1  Take over an exact, exclusive translated audio stream. Off by default. */
static struct block apps_smmu = { "apps smmu", 0x15000000, 0x2000 };
static struct block apps_smmu_second = { "apps smmu", 0, 0x1000 };              /* the second page: a word per context */
static struct block apps_smmu_context = { "apps smmu, the audio context", 0, 0x1000 };
#define SMMU_SCR0               0x000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_SGFSR              0x048
#define SMMU_SGFSYNR1           0x054
#define SMMU_SMR(n)             (0x800 + 4 * (n))       /* bit 31 valid, [30:16] mask, [14:0] stream */
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))       /* [17:16] 0 translate 1 bypass 2 fault, [7:0] context */
#define SMMU_CBAR(n)            (4 * (n))
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (0x800 + 4 * (n))
#define SMMU_CBA2R_64_BIT       1
#define SMMU_CB_SCTLR           0x00
#define SMMU_CB_TCR2            0x10
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TTBR1           0x28
#define SMMU_CB_TCR             0x30
#define SMMU_CB_MAIR0           0x38
#define SMMU_CB_MAIR1           0x3c
#define SMMU_CB_FSR             0x58
#define SMMU_CB_FAR             0x60
#define SMMU_CB_FSYNR0          0x68
#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44
#define SMMU_FSR_ALL            0xc00001fe
#define PTE_ADDRESS             0x0000fffffffff000ull
#define AUDIO_PTE               (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)       /* as hakios.wifi.c's */

#define AUDIO_STREAM            0x1801
#define AUDIO_ADDRESSES         0x10000000ull   /* dt: qcom,iommu-dma-addr-pool of qcom,msm-audio-ion */
#define AUDIO_STREAM_BITS       (1ull << 32)    /* the stream's low bits (0x1801 & 0xf), where the DSP takes them from */

#define PERIODS                 8
#define PERIOD_FRAMES           960             /* 20 ms */
#define PERIOD_BYTES            (PERIOD_FRAMES * 4)
#define BUFFER_BYTES            (PERIODS * 4096)        /* a page each */
#define MIC_BYTES               (16 * 4096)             /* the microphones' (hakios.mic.c), behind the periods */
#define SHARED_BYTES            (BUFFER_BYTES + MIC_BYTES)
#define VOICE_MAILBOX_IOVA      (AUDIO_ADDRESSES + HAKIOS_VOICE_MAILBOX_BYTES)
#define VOICE_WORK_IOVA         (VOICE_MAILBOX_IOVA + HAKIOS_VOICE_MAILBOX_BYTES)
#define VOICE_WORK_BYTES        (HAKIOS_VOICE_PCM_BYTES + HAKIOS_VOICE_CAL_BYTES)

static struct {
	bool on, passed;         /* passed: the boot chain lets the stream through untranslated */
	uint32_t page, pages, match, context, old_smr, old_s2cr;
	uint32_t old_cbar, old_cba2r, old_sctlr, old_tcr2, old_tcr;
	uint32_t old_ttbr0_low, old_ttbr0_high, old_ttbr1_low, old_ttbr1_high, old_mair0, old_mair1;
	vm_offset_t tables;             /* three of 4K: the root, one of the second level, one of the third */
} space;
static vm_offset_t buffer;              /* BUFFER_BYTES of ours, the periods (and MIC_BYTES behind them: the microphones') */
static vm_offset_t voice_mailbox, voice_work;
static uint64_t buffer_address;         /* as the DSP is to know it */

static vm_offset_t context_mapping;
static vm_size_t context_mapping_size;

static void
space_unmap_context(void)
{
	if (context_mapping != 0) {
		ml_io_unmap(context_mapping, context_mapping_size);
		context_mapping = apps_smmu_context.base = 0;
	}
}

static bool
space_map_context(void)
{
	apps_smmu_context.phys = apps_smmu.phys + (space.pages + space.context) * space.page;
	vm_offset_t phys = trunc_page(apps_smmu_context.phys);
	vm_offset_t offset = apps_smmu_context.phys - phys;

	context_mapping_size = round_page(offset + apps_smmu_context.size);
	context_mapping = ml_io_map_unmappable(phys, context_mapping_size, VM_WIMG_IO);
	if (context_mapping == 0) {
		return false;
	}
	apps_smmu_context.base = context_mapping + offset;
	return true;
}

static void
space_context_save(void)
{
	space.old_cbar = get(&apps_smmu_second, "cbar", SMMU_CBAR(space.context));
	space.old_cba2r = get(&apps_smmu_second, "cba2r", SMMU_CBA2R(space.context));
	space.old_sctlr = get(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR);
	space.old_tcr2 = get(&apps_smmu_context, "tcr2", SMMU_CB_TCR2);
	space.old_tcr = get(&apps_smmu_context, "tcr", SMMU_CB_TCR);
	space.old_ttbr0_low = get(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0);
	space.old_ttbr0_high = get(&apps_smmu_context, "ttbr0, high", SMMU_CB_TTBR0 + 4);
	space.old_ttbr1_low = get(&apps_smmu_context, "ttbr1, low", SMMU_CB_TTBR1);
	space.old_ttbr1_high = get(&apps_smmu_context, "ttbr1, high", SMMU_CB_TTBR1 + 4);
	space.old_mair0 = get(&apps_smmu_context, "mair0", SMMU_CB_MAIR0);
	space.old_mair1 = get(&apps_smmu_context, "mair1", SMMU_CB_MAIR1);
}

static void
space_context_restore(void)
{
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, 0);
	put(&apps_smmu_context, "tlbiasid", SMMU_CB_TLBIASID, space.context);
	put(&apps_smmu_context, "tlbsync", SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; rd(apps_smmu_context.base + SMMU_CB_TLBSTATUS) & 1; ms++) {
		if (ms == 100) {
			say("sound: the SMMU does not finish forgetting our audio translations before restore\n");
			break;
		}
		sleep_ms(1);
	}
	put(&apps_smmu_context, "tcr2", SMMU_CB_TCR2, space.old_tcr2);
	put(&apps_smmu_context, "tcr", SMMU_CB_TCR, space.old_tcr);
	put(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0, space.old_ttbr0_low);
	put(&apps_smmu_context, "ttbr0, high", SMMU_CB_TTBR0 + 4, space.old_ttbr0_high);
	put(&apps_smmu_context, "ttbr1, low", SMMU_CB_TTBR1, space.old_ttbr1_low);
	put(&apps_smmu_context, "ttbr1, high", SMMU_CB_TTBR1 + 4, space.old_ttbr1_high);
	put(&apps_smmu_context, "mair0", SMMU_CB_MAIR0, space.old_mair0);
	put(&apps_smmu_context, "mair1", SMMU_CB_MAIR1, space.old_mair1);
	put(&apps_smmu_second, "cba2r", SMMU_CBA2R(space.context), space.old_cba2r);
	put(&apps_smmu_second, "cbar", SMMU_CBAR(space.context), space.old_cbar);
	/* Restore the bank and match before allowing the stream to reach either. */
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, space.old_sctlr);
	put(&apps_smmu, "smr", SMMU_SMR(space.match), space.old_smr);
	put(&apps_smmu, "s2cr", SMMU_S2CR(space.match), space.old_s2cr);
	get(&apps_smmu, "smr", SMMU_SMR(space.match));
	get(&apps_smmu, "s2cr", SMMU_S2CR(space.match));
	get(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR);
}

static bool
space_find(void)
{
	bool used[256] = { false };
	uint32_t context_users[256] = { 0 }, covered = 0, covered_match = ~0u, covered_smr = 0, covered_s2cr = 0;
	uint32_t scr0 = get(&apps_smmu, "scr0", SMMU_SCR0), idr0 = get(&apps_smmu, "idr0", SMMU_IDR0);
	uint32_t idr1 = get(&apps_smmu, "idr1", SMMU_IDR1), matches = idr0 & 0xff, contexts = idr1 & 0xff;

	space.passed = false;
	if (scr0 & 1u << 3) {
		say("sound: this SMMU numbers its streams with 16 bits, which nothing here is written for\n");
		return false;
	}
	space.page = idr1 >> 31 ? 0x10000 : 0x1000;
	space.pages = 2u << (idr1 >> 28 & 7);
	if (2 * space.pages * space.page != 0x100000) {
		say("sound: the SMMU says it has 2 x %u pages of %#x bytes, not a megabyte: its contexts are not looked for\n",
		    space.pages, space.page);
		return false;
	}
	if (contexts > space.pages) {
		say("sound: the SMMU advertises more context banks than its context window can hold\n");
		return false;
	}
	apps_smmu_second.phys = apps_smmu.phys + space.page;
	space.match = ~0u;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(apps_smmu.base + SMMU_SMR(n)), s2cr = rd(apps_smmu.base + SMMU_S2CR(n));
		uint32_t stream = smr & 0x7fff, mask = smr >> 16 & 0x7fff;

		if (smr >> 31) {
			used[s2cr & 0xff] = true;
			if ((s2cr >> 16 & 3) == 0) {
				context_users[s2cr & 0xff]++;
			}
			if (((stream ^ AUDIO_STREAM) & ~mask) == 0) {
				say("sound: match register %u covers the audio stream already: stream %#x mask %#x, s2cr %#x\n", n,
				    stream, mask, s2cr);
				covered++;
				covered_match = n;
				covered_smr = smr;
				covered_s2cr = s2cr;
			}
		} else if (space.match == ~0u) {
			space.match = n;
			space.old_smr = smr;
			space.old_s2cr = s2cr;
		}
	}
	if (covered) {
		uint32_t kind = covered_s2cr >> 16 & 3, context = covered_s2cr & 0xff;

		if (covered != 1) {
			say("sound: %u match registers cover the audio stream; it is ambiguous and left alone\n", covered);
			return false;
		}
		if (kind == 1) {
			space.passed = true;
			return true;
		}
		if (kind != 0 || (covered_smr & 0x7fff) != AUDIO_STREAM || (covered_smr >> 16 & 0x7fff) != 0 || context >= contexts) {
			say("sound: the existing match is not an exact translated audio stream; it is left alone\n");
			return false;
		}
		if (context_users[context] != 1) {
			say("sound: audio context %u also serves %u other translated SMMU streams; it is left alone\n", context,
			    context_users[context] - 1);
			return false;
		}
		uint32_t reclaim = 0;

		if (!PE_parse_boot_argn("sound_reclaim", &reclaim, sizeof(reclaim)) || reclaim == 0) {
			say("sound: the translated audio stream is left alone (sound_reclaim is off)\n");
			return false;
		}
		space.match = covered_match;
		space.context = context;
		space.old_smr = covered_smr;
		space.old_s2cr = covered_s2cr;
		if (!space_map_context()) {
			return false;
		}
		say("sound: reclaiming the exact audio-only translated stream in match register %u and context %u; its complete state will be restored "
		    "when audio stops\n", space.match, space.context);
		space_context_save();
		return true;
	}
	if (space.match == ~0u) {
		say("sound: the SMMU has no match register left\n");
		return false;
	}
	/* oosexgang/hakios-xnu-kernel aa962365: acquire a current context on every first use. */
	for (space.context = 0; space.context < contexts; space.context++) {
		if (used[space.context]) {
			continue;
		}
		if (!space_map_context()) {
			return false;
		}
		space_context_save();
		if (!(space.old_sctlr & 1)) {
			say("sound: stream %#x can use match register %u and context %u\n", AUDIO_STREAM, space.match, space.context);
			return true;
		}
		say("sound: context %u is switched on without a stream and is left alone\n", space.context);
		space_unmap_context();
	}
	say("sound: the SMMU has no context left\n");
	return false;
}

static void
space_faults(void)
{
	uint32_t status, global;

	if (!space.on) {
		return;
	}
	status = rd(apps_smmu_context.base + SMMU_CB_FSR);
	global = rd(apps_smmu.base + SMMU_SGFSR);
	if ((status & SMMU_FSR_ALL) == 0 && global == 0) {
		say("sound: the SMMU has refused the DSP nothing (context %u: fsr %#x; sgfsr 0)\n", space.context, status);
		return;
	}
	say("sound: THE SMMU HAS REFUSED A REQUEST: context %u: status %#x, address %#llx, syndrome %#x; the SMMU as a whole: status "
	    "%#x, stream %#x\n", space.context, status, (uint64_t)rd(apps_smmu_context.base + SMMU_CB_FAR + 4) << 32 |
	    rd(apps_smmu_context.base + SMMU_CB_FAR), rd(apps_smmu_context.base + SMMU_CB_FSYNR0), global,
	    rd(apps_smmu.base + SMMU_SGFSYNR1));
}

/* Our buffer behind the DSP's addresses from AUDIO_ADDRESSES on, through a context of ours. */
static bool
space_on(void)
{
	uint64_t *root, *second, *third, table_root;
	uint32_t smr = SMMU_SMR(space.match), s2cr = SMMU_S2CR(space.match), sees = 1u << 31 | AUDIO_STREAM;

	/*
	 * (the page tables are allocated once and reused: this runs at every first user of the DSP's buffers, and nothing frees
	 * the tables, so a new allocation each time would lose 12 KB of wired memory per recording or run)
	 */
	if (space.tables != 0) {
		bzero((void *)space.tables, 3 * 4096);
	} else if (kmem_alloc(kernel_map, &space.tables, 3 * 4096, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		space.tables = 0;
		return false;
	}
	root = (uint64_t *)space.tables;
	second = (uint64_t *)(space.tables + 4096);
	third = (uint64_t *)(space.tables + 8192);
	root[AUDIO_ADDRESSES >> 30 & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
	second[AUDIO_ADDRESSES >> 21 & 0x1ff] = kvtophys((vm_offset_t)third) | 3;
	for (unsigned page = 0; page < SHARED_BYTES / 4096; page++) {
		third[(AUDIO_ADDRESSES >> 12 & 0x1ff) + page] = kvtophys(buffer + 4096 * page) | AUDIO_PTE;
	}
	if (voice_mailbox != 0) {
		uint64_t physical = kvtophys(voice_mailbox);
		for (unsigned page = 0; page < HAKIOS_VOICE_MAILBOX_BYTES / 4096; page++) {
			third[(VOICE_MAILBOX_IOVA >> 12 & 0x1ff) + page] = (physical + 4096 * page) | AUDIO_PTE;
		}
	}
	if (voice_work != 0) {
		uint64_t physical = kvtophys(voice_work);
		for (unsigned page = 0; page < VOICE_WORK_BYTES / 4096; page++) {
			third[(VOICE_WORK_IOVA >> 12 & 0x1ff) + page] = (physical + 4096 * page) | AUDIO_PTE;
		}
	}
	for (vm_offset_t line = space.tables; line < space.tables + 3 * 4096; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	table_root = kvtophys(space.tables) | (uint64_t)space.context << 48;
	say("sound: THE SMMU IS ABOUT TO BE WRITTEN: context %u gets page tables of ours (root %#llx) for the %u KB of the periods and the microphones' "
	    "at %#llx, and match register %u sends stream %#x through it\n", space.context, table_root & PTE_ADDRESS,
	    SHARED_BYTES / 1024, AUDIO_ADDRESSES, space.match, AUDIO_STREAM);
	if (pause_ms) {
		sleep_ms(pause_ms);
	}
	if (space.old_smr & (1u << 31)) {
		uint32_t blocked = (space.old_s2cr & ~0x300ffu) | (2u << 16) | space.context;

		put(&apps_smmu, "s2cr (block during takeover)", s2cr, blocked);
		if ((get(&apps_smmu, "s2cr", s2cr) & 0x300ffu) != (blocked & 0x300ffu)) {
			put(&apps_smmu, "s2cr", s2cr, space.old_s2cr);
			return false;      /* the context bank has not been touched */
		}
	}
	space.on = true;                /* even a failed setup must restore the saved stream/context */
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, 0);
	put(&apps_smmu_second, "cba2r", SMMU_CBA2R(space.context), SMMU_CBA2R_64_BIT);
	put(&apps_smmu_second, "cbar", SMMU_CBAR(space.context), SMMU_CBAR_STAGE_1);
	put(&apps_smmu_context, "tcr2", SMMU_CB_TCR2, SMMU_TCR2);
	put(&apps_smmu_context, "tcr", SMMU_CB_TCR, SMMU_TCR_39_BITS);
	put(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0, (uint32_t)table_root);
	put(&apps_smmu_context, "ttbr0, high", SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32));
	put(&apps_smmu_context, "ttbr1, low", SMMU_CB_TTBR1, 0);
	put(&apps_smmu_context, "ttbr1, high", SMMU_CB_TTBR1 + 4, 0);
	put(&apps_smmu_context, "mair0", SMMU_CB_MAIR0, SMMU_MAIR0);
	put(&apps_smmu_context, "mair1", SMMU_CB_MAIR1, 0);
	put(&apps_smmu_context, "fsr", SMMU_CB_FSR, SMMU_FSR_ALL);
	put(&apps_smmu_context, "tlbiasid", SMMU_CB_TLBIASID, space.context);
	put(&apps_smmu_context, "tlbsync", SMMU_CB_TLBSYNC, 1);
	for (unsigned ms = 0; rd(apps_smmu_context.base + SMMU_CB_TLBSTATUS) & 1; ms++) {
		if (ms == 100) {
			say("sound: the SMMU does not finish forgetting old translations\n");
			return false;
		}
		sleep_ms(1);
	}
	put(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR, SMMU_SCTLR_ON);
	put(&apps_smmu, "s2cr", s2cr, space.context);
	put(&apps_smmu, "smr", smr, sees);
	if (get(&apps_smmu, "smr", smr) != sees || (get(&apps_smmu, "s2cr", s2cr) & 0x300ff) != space.context ||
	    !(get(&apps_smmu_context, "sctlr", SMMU_CB_SCTLR) & 1) ||
	    get(&apps_smmu_context, "ttbr0, low", SMMU_CB_TTBR0) != (uint32_t)table_root) {
		say("sound: THE SMMU DID NOT TAKE WHAT WAS WRITTEN: stream %#x is not going through context %u\n", AUDIO_STREAM,
		    space.context);
		return false;
	}
	say("sound: THE AUDIO STREAM GOES THROUGH CONTEXT %u of the SMMU, with our page tables\n", space.context);
	return true;
}

static void
space_off(void)
{
	/* oosexgang/hakios-xnu-kernel 4c322e85: put back a partially installed context as well. */
	if (space.on) {
		space_faults();
		say("sound: the audio stream and context %u of the SMMU are put back as they were found\n", space.context);
		uint32_t s2cr = rd(apps_smmu.base + SMMU_S2CR(space.match));
		s2cr = (s2cr & ~0x300ffu) | (2u << 16) | space.context;  /* fault while the old context is restored */
		put(&apps_smmu, "s2cr (block during restore)", SMMU_S2CR(space.match), s2cr);
		space_context_restore();
		space.on = false;
	}
	space_unmap_context();
}

/*
 * The DSP's view of our memory is one: the sound's periods and the microphones' buffers behind them
 * (hakios.mic.c), through the same stream and context. Whoever comes first sets it up, whoever
 * leaves last takes it down. user: 0 the sound, 1 the microphones. With hakios_smmu_lock held.
 */
static uint32_t space_users;

static bool
shared_get(unsigned user)
{
	if (space_users == 0) {
		if (buffer == 0 && kmem_alloc(kernel_map, &buffer, SHARED_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			buffer = 0;
			say("sound: no memory for the DSP's buffers\n");
			return false;
		}
		if (!space_find()) {
			return false;
		}
		if (!space.passed && !space_on()) {
			space_off();
			return false;
		}
		buffer_address = space.passed ? (kvtophys(buffer) | AUDIO_STREAM_BITS) : (AUDIO_ADDRESSES | AUDIO_STREAM_BITS);
		if (space.passed) {
			for (unsigned page = 1; page < SHARED_BYTES / 4096; page++) {
				if (kvtophys(buffer + 4096 * page) != kvtophys(buffer) + 4096 * page) {
					say("sound: the DSP's buffers are not one piece of memory, and the stream is not translated\n");
					return false;
				}
			}
		}
	}
	space_users |= 1u << user;
	return true;
}

static void
shared_put(unsigned user)
{
	if (!(space_users & 1u << user)) {
		return;
	}
	space_users &= ~(1u << user);
	if (space_users == 0) {
		space_off();
	}
}

bool
hakios_audio_dsp_memory(uintptr_t *memory, uint64_t *dsp_address, uint32_t *bytes)
{
	bool ok;

	lck_mtx_lock(&hakios_smmu_lock);
	ok = shared_get(1);
	lck_mtx_unlock(&hakios_smmu_lock);
	if (ok) {
		*memory = buffer + BUFFER_BYTES;
		*dsp_address = buffer_address + BUFFER_BYTES;
		*bytes = MIC_BYTES;
	}
	return ok;
}

void
hakios_audio_dsp_memory_put(void)
{
	lck_mtx_lock(&hakios_smmu_lock);
	shared_put(1);
	lck_mtx_unlock(&hakios_smmu_lock);
}

/* dekefake/hackios-op8pro 37f3812 (APSL 2.0): the X55 and ADSP share a
 * physically contiguous mailbox. Pin the existing audio SMMU context.
 */
bool
hakios_audio_voice_mailbox(uintptr_t *memory, uint64_t *dsp_address)
{
	lck_mtx_lock(&hakios_smmu_lock);
	bool ok = voice_mailbox != 0 && shared_get(2);

	if (ok) {
		*memory = voice_mailbox;
		*dsp_address = AUDIO_STREAM_BITS | (space.passed ? kvtophys(voice_mailbox) : VOICE_MAILBOX_IOVA);
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	return ok;
}

/* The modem holds a shared mapping reference through the mailbox API. */
bool
hakios_audio_voice_work_memory(uintptr_t *memory, uint64_t *dsp_address)
{
	if (voice_work == 0) {
		return false;
	}
	*memory = voice_work;
	*dsp_address = AUDIO_STREAM_BITS | (space.passed ? kvtophys(voice_work) : VOICE_WORK_IOVA);
	return true;
}

void
hakios_audio_voice_mailbox_put(void)
{
	lck_mtx_lock(&hakios_smmu_lock);
	shared_put(2);
	lck_mtx_unlock(&hakios_smmu_lock);
}

/* ---- ADM and ASM: the path and the stream --------------------------------------------------------------- */

#define ADM_CMD_DEVICE_OPEN_V5                  0x00010326u
#define ADM_CMDRSP_DEVICE_OPEN_V5               0x00010329u
#define ADM_CMD_DEVICE_CLOSE_V5                 0x00010327u
#define ADM_CMD_MATRIX_MAP_ROUTINGS_V5          0x00010325u
#define ADM_PATH_PLAYBACK                       1
#define ADM_MATRIX_AUDIO_RX                     0
#define ADM_TOPOLOGY_NONE                       0x00010312u

#define ASM_CMD_SHARED_MEM_MAP_REGIONS          0x00010d92u
#define ASM_CMDRSP_SHARED_MEM_MAP_REGIONS       0x00010d93u
#define ASM_CMD_SHARED_MEM_UNMAP_REGIONS        0x00010d94u
#define ASM_STREAM_CMD_OPEN_WRITE_V3            0x00010db3u
#define ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2        0x00010d98u
#define ASM_SESSION_CMD_RUN_V2                  0x00010daau
#define ASM_SESSION_CMD_PAUSE                   0x00010bd3u     /* (sound_pause) */
#define ASM_DATA_CMD_WRITE_V2                   0x00010dabu
#define ASM_DATA_EVENT_WRITE_DONE_V2            0x00010d99u
#define ASM_SESSION_EVENT_RX_UNDERFLOW          0x00010c17u
#define ASM_STREAM_CMD_CLOSE                    0x00010bcdu
#define ASM_TOPOLOGY_NONE                       0x00010c68u
#define ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2      0x00010da5u
#define ASM_SHMEM_4K_POOL                       3
#define SESSION                                 1
#define STREAM_PORT                             (SESSION << 8 | 1)
#define WRITE_TOKEN                             0x80000000u     /* | the period: what a write's "done" carries back */
#define PCM_CHANNEL_FL                          1
#define PCM_CHANNEL_FR                          2

static volatile bool stopping;          /* the run is ending: whatever plays stops */
static bool mapped, copp_open, stream_open;
static uint32_t map_handle, copp;
static volatile uint32_t returned;      /* the periods the DSP has said it is done with (a bit each) */
static volatile uint32_t written_done, underflows, write_errors;
static uint32_t feed_wait_ms, sound_idle_ms;
static bool watcher_napping;
/* sound_pause=N at sound=4: after N additional seconds of silence, pause the
 * ASM session. Keep its queued periods and resume ahead of amplifier start. */
static uint32_t sound_pause_s;
static bool sound_paused;
static uint64_t paused_silence;

static void
period_back(uint32_t token)
{
	OSBitOrAtomic(1u << (token & 31), &returned);
	if (feed_wait_ms != 0) {
		thread_wakeup((event_t)&returned);
	}
}

/* The DSP's events: the "done" of every write, and underflows. On the link's thread. */
static bool
events(uint8_t service, __unused uint16_t port, uint32_t opcode, uint32_t token, const uint32_t *payload, uint32_t length)
{
	if (service != APR_SVC_ASM) {
		return false;
	}
	if (opcode == ASM_DATA_EVENT_WRITE_DONE_V2 && (token & WRITE_TOKEN)) {
		if (length >= 16 && payload[3] != 0) {
			OSIncrementAtomic((volatile SInt32 *)&write_errors);
		}
		OSIncrementAtomic((volatile SInt32 *)&written_done);
		period_back(token);
		return true;
	}
	if (opcode == APR_BASIC_RSP_RESULT && (token & WRITE_TOKEN)) {
		/* (a write the DSP refused outright: it answers it as a command) */
		OSIncrementAtomic((volatile SInt32 *)&write_errors);
		OSIncrementAtomic((volatile SInt32 *)&written_done);
		period_back(token);
		return true;
	}
	if (opcode == ASM_SESSION_EVENT_RX_UNDERFLOW) {
		OSIncrementAtomic((volatile SInt32 *)&underflows);
		return true;
	}
	return false;
}

static bool
stream_on(void)
{
	struct {
		uint16_t pool, regions;
		uint32_t property;
		uint32_t low, high, size;
	} __attribute__((packed)) map = { ASM_SHMEM_4K_POOL, 1, 0, (uint32_t)buffer_address, (uint32_t)(buffer_address >> 32),
		                          BUFFER_BYTES };
	struct {
		uint16_t flags, mode, endpoint1, endpoint2;
		uint32_t topology;
		uint16_t channels, bits;
		uint32_t rate;
		uint8_t map[8];
	} __attribute__((packed)) open = { 0, ADM_PATH_PLAYBACK, board->port, 0xffff, ADM_TOPOLOGY_NONE, 2, board->adm_bits, port_rate,
		                           { PCM_CHANNEL_FL, PCM_CHANNEL_FR } };
	struct {
		uint32_t matrix, sessions;
		uint16_t session, copps;
		uint16_t copp[2];
	} __attribute__((packed)) route = { ADM_MATRIX_AUDIO_RX, 1, SESSION, 1, { 0, 0 } };
	struct {
		uint32_t flags;
		uint16_t sink, bits;
		uint32_t topology, format;
	} __attribute__((packed)) write = { 0, 0, 16, ASM_TOPOLOGY_NONE, ASM_MEDIA_FMT_MULTI_CHANNEL_PCM_V2 };
	struct {
		uint32_t size;
		uint16_t channels, bits;
		uint32_t rate;
		uint16_t is_signed, reserved;
		uint8_t map[8];
	} __attribute__((packed)) format = { 20, 2, 16, RATE, 1, 0, { PCM_CHANNEL_FL, PCM_CHANNEL_FR } };
	uint32_t run[3] = { 0, 0, 0 };
	struct hakios_apr_answer answer;

	announce("the DSP is given our periods (ASM), a device path to the port (ADM) and a stream routed to it (ASM)");
	if (!command("our periods, mapped for the DSP", APR_SVC_ASM, 0, ASM_CMD_SHARED_MEM_MAP_REGIONS, &map, sizeof(map),
	    ASM_CMDRSP_SHARED_MEM_MAP_REGIONS, &answer)) {
		return false;
	}
	mapped = true;
	map_handle = answer.words[0];
	say("sound: our %u KB at %#llx are the DSP's handle %#x\n", BUFFER_BYTES / 1024, buffer_address, map_handle);
	if (!command(board->adm_bits == 16 ? "a device path to the port: playback, no processing, 2 channels of 16 bits at 48 kHz" :
	    "a device path to the port: playback, no processing, 2 channels of 24 bits at 48 kHz", APR_SVC_ADM, board->port,
	    ADM_CMD_DEVICE_OPEN_V5, &open, sizeof(open), ADM_CMDRSP_DEVICE_OPEN_V5, &answer)) {
		return false;
	}
	if (answer.words[0] != 0) {
		say("sound: the device path: REFUSED: %s\n", dsp_error(answer.words[0]));
		return false;
	}
	copp_open = true;
	copp = answer.words[1] & 0xffff;        /* (the upper half is reserved) */
	route.copp[0] = (uint16_t)copp;
	say("sound: the device path is open: COPP %u\n", copp);
	if (!command("the stream, opened for writing: 16-bit linear PCM, no processing", APR_SVC_ASM, STREAM_PORT,
	    ASM_STREAM_CMD_OPEN_WRITE_V3, &write, sizeof(write), 0, NULL)) {
		return false;
	}
	stream_open = true;
	return command("session 1 routed to the device path", APR_SVC_ADM, 0, ADM_CMD_MATRIX_MAP_ROUTINGS_V5, &route, sizeof(route),
	           0, NULL) &&
	       command("the stream's format: 2 channels of 16 bits at 48 kHz, left and right", APR_SVC_ASM, STREAM_PORT,
	           ASM_DATA_CMD_MEDIA_FMT_UPDATE_V2, &format, sizeof(format), 0, NULL) &&
	       command("the session, run", APR_SVC_ASM, STREAM_PORT, ASM_SESSION_CMD_RUN_V2, run, sizeof(run), 0, NULL);
}

static bool
stream_off(bool strict)
{
	uint32_t handle = map_handle;

	if (stream_open) {
		if (!command("the stream, closed", APR_SVC_ASM, STREAM_PORT, ASM_STREAM_CMD_CLOSE, NULL, 0, 0, NULL) &&
		    strict) return false;
		stream_open = false;
	}
	if (copp_open) {
		if (!command("the device path, closed", APR_SVC_ADM, (uint16_t)copp, ADM_CMD_DEVICE_CLOSE_V5, NULL, 0, 0, NULL) &&
		    strict) return false;
		copp_open = false;
	}
	if (mapped) {
		if (!command("our periods, unmapped", APR_SVC_ASM, 0, ASM_CMD_SHARED_MEM_UNMAP_REGIONS, &handle, sizeof(handle), 0, NULL) &&
		    strict) return false;
		mapped = false;
	}
	return true;
}

/* ---- the test tone ----------------------------------------------------------------------------------- */

/* 1 kHz at 48 kHz, -20 dBFS (a peak of 3277): one cycle */
static const int16_t tone[48] = {
	0, 428, 848, 1254, 1638, 1995, 2317, 2600, 2838, 3028, 3165, 3249,
	3277, 3249, 3165, 3028, 2838, 2600, 2317, 1995, 1638, 1254, 848, 428,
	0, -428, -848, -1254, -1638, -1995, -2317, -2600, -2838, -3028, -3165, -3249,
	-3277, -3249, -3165, -3028, -2838, -2600, -2317, -1995, -1638, -1254, -848, -428,
};
static uint32_t tone_at;

static void
period_fill(unsigned period, bool silent)
{
	int16_t *samples = (int16_t *)(buffer + 4096 * period);

	for (unsigned frame = 0; frame < PERIOD_FRAMES; frame++) {
		int16_t sample = silent ? 0 : tone[tone_at++ % 48];

		samples[2 * frame] = sample;
		samples[2 * frame + 1] = sample;
	}
	amp_scale(samples, PERIOD_FRAMES);
	for (vm_offset_t line = (vm_offset_t)samples; line < (vm_offset_t)samples + PERIOD_BYTES; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line));        /* the DSP reads memory, not our caches */
	}
	__asm__ volatile ("dsb sy");
}

static bool
period_write(unsigned period)
{
	uint32_t write[8] = { (uint32_t)(buffer_address + 4096 * period), (uint32_t)((buffer_address + 4096 * period) >> 32),
		              map_handle, PERIOD_BYTES, period, 0, 0, 0 };

	return hakios_adsp_apr(APR_SVC_ASM, STREAM_PORT, WRITE_TOKEN | period, ASM_DATA_CMD_WRITE_V2, write, sizeof(write), 0, NULL);
}

/*
 * The tone, written period after period as the DSP gives them back, for `ms'; then silence until
 * the DSP has given every period back. What came back and how fast is said.
 */
static bool
play(uint32_t ms, bool amplifiers)
{
	uint64_t began, last_look, ended;
	uint32_t sent = 0, done_before = written_done, healthy_looks = 0;
	bool ok = true, tone_over = false, data_looked = false;

	returned = 0;
	tone_at = 0;
	for (unsigned p = 0; p < PERIODS; p++) {
		period_fill(p, false);
	}
	began = last_look = now_us();
	for (unsigned p = 0; p < PERIODS; p++) {
		if (!period_write(p)) {
			say("sound: the write of period %u could not be sent\n", p);
			return false;
		}
		sent++;
	}
	for (;;) {
		uint32_t back = returned;
		uint64_t now = now_us();

		if (back != 0) {
			OSBitAndAtomic(~back, &returned);
			for (unsigned p = 0; p < PERIODS; p++) {
				if (!(back & 1u << p) || tone_over) {
					continue;
				}
				period_fill(p, false);
				if (!period_write(p)) {
					say("sound: the write of period %u could not be sent\n", p);
					ok = false;
					tone_over = true;
					break;
				}
				sent++;
			}
		}
		if (board->tfa && !data_looked && now - began >= 1000000) {
			uint32_t changes, ones;

			/* (the tone is on its way out: do its bits leave the chip, and on which of the data lines?) */
			data_looked = true;
			pin_activity(board->pins[2].pin, "during the tone: gpio134 (data 0)", &changes, &ones);
			pin_activity(board->pins[3].pin, "during the tone: gpio137 (data 1, to the amplifiers)", &changes, &ones);
		}
		if (!tone_over && (now - began >= ms * 1000ull || stopping)) {
			tone_over = true;
		}
		if (tone_over && written_done - done_before >= sent) {
			break;
		}
		if (now - began > ms * 1000ull + 2000000) {
			say("sound: THE DSP HAS NOT GIVEN EVERY PERIOD BACK 2 s after the end (%u of %u)\n", written_done - done_before,
			    sent);
			ok = false;
			break;
		}
		if (written_done == done_before && now - began > 1000000) {
			say("sound: THE DSP HAS GIVEN NO PERIOD BACK IN A SECOND\n");
			ok = false;
			break;
		}
		if (amplifiers && now - last_look >= 200000) {
			last_look = now;
			healthy_looks++;
			if (!amp_healthy()) {
				ok = false;
				tone_over = true;
			}
		}
		sleep_ms(2);
	}
	ended = now_us();
	{
		uint32_t done = written_done - done_before;
		uint64_t frames = (uint64_t)done * PERIOD_FRAMES, us = ended - began;

		say("sound: %u periods written, %u given back (%u with an error), %u underflows, in %llu ms: the DSP took %llu frames a "
		    "second%s\n", sent, done, write_errors, underflows, us / 1000, us ? frames * 1000000 / us : 0,
		    amplifiers ? "" : " (the amplifiers off: nothing to hear)");
		if (amplifiers) {
			say("sound: the amplifiers' status looked at %u times while it played\n", healthy_looks);
		}
	}
	return ok;
}

/* ---- sound=4: what Darwin plays ------------------------------------------------------------------------------ */

/*
 * /dev/hakios-audio's writer (the audio server's real-time thread, hakios.audio.c) puts frames
 * into a ring and does not wait; the feeder, a thread of ours, takes them from there into each
 * period the DSP gives back (and silence when there is nothing), so the stream never stops
 * while the run lasts. The amplifiers are only on while there is sound: the watcher starts them
 * (and fades them in to sound_below) when a write is not silence, and stops them after
 * amp_hold_ms of silence or no writes. A sound that comes while they are off is held in the ring until
 * they are up, and not sent past them: the munch's take a good part of a second to start over
 * their slow bus, and a key's click, lock's or keyboard's, is over long before that (1 November:
 * no short sound was ever heard).
 * The timing arguments come from xiongnemo/hakios-alioth (bcd1819).
 */
#define RING_FRAMES             65536           /* 1.37 s; a power of two, the indices run on and wrap */
#define SILENCE                 8               /* samples no larger than this are silence (as hakios.audio.c's) */
#define AMP_HOLD_DEFAULT_MS     3000
#define AMP_LOOK_DEFAULT_MS     200

static int16_t ring[RING_FRAMES * 2];
static volatile uint32_t ring_head, ring_tail;  /* frames: written by the sink, taken by the feeder */
static uint64_t last_sound_us;                  /* when the latest write that was not silence came */
static volatile bool feeder_runs, watcher_runs;
static uint64_t fed_frames, silent_frames, darwin_frames;
static volatile uint32_t darwin_peak;              /* the largest sample since the amplifiers last started */
static bool hold_allowed;                       /* the amplifiers are usable and unmuted */
static uint64_t hold_started_us;                 /* time of the first write held for an amplifier start */
static bool feed_silence;                       /* mute or amplifier failure */
static bool voice_hold;
static bool call_claimed, call_feeder_parked, call_watcher_parked;
static unsigned call_stream_epoch;
static bool guard_on;                           /* the amplifiers are on: what the guard lets through is heard */
static uint32_t amp_hold_ms = AMP_HOLD_DEFAULT_MS, amp_lead_ms, amp_look_ms = AMP_LOOK_DEFAULT_MS;

#define VOICE_RING_FRAMES (4u * PERIOD_FRAMES)
static LCK_MTX_DECLARE(voice_ring_lock, &sound_lock_group);
static int16_t voice_ring[VOICE_RING_FRAMES];
static unsigned voice_ring_head, voice_ring_tail;

uint32_t
hakios_audio_voice_play(const int16_t *samples, uint32_t frames)
{
	if (!feeder_runs || stopping) {
		return 0;
	}
	lck_mtx_lock(&voice_ring_lock);
	uint32_t taken = MIN(frames, VOICE_RING_FRAMES - (voice_ring_head - voice_ring_tail));
	for (uint32_t i = 0; i < taken; i++) {
		voice_ring[voice_ring_head++ % VOICE_RING_FRAMES] = samples[i] / 2;
	}
	lck_mtx_unlock(&voice_ring_lock);
	return taken;
}

void
hakios_audio_voice_flush(void)
{
	lck_mtx_lock(&voice_ring_lock);
	bzero(voice_ring, sizeof(voice_ring));
	voice_ring_tail = voice_ring_head = 0;
	lck_mtx_unlock(&voice_ring_lock);
}

static void
voice_mix(int16_t *samples)
{
	lck_mtx_lock(&voice_ring_lock);
	unsigned frames = MIN(voice_ring_head - voice_ring_tail, PERIOD_FRAMES);
	for (unsigned i = 0; i < frames; i++) {
		unsigned at = voice_ring_tail++ % VOICE_RING_FRAMES;
		int32_t voice = voice_ring[at];
		voice_ring[at] = 0;
		for (unsigned channel = 0; channel < 2; channel++) {
			int32_t value = samples[2 * i + channel] + voice;
			samples[2 * i + channel] = (int16_t)MAX(INT16_MIN, MIN(INT16_MAX, value));
		}
	}
	lck_mtx_unlock(&voice_ring_lock);
}

/* From the writer's thread, under hakios.audio.c's lock: never waits. */
static uint32_t
darwin_sink(const int16_t *frames, uint32_t count)
{
	if (__atomic_load_n(&call_claimed, __ATOMIC_ACQUIRE)) return count;
	uint32_t head = ring_head, tail = __atomic_load_n(&ring_tail, __ATOMIC_ACQUIRE);
	uint32_t room = RING_FRAMES - (head - tail), taken = count < room ? count : room;
	uint64_t sounded = 0;
	bool sound = false, paused_sound = false;

	if (__atomic_load_n(&sound_paused, __ATOMIC_ACQUIRE)) {
		for (uint32_t i = 0; i < count && !paused_sound; i++) {
			paused_sound = frames[2ull * i] > SILENCE || frames[2ull * i] < -SILENCE ||
			    frames[2ull * i + 1] > SILENCE || frames[2ull * i + 1] < -SILENCE;
		}
		if (!paused_sound) {
			darwin_frames += count;
			__atomic_add_fetch(&paused_silence, count, __ATOMIC_RELAXED);
			return count;
		}
	}

	for (uint32_t i = 0; i < taken; i++) {
		int16_t left = frames[2 * i], right = frames[2 * i + 1];
		uint32_t l = left < 0 ? (uint32_t)-(int32_t)left : (uint32_t)left, r = right < 0 ? (uint32_t)-(int32_t)right : (uint32_t)right;

		ring[2 * ((head + i) % RING_FRAMES)] = left;
		ring[2 * ((head + i) % RING_FRAMES) + 1] = right;
		sound |= l > SILENCE || r > SILENCE;
		if (l > darwin_peak || r > darwin_peak) {
			darwin_peak = l > r ? l : r;
		}
	}
	/* A paused stream with a full ring must resume before the writer can retry. */
	if (sound || paused_sound) {
		sounded = now_us();
		if (__atomic_load_n(&hold_allowed, __ATOMIC_ACQUIRE) && !__atomic_load_n(&guard_on, __ATOMIC_ACQUIRE)) {
			uint64_t no_hold = 0;

			(void)__atomic_compare_exchange_n(&hold_started_us, &no_hold, sounded, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
		}
	}
	__atomic_store_n(&ring_head, head + taken, __ATOMIC_RELEASE);
	darwin_frames += taken;
	if (sounded != 0) {
		__atomic_store_n(&last_sound_us, sounded, __ATOMIC_RELEASE);
		if (sound_idle_ms != 0) {
			OSMemoryBarrier();
			if (__atomic_load_n(&watcher_napping, __ATOMIC_RELAXED)) {
				thread_wakeup((event_t)&last_sound_us);
			}
		}
	}
	return taken;
}

static uint32_t guard_periods;                  /* periods through the guard */

/* tenths of a dB as text: "-5.7" */
static const char *
db_text(char *text, int tenths)
{
	snprintf(text, 16, "%s%d.%d", tenths < 0 ? "-" : "", (tenths < 0 ? -tenths : tenths) / 10, (tenths < 0 ? -tenths : tenths) % 10);
	return text;
}

/* What the guard has done since it was last said (hakios.guard.c), as one line; nothing if `quiet'. */
static void
guard_say(const char *when, bool quiet)
{
	struct hakios_guard_report r;
	char t[6][16];

	hakios_guard_take_report(&r);
	if (r.blocks == 0 || quiet) {
		return;
	}
	/* (levels at the speakers: dB under a full-scale square wave at Android's level; gains in dB) */
	say("sound: the guard%s: peaks in %u, out %u (of 32768); gain now %s dB, least %s dB, held down by the 0.2 s/3 s/60 s "
	    "averages in %u/%u/%u of %u periods; peaks limited in %u frames (by %s dB at most); averages %s/%s/%s dB\n",
	    when, r.peak_in, r.peak_out, db_text(t[0], hakios_guard_decibels(r.gain * r.gain >> 30)),
	    db_text(t[1], hakios_guard_decibels(r.least_gain * r.least_gain >> 30)), r.rms_blocks, r.fast_blocks, r.slow_blocks,
	    r.blocks, r.limited_frames, db_text(t[2], hakios_guard_decibels((uint64_t)r.least_peak_gain * r.least_peak_gain >> 2)),
	    db_text(t[3], hakios_guard_decibels(r.rms)), db_text(t[4], hakios_guard_decibels(r.fast)),
	    db_text(t[5], hakios_guard_decibels(r.slow)));
}

/* A period from the ring, the rest of it silence. */
static void
period_fill_darwin(unsigned period)
{
	int16_t *samples = (int16_t *)(buffer + 4096 * period);
	uint32_t tail = ring_tail, available = __atomic_load_n(&ring_head, __ATOMIC_ACQUIRE) - tail, n;
	uint64_t held = __atomic_load_n(&hold_started_us, __ATOMIC_ACQUIRE);
	bool silence = __atomic_load_n(&feed_silence, __ATOMIC_ACQUIRE);

	if (held != 0 && __atomic_load_n(&hold_allowed, __ATOMIC_ACQUIRE) &&
	    (!__atomic_load_n(&guard_on, __ATOMIC_ACQUIRE) || now_us() - held < (uint64_t)amp_lead_ms * 1000)) {
		available = 0;                          /* send silence until the amplifier is ready and the lead time elapsed */
	} else {
		if (held != 0) {
			__atomic_store_n(&hold_started_us, 0, __ATOMIC_RELEASE);
		}
		/*
		 * What held a sound back has left the rest late by as much. Silence is what can be left out to catch up: the
		 * amplifiers do not miss it, and the sound comes when it was meant to again.
		 */
		while (available > 2 * PERIOD_FRAMES) {
			bool silent = true;

			for (uint32_t i = 0; i < 2 * PERIOD_FRAMES && silent; i++) {
				int32_t v = ring[(2 * (uint64_t)(tail % RING_FRAMES) + i) % (2 * RING_FRAMES)];

				silent = v <= SILENCE && v >= -SILENCE;
			}
			if (!silent) {
				break;
			}
			tail += PERIOD_FRAMES;
			available -= PERIOD_FRAMES;
		}
	}
	n = available < PERIOD_FRAMES ? available : PERIOD_FRAMES;
	for (uint32_t i = 0; i < n; i++) {
		samples[2 * i] = ring[2 * ((tail + i) % RING_FRAMES)];
		samples[2 * i + 1] = ring[2 * ((tail + i) % RING_FRAMES) + 1];
	}
	bzero(samples + 2 * n, (PERIOD_FRAMES - n) * 4);
	__atomic_store_n(&ring_tail, tail + n, __ATOMIC_RELEASE);
	fed_frames += n;
	silent_frames += PERIOD_FRAMES - n;
	bool voice = __atomic_load_n(&voice_hold, __ATOMIC_ACQUIRE);
	if (voice) {
		voice_mix(samples);
	}
	/* the guard, on every period, silence too: its filter and its averages go on (hakios.guard.c) */
	if (silence) {
		bzero(samples, PERIOD_BYTES);
	}
	hakios_guard_process(samples, PERIOD_FRAMES);
	if (silence || __atomic_load_n(&feed_silence, __ATOMIC_ACQUIRE)) {
		bzero(samples, PERIOD_BYTES);
	} else {
		amp_scale(samples, PERIOD_FRAMES);
	}
	if (n != 0 && !voice && hakios_audio_recording_fed()) {
		hakios_audio_record_fed(samples, n);
	}
	guard_periods++;
	for (vm_offset_t line = (vm_offset_t)samples; line < (vm_offset_t)samples + PERIOD_BYTES; line += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
}

static void
feeder_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t sent = 0, failed = 0, pending = (1u << PERIODS) - 1;

	thread_set_thread_name(current_thread(), "sound-feeder");
	if (feed_wait_ms != 0) {
		say("sound: feeder waits up to %u ms for DSP completions (sound_feed_wait)\n", feed_wait_ms);
	}
	returned = 0;
	uint64_t last_heartbeat = now_us();

	unsigned epoch = 0;
	while (!stopping) {
		if (__atomic_load_n(&call_claimed, __ATOMIC_ACQUIRE)) {
			__atomic_store_n(&call_feeder_parked, true, __ATOMIC_RELEASE);
			sleep_ms(2);
			continue;
		}
		__atomic_store_n(&call_feeder_parked, false, __ATOMIC_RELEASE);
		unsigned current = __atomic_load_n(&call_stream_epoch, __ATOMIC_ACQUIRE);
		if (epoch != current) {
			epoch = current;
			returned = 0;
			pending = (1u << PERIODS) - 1;
		}
		uint32_t back = returned;
		static bool was_on;
		bool is_on = __atomic_load_n(&guard_on, __ATOMIC_ACQUIRE);

		if (now_us() - last_heartbeat >= 30000000) {
			/* (a run that hangs keeps no log of its end: this says how far the stream had got) */
			last_heartbeat = now_us();
			say("sound: the feeder so far: %u periods written (%u could not be sent), %u given back (%u with an error), "
			    "%u underflows; from iOS %llu frames\n", sent, failed, written_done, write_errors, underflows, darwin_frames);
		}

		if (is_on && !was_on) {
			guard_say("", true);    /* (what it did to the silence meanwhile is of no interest) */
			guard_periods = 0;
		} else if (was_on && !is_on) {
			guard_say(" until the amplifiers stopped", false);
		} else if (is_on && guard_periods >= 250) {
			guard_say(", 5 s", false);
			guard_periods = 0;
		}
		was_on = is_on;
		if (back != 0) {
			OSBitAndAtomic(~back, &returned);
		}
		/* oosexgang/hakios-xnu-kernel aa962365: retry unsent periods with fresh audio. */
		pending |= back;
		bool paused = __atomic_load_n(&sound_paused, __ATOMIC_ACQUIRE);

		for (unsigned p = 0; p < PERIODS && !stopping && !paused; p++) {
			uint32_t bit = 1u << p;

			if (!(pending & bit)) {
				continue;
			}
			period_fill_darwin(p);
			if (period_write(p)) {
				pending &= ~bit;
				sent++;
			} else {
				failed++;
			}
		}
		if (paused || (feed_wait_ms != 0 && pending == 0)) {
			assert_wait_timeout((event_t)&returned, THREAD_UNINT, paused ? 1000 : feed_wait_ms, NSEC_PER_MSEC);
			if (stopping || __atomic_load_n(&call_claimed, __ATOMIC_ACQUIRE) || (paused ? !__atomic_load_n(&sound_paused, __ATOMIC_ACQUIRE) : returned != 0)) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
		} else {
			sleep_ms(2);
		}
	}
	say("sound: the feeder stops: %u periods written (%u could not be sent), %u given back (%u with an error), %u underflows; "
	    "from Darwin %llu frames came, %llu went to the DSP, %llu of silence filled in\n", sent, failed, written_done, write_errors,
	    underflows, darwin_frames, fed_frames, silent_frames);
	feeder_runs = false;
	thread_terminate(current_thread());
}

/* The amplifiers' level as the guard is to reckon with it (sound_guard_as: louder than it is, for a test). */
static void
guard_level(uint32_t level_below)
{
	uint32_t as = level_below < guard_as ? level_below : guard_as;

	/* (HAKIOS_GUARD_SILENT means "the amplifiers are off": a level must never be taken for it, it would turn the power limits off) */
	hakios_guard_attenuation(as >= HAKIOS_GUARD_SILENT ? HAKIOS_GUARD_SILENT - 1 : as);
}

/*
 * sound_below and the volume Darwin has set (`extra', eighths of a dB under it), added up: saturating, so that a
 * huge sound_below or `extra' cannot wrap the sum round to a small number, that is to a loud level.
 */
static uint32_t
below_with(uint32_t extra)
{
	uint64_t total = (uint64_t)below + extra;

	return total > HAKIOS_GUARD_SILENT - 1 ? HAKIOS_GUARD_SILENT - 1 : (uint32_t)total;
}

/*
 * The amplifiers are off. The guard goes on at their level all the same: what it lets through now reaches them
 * 160 ms later, behind the periods queued at the DSP, and if that is sound, they will have been started by then
 * (70 ms after it comes). While they are off nothing but silence comes, and the averages fall as a speaker cools.
 * Only when nothing can be heard at all -- Darwin's volume at 0, the amplifiers given up on -- is the guard told so.
 */
static void
guard_off(bool unheard)
{
	if (unheard) {
		/* oosexgang/hakios-xnu-kernel a6c55966: silence the stream when the guard is silent. */
		__atomic_store_n(&feed_silence, true, __ATOMIC_RELEASE);
		__atomic_store_n(&hold_allowed, false, __ATOMIC_RELEASE);
		hakios_guard_attenuation(HAKIOS_GUARD_SILENT);
	}
	__atomic_store_n(&guard_on, false, __ATOMIC_RELEASE);
}

bool
hakios_sound_voice_format(uint32_t *rate, uint16_t *format)
{
	if (board != &board_munch || !watcher_runs || stopping) {
		return false;
	}
	*rate = port_rate;
	*format = board_munch.adm_bits == 16 ? 2 : 6;    /* ALSA S16_LE or S24_LE */
	return true;
}

bool
hakios_sound_voice_hold(bool hold)
{
	if (hold && (board != &board_munch || !watcher_runs || stopping)) {
		return false;
	}
	__atomic_store_n(&voice_hold, hold, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&last_sound_us);
	return hold && __atomic_load_n(&guard_on, __ATOMIC_ACQUIRE);
}

/*
 * The amplifiers on while there is sound, at the volume Darwin has set (hakios_audio_volume(): how
 * far under the loudest, sound_below under Android's level), and off while Darwin's volume is 0;
 * their status looked at every amp_look_ms while they are on. On the sound's thread.
 */
static void
watch(void)
{
	bool on = false, given_up = false, retry_powerdown = false, muted = false;
	uint64_t last_look = 0, last_monitor = 0, last_stop = 0;
	uint32_t starts = 0, changes = 0, generation = 0, extra = 0, monitor = 0, monitor_looks = 0;
	uint32_t pause_s = sound_pause_s, pauses = 0, resumes = 0, run_fails = 0;
	uint64_t watch_began = now_us(), amps_off_at = 0, paused_at_sound = 0, resume_us_max = 0;

	thread_set_thread_name(current_thread(), "sound-watcher");
	if (pause_s != 0) {
		say("sound: sound_pause=%u: pause the DSP after %u additional seconds of silence with the amplifiers off\n",
		    pause_s, pause_s);
	}
	if (sound_idle_ms != 0) {
		say("sound: watcher waits up to %u ms for sound while amplifiers are off (sound_idle)\n", sound_idle_ms);
	}
	guard_level(below);                     /* (from the first sample on: see guard_off()) */

	while (!stopping) {
		if (__atomic_load_n(&call_claimed, __ATOMIC_ACQUIRE)) {
			if (!__atomic_load_n(&call_watcher_parked, __ATOMIC_RELAXED)) {
				guard_off(false);
				retry_powerdown = !amp_stop();
				on = false;
				__atomic_store_n(&call_watcher_parked, true, __ATOMIC_RELEASE);
			}
			sleep_ms(2);
			continue;
		}
		if (__atomic_load_n(&call_watcher_parked, __ATOMIC_RELAXED)) {
			given_up |= retry_powerdown;
			__atomic_store_n(&call_watcher_parked, false, __ATOMIC_RELEASE);
		}
		uint64_t sounded = __atomic_load_n(&last_sound_us, __ATOMIC_ACQUIRE), now = now_us();
		bool voice = __atomic_load_n(&voice_hold, __ATOMIC_ACQUIRE);
		uint32_t extra_now, generation_now;
		bool muted_now, was_on = on;

		if (hakios_audio_volume(&extra_now, &muted_now, &generation_now) && generation_now != generation) {
			generation = generation_now;
			extra = extra_now;
			muted = muted_now;
			changes++;
			say("sound: Darwin sets the volume: %s%u.%03u dB under the loudest, which is %u.%03u dB under Android's level%s\n",
			    muted ? "muted (0), " : "", extra / 8, extra % 8 * 125, below / 8, below % 8 * 125,
			    on ? (muted ? ": the amplifiers are stopped" : ": the amplifiers follow") : "");
			if (muted) {
				guard_off(true);
				if (on) {
					retry_powerdown = !amp_stop();
					given_up |= retry_powerdown;
					on = false;
				}
			} else if (on && !amp_volume(below_with(extra), 1)) {
				guard_off(true);
				on = false;
				given_up = retry_powerdown = true;
			} else if (!given_up) {
				guard_level(below_with(extra));
				__atomic_store_n(&feed_silence, false, __ATOMIC_RELEASE);
				__atomic_store_n(&hold_allowed, true, __ATOMIC_RELEASE);
			}
		}
		if (__atomic_load_n(&sound_paused, __ATOMIC_ACQUIRE) && (voice || sounded != paused_at_sound)) {
			uint32_t run[3] = { 0, 0, 0 };
			uint64_t asked = now_us();

			if (command("the session, run again (sound_pause)", APR_SVC_ASM, STREAM_PORT, ASM_SESSION_CMD_RUN_V2,
			    run, sizeof(run), 0, NULL)) {
				__atomic_store_n(&sound_paused, false, __ATOMIC_RELEASE);
				thread_wakeup((event_t)&returned);
				resumes++;
				now = now_us();
				resume_us_max = MAX(resume_us_max, now - asked);
			} else if (++run_fails % 50 == 1) {
				say("sound: sound_pause: DSP resume failed (%u tries), audio remains queued\n", run_fails);
			}
		}
		if (!on && !given_up && !muted && !__atomic_load_n(&sound_paused, __ATOMIC_ACQUIRE) && (voice || (sounded != 0 &&
		    (now - MIN(now, sounded) < 100000 || __atomic_load_n(&hold_started_us, __ATOMIC_ACQUIRE) != 0)))) {
			say_when("Darwin plays: the amplifiers are started");
			starts++;
			darwin_peak = 0;
			if (!amp_start() || !amp_volume(below_with(extra), 1)) {
				say("sound: THE AMPLIFIERS DID NOT START; the DSP is fed silence\n");
				guard_off(true);
				given_up = retry_powerdown = true;
			} else {
				on = true;
				__atomic_store_n(&guard_on, true, __ATOMIC_RELEASE);
				last_look = now_us();
				last_monitor = 0;
				monitor_looks = 0;
				say("sound: the amplifiers are up %llu ms after the first write that was not silence\n",
				    (last_look - (voice ? now : sounded)) / 1000);
			}
		} else if (on && !voice && now >= sounded && now - sounded > (uint64_t)amp_hold_ms * 1000 &&
		    sounded == __atomic_load_n(&last_sound_us, __ATOMIC_ACQUIRE)) {
			say_when("the amplifiers are stopped after amp_hold_ms of silence");
			say("sound: what Darwin wrote while they were on peaked at %u%% of full scale (%u)\n", darwin_peak * 100 / 32768,
			    darwin_peak);
			guard_off(false);
			if (!amp_stop()) {
				guard_off(true);
				given_up = retry_powerdown = true;
			}
			on = false;
		} else if (on && now - last_look >= (uint64_t)amp_look_ms * 1000) {
			last_look = now;
			if (!amp_healthy()) {
				guard_off(true);
				on = false;
				given_up = retry_powerdown = true;
			} else if (now - last_monitor >= 1000000) {
				/* the amplifiers' temperature and the battery as they see it, every second: a reduction if Android's table asks for one */
				uint32_t wanted;

				last_monitor = now;
				wanted = amp_monitor(monitor_looks++ % 10 == 0);
				if (wanted != monitor) {
					say("sound: the amplifiers' watch asks for %u.%03u dB less (it was %u.%03u)\n", wanted / 8, wanted % 8 * 125,
					    monitor / 8, monitor % 8 * 125);
					monitor = wanted;
					hakios_guard_monitor(monitor);
				}
			}
		}
		if (retry_powerdown && now - last_stop >= 200000) {
			last_stop = now;
			retry_powerdown = !amp_stop();
			if (!retry_powerdown) {
				amps_off_at = now_us();
			}
		}
		if (was_on && !on) {
			amps_off_at = now_us();
		}
		if (pause_s != 0 && !on && !voice && !retry_powerdown && !stopping &&
		    !__atomic_load_n(&sound_paused, __ATOMIC_ACQUIRE)) {
			uint64_t quiet_from = (sounded != 0 ? sounded : watch_began) + (uint64_t)amp_hold_ms * 1000;

			quiet_from = MAX(quiet_from, amps_off_at);
			if (now >= quiet_from && now - quiet_from >= (uint64_t)pause_s * 1000000 &&
			    sounded == __atomic_load_n(&last_sound_us, __ATOMIC_ACQUIRE) &&
			    !__atomic_load_n(&voice_hold, __ATOMIC_ACQUIRE)) {
				paused_at_sound = sounded;
				if (command("the session, paused (sound_pause)", APR_SVC_ASM, STREAM_PORT, ASM_SESSION_CMD_PAUSE,
				    NULL, 0, 0, NULL)) {
					__atomic_store_n(&sound_paused, true, __ATOMIC_RELEASE);
					thread_wakeup((event_t)&returned);
					pauses++;
				} else {
					say("sound: sound_pause: DSP pause failed, disabling idle pause for this run\n");
					pause_s = 0;
				}
			}
		}
		if (sound_idle_ms != 0 && !on && !retry_powerdown && !stopping) {
			/* Arm before checking for new sound, paired with the sink's barrier. */
			assert_wait_timeout((event_t)&last_sound_us, THREAD_UNINT, sound_idle_ms, NSEC_PER_MSEC);
			__atomic_store_n(&watcher_napping, true, __ATOMIC_RELAXED);
			OSMemoryBarrier();
			if (__atomic_load_n(&last_sound_us, __ATOMIC_ACQUIRE) != sounded ||
			    voice != __atomic_load_n(&voice_hold, __ATOMIC_ACQUIRE) ||
			    __atomic_load_n(&call_claimed, __ATOMIC_ACQUIRE) || stopping) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
			__atomic_store_n(&watcher_napping, false, __ATOMIC_RELAXED);
		} else {
			sleep_ms(5);
		}
	}
	guard_off(true);
	say("sound: the watcher stops; the amplifiers were started %u times, Darwin set the volume %u times%s\n", starts, changes,
	    given_up ? ", and the amplifiers were then given up on" : "");
	if (pauses != 0 || run_fails != 0) {
		say("sound: sound_pause: %u pauses, %u resumes (longest %llu us), %u refused resumes, %llu silence frames dropped%s\n",
		    pauses, resumes, resume_us_max, run_fails, __atomic_load_n(&paused_silence, __ATOMIC_RELAXED),
		    __atomic_load_n(&sound_paused, __ATOMIC_ACQUIRE) ? ", paused at shutdown" : "");
	}
	watcher_runs = false;
}

/* ---- the whole ---------------------------------------------------------------------------------------- */

static bool running, taken_down;

static bool
call_mic_enabled(void)
{
	/*
	 * voice_mic=1  Claim the physical TX port for voice_audio=3. Zero tests downlink only.
	 */
	uint32_t mic = 1;
	PE_parse_boot_argn("voice_mic", &mic, sizeof(mic));
	return mic != 0;
}

#include "munch_call_sound.inc"

static void
take_down(void)
{
	stopping = true;
	if (sound_idle_ms != 0) {
		thread_wakeup((event_t)&last_sound_us);
	}
	if (feed_wait_ms != 0 || sound_pause_s != 0) {
		thread_wakeup((event_t)&returned);
	}
	/* oosexgang/hakios-xnu-kernel 4c322e85: synchronize with setup before joining its workers. */
	lck_mtx_lock(&sound_lock);
	if (level >= 4) {
		hakios_audio_set_sink("nothing", NULL);
	}
	while (feeder_runs || watcher_runs) {
		lck_mtx_unlock(&sound_lock);
		sleep_ms(1);
		lck_mtx_lock(&sound_lock);
	}
	if (running && !taken_down) {
		taken_down = true;
		if (!amp_stop()) {
			amp_stop();
		}
		stream_off(false);
		afe_off();
		if (call_switch_taken) {
			put(&tlmm, "receiver switch", GPIO_IO(127), call_switch_io);
			put(&tlmm, "receiver switch", GPIO_CFG(127), call_switch_cfg);
			call_switch_taken = false;
		}
		pins_off();
		lck_mtx_lock(&hakios_smmu_lock);
		shared_put(0);
		lck_mtx_unlock(&hakios_smmu_lock);
		hakios_adsp_apr_events(NULL);
		say("sound: everything of the sound's is stopped and put back\n");
	}
	lck_mtx_unlock(&sound_lock);
}

static void
sound_thread(__unused void *parameter, __unused wait_result_t result)
{
	const uint8_t *acf = NULL;
	uint64_t acf_size = 0;
	uint32_t changes, ones, sync_changes, sync_ones;
	bool ok = false;

	lck_mtx_lock(&sound_lock);
	if (taken_down || stopping) {
		lck_mtx_unlock(&sound_lock);
		thread_terminate(current_thread());
	}
	if (level == 4) {
		say("sound: level 4: what Darwin plays, through the port, a stream and the amplifiers, until the run ends\n");
	} else {
		say("sound: level %u: %s, for %u s\n", level, level == 1 ? "the speakers' port" : level == 2 ?
		    "the port and a stream with a test tone, the amplifiers off" :
		    "the port, a stream with a test tone, and the amplifiers", seconds);
	}
	if (level >= 3) {
		acf = hakios_adsp_fw_file(board->amp_file, &acf_size);
		if (acf == NULL) {
			say("sound: no /fw/%s: put the phone's %s into fw-audio/ and run SYSTEM=1 ", board->amp_file,
			    board->amp_file_android);
			say("userland/build.sh\n");
			goto out;
		}
	}
	if (level >= 2) {
		lck_mtx_lock(&hakios_smmu_lock);
		ok = shared_get(0);
		lck_mtx_unlock(&hakios_smmu_lock);
		if (!ok) {
			goto out;
		}
		ok = false;
		hakios_adsp_apr_events(events);
	}
	{
		char what[160];

		snprintf(what, sizeof(what), "%s to the interface, as Android's active state has them", board->what_pins);
		announce(what);
	}
	pins_on();
	if (!afe_on()) {
		goto out;
	}
	sleep_ms(20);
	pin_activity(board->pins[0].pin, board->pins[0].name, &changes, &ones);
	pin_activity(board->pins[1].pin, board->pins[1].name, &sync_changes, &sync_ones);
	say("sound: %s, %s\n", board->what_port, changes > 100 && sync_changes > 4 ? "THE BIT CLOCK AND FRAME SYNC RUN at the pins" :
	    "THE PINS DO NOT SHOW A RUNNING BIT CLOCK");
	if (level == 1) {
		for (uint64_t ms = 0; ms < seconds * 1000ull && !stopping; ms += 10) {
			sleep_ms(10);
		}
		ok = true;
		goto out;
	}
	if (!stream_on()) {
		goto out;
	}
	if (level == 4) {
		thread_t feeder;

		announce("the amplifiers, set up from Android's Music profile, powered down until Darwin plays");
		if (!amp_prepare(acf, acf_size)) {
			goto out;
		}
		hakios_adsp_fw_free(acf, acf_size);
		acf = NULL;
		hakios_idle_arg("sound_idle", &sound_idle_ms, HAKIOS_IDLE_SOUND);
		sound_idle_ms = MIN(sound_idle_ms, 1000u);
		hakios_idle_arg("sound_feed_wait", &feed_wait_ms, HAKIOS_IDLE_FEED);
		feed_wait_ms = MIN(feed_wait_ms, 20u);
		if (stopping) {
			goto out;
		}
		feeder_runs = true;
		if (kernel_thread_start(feeder_thread, NULL, &feeder) != KERN_SUCCESS) {
			feeder_runs = false;
			say("sound: no thread for the feeder\n");
			goto out;
		}
		thread_deallocate(feeder);
		watcher_runs = true;
		__atomic_store_n(&hold_allowed, true, __ATOMIC_RELEASE);
		hakios_audio_set_sink("the speakers (the audio DSP, hakios.sound.c)", darwin_sink);
		say("sound: WHAT DARWIN PLAYS GOES TO THE SPEAKERS from here on, %u.%03u dB under Android's level, until the run ends\n",
		    below / 8, below % 8 * 125);
		say("sound: amplifier hold %u ms, lead %u ms, health check every %u ms\n", amp_hold_ms, amp_lead_ms, amp_look_ms);
		say("sound: through the guard (hakios.guard.c): %u.%03u dB of gain first (sound_gain), then high-pass at 200 Hz; peaks "
		    "3 dB, the 0.2 s/3 s/60 s power 6/9/12 dB under full scale at Android's level\n", gain / 8, gain % 8 * 125);
		if (guard_as < below) {
			say("sound: sound_guard_as=%u: FOR A TEST the guard reckons the amplifiers %u.%03u dB under Android's level, louder "
			    "than they are, and holds back as much as it would there\n", guard_as, guard_as / 8, guard_as % 8 * 125);
		}
		lck_mtx_unlock(&sound_lock);
		watch();
		thread_terminate(current_thread());
	}
	if (level >= 3) {
		/* the clock runs (the port is started, the stream as well): the amplifiers can lock to it */
		announce("the amplifiers, set up from Android's Music profile, then started at the lowest volume");
		if (!amp_prepare(acf, acf_size) || !amp_start()) {
			goto out;
		}
	}
	/* (the amplifiers are faded in before the tone begins: they fade in on silence, and the tone starts at that level) */
	if (level >= 3 && !amp_volume(below, 50)) {
		goto out;
	}
	if (level >= 3) {
		say("sound: THE TONE PLAYS NOW for %u s: 1 kHz at -20 dBFS, both speakers, %u.%03u dB under Android's level\n",
		    seconds, below / 8, below % 8 * 125);
	}
	say_when("the tone begins");
	ok = play(seconds * 1000, level >= 3);
	say_when("the tone has ended");
	space_faults();
out:
	if (acf != NULL) {
		hakios_adsp_fw_free(acf, acf_size);
	}
	lck_mtx_unlock(&sound_lock);
	take_down();
	say("sound: %s; last: %s\n", ok ? "LEVEL DONE" : "STOPPED SHORT", last_write);
	thread_terminate(current_thread());
}

/*
 * The DSP's buffers taken at the start, once: the audio DSP comes up beside the system's start, and by the time it
 * has (half a minute, more with Wi-Fi) the window server's GPU buffers may have taken the kernel's data range, and a
 * megabyte of it is no longer there: kmem_alloc() then panics (the POCO F4, 6 November, gpu=1: "kmem_alloc(..., 1048576,
 * 0x100021): failed with 3" from sound_thread). shared_get() takes this one when it is there.
 */
__startup_func
static void
sound_reserve(void)
{
	uint32_t wanted = 0;

	if (!PE_parse_boot_argn("sound", &wanted, sizeof(wanted)) || wanted < 2) {
		return;
	}
	if (kmem_alloc(kernel_map, &buffer, SHARED_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		buffer = 0;
	}
	uint32_t voice = 0, audio = 0, stage = 0;
	PE_parse_boot_argn("munch_modem_voice", &voice, sizeof(voice));
	PE_parse_boot_argn("munch_modem_voice_audio", &audio, sizeof(audio));
	/*
	 * voice_audio=0  Reserve the shared ADSP mailbox for call audio stages 1 through 3.
	 */
	PE_parse_boot_argn("voice_audio", &stage, sizeof(stage));
	char flash_root[32];
	if (((voice == 1 && audio == 1) || (stage >= 1 && stage <= 3)) && !PE_parse_boot_arg_str("root_apfs", flash_root, sizeof(flash_root)) &&
	    kmem_alloc_contig(kernel_map, &voice_mailbox, HAKIOS_VOICE_MAILBOX_BYTES,
	    PAGE_MASK, (ppnum_t)((1ull << (32 - PAGE_SHIFT)) - 1),
	    (HAKIOS_VOICE_MAILBOX_BYTES >> PAGE_SHIFT) - 1, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		voice_mailbox = 0;
	}
	if (voice_mailbox != 0 && voice == 1 && audio == 1 && kmem_alloc_contig(kernel_map, &voice_work, VOICE_WORK_BYTES,
	    PAGE_MASK, (ppnum_t)((1ull << (32 - PAGE_SHIFT)) - 1), 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		voice_work = 0;
	}
	/*
	 * And the pin controller's megabyte of addresses, at the start rather than where pins_on() first needs it: ml_io_map()
	 * takes from a submap that was once full by then (osfmk/arm/io_map.c, IO_MAP_SIZE), and the kernel stopped right
	 * after "the MI2S pins ..." (the POCO F4, 6 November, gpu=1 wifi=1 sound=4).
	 */
	tlmm.base = ml_io_map(tlmm.phys, tlmm.size);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, sound_reserve);

void
hakios_sound_dsp_up(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("sound", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (hakios_soc_is("sm8250")) {
		PE_parse_boot_argn("sound_bits", &i2s_bits, sizeof(i2s_bits));
		port_rate = 96000;
		PE_parse_boot_argn("sound_rate", &port_rate, sizeof(port_rate));
		board_munch.clock_hz = port_rate * 2 * i2s_bits;
		say("sound: the interface: %u Hz, 2 slots of %u bits, its bit clock %u Hz\n", port_rate, i2s_bits, board_munch.clock_hz);
		board_munch.adm_bits = i2s_bits == 16 ? 16 : 24;
		hakios_munch_amp_slots(i2s_bits);
		board = &board_munch;
	} else if (!hakios_soc_is("sc7280")) {
		return;
	}
	if (level > board->levels) {
		say("sound: on %s only the levels up to %u are written: sound=%u\n", board->name, board->levels, board->levels);
		level = board->levels;
	}
	PE_parse_boot_argn("sound_secs", &seconds, sizeof(seconds));
	if (!PE_parse_boot_argn("sound_below", &below, sizeof(below)) && hakios_soc_is("sm8250")) {
		below = 96;     /* 12 dB under full scale, which is Android's level there (its gain is all in the samples) */
	}
	/* oosexgang/hakios-xnu-kernel aa962365: bound the parsed attenuation before using it. */
	below = MIN(below, 960u);
	/* Only Munch playback uses seconds. Other modes and boards keep the diagnostic wait in milliseconds. */
	if (level == 4 && board == &board_munch) {
		if (PE_parse_boot_argn("sound_pause", &sound_pause_s, sizeof(sound_pause_s)) && sound_pause_s == 0) {
			pause_ms = 0;        /* Preserve the existing fast startup override. */
		}
		sound_pause_s = MIN(sound_pause_s, 600u);
		PE_parse_boot_argn("sound_step_pause_ms", &pause_ms, sizeof(pause_ms));
	} else {
		PE_parse_boot_argn("sound_pause", &pause_ms, sizeof(pause_ms));
	}
	PE_parse_boot_argn("sound_guard_as", &guard_as, sizeof(guard_as));
	PE_parse_boot_argn("sound_gain", &gain, sizeof(gain));
	if (level == 4) {
		PE_parse_boot_argn("amp_hold_ms", &amp_hold_ms, sizeof(amp_hold_ms));
		/* xiongnemo/hakios-alioth b0b440c: hold the first sound while the amplifiers start. */
		amp_lead_ms = board == &board_munch ? 40 : 0;
		PE_parse_boot_argn("amp_lead_ms", &amp_lead_ms, sizeof(amp_lead_ms));
		PE_parse_boot_argn("amp_look_ms", &amp_look_ms, sizeof(amp_look_ms));
		amp_hold_ms = MIN(MAX(amp_hold_ms, 1000u), 600000u);
		amp_lead_ms = MIN(amp_lead_ms, 200u);
		amp_look_ms = MIN(MAX(amp_look_ms, 20u), 5000u);
	}
	if (gain > HAKIOS_GUARD_MAX_GAIN) {
		gain = HAKIOS_GUARD_MAX_GAIN;
	}
	hakios_guard_configure(true, gain);
	if (level >= 2 && level <= 3 && seconds > 3) {
		seconds = 3;            /* the test tone: three seconds at most */
	}
	running = true;
	if (kernel_thread_start(sound_thread, NULL, &thread) != KERN_SUCCESS) {
		running = false;
		say("sound: no thread\n");
		return;
	}
	thread_deallocate(thread);
}

void
hakios_sound_dsp_down(void)
{
	if (running) {
		take_down();
	}
}

void
hakios_sound_quiesce(void)
{
	hakios_speaker_quiesce();
	hakios_munch_amp_quiesce();
}
