/* Based on xiongnemo/hakios-alioth a26de6c devices/redmi-k40/overlays/xnu/files/osfmk/arm64/loader_return.c. */
/* APSS watchdog lease adapted from printlndarling/hakios-thyme dc1cc4e. */
/* OTG quiesce from xiongnemo/hakios-alioth 086d6e3. */
/* Threaded X55 shutdown follows JopangJovan/hackios-xnu-kernel-umi 4b09a24 (APSL 2.0). */
/*
 * Return-to-loader debug channel.
 *
 * On hardware without a serial port there is no way to get the kernel log
 * out. The XNU loader therefore leaves UEFI intact (no ExitBootServices) and
 * publishes the physical address of a return stub in /chosen/loader-return.
 * When the kernel has nothing more to do (panic, halt, timer) it collects its
 * message buffer, the panic buffer and any kprintf output, maps the stub 1:1
 * through TTBR0 and jumps to it with that log. The loader then restores the UEFI environment and writes
 * the log to storage.
 *
 * Only valid while the kernel does not drive hardware that UEFI also uses.
 */
/* Orderly manual return adapted from xiongnemo/hakios-alioth 4733a1d. */
#include <mach/mach_types.h>
#include <machine/atomic.h>
#include <kern/cpu_number.h>
#include <kern/debug.h>
#include <kern/startup.h>
#include <kern/thread_call.h>
#include <kern/processor.h>
#include <kern/recount.h>
#include <kern/task.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <kern/recount.h>
#include <kern/task.h>
#include <arm/cpu_internal.h>
#include <arm/machine_routines.h>
#include <arm64/psci_smp.h>
#include <arm64/proc_reg.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/board_config.h>
#include <vm/vm_page.h>
#include <vm/vm_compressor.h>
#include <vm/vm_object.h>
#include <vm/vm_map.h>
#include <vm/vm_kern.h>

/*
 * The console log handed back to the loader. A long session writes more than fits, and both
 * ends matter: the start of the boot is kept as it is, and of everything after it the most
 * recent part (a ring); room is left for what is appended on the way out (the kernel message
 * buffer, a panic's text). loader_log_linearize() puts the pieces in order before returning.
 */
#define LOADER_LOG_SIZE (1536 * 1024)
#define LOADER_LOG_HEAD (256 * 1024)
#define LOADER_LOG_RING (1024 * 1024)

#if defined(GENERIC_GIC_V3_IRQ)
extern void gic_v3_irq_quiesce(void);
extern void gic_v3_irq_cpu_shutdown(void);
#endif

void loader_log_putc(char c);
void loader_return(void);
static uint64_t loader_return_reason;   /* the loader's reason: 0 end of run, 3 power off, 4 restart */
void loader_return_manual(void);
extern void hakios_adreno_quiesce(void);
extern void hakios_adreno_stop(void);
extern void hakios_adreno_minute(void);
extern void hakios_wifi_stop(void);
extern void hakios_wifi_quiesce(void);
extern void hakios_munch_bt_quiesce(void) __attribute__((weak));
extern void hakios_munch_bt_stop(void) __attribute__((weak));
extern void hakios_adsp_stop(void);
extern void hakios_adsp_quiesce(void);
extern void hakios_mpss_stop(void);
extern void hakios_mpss_quiesce(void);
extern void hakios_ddr_quiesce(void);
extern void hakios_haptic_quiesce(void);
extern void hakios_torch_quiesce(void);
extern void hakios_camera_quiesce(void);
extern void hakios_munch_x55_stop(void) __attribute__((weak));
extern void hakios_munch_modem_quiesce(void) __attribute__((weak));    /* devices/munch/drivers/modem */
extern void hakios_slpi_quiesce(void) __attribute__((weak));   /* devices/munch/drivers/sensors (the sensor DSP) */
extern void hakios_slpi_stop(void) __attribute__((weak));
extern void hakios_munch_display_quiesce(void) __attribute__((weak));        /* devices/munch/drivers/display (page flips) */
extern void hakios_munch_display_trace(const char *where) __attribute__((weak));       /* return_trace=1 */
#define RETURN_TRACE(where) do { if (hakios_munch_display_trace != NULL) hakios_munch_display_trace(where); } while (0)
extern void hakios_mic_quiesce(void);
extern void hakios_ufs_quiesce(void);
extern void hakios_usb_quiesce(void);
extern void hakios_nfc_quiesce(void) __attribute__((weak));
extern void hakios_otg_quiesce(void);
extern void hakios_var_save_on_return(void);   /* drivers/storage/hakios.ufs.c: the data volume into the flash */
void loader_checkpoint(uint64_t n);

/* Also referenced from the early exception vector in start.s. */
/* oosexgang/hakios-xnu-kernel 299eb9c9: start.s flushes the early log in 64-byte steps. */
char     loader_log[LOADER_LOG_SIZE] __attribute__((aligned(64)));
uint32_t loader_log_len;
static bool     loader_return_entered;

/* One L1 table and one L2 table are enough to map a single 2 MB block. */
static uint64_t loader_l1[512] __attribute__((aligned(4096)));
static uint64_t loader_l2[512] __attribute__((aligned(4096)));

static uint32_t loader_log_ring_at;      /* where the next character goes in the ring */
static bool     loader_log_wrapped;
static bool     loader_log_linear;       /* the pieces have been put in order: only appending from now on */
static char     loader_log_scratch[LOADER_LOG_RING];

/*
 * Characters come from every processor, and from interrupt handlers on top of whatever was
 * writing one. The lock is of the simplest kind, good from the first line of C code to the
 * last of a panic; whoever cannot have it for a long while (its holder is gone: a panic
 * inside this very function) goes ahead without it.
 *
 * It holds its holder's MPIDR affinity, plus one (0: free), read from the processor itself and so there from the first
 * instruction: a processor that finds it holds the lock already (a panic while it was writing) goes ahead at once. And
 * once somebody has waited the long while in vain, nobody waits for it again: the processor that holds it is not coming
 * back, and without that every later character, of every processor, would wait as long -- upstream saw hours for the
 * rest of a log. (From oosexgang/hakios-xnu-kernel common 299eb9c9: loader_return: the log's lock knows its holder and,
 * once timed out, is not waited for again.)
 */
static uint32_t loader_log_lock;
static bool loader_log_lock_broken;

/* The CDC console drains a separate tail of the loader log in usb=2. */
#define LOADER_LOG_TEE (4 * 1024 * 1024) /* kern.hakios.conslog, alioth 950e868 */
char loader_log_tee[LOADER_LOG_TEE];
volatile uint64_t loader_log_tee_total;

void loader_log_usb_enable(void);

/*
 * The tee is always filled, as on alioth: logsave (kern.hakios.conslog) reads it on every boot, and a kit boot has no
 * usb=2 (the console's files stayed empty when only usb=2 turned the tee on). Kept for hakios.usb.c's call.
 */
void
loader_log_usb_enable(void)
{
}


static void loader_log_put_locked(char c);

/* oosexgang/hakios-xnu-kernel 299eb9c9: write without waiting on a recursive or abandoned lock. */
static bool
loader_log_lock_take(void)
{
	uint32_t owner = (uint32_t)(__builtin_arm_rsr64("MPIDR_EL1") & 0xffffff) + 1;

	if (os_atomic_load(&loader_log_lock, relaxed) == owner ||
	    os_atomic_load(&loader_log_lock_broken, relaxed)) {
		return false;
	}
	for (uint32_t tries = 0; tries < 10000000; tries++) {
		if (os_atomic_cmpxchg(&loader_log_lock, 0, owner, acquire)) {
			return true;
		}
	}
	if (!os_atomic_xchg(&loader_log_lock_broken, true, relaxed)) {
		const char *note = "\n[loader log lock timed out; writing without it]\n";

		for (; *note != 0; note++) {
			loader_log_put_locked(*note);
		}
	}
	return false;
}

void
loader_log_putc(char c)
{
	uint64_t daif;
	bool locked;

	if (c == '\r') {
		return;
	}
	daif = __builtin_arm_rsr64("DAIF");
	__builtin_arm_wsr("DAIFSet", DAIFSC_IRQF | DAIFSC_FIQF);
	locked = loader_log_lock_take();
	loader_log_put_locked(c);
	if (locked) {
		os_atomic_store(&loader_log_lock, 0, release);
	}
	__builtin_arm_wsr64("DAIF", daif);
}

/*
 * A whole line at once, under the lock: lines written from several processors at the same time
 * (tools/latency.py's "tl:" lines, a frame's on one and a touch's on another) are not mixed up.
 */
void loader_log_line(const char *line);

void
loader_log_line(const char *line)
{
	uint64_t daif;
	bool locked;

	daif = __builtin_arm_rsr64("DAIF");
	__builtin_arm_wsr("DAIFSet", DAIFSC_IRQF | DAIFSC_FIQF);
	locked = loader_log_lock_take();
	for (; *line != 0; line++) {
		if (*line != '\r') {
			loader_log_put_locked(*line);
		}
	}
	if (locked) {
		os_atomic_store(&loader_log_lock, 0, release);
	}
	__builtin_arm_wsr64("DAIF", daif);
}

static void
loader_log_put_locked(char c)
{
	loader_log_tee[loader_log_tee_total % LOADER_LOG_TEE] = c;
	os_atomic_store(&loader_log_tee_total, loader_log_tee_total + 1, release);

	if (loader_log_linear || loader_log_len < LOADER_LOG_HEAD) {
		if (loader_log_len < LOADER_LOG_SIZE) {
			loader_log[loader_log_len++] = c;
		}
	} else {
		loader_log[LOADER_LOG_HEAD + loader_log_ring_at] = c;
		if (++loader_log_ring_at == LOADER_LOG_RING) {
			loader_log_ring_at = 0;
			loader_log_wrapped = true;
		}
		if (!loader_log_wrapped) {
			loader_log_len = LOADER_LOG_HEAD + loader_log_ring_at;
		}
	}
}

/* Oldest first: the head, a note about what was dropped, then the ring from its oldest character. */
static void
loader_log_linearize(void)
{
	static const char note[] = "\n\n[... the log between the first 256 KB and the last 1 MB was dropped ...]\n\n";
	uint32_t older = LOADER_LOG_RING - loader_log_ring_at, n = LOADER_LOG_HEAD;

	if (loader_log_linear) {
		return;
	}
	loader_log_linear = true;
	if (!loader_log_wrapped) {
		return;
	}
	__builtin_memcpy(loader_log_scratch, loader_log + LOADER_LOG_HEAD + loader_log_ring_at, older);
	__builtin_memcpy(loader_log_scratch + older, loader_log + LOADER_LOG_HEAD, loader_log_ring_at);
	/* the note takes the place of the oldest characters of the ring */
	__builtin_memcpy(loader_log + n, note, sizeof(note) - 1);
	n += sizeof(note) - 1;
	__builtin_memcpy(loader_log + n, loader_log_scratch + sizeof(note) - 1, LOADER_LOG_RING - (sizeof(note) - 1));
	loader_log_len = LOADER_LOG_HEAD + LOADER_LOG_RING;
}

/* Patched by the loader: { magic, PA of its return stub, checkpoint to stop at, PA - VA }. See start.s. */
extern uint64_t loader_stub_slot[4];

/*
 * For a loader that watches from another processor core while the kernel runs (it starts the
 * kernel on a core of its choice and stays on the first one): a sign of life, and where the log
 * is, so that the log of a kernel that hangs -- or dies before it has said a word through any
 * other channel -- is not lost with it. The loader finds this by its first word in the kernel
 * it has loaded. The addresses are the kernel's virtual ones, filled in by the linker and so
 * valid from the first instruction; the loader knows the distance to the physical ones.
 */
struct loader_live {
	uint64_t magic;                 /* "XNULIVE!" */
	uint64_t heartbeat;             /* goes up every HV_WDT_PET_SECONDS while the kernel is alive */
	const char *log;                /* loader_log */
	const uint32_t *log_len;        /* how much of it is in use */
	const uint32_t *log_ring_at;    /* where the ring part is being written */
	const bool *log_wrapped;        /* the ring has gone round */
	uint64_t log_head, log_ring;    /* sizes of the two parts */
	const uint64_t *recording;      /* loader_recording: { physical address, length } of a screen recording */
	volatile uint64_t stop;         /* the loader's to write: the host has asked for the run to end */
	uint64_t magic2;                /* "XNULIVE2": what follows is there (a loader may meet an older kernel) */
	const uint64_t *sound;          /* loader_sound: the same for a recording of the sound */
	uint64_t magic3;                /* "XNULIVE3": untimed APSS watchdog lease */
};

/*
 * A screen recording (the display driver makes one with boot-arg rec_secs): where it is, for the
 * loader to hand to the host once the kernel is back. { physical address, bytes, kernel address }.
 */
uint64_t loader_recording[3];
/* ... and of the sound (/dev/hakios-audio makes one with boot-arg rec_sound). */
uint64_t loader_sound[3];

struct loader_live loader_live = {
	.magic = 0x214556494c554e58ULL, .log = loader_log, .log_len = &loader_log_len, .log_ring_at = &loader_log_ring_at,
	.log_wrapped = &loader_log_wrapped, .log_head = LOADER_LOG_HEAD, .log_ring = LOADER_LOG_RING,
	.recording = loader_recording,
	.magic2 = 0x324556494c554e58ULL, .sound = loader_sound,
	.magic3 = 0x334556494c554e58ULL,
};

/* Valid from the first instruction of C code: does not depend on gVirtBase/gPhysBase being set up. */
static inline uint64_t
static_kvtophys(const void *va)
{
	return (uint64_t)va + loader_stub_slot[3];
}

/*
 * Jump to the loader's return stub. reason: 0 = orderly end, 2 = checkpoint.
 * Returns only if no loader is listening.
 */
static void
loader_jump(uint64_t reason, uint64_t code)
{
#if ARM_PGSHIFT == 12
	uint64_t stub = loader_stub_slot[1];
	uint64_t tcr, t0sz;
	uint32_t own_core = 0;

	if (stub == 0 || loader_return_entered) {
		return;
	}

	tcr = __builtin_arm_rsr64("TCR_EL1");
	t0sz = tcr & 0x3f;
	/* The TTBR0 walk must start at L1 (1 GB per entry) and reach the stub. */
	if (t0sz < 25 || t0sz > 33 || (stub >> (64 - t0sz)) != 0) {
		return;
	}
	loader_return_entered = true;
#if defined(GENERIC_GIC_V3_IRQ)
	gic_v3_irq_quiesce();
	/*
	 * With a core of its own (bootcpu=) the kernel does not go back into the loader's code on
	 * this processor: the stub leaves the log where the loader's core finds it and has the
	 * firmware switch this one off. It must go as the other cores do (psci_smp_cpu_off()), with
	 * nothing pending: after a panic the "stop" signal and the timer are.
	 */
	if (PE_parse_boot_argn("bootcpu", &own_core, sizeof(own_core))) {
		__builtin_arm_wsr64("CNTV_CTL_EL0", CNTV_CTL_EL0_IMASKED);
		gic_v3_irq_cpu_shutdown();
	}
#endif

	loader_l1[stub >> 30] = static_kvtophys(loader_l2) | ARM_TTE_TYPE_TABLE | ARM_TTE_VALID;
	loader_l2[(stub >> 21) & 0x1ff] = (stub & ~0x1fffffULL) | ARM_TTE_VALID | ARM_TTE_TYPE_BLOCK |
	    ARM_TTE_BLOCK_AF | ARM_TTE_BLOCK_SH(SH_OUTER_MEMORY) | ARM_TTE_BLOCK_AP(AP_RWNA) |
	    ARM_TTE_BLOCK_ATTRINDX(CACHE_ATTRINDX_WRITEBACK);

	/*
	 * The stub turns the MMU off, and on real hardware dirty cache lines do
	 * not survive that: write the log back to RAM first.
	 */
	for (uintptr_t p = (uintptr_t)loader_log & ~63UL; p < (uintptr_t)loader_log + loader_log_len; p += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (p));
	}
	/* ... and a screen recording, and the note of where it is */
	for (uintptr_t p = loader_recording[2] & ~63UL; p < loader_recording[2] + loader_recording[1]; p += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (p));
	}
	/* oosexgang/hakios-xnu-kernel 8871a9c0: order these cache cleans after the handoff writes. */
	__asm__ volatile ("dc cvac, %0" : : "r" ((uintptr_t)loader_recording) : "memory");
	__asm__ volatile ("dc cvac, %0" : : "r" ((uintptr_t)loader_recording + 16) : "memory");
	for (uintptr_t p = loader_sound[2] & ~63UL; p < loader_sound[2] + loader_sound[1]; p += 64) {
		__asm__ volatile ("dc cvac, %0" : : "r" (p));
	}
	__asm__ volatile ("dc cvac, %0" : : "r" ((uintptr_t)loader_sound) : "memory");
	__asm__ volatile ("dc cvac, %0" : : "r" ((uintptr_t)loader_sound + 16) : "memory");
	__asm__ volatile ("dsb sy");

	register uint64_t r_ttbr0 __asm__("x0") = static_kvtophys(loader_l1);
	register uint64_t r_log __asm__("x2") = static_kvtophys(loader_log);
	register uint64_t r_len __asm__("x3") = loader_log_len;
	register uint64_t r_tcr __asm__("x4") = tcr;
	register uint64_t r_stub __asm__("x5") = stub;
	register uint64_t r_reason __asm__("x6") = reason;
	register uint64_t r_code __asm__("x7") = code;

	__asm__ volatile (
                "msr DAIFSet, #0xf\n"
                "bic x4, x4, #0x80\n"           /* TCR_EL1.EPD0: allow TTBR0 walks */
                "msr TCR_EL1, x4\n"
                "msr TTBR0_EL1, x0\n"
                "isb\n"
                "tlbi vmalle1\n"
                "dsb sy\n"
                "isb\n"
                "mov x0, x2\n"
                "mov x1, x3\n"
                "mov x2, x6\n"
                "mov x3, x7\n"
                "br x5\n"
                : : "r" (r_ttbr0), "r" (r_log), "r" (r_len), "r" (r_tcr), "r" (r_stub), "r" (r_reason), "r" (r_code));
	__builtin_unreachable();
#else
	(void)reason; (void)code;
#endif /* ARM_PGSHIFT == 12 */
}

extern char *debug_buf_base, *debug_buf_ptr;

/* bsd/sys/msgbuf.h (not includable from osfmk) */
struct msgbuf {
	int   msg_magic;
	int   msg_size;
	int   msg_bufx;         /* write pointer */
	int   msg_bufr;         /* read pointer */
	char *msg_bufc;         /* buffer */
};
extern struct msgbuf *msgbufp;

static void
loader_log_puts(const char *s)
{
	for (; *s; s++) {
		loader_log_putc(*s);
	}
}

/*
 * Everything printf()/IOLog()/os_log wrote ends up in the kernel message
 * buffer (what dmesg shows), whether or not a console displayed it.
 */
static void
loader_log_append_msgbuf(void)
{
	struct msgbuf *mb = msgbufp;

	if (mb == NULL || mb->msg_bufc == NULL || mb->msg_size <= 0 || mb->msg_bufx < 0 || mb->msg_bufx > mb->msg_size) {
		return;
	}
	loader_log_puts("\n--- kernel message buffer ---\n");
	/* Keep the newest 256 KiB so the panic log still fits (xiongnemo/hakios-alioth). */
	int skip = mb->msg_size > 256 * 1024 ? mb->msg_size - 256 * 1024 : 0;
	for (int pass = 0; pass < 2; pass++) {
		int from = pass == 0 ? mb->msg_bufx : 0;
		int to = pass == 0 ? mb->msg_size : mb->msg_bufx;
		int dropped = MIN(to - from, skip);

		skip -= dropped;
		for (int i = from + dropped; i < to; i++) {
			if (mb->msg_bufc[i] != 0) {
				loader_log_putc(mb->msg_bufc[i]);
			}
		}
	}
}

void
loader_return(void)
{
	static bool quiescing;
	uint32_t mask_irqs = 0;

#if defined(GENERIC_PSCI_SMP)
	/*
	 * With more than one processor: the others switch themselves off first, and the rest of
	 * this is done by the boot processor, the one the loader gave us. This call comes back
	 * on that processor only (on another one it has it call loader_return() in its turn).
	 */
	psci_smp_stop_others();
	RETURN_TRACE("smp_stop");
#endif
	/* oosexgang/hakios-xnu-kernel 27b8103d: do not re-enter a driver quiesce after a panic. */
	if (quiescing) {
		loader_jump(0, 0);
		return;
	}
	quiescing = true;
	/* loader_quiesce_irqoff=1  Mask interrupts before driver quiesce, including on single-core boots (default 0). */
	if (PE_parse_boot_argn("loader_quiesce_irqoff", &mask_irqs, sizeof(mask_irqs)) && mask_irqs == 1) {
		(void) ml_set_interrupts_enabled(FALSE);
	}
	if (hakios_nfc_quiesce != NULL) {
		hakios_nfc_quiesce();
	}
	hakios_otg_quiesce();          /* halt host DMA before the gadget and firmware get the controller */
	hakios_usb_quiesce();          /* stop USB DMA before handing the controller back */
	RETURN_TRACE("usb_quiesce");
	hakios_ufs_quiesce();          /* this kernel's requests to the storage done, UEFI's list as it was, for the log */
	RETURN_TRACE("ufs_quiesce");
	hakios_adreno_quiesce();       /* the GPU block, if it was started, has tables in memory that is about to be reused */
	RETURN_TRACE("adreno_quiesce");
	if (hakios_munch_bt_quiesce != NULL) {
		hakios_munch_bt_quiesce();
		RETURN_TRACE("bt_quiesce");
	}
	hakios_wifi_quiesce();         /* the Wi-Fi DSP, if it still runs (a panic), is not left to itself */
	RETURN_TRACE("wifi_quiesce");
	hakios_adsp_quiesce();         /* nor the audio DSP */
	RETURN_TRACE("adsp_quiesce");
	if (hakios_slpi_quiesce != NULL) {
		hakios_slpi_quiesce();  /* nor the sensor DSP */
		RETURN_TRACE("slpi_quiesce");
	}
	if (hakios_munch_display_quiesce != NULL) {
		hakios_munch_display_quiesce();         /* the display engine back on Silicium's framebuffer */
		RETURN_TRACE("display_quiesce");
	}
	hakios_mpss_quiesce();         /* nor the modem */
	RETURN_TRACE("mpss_quiesce");
	if (hakios_munch_modem_quiesce != NULL) {
		hakios_munch_modem_quiesce();  /* (the POCO F4's X55, on its PCIe 2) */
		RETURN_TRACE("modem_quiesce");
	}
	hakios_ddr_quiesce();          /* and the vote for the memory's bandwidth taken away */
	RETURN_TRACE("ddr_quiesce");
	hakios_haptic_quiesce();       /* the vibration motor's chip back into reset, if it was let out */
	RETURN_TRACE("haptic_quiesce");
	hakios_torch_quiesce();        /* the flashlight off, if it was lit */
	RETURN_TRACE("torch_quiesce");
	hakios_camera_quiesce();       /* the camera powered down, if it was powered up */
	RETURN_TRACE("camera_quiesce");
	hakios_mic_quiesce();          /* (what the microphones' path did, said again: it happens in the log's middle) */
	RETURN_TRACE("mic_quiesce");
	/*
	 * A panic's text is first collected in the panic buffer and only later
	 * flushed to the console; if the console itself is what failed, that
	 * never happens. Append the buffer so the loader gets it either way.
	 */
	loader_log_linearize();
	if (!loader_return_entered) {
		loader_log_append_msgbuf();
	}
	if (!loader_return_entered && debug_buf_base != NULL && debug_buf_ptr > debug_buf_base &&
	    (size_t)(debug_buf_ptr - debug_buf_base) < 256 * 1024) {
		loader_log_puts("\n--- panic buffer ---\n");
		for (const char *c = debug_buf_base; c < debug_buf_ptr; c++) {
			loader_log_putc(*c);
		}
	}
	loader_jump(loader_return_reason, 0);
}

/* Bring-up aid: stop here if the loader asked for checkpoint n. */
void
loader_checkpoint(uint64_t n)
{
	uint32_t hang = 0;

	if (loader_stub_slot[2] == n) {
		loader_jump(2, n);
	}
	/* Opt-in loader recovery test adapted from xiongnemo/hakios-alioth. */
	if (n >= 17 && PE_parse_boot_argn("test_hang", &hang, sizeof(hang)) && hang == n) {
		loader_log_puts("\n--- test_hang: stopping at the requested checkpoint ---\n");
		__asm__ volatile ("msr daifset, #0xf");
		for (;;) {
			__asm__ volatile ("wfe");
		}
	}
}

/*
 * boot-arg loader_return_after=<seconds>: hand control back to the loader
 * after that long, whatever the kernel is doing. This is how the log gets out
 * when the kernel does not panic but simply waits (e.g. for a root device).
 */
/*
 * For trying the ways out when there is more than one processor: boot-arg return_cpu=<n> has
 * that processor make the timed return, from an interrupt handler -- any but the boot processor
 * has to hand it over (psci_smp_stop_others()) --, and return_panic=1 makes a panic of it.
 */
static void
loader_return_test(void *as_panic)
{
	if (as_panic != (void *)1) {
		panic("return_panic: the panic that was asked for, on cpu %d", cpu_number());
	}
	loader_return();
}

/*
 * The timed return and "xl stop" are thread calls, and a thread call runs on whichever processor
 * has a worker free. On any but the boot processor the return is handed over by an interrupt
 * (psci_smp_stop_others()), and the boot processor then does all of it -- the storage, the GPU,
 * the DSPs -- from inside that interrupt's handler. Run 173038 (9 November, the second kernel of
 * a loader session) went that way and hung there, after "cpu 1 ends the system"; every return
 * made on the boot processor itself came back. So this thread goes to the boot processor first,
 * as thread_vm_bind_group_add() does, and the return is made there, in a thread.
 */
/*
 * A panel put to sleep while the screen was blanked (fb_sleep) is woken before the return: the loader shows its log on it,
 * and the next kernel's system draws on it. From a thread (it waits); a panic's way back cannot.
 */
extern int hakios_munch_panel_power(bool on) __attribute__((weak));

extern void hakios_munch_torch_stop(void) __attribute__((weak));       /* the POCO F4's flashlight, if Darwin left it lit */

static void
loader_return_wake_panel(void)
{
	if (hakios_munch_panel_power != NULL) {
		(void)hakios_munch_panel_power(true);
	}
	if (hakios_munch_torch_stop != NULL) {
		hakios_munch_torch_stop();
	}
}

static void
loader_return_move_to_boot_cpu(void)
{
	/*
	 * Bound in every case, not only when it is elsewhere: the GPU's and the DSPs' teardown that follows waits, and an
	 * unbound thread that happened to start on the boot processor went on from cpu 1 after one of those waits (run
	 * 185425: "cpu 1 ends the system", and the return hung as before).
	 */
	thread_bind(master_processor);
	if (cpu_number() != master_cpu) {
		thread_block(THREAD_CONTINUE_NULL);
	}
	if (cpu_number() != master_cpu) {
		static const char note[] = "loader_return: this thread did not get to the boot processor: the return is handed over\n";
		for (const char *c = note; *c; c++) {
			loader_log_putc(*c);
		}
	}
}

static bool return_worker_entered;

/* Timer, host and manual exits can all fire while the thread waits for a DSP. */
static bool
loader_return_claim_worker(void)
{
	return !__atomic_exchange_n(&return_worker_entered, true, __ATOMIC_ACQ_REL);
}

static void
loader_return_stop_devices(bool stop_mpss)
{
	hakios_adreno_stop();
	RETURN_TRACE("adreno_stop");
	if (hakios_munch_bt_stop != NULL) {
		hakios_munch_bt_stop();
		RETURN_TRACE("bt_stop");
	}
	hakios_wifi_stop();
	RETURN_TRACE("wifi_stop");
	if (hakios_munch_x55_stop != NULL) {
		hakios_munch_x55_stop();
		RETURN_TRACE("x55_stop");
	}
	hakios_adsp_stop();
	RETURN_TRACE("adsp_stop");
	if (hakios_slpi_stop != NULL) {
		hakios_slpi_stop();
		RETURN_TRACE("slpi_stop");
	}
	if (stop_mpss) {
		hakios_mpss_stop();
		RETURN_TRACE("mpss_stop");
	}
}

void
loader_return_manual(void)
{
	if (!loader_return_claim_worker()) {
		return;
	}
	RETURN_TRACE("begin");
	loader_return_move_to_boot_cpu();
	loader_return_wake_panel();
	RETURN_TRACE("wake_panel");
	loader_return_stop_devices(true);
	loader_return();
}

/*
 * iOS shutdown and restart (PEHaltRestart -> IOPlatformExpert::haltRestart -> PE_halt_restart, NULL until now, so
 * "slide to power off" only hung). The run ends as a manual return; the loader then powers the phone off (reason 3:
 * UEFI EfiResetShutdown, the PMICs off as with Android's power-off: a cold X55 on the next boot) or restarts it
 * (reason 4). Boot-arg halt_to_loader=0 leaves PE_halt_restart unset.
 */
extern int (*PE_halt_restart)(unsigned int type);

static int
hakios_halt_restart(unsigned int type)
{
	if (type != 0 /* kPEHaltCPU */ && type != 1 /* kPERestartCPU */) {
		return -1;
	}
	loader_return_reason = type == 0 ? 3 : 4;
	printf("\n--- iOS %s: back to the loader, which %s the phone ---\n", type == 0 ? "shutdown" : "restart",
	    type == 0 ? "powers off" : "restarts");
	loader_return_manual();
	loader_return_reason = 0;
	return -1;
}

__startup_func
static void
hakios_halt_restart_init(void)
{
	uint32_t on = 1;

	PE_parse_boot_argn("halt_to_loader", &on, sizeof(on));
	if (on && PE_halt_restart == NULL) {
		PE_halt_restart = hakios_halt_restart;
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hakios_halt_restart_init);

static void
loader_return_timer(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	static const char banner[] = "\n--- loader_return_after expired ---\n";
	uint32_t cpu = 0, as_panic = 0;

	if (!loader_return_claim_worker()) {
		return;
	}
	for (const char *c = banner; *c; c++) {
		loader_log_putc(*c);
	}
	PE_parse_boot_argn("return_panic", &as_panic, sizeof(as_panic));
	if (!PE_parse_boot_argn("return_cpu", &cpu, sizeof(cpu))) {
		RETURN_TRACE("begin");
		loader_return_move_to_boot_cpu();       /* (return_cpu=N asks for the other way on purpose) */
	}
	if (!as_panic) {
		loader_return_wake_panel();
		RETURN_TRACE("wake_panel");
		hakios_var_save_on_return();   /* the data volume kept, while the system is still whole */
		RETURN_TRACE("var_save");
		loader_return_stop_devices(true);
	}
	if (PE_parse_boot_argn("return_cpu", &cpu, sizeof(cpu)) && cpu <= (uint32_t)ml_get_max_cpu_number() &&
	    cpu_xcall((int)cpu, loader_return_test, (void *)(uintptr_t)(as_panic ? 2 : 1)) == KERN_SUCCESS) {
		for (;;) {
			delay_for_interval(1000, NSEC_PER_MSEC);        /* that processor ends it */
		}
	}
	loader_return_test((void *)(uintptr_t)(as_panic ? 2 : 1));
}

/*
 * boot-arg loader_return_wall=1 (alioth 03ba485): loader_return_after counted on CNTVCT_EL0, the counter that runs on
 * while the system sleeps (psci_smp.c's sleep loop counts by it). The timer above runs on mach_absolute_time(), which
 * stops for a sleep (ml_arm_sleep()), so a run that slept did not end at its time. With it, a sleeping system wakes for
 * the run's end (hakios_sleep_run_over()) and loader_stop_poll() ends the run within a second; the timer stays as the
 * end for a run that never slept. Off by default.
 */
static uint64_t loader_return_wall_at;          /* CNTVCT_EL0 of the run's end; 0: not asked for */

static uint64_t
loader_return_counter(void)
{
	__builtin_arm_isb(ISB_SY);
	return __builtin_arm_rsr64("CNTVCT_EL0");
}

__startup_func
static void
loader_return_timer_init(void)
{
	uint32_t seconds = 0, wall = 0;
	uint64_t deadline;

	if (!PE_parse_boot_argn("loader_return_after", &seconds, sizeof(seconds)) || seconds == 0) {
		return;
	}
	thread_call_t call = thread_call_allocate(loader_return_timer, NULL);
	clock_interval_to_deadline(seconds, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(call, deadline);
	if (PE_parse_boot_argn("loader_return_wall", &wall, sizeof(wall)) && wall != 0) {
		loader_return_wall_at = loader_return_counter() + (uint64_t)seconds * __builtin_arm_rsr64("CNTFRQ_EL0");
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, loader_return_timer_init);

/*
 * A loader that watches from another core also listens to the host, and passes on a request to
 * end the run ("xl stop") by setting loader_live.stop. Look once a second.
 */
static thread_call_t loader_stop_call;

static void
loader_stop_poll(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;

	if (loader_return_wall_at != 0 && loader_return_counter() >= loader_return_wall_at) {
		loader_return_wall_at = 0;
		loader_return_timer(NULL, NULL);      /* (loader_return_wall=1: the run's end by the counter, after a sleep) */
	}
	if (loader_live.stop) {
		if (!loader_return_claim_worker()) {
			return;
		}
		static const char banner[] = "\n--- the host asked for the end of the run: back to the loader ---\n";
		for (const char *c = banner; *c; c++) {
			loader_log_putc(*c);
		}
		RETURN_TRACE("begin");
		loader_return_move_to_boot_cpu();
		loader_return_wake_panel();
		RETURN_TRACE("wake_panel");
		hakios_var_save_on_return();
		RETURN_TRACE("var_save");
		loader_return_stop_devices(false);
		loader_return();
	}
	clock_interval_to_deadline(1, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(loader_stop_call, deadline);
}

__startup_func
static void
loader_stop_poll_init(void)
{
	loader_stop_call = thread_call_allocate(loader_stop_poll, NULL);
	loader_stop_poll(NULL, NULL);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, loader_stop_poll_init);

/*
 * boot-arg hv_wdt_pet=1: the loader has armed the Qualcomm hypervisor's
 * virtual watchdog (it resets the phone when a kernel hangs, so that test
 * runs need nobody at the device). Its timeout is at most 65 seconds; feed
 * it from a timer so that a healthy kernel can run for as long as it likes.
 */
#define VIRT_WDT_PET            0x86000007u
#define HV_WDT_PET_SECONDS      10

static thread_call_t hv_wdt_call;
static uint32_t hv_wdt_enabled;

#define APSS_WDT_PA     0x17c10000UL
#define APSS_WDT_RST    (0x04 / sizeof(uint32_t))
#define APSS_WDT_CTL    (0x08 / sizeof(uint32_t))
#define APSS_WDT_BARK   (0x10 / sizeof(uint32_t))
#define APSS_WDT_BITE   (0x14 / sizeof(uint32_t))

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
static volatile uint32_t *apss_wdt;

/* cpu0_ram=1  Inherit the loader's untimed Munch APSS watchdog lease (default 0). */
static void
apss_wdt_inherit(void)
{
	DTEntry chosen;
	const void *prop;
	unsigned size;
	uint32_t mode = 0;

	if (!PE_parse_boot_argn("cpu0_ram", &mode, sizeof(mode)) || mode != 1 ||
	    SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "hakios-apss-wdt-loader", &prop, &size) != kSuccess ||
	    size != sizeof(uint32_t) || *(const uint32_t *)prop != 2) {
		return;
	}
	volatile uint32_t *regs = (volatile uint32_t *)ml_io_map(APSS_WDT_PA, 0x1000);

	if (regs == NULL || regs[APSS_WDT_CTL] != 1 || regs[APSS_WDT_BARK] != 16u * 32768u - 1 ||
	    regs[APSS_WDT_BITE] != 32u * 32768u - 1) {
		printf("APSS watchdog: inherited lease could not be verified\n");
		return;
	}
	apss_wdt = regs;
	printf("APSS watchdog: inherited untimed CPU0 lease, bark 16 s, bite 32 s\n");
}

#define MEMORY_REPORT_BEATS     6               /* a line about memory every so many heartbeats */

extern unsigned int memorystatus_available_pages, memorystatus_available_pages_critical,
    memorystatus_available_pages_critical_base;
extern uint32_t c_segment_pages_compressed;
extern _Atomic uint64_t ramfs_pages_in_use;
extern void MiniIOSurfaceUsage(uint32_t *count, uint64_t *bytes);

/*
 * Where the memory is, in megabytes: for reading a session's log afterwards. "available" is what
 * the kernel's own count says (free and file-backed): below the first threshold it kills idle
 * daemons, and once none is left and it is below the second, whatever is next in line -- the
 * window server included.
 */
void hakios_memory_line(char *buf, size_t len);

/* The line itself (also kern.hakios_memory, for a job list to keep: bsd/miscfs/apfs/apfs_vfsops.c) */
void
hakios_memory_line(char *buf, size_t len)
{
#define MB(pages)       ((unsigned int)(((uint64_t)(pages) * PAGE_SIZE) >> 20))
	uint32_t surfaces = 0;
	uint64_t surface_bytes = 0;

	MiniIOSurfaceUsage(&surfaces, &surface_bytes);
	snprintf(buf, len, "memory: free %u, files %u, programs %u, wired %u (%u surfaces %u, ramfs %u), compressor %u "
	    "(holding %u) MB; available %u, kills below %u (the idle) and %u (anybody)\n",
	    MB(vm_page_free_count), MB(vm_page_pageable_external_count), MB(vm_page_pageable_internal_count),
	    MB(vm_page_wire_count), surfaces, (unsigned int)(surface_bytes >> 20),
	    MB(os_atomic_load(&ramfs_pages_in_use, relaxed)),
	    MB(VM_PAGE_COMPRESSOR_COUNT), MB(c_segment_pages_compressed),
	    MB(memorystatus_available_pages),
	    MB(memorystatus_available_pages_critical), MB(memorystatus_available_pages_critical_base));
#undef MB
}

/* Large kernel data allocation range metrics adapted from xiongnemo/hakios-alioth 1102b85. */
void hakios_data_range(uint32_t *size_mb, uint32_t *used_mb, uint32_t *hole_mb);

void
hakios_data_range(uint32_t *size_mb, uint32_t *used_mb, uint32_t *hole_mb)
{
	const struct mach_vm_range r = kmem_large_ranges[KMEM_RANGE_ID_DATA];
	mach_vm_offset_t at = r.min_address;
	uint64_t used = 0, hole = 0;
	vm_map_entry_t e;

	vm_map_lock_read(kernel_map);
	for (e = vm_map_first_entry(kernel_map); e != vm_map_to_entry(kernel_map); e = e->vme_next) {
		mach_vm_offset_t s = e->vme_start, t = e->vme_end;

		if (t <= r.min_address) {
			continue;
		}
		if (s >= r.max_address) {
			break;
		}
		s = MAX(s, r.min_address);
		t = MIN(t, r.max_address);
		if (s > at && s - at > hole) {
			hole = s - at;
		}
		used += t - s;
		at = t;
	}
	vm_map_unlock_read(kernel_map);
	if (r.max_address > at && r.max_address - at > hole) {
		hole = r.max_address - at;
	}
	*size_mb = (uint32_t)((r.max_address - r.min_address) >> 20);
	*used_mb = (uint32_t)(used >> 20);
	*hole_mb = (uint32_t)(hole >> 20);
}

static void
memory_report(void)
{
	char line[256];
	uint32_t size, used, hole;

	hakios_memory_line(line, sizeof(line));
	printf("%s", line);
	hakios_data_range(&size, &used, &hole);
	printf("memory: large data range %u MiB total, %u used, %u largest free span\n", size, used, hole);
	hakios_adreno_minute();                /* (and how warm the GPU is, if it is in use) */
}

static void
hv_wdt_feed(void)
{
	if (hv_wdt_enabled) {
		register uint64_t x0 __asm__("x0") = VIRT_WDT_PET;
		register uint64_t x1 __asm__("x1") = 0;
		register uint64_t x2 __asm__("x2") = 0;
		register uint64_t x3 __asm__("x3") = 0;

		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
		    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
	}
	if (apss_wdt != NULL) {
		apss_wdt[APSS_WDT_RST] = 1;
		__asm__ volatile ("dsb sy" : : : "memory");
	}
}

/*
 * For the boot processor while the system sleeps (psci_smp.c psci_smp_sleep_boot_cpu(), syssleep=1), when no thread call
 * runs: the watchdog fed and the heartbeat raised (FEED), as hv_wdt_pet() does, so that neither the hypervisor nor a
 * watching loader takes a sleeping kernel for a hung one. Says whether the host has asked for the run to end: the system
 * wakes for that, and loader_stop_poll() ends the run as usual a second later. Interrupts off, nothing else running.
 * (W8, from oosexgang/hakios-xnu-kernel common 8637bd1a: sleep: the system sleeps (syssleep=1).)
 */
bool hakios_sleep_alive(bool feed);

bool
hakios_sleep_alive(bool feed)
{
	if (feed) {
		hv_wdt_feed();
		loader_live.heartbeat++;
	}
	return loader_live.stop != 0;
}

/* For the same loop: the run's end has come by the counter (loader_return_wall=1) -- the system wakes for it */
bool hakios_sleep_run_over(void);

bool
hakios_sleep_run_over(void)
{
	return loader_return_wall_at != 0 && loader_return_counter() >= loader_return_wall_at;
}

/* Every HV_WDT_PET_SECONDS: feed the watchdog if there is one, and show any watching loader a sign of life. */
static void
hv_wdt_pet(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t deadline;

	hv_wdt_feed();
	if (++loader_live.heartbeat % MEMORY_REPORT_BEATS == 0) {
		memory_report();
	}

	clock_interval_to_deadline(HV_WDT_PET_SECONDS, NSEC_PER_SEC, &deadline);
	thread_call_enter_delayed(hv_wdt_call, deadline);
}

__startup_func
static void
hv_wdt_pet_init(void)
{
	apss_wdt_inherit();
	PE_parse_boot_argn("hv_wdt_pet", &hv_wdt_enabled, sizeof(hv_wdt_enabled));
	hv_wdt_call = thread_call_allocate(hv_wdt_pet, NULL);
	hv_wdt_pet(NULL, NULL);
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, hv_wdt_pet_init);


/* Ramfs backing pages adapted from xiongnemo/hakios-alioth. They are wired
 * VM pages accessed through the physical map without using kernel_map VA. */
static vm_object_t hakios_file_object;

void hakios_file_pages_init(void);
void *hakios_file_page_alloc(bool wait);
void hakios_file_page_free(void *page);

void
hakios_file_pages_init(void)
{
	if (hakios_file_object == VM_OBJECT_NULL) {
		hakios_file_object = vm_object_allocate((vm_object_size_t)64 << 30);
		hakios_file_object->copy_strategy = MEMORY_OBJECT_COPY_NONE;
	}
}

/* wait=false: never wait for memory (the page-out path may be the one asking) */
void *
hakios_file_page_alloc(bool wait)
{
	vm_page_t mem;
	pmap_paddr_t pa;

	while ((mem = vm_page_grab()) == VM_PAGE_NULL) {
		if (!wait) {
			return NULL;
		}
		VM_PAGE_WAIT();
	}
	vm_page_lock_queues();
	vm_page_wire(mem, VM_KERN_MEMORY_FILE, TRUE);
	vm_page_unlock_queues();
	pa = (pmap_paddr_t)ptoa(VM_PAGE_GET_PHYS_PAGE(mem));
	vm_object_lock(hakios_file_object);
	vm_page_insert_wired(mem, hakios_file_object, (vm_object_offset_t)(pa - gPhysBase), VM_KERN_MEMORY_FILE);
	vm_object_unlock(hakios_file_object);
	bzero((void *)phystokv(pa), PAGE_SIZE);
	return (void *)phystokv(pa);
}

void
hakios_file_page_free(void *page)
{
	pmap_paddr_t pa = kvtophys((vm_offset_t)page);
	vm_page_t mem;

	vm_object_lock(hakios_file_object);
	mem = vm_page_lookup(hakios_file_object, (vm_object_offset_t)(pa - gPhysBase));
	if (mem == VM_PAGE_NULL) {
		panic("hakios_file_page_free: %p (%#llx) is not a page of a file", page, (unsigned long long)pa);
	}
	vm_page_lock_queues();
	vm_page_free(mem);
	vm_page_unlock_queues();
	vm_object_unlock(hakios_file_object);
}

/* Default to quiet TCP logs, as in xiongnemo/hakios-alioth. tcp_init can
 * still read the same tcp_log boot argument. */
extern uint32_t tcp_log_enable_flags;
__startup_func
static void
tcp_log_quiet_init(void)
{
	uint32_t flags = 0;

	PE_parse_boot_argn("tcp_log", &flags, sizeof(flags));
	tcp_log_enable_flags = flags;
}
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, tcp_log_quiet_init);

/* PSCI version and capability queries and kernel thread census are adapted
 * from xiongnemo/hakios-alioth. The PSCI calls here only query firmware. */
static int64_t
psci_probe_call(bool hvc, uint64_t function, uint64_t arg1)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = arg1;
	register uint64_t x2 __asm__("x2") = 0;
	register uint64_t x3 __asm__("x3") = 0;

	if (hvc) {
		__asm__ volatile ("hvc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
		    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
	} else {
		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
		    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17");
	}
	return (int64_t)x0;
}

/*
 * Read on demand by kern.hakios.psci. Firmware is queried only with psci_probe=1.
 */
size_t hakios_psci_probe_text(char *buf, size_t size);

size_t
hakios_psci_probe_text(char *buf, size_t size)
{
	uint32_t want = 0;
	static const struct {
		const char *name;
		uint32_t id;
	} asked[] = {
		{ "CPU_SUSPEND (64)", 0xC4000001u }, { "PSCI_SET_SUSPEND_MODE", 0x8400000Fu },
		{ "SYSTEM_SUSPEND (64)", 0xC400000Eu }, { "CPU_DEFAULT_SUSPEND (64)", 0xC400000Cu },
		{ "PSCI_STAT_RESIDENCY (64)", 0xC4000010u }, { "PSCI_STAT_COUNT (64)", 0xC4000011u },
		{ "CPU_OFF", 0x84000002u }, { "AFFINITY_INFO (64)", 0xC4000004u },
	};
	size_t n = 0;
	int64_t version;
	DTEntry chosen;
	const void *method;
	unsigned int method_size;
	bool hvc;

	if (size < 1024) {
		return 0;
	}
	if (!PE_parse_boot_argn("psci_probe", &want, sizeof(want)) || want == 0) {
		return (size_t)scnprintf(buf, size, "off (boot-arg psci_probe=1 asks the firmware when this is read)\n");
	}
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "psci-method", &method, &method_size) != kSuccess ||
	    method_size != 4 || (memcmp(method, "hvc", 4) != 0 && memcmp(method, "smc", 4) != 0)) {
		return (size_t)scnprintf(buf, size, "PSCI conduit unavailable\n");
	}
	hvc = memcmp(method, "hvc", 4) == 0;
	version = (int32_t)psci_probe_call(hvc, 0x84000000u, 0);      /* PSCI_VERSION */
	if (version < 0) {
		return (size_t)scnprintf(buf, size, "PSCI_VERSION returned %lld\n", version);
	}
	n += (size_t)scnprintf(buf + n, size - n, "PSCI %lld.%lld (%#llx), by %s\n", (version >> 16) & 0xffff,
	    version & 0xffff, (unsigned long long)version, hvc ? "HVC" : "SMC");
	for (unsigned i = 0; i < sizeof(asked) / sizeof(asked[0]); i++) {
		int64_t r = (int32_t)psci_probe_call(hvc, 0x8400000Au, asked[i].id);     /* PSCI_FEATURES */

		n += (size_t)scnprintf(buf + n, size - n, "FEATURES %s (%#x): %lld (%#llx)%s\n", asked[i].name, asked[i].id,
		    r, (unsigned long long)r, r < 0 ? " = not supported" : "");
	}
	return n;
}

/*
 * The kernel thread census reports IDs, switch counts, CPU time in
 * microseconds, priorities and names for kern.hakios.kthreads.
 */
size_t hakios_kthreads_text(char *buf, size_t size);

size_t
hakios_kthreads_text(char *buf, size_t size)
{
	size_t n = 0;
	unsigned count = 0;
	bool truncated = false;
	thread_t th;

	task_lock(kernel_task);
	queue_iterate(&kernel_task->threads, th, thread_t, task_threads) {
		char name[MAXTHREADNAMESIZE] = "";
		uint64_t ns = 0;

		if (size - n < sizeof(name) + 96) {
			truncated = true;
			break;
		}
		absolutetime_to_nanoseconds(recount_thread_time_mach(th), &ns);
		if (get_bsdthread_info(th) != NULL) {
			thread_get_thread_name(th, name);
			name[sizeof(name) - 1] = '\0';
		}
		n += (size_t)snprintf(buf + n, size - n, "%llu %u %llu %d %s\n", thread_tid(th),
		    __atomic_load_n(&th->c_switch, __ATOMIC_RELAXED), ns / 1000, th->sched_pri, name[0] ? name : "-");
		count++;
	}
	task_unlock(kernel_task);
	n += (size_t)snprintf(buf + n, size - n, "# %u kernel threads%s\n", count, truncated ? " (truncated)" : "");
	return n;
}
