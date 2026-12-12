/* Based on xiongnemo/hakios-alioth a26de6c devices/redmi-k40/overlays/xnu/files/iokit/Kernel/hakios.gpu.cpp. */
/*
 * HakiosGPU: the phone's Adreno for programs to draw with.
 * IRQ waits, per-client spaces and IOSurface caching adapted from xiongnemo/hakios-alioth 1102b85.
 *
 * bsd/dev/hakios.adreno.c wakes the GPU and, with boot-arg adreno_keep=1, keeps it on and
 * starts this service. A program that opens it speaks the interface of Linux's msm DRM driver,
 * the one Mesa's freedreno knows: every request of that interface is a call of the user client
 * with the request's number as the selector and the request's structure passed in and back
 * (userland: tools/mesa/hakios-drm, which stands in for libdrm inside Mesa). What Linux does
 * with mmap() on the device is the client memory of the type that is the buffer's handle.
 *
 * What there is of the interface is what freedreno uses to draw: parameters, buffers (made,
 * told their address in the GPU's address space, mapped, given back), submission of command
 * buffers, and waiting for one to be done. A buffer is wired kernel memory entered into the 3D
 * core's SMMU context; it is zero when made, and write-combined: what the program writes goes to
 * memory, where the GPU reads it, and not into this processor's cache (as Linux maps them for
 * freedreno; boot-arg gpu_cached=1 makes them ordinary memory, pushed out of the cache whenever
 * the GPU is given something to do: see submit()).
 *
 * One request is not Linux's: a buffer that is the memory of an IOSurface (surfaceBuffer()), for
 * drawing into what the display shows and for reading pictures where other programs have drawn
 * them. Linux hands such memory around as file descriptors; here it has a name already. That
 * memory is ordinary, cached memory, which everybody else reads and writes as such.
 *
 * GPU work is tracked by sequence-number fences.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <sys/systm.h>
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);

#include "MiniIOSurface.h"

extern "C" void hakios_data_range(uint32_t *size_mb, uint32_t *used_mb, uint32_t *hole_mb);
extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);

extern "C" {
/* bsd/dev/hakios.adreno.c ("the GPU kept on"; declared in bsd/sys/hakios.input.h, which is not seen from here) */
bool hakios_gpu_ready(void);
bool hakios_gpu_parameter(uint32_t which, uint64_t * value);
uint64_t hakios_gpu_address(uint64_t size);
void hakios_gpu_address_free(uint64_t address, uint64_t size);
bool hakios_gpu_map(uint64_t address, uint64_t phys, bool read_only);
void hakios_gpu_mapped(void);
void hakios_gpu_to_memory(void * start, uint64_t size);
void hakios_gpu_from_memory(void * start, uint64_t size);
uint32_t hakios_gpu_submit(const uint64_t * addresses, const uint32_t * words, uint32_t count);
/* a client's own address space (boot-arg gpu_spaces=1; NULL: the shared one) */
bool hakios_gpu_spaces_on(void);
void * hakios_gpu_space_new(void);
void hakios_gpu_space_free(void * space);
bool hakios_gpu_map_in(void * space, uint64_t address, uint64_t phys, bool read_only);
void hakios_gpu_mapped_in(void * space);
bool hakios_gpu_unmap_in(void * space, uint64_t address, uint64_t size);
uint32_t hakios_gpu_submit_in(void * space, const uint64_t * addresses, const uint32_t * words, uint32_t count);
uint32_t hakios_gpu_fixes(void);                /* (12-06, W8) boot-arg gpu_fixes=MASK: hakios.adreno.c says each bit */
extern uint32_t gpu_log;
bool hakios_gpu_done(uint32_t fence);
/* (11-19) the 3D core's interrupt, boot-arg gpu_irq=1: whether the waits may sleep until it, on what, and its counts */
bool hakios_gpu_irq_ready(void);
uint64_t hakios_gpu_irq_last(void);
bool hakios_gpu_irq_raised(void);
void hakios_gpu_irq_late(uint32_t * n, uint64_t * sched, uint64_t * lock);
int hakios_gpu_irq_wait(uint32_t fence, uint64_t deadline, lck_mtx_t * held);
void hakios_gpu_irq_counts(uint64_t * arrived, uint64_t * empty);
uint32_t hakios_gpu_last(void);
void hakios_gpu_worked(uint64_t * microseconds, uint32_t * submissions, uint32_t by[7]);
void hakios_gpu_report(const char * why);
void hakios_gpu_stop(void);
int hakios_gpu_sleep(void);
bool hakios_gpu_wake(void);
bool hakios_gpu_hung(void);
bool hakios_gpu_recover(void);
bool hakios_gpu_fence_failed(uint32_t fence);
bool hakios_gpu_space_faulted(void * space);
void hakios_gpu_test_hang(void);
extern bool hakios_screen_off;
void hakios_gpu_screen_state(bool on);
void hakios_gpu_dcvs(uint32_t submissions);

void HakiosGPUStart(void);
void HakiosGPUStop(void);
void HakiosGPUTick(void);
bool HakiosGPUGovernorLock(uint32_t *submissions);
void HakiosGPUGovernorUnlock(void);
void hakios_gpu_screen(bool on);
void MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes);
}

/* Linux's include/uapi/drm/msm_drm.h and drm.h: the requests' numbers and structures. */
enum {
	kDrmGemClose            = 0x09,
	kMsmGetParam            = 0x40,
	kMsmSetParam            = 0x41,
	kMsmGemNew              = 0x42,
	kMsmGemInfo             = 0x43,
	kMsmGemCpuPrep          = 0x44,
	kMsmGemCpuFini          = 0x45,
	kMsmGemSubmit           = 0x46,
	kMsmWaitFence           = 0x47,
	kMsmGemMadvise          = 0x48,
	kMsmSubmitQueueNew      = 0x4a,
	kMsmSubmitQueueClose    = 0x4b,
	kMsmSubmitQueueQuery    = 0x4c,
	kHakiosUserMemory      = 0x7d,
	kHakiosSurface         = 0x7e,         /* ours: an IOSurface's memory as a buffer */
	kHakiosShow            = 0x7f,         /* ours: pixels of the caller's onto the panel, to see a test's result */
};

struct msm_timespec {
	int64_t seconds, nanoseconds;           /* of the clock that goes on while the machine sleeps */
};
struct msm_param {
	uint32_t pipe, param;
	uint64_t value;
	uint32_t len, pad;
};
struct msm_gem_new {
	uint64_t size;
	uint32_t flags, handle;
};
struct msm_gem_info {
	uint32_t handle, info;
	uint64_t value;
	uint32_t len, pad;
};
struct msm_gem_cpu_prep {
	uint32_t handle, op;
	struct msm_timespec timeout;
};
struct msm_gem_submit_cmd {
	uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs;
	uint64_t relocs;
};
struct msm_gem_submit_bo {
	uint32_t flags, handle;
	uint64_t presumed;
};
struct msm_gem_submit {
	uint32_t flags, fence, nr_bos, nr_cmds;
	uint64_t bos, cmds;
	int32_t fence_fd;
	uint32_t queueid;
	uint64_t in_syncobjs, out_syncobjs;
	uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};
struct msm_wait_fence {
	uint32_t fence, flags;
	struct msm_timespec timeout;
	uint32_t queueid;
};
struct msm_gem_madvise {
	uint32_t handle, madv, retained;
};
struct msm_submitqueue {
	uint32_t flags, prio, id;
};
struct msm_submitqueue_query {
	uint64_t data;
	uint32_t id, param, len, pad;
};
struct drm_gem_close {
	uint32_t handle, pad;
};
struct hakios_user_memory {
	uint64_t address, size;                 /* in the caller, in whole pages */
	uint32_t handle;                        /* back: the buffer */
	uint32_t flags;
};
struct hakios_surface {
	uint32_t surface;                       /* the IOSurface's ID */
	uint32_t handle;                        /* kHakiosDescribe: no buffer is wanted; else, back: the buffer, */
	uint64_t size;                          /* how big it is, */
	uint32_t offset, rowBytes;              /* where the pixels start in it and how long a row of them is, */
	uint32_t width, height, pixelFormat, planes;    /* and what they are */
};
struct hakios_show {
	uint64_t pixels;
	uint32_t width, height, rowBytes, pad;
};

#define kHakiosDescribe        0xffffffffu

#define MSM_INFO_GET_OFFSET     0
#define MSM_INFO_GET_IOVA       1
#define MSM_INFO_SET_NAME       2
#define MSM_INFO_GET_FLAGS      5
#define MSM_BO_GPU_READONLY     0x00000002
#define MSM_PREP_NOSYNC         0x04
#define MSM_SUBMIT_CMD_BUF      1
#define MSM_SUBMIT_BO_WRITE     0x0002
#define MSM_SUBMIT_FENCE_FD_OUT 0x20000000

#define GPU_BUFFERS             8192            /* a client's, at most */
#define GPU_BUFFER_MAX          (256u << 20)
#define GPU_SUBMIT_CMDS         128
#define GPU_SUBMIT_BOS          8192

/*
 * (2026-12-06, W8) Boot-arg gpu_fixes=MASK: upstream's review fixes of 11-17..19, one bit each, off by default; the list
 * with their commits is at hakios_gpu_fixes() in bsd/dev/hakios.adreno.c.
 */
#define GPU_FIX_CLOSED          0x008u          /* 51fc677c, b12ed454 */
#define GPU_FIX_LOG_LIMIT       0x040u          /* 7a9ecefe */
#define GPU_FIX_SHOW_ROOT       0x100u          /* b12ed454 */

static inline bool
gpuFix(uint32_t bit)
{
	return (hakios_gpu_fixes() & bit) != 0;
}

/*
 * (gpu_fixes 0x40) Whether a refusal of a client's request is still said in the log: the first 64 of a boot. Any program
 * may open the GPU and ask what it likes as often as it likes, and every refusal was a line -- the kernel's log filled
 * by one loop. Without the bit, every one as before.
 * from oosexgang/hakios-xnu-kernel common 7a9ecefe: gpu: a refused request of a client's is said in the log for the
 * first 64 of a boot (any program could fill the kernel's log with one loop of bad submissions)
 */
static bool
gpuRefusalSaid(void)
{
	static volatile uint32_t said;

	if (!gpuFix(GPU_FIX_LOG_LIMIT)) {
		return true;
	}
	if (said >= 64) {
		return false;
	}
	return OSIncrementAtomic((volatile SInt32 *) &said) <= 64;
}
#define GPU_PATIENCE_MS         5000            /* for a buffer or a submission that somebody waits for without a limit */
#define GPU_ASK_AGAIN_US        50              /* while waiting for the core: how long between two looks at how far it is
	                                                 * (200 put idle frames on two peaks 220 us apart: 0.1 ms on average
	                                                 * of every frame's way to the flip, work/research/gpu-120hz.md) */
#define GPU_PUSH_AGAIN_MS       4               /* a surface is pushed out of the cache again for a submission this long after the last */

static uint32_t gSubmissionsSinceTick;
static IOLock * gGPULock;                       /* around everything that is the GPU's (hakios_gpu_...) */
static bool gGPUReported;
static bool gGPUStopping;
static bool gGPUCached;                         /* boot-arg gpu_cached=1 */

/* What the last seconds' submissions were and cost here, for the log. */
static struct {
	uint64_t since, flushing, waiting, taking;      /* times of the processor's clock */
	uint64_t forgot;
	uint64_t flushed;                       /* bytes sent out of the cache */
	uint32_t submissions, commands, buffers, surfaces, waits, over;
	uint32_t made, given_again;             /* buffers of their own made for programs, and of those kept ones given again */
	uint64_t making;                        /* ... and the time it took to make the others */
	uint32_t invalidated;                   /* surfaces the GPU wrote, out of this processor's cache before they are shown */
	uint64_t invalidating;                  /* ... and the time that took */
	uint32_t pushes;                        /* (11-17) surfaces pushed out of the cache for a submission ... */
	uint64_t biggest_push;                  /* ... and the biggest of them, bytes */
	uint32_t irq_woken, irq_timed;          /* (11-19, gpu_irq=1) waits' sleeps ended by the interrupt / by the 2 ms */
	uint32_t irq_missed;                    /* ... of the latter, those that found the fence done (an interrupt lost) */
	uint32_t irq_soon, irq_soon_done;       /* (11-19) 0.2 ms looks after a wake without the fence, and those that found it */
	uint32_t irq_missed_woke;               /* (11-19) of irq_missed: an interrupt came during the sleep all the same */
	uint32_t irq_missed_raised;             /* ... none came, and the core's interrupt bit was set at the look */
	uint32_t irq_missed_after;              /* ... one came after the sleep's deadline, before the look (gGPULock taken again) */
	uint64_t irq_missed_late;               /* ... how late the looks came after their deadlines, together */
	uint32_t push_n[4];                     /* (11-19) surfaces pushed for: the seed moved, mapped here, written, interval */
	uint64_t push_bytes[4];                 /* ... and their bytes */
	uint32_t gpuonly_skips;                 /* (11-19) interval pushes left out for surfaces said GPU-only (gpu_push_gpuonly) */
	uint64_t gpuonly_bytes;
	uint32_t wrapped;                       /* (11-19) surfaces around a program's memory made GPU buffers (gpu_wrap=1) */
	uint32_t freed;                         /* (11-19) buffers given back (freeBuffer), and the time in it, the lock held */
	uint64_t freeing;
	uint32_t scan_held, scan_gave_up;       /* (11-19, fb_swap_async) submissions held for the surface on the panel */
	uint64_t scan_holding;                  /* ... and for how long together (processor's clock) */
} gGPUStat;
static uint64_t gIrqSeen, gIrqEmptySeen;        /* (11-19) the interrupt's counts at the last 5-s line */
static TUNABLE(uint32_t, gInvalScan, "gpu_inval_scan", 0);
/*
 * (the K40's, 11-17) Test roads for the cache pass of a submission (submit()). It pushes a surface's every line out of
 * this processor's cache when its seed moved, when this program has the buffer mapped, when it was last pushed
 * gpu_push_ms ago or more -- and whenever the submission names it for WRITING. freedreno names every buffer for
 * reading and writing alike, so that last reason is every submission: 3-3.5 MB pushed a submission while Flutter
 * animates, 94-162 us each, 215-370 ms of the submitting threads' time every 5 s (rounds b12/b13), for surfaces only
 * the GPU writes -- a drawable, CoreAnimation's frames -- whose lines this processor never dirtied.
 * gpu_push_write=0: naming a surface for writing is no reason by itself. gpu_push_ms=N: the again-interval.
 */
static TUNABLE(uint32_t, gPushWrite, "gpu_push_write", 1);
static TUNABLE(uint32_t, gPushAgainMs, "gpu_push_ms", GPU_PUSH_AGAIN_MS);
/* (11-19) the interval rule left out for surfaces said GPU-only (MiniIOSurface.h gpu_only; submit() says why) */
static TUNABLE(uint32_t, gPushGPUOnly, "gpu_push_gpuonly", 0);
/* (11-19) a surface around a program's memory made a GPU buffer when its rows and start allow (surfaceBuffer()) */
static TUNABLE(uint32_t, gWrapImport, "gpu_wrap", 0);
/*
 * (11-19) ... and its own interval: census c6 (gpu_wrap=1) moved the compositor's cost from copying and hashing those
 * surfaces to pushing them -- 3-5 GB in 5 s in home flicks, Control Center and the app switcher on the 4 ms rule. They
 * are pictures (decoded images, the apps' snapshots) seldom drawn again; one drawn again without a seed shows that
 * much later at most. 0: gpu_push_ms's.
 *
 * (2026-12-12, from xiongnemo/hakios-alioth 33ef057) 100 is the default there after 8 census boots: ~90 % fewer cache
 * pushes in home, Control Center and the switcher, backboardd's kernel share -3..-6 points, frames unchanged.
 * gpu_wrap_ms=0: as before.
 */
static TUNABLE(uint32_t, gWrapAgainMs, "gpu_wrap_ms", 100);

/*
 * (11-19) fb_swap_async=1 (MiniIOMobileFramebuffer.cpp): CoreAnimation is back from SwapEnd before the GPU has drawn its
 * frame, and may have the next one drawn into the surface still on the panel (it draws into two or three in turn). So
 * while a newer frame is on its way there, the display's driver names the surface on the panel here (0: none), and a
 * submission that names it waits in submit() until that is over -- the newer frame's flip taken -- SCAN_GUARD_MS at most.
 * (freedreno names every buffer for reading and writing alike: a submission that only reads it waits too; none should:
 * a frame reads the one before it, not the one before that.)
 * 50 ms (20 in 298a95e: census c19, 24,371 held, one gave up -- as Flutter Check started, its frame slow to draw): the
 * newer frame was handed over before the held submission was made, so its flip never waits for it; the bound is only
 * for a frame never shown.
 */
#define SCAN_GUARD_MS           50
static uint32_t gScanGuard;
static IOLock * gScanGuardLock;

/*
 * (11-19) A buffer's memory let go of AFTER gGPULock: freeBuffer(), reap() and dropKept() released it under the lock,
 * and letting go of tens of MB frees as many pages -- milliseconds, while every GPU wait of the system waited for the
 * lock (census c25-c27: 0.4-3.6 ms on average in the windows where an application closed and the next one started).
 * The GPU's pages of it are taken away under the lock as before; the memory itself goes on a thread call of its own.
 */
static IOLock * gReleaseLock;
static OSArray * gReleaseList;
static thread_call_t gReleaseCall;

static void
releaseWork(thread_call_param_t, thread_call_param_t)
{
	for (;;) {
		IOLockLock(gReleaseLock);
		OSArray * list = gReleaseList;

		gReleaseList = NULL;
		IOLockUnlock(gReleaseLock);
		if (list == NULL) {
			return;
		}
		list->release();                        /* (and with it what it holds) */
	}
}

/* Takes over one reference of `o` (with gGPULock held, or not). */
static void
releaseLater(OSObject * o)
{
	bool queued = false;

	if (o == NULL) {
		return;
	}
	if (gReleaseLock != NULL && gReleaseCall != NULL) {
		IOLockLock(gReleaseLock);
		if (gReleaseList == NULL) {
			gReleaseList = OSArray::withCapacity(16);
		}
		queued = gReleaseList != NULL && gReleaseList->setObject(o);
		IOLockUnlock(gReleaseLock);
	}
	o->release();                                   /* (the list's own reference holds it, if it was queued) */
	if (queued) {
		thread_call_enter(gReleaseCall);
	}
}

extern "C" void
hakios_gpu_scan_guard(uint32_t sid)
{
	if (gScanGuardLock == NULL || __atomic_load_n(&gScanGuard, __ATOMIC_RELAXED) == sid) {
		return;
	}
	IOLockLock(gScanGuardLock);
	__atomic_store_n(&gScanGuard, sid, __ATOMIC_RELEASE);
	IOLockWakeup(gScanGuardLock, &gScanGuard, false);
	IOLockUnlock(gScanGuardLock);
}

/*
 * Ordinary memory the GPU may have written (an IOSurface, a client's own pages): what this processor's cache
 * holds of it is forgotten once the submission is done, before anybody here reads it. Pushing it out of the
 * cache before the submission (submit()) is not enough: whatever is read of it meanwhile -- the display's
 * driver reads the surfaces it shows, a program the picture it has drawn, the processor reads ahead of
 * itself -- comes back into the cache as it was before the GPU wrote it, and is read from there afterwards.
 * On the POCO F4 that was icons black (read when the surface was still zero) and rows of the last frame
 * among the new one's (6 November). Each entry holds a reference to the memory, so that its pages stay
 * wired and its own until then. With the lock held.
 */
struct gpu_dirty {
	IOMemoryDescriptor *            memory;
	uint64_t                        size;
	uint32_t                        fence;
};
#define GPU_DIRTY               256
static struct gpu_dirty gGPUDirty[GPU_DIRTY];
static uint32_t gGPUDirtyCount, gGPUDirtyFull;

static void
gpuForget(struct gpu_dirty * d)
{
	for (uint64_t offset = 0; offset < d->size;) {
		IOByteCount length = 0;
		addr64_t phys = d->memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);

		if (phys == 0 || length == 0) {
			break;
		}
		length = MIN(length, d->size - offset);
		flush_dcache64(phys, (unsigned) length, TRUE);
		offset += length;
	}
	gGPUStat.forgot += d->size;
	d->memory->release();
}

/* Forget what the cache holds of the memory of every submission that is done. */
static void
gpuRetire(void)
{
	for (uint32_t i = 0; i < gGPUDirtyCount;) {
		if (hakios_gpu_ready() && !hakios_gpu_done(gGPUDirty[i].fence)) {
			i++;
			continue;
		}
		gpuForget(&gGPUDirty[i]);
		gGPUDirty[i] = gGPUDirty[--gGPUDirtyCount];
	}
}

static void
gpuDirty(IOMemoryDescriptor * memory, uint64_t size, uint32_t fence)
{
	for (uint32_t i = 0; i < gGPUDirtyCount; i++) {
		if (gGPUDirty[i].memory == memory) {
			gGPUDirty[i].fence = fence;
			gGPUDirty[i].size = MAX(gGPUDirty[i].size, size);
			return;
		}
	}
	if (gGPUDirtyCount == GPU_DIRTY) {
		gpuRetire();
	}
	if (gGPUDirtyCount == GPU_DIRTY) {
		/* (nowhere to keep it: the oldest is forgotten now, as it was before there was this) */
		if (gGPUDirtyFull++ < 4) {
			IOLog("HakiosGPU: more than %u buffers drawn into at once: the cache is forgotten early for one\n", GPU_DIRTY);
		}
		gpuForget(&gGPUDirty[0]);
		gGPUDirty[0] = gGPUDirty[--gGPUDirtyCount];
	}
	memory->retain();
	gGPUDirty[gGPUDirtyCount++] = (struct gpu_dirty){ memory, size, fence };
}

/* Wait for the 3D core to be done with submission `fence`; with the lock held, which is let go of while waiting. */
static bool
gpuWait(uint32_t fence, uint64_t milliseconds)
{
	uint64_t began = mach_absolute_time(), patience;
	bool soon = false;                      /* (11-19) the next sleep a short one: woken, and the fence not there yet */

	nanoseconds_to_absolutetime(milliseconds * NSEC_PER_MSEC, &patience);
	for (bool waited = false;; waited = true) {
		if (!hakios_gpu_ready()) {
			return false;
		}
		if (hakios_gpu_done(fence)) {
			gpuRetire();
			if (waited) {
				gGPUStat.waits++;
				gGPUStat.waiting += mach_absolute_time() - began;
			}
			return !hakios_gpu_fence_failed(fence);
		}
		if (mach_absolute_time() - began >= patience || gGPUReported) {
			break;                  /* (a GPU that has stopped answering is not waited for again) */
		}
		/*
		 * (the K40's) Asked again every 50 us for the first millisecond -- where the display's own waits end, and
		 * where 200 us cost every frame 0.1 ms (GPU_ASK_AGAIN_US) -- then every 200 us to 4 ms, and every 500 us
		 * after. A client waiting for a whole frame of GPU work (an application's command buffer, 10-20 ms) woke
		 * this processor up to 20000 times a second: Flutter Check 7500 a second, "caught waking the CPU"
		 * (2026-11-10). A wait that long now learns of its end at most 0.5 ms late, 0.25 ms on average.
		 */
		uint64_t waited_ns;

		/*
		 * (11-19, boot-arg gpu_irq=1) Or asleep until the 3D core's interrupt says that a submission has ended
		 * (bsd/dev/hakios.adreno.c, gpu_irq_arrived()): no processor kept busy for it. At most 2 ms at a time, so
		 * that a lost interrupt costs that and no more, and never past the patience.
		 */
		if (hakios_gpu_irq_ready()) {
			uint64_t now = mach_absolute_time(), step, deadline, recent;

			/*
			 * (11-19) b117 / census c2: in Metal apps' windows most 2 ms looks found the fence done (270 of 334) --
			 * waits that BEGAN just after an interrupt, when the fence's word was not yet in memory: they slept, and
			 * no interrupt more came for it. (a27b630's look 0.2 ms after a WAKE found the fence 11 times in 53047:
			 * not that road.) So a wait that begins within 0.3 ms of an interrupt looks again 0.3 ms on.
			 */
			nanoseconds_to_absolutetime(300 * NSEC_PER_USEC, &recent);
			soon = now - hakios_gpu_irq_last() < recent;
			bool was_soon = soon;

			nanoseconds_to_absolutetime(soon ? 300 * NSEC_PER_USEC : 2 * NSEC_PER_MSEC, &step);
			deadline = MIN(now + step, began + patience);
			int woken = hakios_gpu_irq_wait(fence, deadline, IOLockGetMachLock(gGPULock));

			if (woken > 0) {
				gGPUStat.irq_woken++;
			} else if (woken == 0 && was_soon) {
				gGPUStat.irq_soon++;
				if (hakios_gpu_done(fence)) {
					gGPUStat.irq_soon_done++;       /* (the fence came after its interrupt: caught 0.2 ms on) */
				}
			} else if (woken == 0) {
				gGPUStat.irq_timed++;
				/* (a look that finds the fence done: the interrupt that should have said so did not come) */
				if (hakios_gpu_done(fence)) {
					gGPUStat.irq_missed++;
					/*
					 * (11-19) which way: an interrupt DID come while this slept (its wake-up did not reach this
					 * wait); or none came and the core's bit is set now (raised, not taken: the line's delivery);
					 * or none came and the bit is clear (nothing raised for this fence)
					 */
					/*
					 * (census c23: nearly all "slept through" one -- but an interrupt after the deadline, while this
					 * took gGPULock again, counted the same: told apart now, with how late the look came)
					 */
					uint64_t last = hakios_gpu_irq_last(), look = mach_absolute_time();

					gGPUStat.irq_missed_late += look > deadline ? look - deadline : 0;
					if (last > now && last < deadline) {
						gGPUStat.irq_missed_woke++;
					} else if (last >= deadline) {
						gGPUStat.irq_missed_after++;
					} else if (hakios_gpu_irq_raised()) {
						gGPUStat.irq_missed_raised++;
					}
				}
			}
			continue;
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - began, &waited_ns);
		uint32_t again = waited_ns < 1000000 ? GPU_ASK_AGAIN_US : waited_ns < 4000000 ? 200 : 500;

		IOLockUnlock(gGPULock);
		delay_for_interval(again, NSEC_PER_USEC);
		IOLockLock(gGPULock);
	}
	if (milliseconds >= 1000 && !gGPUReported) {
		gGPUReported = true;
		hakios_gpu_report("no answer");
	}
	return false;
}

bool
MiniIOSurfaceDrawn(MiniIOSurface * surface, uint64_t milliseconds)
{
	bool done = true;

	if (gGPULock != NULL) {
		IOLockLock(gGPULock);
		uint32_t fence = surface->drawn;
		bool ready = hakios_gpu_ready();
		uint64_t start = mach_absolute_time();
		bool stable = fence == 0 || !ready;
		done = stable;
		/* Waiting drops gGPULock; if the surface was submitted again, wait for its fence too. */
		for (unsigned retry = 0; ready && fence != 0 && retry < 4; retry++) {
			uint64_t elapsed;
			absolutetime_to_nanoseconds(mach_absolute_time() - start, &elapsed);
			elapsed /= NSEC_PER_MSEC;
			done = gpuWait(fence, elapsed < milliseconds ? milliseconds - elapsed : 0);
			if (!done) break;
			uint32_t latest = surface->drawn;
			if (latest == fence) {
				stable = true;
				break;
			}
			fence = latest;
			if (fence == 0) {
				stable = true;
				break;
			}
		}
		if (done && ready && !stable) done = false;
		bool invalidate = false;

		if (done && ready && stable && surface->gpu_written) {
			/*
			 * Not for a surface in a scan-out slot: that memory is write-combined wherever it is mapped (here and
			 * in every program, MiniIOSurface.cpp), so no processor's cache holds a line of it, and the 170,000
			 * lines of a display-sized one were gone through on the way of every frame to the panel.
			 * Boot-arg gpu_inval_scan=1: as before.
			 */
			invalidate = surface->scanPhys == 0 || gInvalScan;
			surface->gpu_written = false;
		}
		if (invalidate) {
			uint64_t began = mach_absolute_time();

			hakios_gpu_from_memory(surface->kpixels, surface->info.allocSize);
			gGPUStat.invalidating += mach_absolute_time() - began;
			gGPUStat.invalidated++;
		}
		IOLockUnlock(gGPULock);
	}
	return done;
}

/*
 * Boot-arg touch_lat=1: a line for every wait of a program's for the GPU that took a millisecond or
 * more ("tl: f KIND US at US"), for telling apart what holds a frame up (tools/frames.py).
 */
static TUNABLE(uint32_t, gWaitLines, "touch_lat", 0);

static void
slowWait(const char * kind, uint64_t began)
{
	uint64_t now = mach_absolute_time(), ns, at;

	if (!gWaitLines) {
		return;
	}
	absolutetime_to_nanoseconds(now - began, &ns);
	if (ns >= NSEC_PER_MSEC) {
		absolutetime_to_nanoseconds(now, &at);
		hakios_tl("tl: f %s %llu at %llu\n", kind, ns / 1000, at / 1000);
	}
}

/* How long from now a time of msm's is, in milliseconds; 0: now or past. */
static uint64_t
millisecondsUntil(const struct msm_timespec * when)
{
	uint64_t now;
	int64_t left, end;

	absolutetime_to_nanoseconds(mach_continuous_time(), &now);
	/* (11-16, oosexgang 7822f30) the seconds are the caller's: a number too big to be nanoseconds is a time far
	 * ahead (or behind), not a wrapped one */
	if (__builtin_mul_overflow(when->seconds, (int64_t) NSEC_PER_SEC, &end) ||
	    __builtin_add_overflow(end, when->nanoseconds, &end)) {
		return when->seconds > 0 && when->nanoseconds >= 0 ? GPU_PATIENCE_MS : 0;
	}
	if (end <= 0) {
		return 0;
	}
	left = end - (int64_t) now;
	if (left <= 0) {
		return 0;
	}
	return (uint64_t) left / NSEC_PER_MSEC > GPU_PATIENCE_MS ? GPU_PATIENCE_MS : (uint64_t) left / NSEC_PER_MSEC;
}

/*
 * A wait that was to end at a time that had passed when it was asked for, and the GPU was not
 * done: whoever asked goes on as if it were (a picture is shown half drawn). That is what comes
 * of a caller whose clock is not this one, so the first few are told.
 */
static void
waitOver(const struct msm_timespec * when, uint32_t fence)
{
	static uint32_t told;
	uint64_t now;

	gGPUStat.over++;
	if (told < 4) {
		told++;
		absolutetime_to_nanoseconds(mach_continuous_time(), &now);
		IOLog("HakiosGPU: a wait for submission %u, which is not done, until %lld.%09lld s, asked for at %llu.%09llu s: "
		    "over before it began\n", fence, when->seconds, when->nanoseconds, now / NSEC_PER_SEC, now % NSEC_PER_SEC);
	}
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class HakiosGPU : public IOService
{
	OSDeclareDefaultStructors(HakiosGPU);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosGPU, IOService);

bool
HakiosGPU::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "HakiosGPUUserClient");
	setName("HakiosGPU");
	registerService();
	return true;
}

static thread_call_t gGPUSleepCall, gGPUWakeCall;      /* (the GPU asleep while the screen is off: hakios_gpu_screen()) */
static void gpuSleepWork(thread_call_param_t, thread_call_param_t);
static void gpuWakeWork(thread_call_param_t, thread_call_param_t);

/*
 * A hung GPU found and brought back (boot-arg gpu_recover=1; hakios.adreno.c hakios_gpu_recover()): a look every
 * quarter of a second while the screen is on, every two while it is off; after a recovery the waits are waited for
 * again (gGPUReported). Boot-arg gpu_test_hang=S: S seconds after the start, the core is given a wait that never ends.
 */
static thread_call_t gGPUWatchCall, gGPUTestHangCall;

static void
gpuWatchWork(thread_call_param_t, thread_call_param_t)
{
	uint64_t deadline;

	IOLockLock(gGPULock);
	if (gGPUStopping) {
		IOLockUnlock(gGPULock);
		return;
	}
	gpuRetire();
	if (hakios_gpu_hung() && hakios_gpu_recover()) {
		gGPUReported = false;
	}
	clock_interval_to_deadline(hakios_screen_off ? 2000 : 250, kMillisecondScale, &deadline);
	thread_call_enter_delayed(gGPUWatchCall, deadline);
	IOLockUnlock(gGPULock);
}

static void
gpuTestHangWork(thread_call_param_t, thread_call_param_t)
{
	IOLockLock(gGPULock);
	hakios_gpu_test_hang();
	IOLockUnlock(gGPULock);
}

void
HakiosGPUStart(void)
{
	IOService * provider = IOService::getPlatform();
	HakiosGPU * gpu;
	uint32_t cached = 0;

	gGPUCached = PE_parse_boot_argn("gpu_cached", &cached, sizeof(cached)) && cached != 0;
	gGPULock = IOLockAlloc();
	if (gGPULock == NULL) {
		hakios_gpu_stop();
		return;
	}
	gScanGuardLock = IOLockAlloc();
	gReleaseLock = IOLockAlloc();
	gReleaseCall = thread_call_allocate_with_options(releaseWork, NULL, THREAD_CALL_PRIORITY_KERNEL, 0);
	uint32_t sleepWanted = 0;
	if (gGPULock != NULL && PE_parse_boot_argn("gpu_sleep", &sleepWanted, sizeof(sleepWanted)) && sleepWanted != 0) {
		gGPUSleepCall = thread_call_allocate_with_options(gpuSleepWork, NULL, THREAD_CALL_PRIORITY_KERNEL, 0);
		gGPUWakeCall = thread_call_allocate_with_options(gpuWakeWork, NULL, THREAD_CALL_PRIORITY_HIGH, 0);
		IOLog("HakiosGPU: the GPU sleeps while the screen is off (gpu_sleep=1)\n");
	}
	uint32_t recover = 0, testHang = 0;
	if (gGPULock != NULL && PE_parse_boot_argn("gpu_recover", &recover, sizeof(recover)) && recover != 0) {
		uint64_t deadline;

		gGPUWatchCall = thread_call_allocate_with_options(gpuWatchWork, NULL, THREAD_CALL_PRIORITY_KERNEL, 0);
		clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
		if (gGPUWatchCall != NULL) {
			thread_call_enter_delayed(gGPUWatchCall, deadline);
		}
		IOLog("HakiosGPU: a hung GPU is brought back (gpu_recover=1)\n");
		if (gGPUWatchCall != NULL && PE_parse_boot_argn("gpu_test_hang", &testHang, sizeof(testHang)) && testHang != 0) {
			gGPUTestHangCall = thread_call_allocate_with_options(gpuTestHangWork, NULL, THREAD_CALL_PRIORITY_KERNEL, 0);
			clock_interval_to_deadline(testHang, kSecondScale, &deadline);
			if (gGPUTestHangCall != NULL) {
				thread_call_enter_delayed(gGPUTestHangCall, deadline);
			}
		}
	}
	gpu = OSTypeAlloc(HakiosGPU);
	if (gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		IOLog("HakiosGPU: cannot create the service\n");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		IOLog("HakiosGPU: the service did not start\n");
	}
	gpu->release();
}

/* The GPU's speed, looked at again (hakios.adreno.c, gpu_dcvs): between two submissions, never in one. */
void
HakiosGPUTick(void)
{
	if (gGPULock == NULL) {
		return;
	}
	IOLockLock(gGPULock);
	hakios_gpu_dcvs(gSubmissionsSinceTick);         /* (gpu_anim_floor: animating is 2+ in a window) */
	gSubmissionsSinceTick = 0;
	IOLockUnlock(gGPULock);
}

/* The governor samples and votes between submissions and GPU power transitions. */
bool
HakiosGPUGovernorLock(uint32_t *submissions)
{
	if (gGPULock == NULL) {
		return false;
	}
	IOLockLock(gGPULock);
	if (submissions != NULL) {
		*submissions = gSubmissionsSinceTick;
		gSubmissionsSinceTick = 0;
	}
	return true;
}

void
HakiosGPUGovernorUnlock(void)
{
	if (gGPULock != NULL) {
		IOLockUnlock(gGPULock);
	}
}

/* The run is ending (hakios.adreno.c): nobody is in the middle of anything when the GPU goes. */
void
HakiosGPUStop(void)
{
	if (gGPULock == NULL) {
		hakios_gpu_stop();
		return;
	}
	IOLockLock(gGPULock);
	gGPUStopping = true;
	if (gGPUWatchCall != NULL) thread_call_cancel(gGPUWatchCall);
	if (gGPUTestHangCall != NULL) thread_call_cancel(gGPUTestHangCall);
	if (gGPUSleepCall != NULL) thread_call_cancel(gGPUSleepCall);
	if (gGPUWakeCall != NULL) thread_call_cancel(gGPUWakeCall);
	hakios_gpu_scan_guard(0);
	hakios_gpu_stop();
	gpuRetire();
	IOLockUnlock(gGPULock);
}

/*
 * The GPU asleep while the screen is off (boot-arg gpu_sleep=1; hakios.adreno.c gpu_sleep_core()): two seconds
 * after the display went off, if the 3D core has done all it was given (else once a second after that); awake when
 * the display comes back -- early, the panel itself takes 120 ms -- or at the first submission meanwhile
 * (hakios_gpu_submit(), which wakes it under gGPULock). Called by MiniIOMobileFramebuffer's display power.
 */
static void
gpuSleepWork(thread_call_param_t, thread_call_param_t)
{
	uint64_t deadline;
	int slept;

	IOLockLock(gGPULock);
	slept = gGPUStopping ? -1 : hakios_gpu_sleep();
	if (slept == 0) {
		clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
		thread_call_enter_delayed(gGPUSleepCall, deadline);
	}
	IOLockUnlock(gGPULock);
}

static void
gpuWakeWork(thread_call_param_t, thread_call_param_t)
{
	IOLockLock(gGPULock);
	if (!gGPUStopping && !hakios_screen_off) {
		(void)hakios_gpu_wake();
	}
	IOLockUnlock(gGPULock);
}

void
hakios_gpu_screen(bool on)
{
	uint64_t deadline;

	if (gGPULock == NULL) {
		return;
	}
	IOLockLock(gGPULock);
	hakios_gpu_screen_state(on);
	if (!gGPUStopping && gGPUSleepCall != NULL && gGPUWakeCall != NULL) {
		if (on) {
			thread_call_cancel(gGPUSleepCall);
			thread_call_enter(gGPUWakeCall);
		} else {
			clock_interval_to_deadline(2000, kMillisecondScale, &deadline);
			thread_call_enter_delayed(gGPUSleepCall, deadline);
		}
	}
	IOLockUnlock(gGPULock);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct gpu_buffer {
	IOMemoryDescriptor *            memory;         /* NULL: this handle is free */
	uint8_t *                       kernel;         /* where it is in the kernel */
	MiniIOSurface *                 surface;        /* whose memory it is, when not its own */
	bool                            client;         /* Munch userptr owns a prepared descriptor */
	uint64_t                        address;        /* the GPU's for it */
	uint64_t                        size;
	uint32_t                        flags;
	uint32_t                        seed;           /* the surface's when it was last pushed out of the cache, */
	uint64_t                        pushed;         /* ... and when that was */
	bool                            seen;           /* by the program: mapped, and from then on written by it */
	uint32_t                        fence;          /* the last submission that names it (0: none has) */
	uint64_t                        flushed;        /* last submission that cleaned this buffer */
};

/*
 * A buffer given back while the GPU is still at it: its memory and its place in the GPU's
 * address space are kept until the submission is done, and nobody waits for that. (A window
 * server that makes a surface for every frame gives the last frame's back while the GPU draws
 * this one: waiting there, for all the GPU had been given, cost it some five milliseconds a
 * frame.)
 */
struct gpu_left {
	IOMemoryDescriptor *            memory;
	MiniIOSurface *                 surface;
	bool                            client;
	uint64_t                        address, size;
	uint32_t                        fence, flags;
};
#define GPU_LEFT                64

/*
 * A buffer of the program's own given back, and done with: kept, memory and place in the GPU's
 * address space, for the next one of the same size and kind. CoreAnimation makes a new texture to
 * draw a blur into for every frame of an animation with one (Search: 1082 x 1226, 6 MB with Mesa's
 * rounding), and gives them back only later, a score at a time; Mesa keeps what is given back for
 * a second and then lets it go. Each made afresh here took 2 to 3.5 ms of the window server's frame
 * (memory got, cleared, made write-combined, and entered page by page into the GPU's address
 * space). A buffer kept is given again as it is, not cleared: it was the same program's (Mesa's own
 * cache gives buffers back the same way). At most GPU_KEPT_BYTES are kept (the one kept longest
 * makes way), none for longer than GPU_KEPT_SECONDS. rc.jobs.fps, Search: 8 such textures made
 * slowly instead of 77, the window server's frames drawn in 6.8 ms instead of 9.3-10 (median).
 */
struct gpu_kept {
	IOMemoryDescriptor *            memory;         /* NULL: this place is free */
	uint8_t *                       kernel;
	uint64_t                        address, size, since;
	uint32_t                        flags;
};
#define GPU_KEPT                48
#define GPU_KEPT_BYTES          (160ull << 20)
#define GPU_KEPT_SECONDS        60              /* a buffer not asked for again in so long is let go */
#define GPU_KEEP_FROM           (256u << 10)    /* bytes: smaller ones are not worth it */
static TUNABLE(uint32_t, gGPUKeep, "gpu_keep", 1);      /* boot-arg gpu_keep=0 (a test): none kept; gpu_keep=2: kept ones cleared when given again */
/* boot-arg gpu_test_nomem=S (a test): from second S of the run on, 20 s of buffers refused as if there were no room */
static TUNABLE(uint32_t, gGPUTestNoMem, "gpu_test_nomem", 0);

class HakiosGPUUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosGPUUserClient);

	task_t                  fTask = TASK_NULL;
	struct gpu_buffer *     fBuffers;               /* handle n is fBuffers[n - 1] */
	uint64_t                fFlushes;
	uint32_t                fNextQueue;
	uint32_t                fNextBuffer;            /* where the search for a free handle starts: one given back is not the next given */
	uint32_t                fBufferCount;
	uint64_t                fBufferBytes;
	uint32_t                fSubmits;
	uint32_t                fLastFence;
	bool                    fClosing;
	uint32_t                fStrangers;             /* requests that named a buffer the client does not have */
	struct gpu_left         fLeft[GPU_LEFT];
	uint32_t                fLeftCount;
	struct gpu_kept         fKept[GPU_KEPT];
	uint64_t                fKeptBytes;
	void *                  fSpace;                 /* its own GPU address space; NULL (gpu_spaces=0): the shared one */

	struct gpu_buffer * buffer(uint32_t handle);
	struct gpu_buffer * newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t flags,
	    uint32_t * handle, MiniIOSurface * surface = NULL, bool * pinned = NULL);
	bool retireMapping(uint64_t address, uint64_t size, IOMemoryDescriptor * memory, MiniIOSurface * surface);
	void freeBuffer(struct gpu_buffer * b);
	void giveBack(void);
	bool keep(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags);
	void dropKept(struct gpu_kept * k);
	void reap(void);
	IOReturn gemNew(struct msm_gem_new * request);
	IOReturn surfaceBuffer(struct hakios_surface * request);
	IOReturn userBuffer(struct hakios_user_memory * request);
	IOReturn gemInfo(struct msm_gem_info * request);
	IOReturn submit(struct msm_gem_submit * request);
	IOReturn show(const struct hakios_show * request);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosGPUUserClient, IOUserClient);

bool
HakiosGPUUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	/* oosexgang/hakios-xnu-kernel b12ed454: a connection can outlive the task that opened it. */
	fTask = owningTask;
	task_reference(fTask);
	return true;
}

bool
HakiosGPUUserClient::start(IOService * provider)
{
	if (!hakios_gpu_ready() || !IOUserClient::start(provider)) {
		return false;
	}
	fBuffers = IONewZero(struct gpu_buffer, GPU_BUFFERS);
	if (fBuffers == NULL) {
		return false;
	}
	IOLockLock(gGPULock);
	fSpace = hakios_gpu_space_new();
	bool ready = hakios_gpu_ready() && (fSpace != NULL || !hakios_gpu_spaces_on());
	IOLockUnlock(gGPULock);
	return ready;
}

/*
 * With the lock held, and the GPU done with everything it has been given (`idle`). If it is
 * not -- it has stopped answering -- the buffer's memory stays the GPU's for good: it may yet be
 * written, and must not be somebody else's by then.
 */
/* oosexgang/hakios-xnu-kernel fc83e188: retain backing until stale translations can no longer reach it.
 * Keep a surface's own reference as well (4b013877), including wrapped pages and scan-out slots. */
bool
HakiosGPUUserClient::retireMapping(uint64_t address, uint64_t size, IOMemoryDescriptor * memory, MiniIOSurface * surface)
{
	if (hakios_gpu_unmap_in(fSpace, address, size)) {
		hakios_gpu_address_free(address, size);
		return true;
	}
	memory->retain();
	if (surface != NULL) {
		surface->retain();
	}
	static unsigned reported;
	if (reported++ < 8) {
		IOLog("HakiosGPU: SMMU sync timed out; keeping %llu bytes at GPU address %#llx\n", size, address);
	}
	return false;
}

void
HakiosGPUUserClient::freeBuffer(struct gpu_buffer * slot)
{
	/*
	 * (11-16, oosexgang 7822f30) gpuWait() below lets go of the lock: the buffer is taken out of its handle FIRST and
	 * worked on as a copy, so that a second close of the same handle (or the client's closing) meanwhile cannot free the
	 * same memory and address twice -- nor find the surface's buffer for an import and get a handle being freed.
	 */
	struct gpu_buffer saved = *slot;
	struct gpu_buffer * b = &saved;
	uint64_t freeBegan = mach_absolute_time();      /* (11-19: the 5-s line's "given back") */

	slot->memory = NULL;
	slot->surface = NULL;
	fBufferCount--;
	fBufferBytes -= b->size;

	bool busy = hakios_gpu_ready() && b->fence != 0 && !hakios_gpu_done(b->fence);

	if (busy && fLeftCount == GPU_LEFT) {
		reap();
		busy = !hakios_gpu_done(b->fence);
	}
	if (busy && fLeftCount < GPU_LEFT) {
		struct gpu_left * left = &fLeft[fLeftCount++];

		left->memory = b->memory;
		left->surface = b->surface;
		left->client = b->client;
		left->address = b->address;
		left->size = b->size;
		left->fence = b->fence;
		left->flags = b->flags;
	} else {
		if (busy) {
			static uint32_t said;

			/* Transfer our original references to the outstanding mapping. This also pins scan-out slots. */
			b->memory = NULL;
			b->surface = NULL;
			if (said++ < 8) {
				IOLog("HakiosGPU: the GPU is not done with what it was given: a buffer of %llu bytes stays its own\n", b->size);
			}
		} else if (b->surface == NULL && !b->client && hakios_gpu_ready() && keep(b->memory, b->kernel, b->address, b->size, b->flags)) {
			b->memory = NULL;               /* (now the kept one's) */
		} else if (hakios_gpu_ready()) {
			retireMapping(b->address, b->size, b->memory, b->surface);
		}
		if (b->memory != NULL) {
			releaseLater(b->memory);                /* (11-19: let go of after gGPULock) */
		}
		if (b->surface != NULL) {
			MiniIOSurfaceDrop(b->surface);
		}
	}
	gGPUStat.freed++;
	gGPUStat.freeing += mach_absolute_time() - freeBegan;
}

/* The buffers that were given back early and that the GPU is done with now: freed. With the lock held. */
void
HakiosGPUUserClient::reap(void)
{
	for (uint32_t i = 0; i < fLeftCount;) {
		struct gpu_left * left = &fLeft[i];

		if (hakios_gpu_ready() && !hakios_gpu_done(left->fence)) {
			i++;
			continue;
		}
		if (left->surface == NULL && !left->client && hakios_gpu_ready() &&
		    keep(left->memory, NULL, left->address, left->size, left->flags)) {
			left->memory = NULL;
		} else if (hakios_gpu_ready()) {
			retireMapping(left->address, left->size, left->memory, left->surface);
		}
		if (left->memory != NULL) {
			releaseLater(left->memory);             /* (11-19: let go of after gGPULock) */
		}
		if (left->surface != NULL) {
			MiniIOSurfaceDrop(left->surface);
		}
		*left = fLeft[--fLeftCount];
	}
}

/*
 * Everything of the client's given back, with the lock held (which freeBuffer() may let go of for a while): its buffers,
 * those given back early that the GPU is done with now, and those kept for it.
 */
void
HakiosGPUUserClient::giveBack(void)
{
	for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL) {
			freeBuffer(&fBuffers[i]);
		}
	}
	reap();
	for (uint32_t i = 0; i < GPU_KEPT; i++) {
		dropKept(&fKept[i]);
	}
}

IOReturn
HakiosGPUUserClient::clientClose(void)
{
	if (fBuffers != NULL) {
		IOLockLock(gGPULock);
		if (fClosing) {
			IOLockUnlock(gGPULock);
			return kIOReturnSuccess;
		}
		fClosing = true;
		if (hakios_gpu_ready() && fLastFence != 0) {
			gpuWait(fLastFence, 1000);
		}
		giveBack();
		if (fLeftCount != 0) {
			IOLog("HakiosGPU: the GPU is not done with %u buffers of a program that is gone: they stay its own\n", fLeftCount);
		} else if (fSpace != NULL) {
			hakios_gpu_space_free(fSpace);          /* (the GPU is done with it: waited for above) */
		}
		fSpace = NULL;
		IOLockUnlock(gGPULock);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
HakiosGPUUserClient::free(void)
{
	if (fBuffers != NULL) {
		/*
		 * (gpu_fixes 0x08) What is still here -- a buffer given back by a call that was waiting for the GPU while the client
		 * closed (early, to be freed once the GPU is done), or everything, for a client that never was closed -- given back
		 * as at close. After a clientClose() with the bit on the table is empty: nothing is put into it once it has closed.
		 */
		if (gGPULock != NULL && gpuFix(GPU_FIX_CLOSED)) {
			IOLockLock(gGPULock);
			fClosing = true;
			giveBack();
			if (fSpace != NULL && fLeftCount == 0) {
				hakios_gpu_space_free(fSpace);
			}
			fSpace = NULL;
			IOLockUnlock(gGPULock);
		}
		IODelete(fBuffers, struct gpu_buffer, GPU_BUFFERS);
		fBuffers = NULL;
	}
	if (fTask != TASK_NULL) {
		task_deallocate(fTask);
		fTask = TASK_NULL;
	}
	IOUserClient::free();
}

struct gpu_buffer *
HakiosGPUUserClient::buffer(uint32_t handle)
{
	if (fClosing || handle == 0 || handle > GPU_BUFFERS || fBuffers[handle - 1].memory == NULL) {
		/* (a program that names a buffer it has given back draws into somebody else's next: worth knowing) */
		if (handle != 0 && fStrangers++ < 16 && gpuRefusalSaid()) {
			IOLog("HakiosGPU: buffer %u is asked for and is not there\n", handle);
		}
		return NULL;
	}
	return &fBuffers[handle - 1];
}

/*
 * A handle and addresses of the GPU's for `size` bytes of a memory descriptor, from byte `from`
 * of it on (wired memory; both in whole pages). With the lock held; NULL: there is no room.
 */
struct gpu_buffer *
HakiosGPUUserClient::newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t flags,
    uint32_t * handle, MiniIOSurface * surface, bool * pinned)
{
	struct gpu_buffer * b = NULL;
	bool mapped = true;

	if (fClosing || !hakios_gpu_ready()) {
		return NULL;
	}
	for (uint32_t n = 0; n < GPU_BUFFERS; n++) {
		uint32_t i = (fNextBuffer + n) % GPU_BUFFERS;

		if (fBuffers[i].memory == NULL) {
			b = &fBuffers[i];
			*handle = i + 1;
			fNextBuffer = i + 1;
			break;
		}
	}
	if (b == NULL || (b->address = hakios_gpu_address(size)) == 0) {
		if (gpuRefusalSaid()) {
			hakios_tl("HakiosGPU: no %s left for a buffer of %llu bytes\n", b ? "addresses" : "handles", size);
		}
		return NULL;
	}
	/*
	 * (11-19) Each physically contiguous run once, its 4 KB pages entered from it -- the segment was asked for again at
	 * every 4 KB, with gGPULock held: buffers made in 1.8-3.2 ms each while Map started (census c26), the GPU's waits
	 * taking the lock again up to ~3 ms late meanwhile.
	 */
	for (uint64_t offset = 0; offset < size && mapped;) {
		IOByteCount length = 0;
		addr64_t phys = memory->getPhysicalSegment(from + offset, &length, kIOMemoryMapperNone);
		uint64_t run = MIN((uint64_t)length & ~4095ULL, size - offset);

		mapped = phys != 0 && (phys & 4095) == 0 && run != 0;
		for (uint64_t k = 0; k < run && mapped; k += 4096) {
			mapped = hakios_gpu_map_in(fSpace, b->address + offset + k, phys + k, flags & MSM_BO_GPU_READONLY);
		}
		offset += run;
	}
	hakios_gpu_mapped_in(fSpace);
	if (!mapped) {
		bool retired = retireMapping(b->address, size, memory, surface);
		if (pinned != NULL) {
			*pinned = !retired;
		}
		hakios_tl("HakiosGPU: a buffer of %llu bytes cannot be entered into the GPU's address space\n", size);
		return NULL;
	}
	b->size = size;
	b->flags = flags;
	b->seed = 0;
	b->pushed = 0;
	b->seen = false;
	b->fence = 0;
	b->flushed = 0;
	b->surface = NULL;
	b->client = false;
	fBufferCount++;
	fBufferBytes += size;
	return b;
}

/* With the lock held. */
void
HakiosGPUUserClient::dropKept(struct gpu_kept * k)
{
	if (k->memory == NULL) {
		return;
	}
	if (hakios_gpu_ready()) {
		retireMapping(k->address, k->size, k->memory, NULL);
	}
	releaseLater(k->memory);                        /* (11-19: let go of after gGPULock) */
	k->memory = NULL;
	fKeptBytes -= k->size;
}

/* With the lock held, the GPU done with the buffer: kept if it is worth it (those kept longest make way). */
bool
HakiosGPUUserClient::keep(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags)
{
	struct gpu_kept * place = NULL;

	if (fClosing) {
		return false;                   /* (gpu_fixes 0x08: the kept ones are given back as the client closes: none after) */
	}
	if (gGPUKeep == 0 || size < GPU_KEEP_FROM || size > GPU_KEPT_BYTES / 4 || memory == NULL ||
	    (kernel == NULL && OSDynamicCast(IOBufferMemoryDescriptor, memory) == NULL)) {
		return false;
	}
	for (;;) {
		struct gpu_kept * oldest = NULL;

		place = NULL;
		for (uint32_t i = 0; i < GPU_KEPT; i++) {
			if (fKept[i].memory == NULL) {
				place = place != NULL ? place : &fKept[i];
			} else if (oldest == NULL || fKept[i].since < oldest->since) {
				oldest = &fKept[i];
			}
		}
		if (place != NULL && fKeptBytes + size <= GPU_KEPT_BYTES) {
			break;
		}
		dropKept(oldest);
	}
	place->memory = memory;
	place->kernel = kernel != NULL ? kernel : (uint8_t *) OSDynamicCast(IOBufferMemoryDescriptor, memory)->getBytesNoCopy();
	place->address = address;
	place->size = size;
	place->flags = flags;
	place->since = mach_absolute_time();
	fKeptBytes += size;
	return true;
}

IOReturn
HakiosGPUUserClient::gemNew(struct msm_gem_new * request)
{
	uint64_t began = mach_absolute_time();
	struct gpu_buffer * b;
	IOBufferMemoryDescriptor * memory;

	/* oosexgang/hakios-xnu-kernel 765bb94a: validate the byte count before page rounding. */
	if (request->size == 0 || request->size > GPU_BUFFER_MAX) {
		return kIOReturnBadArgument;
	}
	uint64_t size = round_page_64(request->size);
	/* one kept of this size and kind, if there is one (the one kept last: likeliest still in the caches' way) */
	IOLockLock(gGPULock);
	if (fClosing) {
		IOLockUnlock(gGPULock);
		return kIOReturnNotOpen;        /* (gpu_fixes 0x08: nothing is put in the table once the client has closed) */
	}
	struct gpu_kept * found = NULL;
	uint64_t old;

	nanoseconds_to_absolutetime(GPU_KEPT_SECONDS * NSEC_PER_SEC, &old);
	for (uint32_t i = 0; i < GPU_KEPT; i++) {
		struct gpu_kept * k = &fKept[i];

		if (k->memory != NULL && began - k->since > old) {
			dropKept(k);
		}

		if (k->memory != NULL && k->size == size && k->flags == request->flags && (found == NULL || k->since > found->since)) {
			found = k;
		}
	}
	for (uint32_t n = 0; found != NULL && n < GPU_BUFFERS; n++) {
		uint32_t h = (fNextBuffer + n) % GPU_BUFFERS;

		if (fBuffers[h].memory == NULL) {
			b = &fBuffers[h];
			bzero(b, sizeof(*b));
			b->memory = found->memory;
			b->kernel = found->kernel;
			b->address = found->address;
			b->size = found->size;
			b->flags = found->flags;
			fNextBuffer = h + 1;
			fBufferCount++;
			fBufferBytes += size;
			request->handle = h + 1;
			found->memory = NULL;
			fKeptBytes -= size;
			gGPUStat.given_again++;
			IOLockUnlock(gGPULock);
			if (gGPUKeep == 2) {
				bzero(b->kernel, (size_t) b->size);
			}
			return kIOReturnSuccess;
		}
	}
	IOLockUnlock(gGPULock);
	if (gGPUTestNoMem != 0) {
		uint64_t ns;

		absolutetime_to_nanoseconds(began, &ns);
		if (ns / NSEC_PER_SEC >= gGPUTestNoMem && ns / NSEC_PER_SEC < gGPUTestNoMem + 20ull) {
			hakios_tl("HakiosGPU: gpu_test_nomem: a buffer of %llu bytes refused, as if there were no room for it\n", size);
			return kIOReturnNoMemory;
		}
	}
	/* (the memory comes zeroed, and making it write-combined pushes the zeroes out of the cache) */
	memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared |
	    (gGPUCached ? 0 : kIOMapWriteCombineCache), (vm_size_t) size, PAGE_SIZE);
	if (memory == NULL) {
		/*
		 * No room in the kernel's range for big data buffers (not no memory: 2026-11-03 00:01 it was refused with 3 GB
		 * free). This client's kept buffers are in that range too: they are let go, and it is tried once more.
		 */
		static uint32_t refused;
		uint32_t range = 0, taken = 0, hole = 0;
		uint64_t kept, bufferBytes;
		uint32_t bufferCount;

		IOLockLock(gGPULock);
		kept = fKeptBytes;
		for (uint32_t i = 0; i < GPU_KEPT; i++) {
			dropKept(&fKept[i]);
		}
		bufferCount = fBufferCount;
		bufferBytes = fBufferBytes;
		IOLockUnlock(gGPULock);
		if (kept != 0) {
			if (gReleaseLock != NULL) releaseWork(NULL, NULL);
			memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared |
			    (gGPUCached ? 0 : kIOMapWriteCombineCache), (vm_size_t) size, PAGE_SIZE);
		}
		if (refused < 8 || refused % 100 == 0) {
			hakios_data_range(&range, &taken, &hole);
			hakios_tl("HakiosGPU: no room for a buffer of %llu bytes (%u buffers, %llu MB with this client): %s %llu MB kept "
			    "were let go; the kernel's range for big data buffers %u MB, %u taken, the biggest hole %u MB\n", size,
			    bufferCount, bufferBytes >> 20, memory != NULL ? "made once this client's" : "refused although its",
			    kept >> 20, range, taken, hole);
		}
		refused++;
		if (memory == NULL) {
			return kIOReturnNoMemory;
		}
	}
	if (gGPUCached) {
		hakios_gpu_to_memory(memory->getBytesNoCopy(), size);
	}

	IOLockLock(gGPULock);
	b = newBuffer(memory, 0, size, request->flags, &request->handle);
	if (b != NULL) {
		b->memory = memory;
		b->kernel = (uint8_t *) memory->getBytesNoCopy();
		gGPUStat.made++;
		gGPUStat.making += mach_absolute_time() - began;
	}
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * The memory of an IOSurface as a buffer: its pixels, from the page after the surface's shared
 * state on (MiniIOSurface.h). The surface is held for as long as the buffer is there. A surface
 * that is a buffer of this client's already is that buffer again, as with Linux's handles: so
 * the client must not be giving that buffer back at the same moment (freedreno asks under the
 * lock it gives buffers back under). Asked only to describe (kHakiosDescribe), no buffer is made.
 */
IOReturn
HakiosGPUUserClient::surfaceBuffer(struct hakios_surface * request)
{
	MiniIOSurface * s = MiniIOSurfaceCopy(request->surface);
	struct gpu_buffer * b = NULL;
	IOMemoryDescriptor * memory;
	uint64_t size, began = mach_absolute_time();

	if (s == NULL) {
		return kIOReturnNotFound;
	}
	/*
	 * (11-19, boot-arg gpu_wrap=1) ... unless it begins on a 4 KB boundary (the GPU's pages: this kernel's are 16 KB,
	 * so a 16 KB page's 4, 8 and 12 KB marks are boundaries too) and its rows are a multiple of 64 bytes (what freedreno
	 * takes): census c4 found 13 of the 22 refused so -- the home screen's 87x87 icons, and the 1326 x 1160 / 1326 x 1326
	 * pictures of the app switcher, which the compositor copied and hashed every frame. The GPU then reads the program's
	 * memory in place (held by the surface for its life, prepare()d where it was made, MiniIOSurface.cpp), read-only
	 * if that is how it was held; submit()'s cache pass pushes it like any other surface (the seed, the interval).
	 */
	if (s->client != NULL && s->scanPhys == 0 && gWrapImport && (s->clientAddress & 4095) == 0 &&
	    s->info.bytesPerRow % 64 == 0 && s->info.planeCount == 0 &&
	    s->info.allocSize != 0 && s->info.allocSize <= GPU_BUFFER_MAX && (s->info.allocSize & 4095) == 0) {
		uint64_t wsize = ((uint64_t) s->info.allocSize + 4095) & ~4095ULL;
		uint32_t wflags = s->client->getDirection() == kIODirectionOut ? MSM_BO_GPU_READONLY : 0;

		request->size = wsize;
		request->offset = s->info.offset;
		request->rowBytes = s->info.bytesPerRow;
		request->width = s->info.width;
		request->height = s->info.height;
		request->pixelFormat = s->info.pixelFormat;
		request->planes = s->info.planeCount;
		if (request->handle == kHakiosDescribe) {
			request->handle = 0;
			MiniIOSurfaceDrop(s);
			return kIOReturnSuccess;
		}
		IOLockLock(gGPULock);
		for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
			if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
				b = &fBuffers[i];
				request->handle = i + 1;
				break;
			}
		}
		if (b != NULL) {
			MiniIOSurfaceDrop(s);
		} else if ((memory = IOSubMemoryDescriptor::withSubRange(s->client, 0, s->info.allocSize,
		    s->client->getDirection())) != NULL && (b = newBuffer(s->client, 0, wsize, wflags, &request->handle, s)) != NULL) {
			b->memory = memory;
			b->kernel = s->kpixels;
			b->surface = s;
			gGPUStat.surfaces++;
			gGPUStat.wrapped++;
		}
		gGPUStat.taking += mach_absolute_time() - began;
		IOLockUnlock(gGPULock);
		if (b == NULL) {
			OSSafeReleaseNULL(memory);
			MiniIOSurfaceDrop(s);
			return kIOReturnNoMemory;
		}
		return kIOReturnSuccess;
	}
	if (s->client != NULL && s->scanPhys == 0) {
		/*
		 * (memory of a program's own with a surface made around it: not in whole pages, and seldom in rows the GPU takes)
		 * (11-19) said, the first 16 and then one every 30 s: the compositor copies and hashes every such surface with
		 * the processor (eagl.c surface_to_texture / surface_changed: 18% of CA's display thread in the app switcher,
		 * 13% in home flicks, census c1) -- how many of them the GPU could take in place, rows of a multiple of 64 bytes
		 * from wherever in a page they begin, is what this is for.
		 */
		static uint32_t told;
		static uint64_t told_at;
		uint64_t now = mach_absolute_time(), thirty;

		nanoseconds_to_absolutetime(30 * NSEC_PER_SEC, &thirty);
		if (told < 16 || now - told_at >= thirty) {
			told++;
			told_at = now;
			IOLog("HakiosGPU: surface %u (%u x %u, format %#x) wraps a program's memory, %u bytes from a page's start, "
			    "%u bytes a row (%s 64; %u for its pixels): no GPU buffer of it (%u asked so far)\n", s->sid,
			    s->info.width, s->info.height, s->info.pixelFormat, (uint32_t) (s->clientAddress & PAGE_MASK),
			    s->info.bytesPerRow, s->info.bytesPerRow % 64 == 0 ? "a multiple of" : "NOT a multiple of",
			    s->info.width * 4, told);
		}
		MiniIOSurfaceDrop(s);
		return kIOReturnUnsupported;
	}
	/* (a scan-out surface's pixels are a piece of the display's memory of their own, from its start: MiniIOSurface.cpp) */
	IOMemoryDescriptor * pixels = s->scanPhys != 0 ? s->client : s->memory;
	uint64_t from = s->scanPhys != 0 ? 0 : PAGE_SIZE;
	size = round_page_64(s->info.allocSize);
	memory = IOSubMemoryDescriptor::withSubRange(pixels, from, size, kIODirectionInOut);
	if (memory == NULL || size == 0 || size > GPU_BUFFER_MAX) {
		OSSafeReleaseNULL(memory);
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	request->size = size;
	request->offset = s->info.offset;
	request->rowBytes = s->info.bytesPerRow;
	request->width = s->info.width;
	request->height = s->info.height;
	request->pixelFormat = s->info.pixelFormat;
	request->planes = s->info.planeCount;
	if (request->handle == kHakiosDescribe) {
		request->handle = 0;
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}

	IOLockLock(gGPULock);
	for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
			b = &fBuffers[i];
			request->handle = i + 1;
			break;
		}
	}
	if (b != NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
	} else if ((b = newBuffer(pixels, from, size, 0, &request->handle, s)) != NULL) {
		b->memory = memory;
		b->kernel = s->kpixels;
		b->surface = s;
		gGPUStat.surfaces++;
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * Pages of the client's own as a buffer, as Linux's userptr: wired for as long as the buffer is there,
 * entered into the GPU's address space, and seen by the kernel through a mapping of its own (for the
 * cache: they are ordinary memory, pushed out of this processor's cache at every submission that
 * names them). Vulkan's VK_EXT_external_memory_host over it (Turnip, tools/mesa/hakios-drm): Metal's
 * no-copy buffers, CoreAnimation's backing stores.
 */
IOReturn
HakiosGPUUserClient::userBuffer(struct hakios_user_memory * request)
{
	IOMemoryDescriptor * memory = NULL;
	struct gpu_buffer * b;
	uint64_t began = mach_absolute_time();

	if ((request->address & PAGE_MASK) || (request->size & PAGE_MASK) || request->size == 0 ||
	    request->size > GPU_BUFFER_MAX) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's: not whole pages of %u bytes\n",
			    request->address, request->size, (unsigned) PAGE_SIZE);
		}
		return kIOReturnBadArgument;
	}
	/* pages the client may only read (a window server's view of another program's backing store): the GPU reads them only */
	IOReturn prepared = kIOReturnNoMemory;
	for (int pass = 0; pass < 2 && prepared != kIOReturnSuccess; pass++) {
		memory = IOMemoryDescriptor::withAddressRange(request->address, request->size,
		    pass == 0 ? kIODirectionInOut : kIODirectionOut, fTask);
		if (memory == NULL) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's: no descriptor\n", request->address, request->size);
			return kIOReturnNoMemory;
		}
		prepared = memory->prepare();
		if (prepared != kIOReturnSuccess) {
			memory->release();
			memory = NULL;
		} else if (pass == 1) {
			request->flags |= MSM_BO_GPU_READONLY;
		}
	}
	if (memory == NULL) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's cannot be wired: %#x\n",
			    request->address, request->size, prepared);
		}
		return kIOReturnVMError;
	}
	IOLockLock(gGPULock);
	bool pinned = false;
	b = newBuffer(memory, 0, request->size, request->flags, &request->handle, NULL, &pinned);
	if (b != NULL) {
		b->memory = memory;             /* (its pages unwired as it goes: IOGeneralMemoryDescriptor::free) */
		b->kernel = NULL;
		b->client = true;
		b->seen = true;
		gGPUStat.surfaces++;
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		static uint32_t said;

		if (said++ < 8) {
			IOLog("HakiosGPU: pages at %#llx (%llu bytes) of the client's: no room for them in the GPU\n",
			    request->address, request->size);
		}
		if (!pinned) {
			memory->complete();
		}
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosGPUUserClient::gemInfo(struct msm_gem_info * request)
{
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnSuccess;

	IOLockLock(gGPULock);
	b = buffer(request->handle);
	if (b == NULL) {
		ret = kIOReturnBadArgument;
	} else if (request->info == MSM_INFO_GET_OFFSET) {
		request->value = (uint64_t) request->handle << 32;      /* nobody maps by it here */
	} else if (request->info == MSM_INFO_GET_IOVA) {
		request->value = b->address;
	} else if (request->info == MSM_INFO_GET_FLAGS) {
		request->value = b->flags;
	} else if (request->info != MSM_INFO_SET_NAME) {            /* a name for somebody's debugger: not kept */
		ret = kIOReturnUnsupported;
	}
	IOLockUnlock(gGPULock);
	return ret;
}

IOReturn
HakiosGPUUserClient::submit(struct msm_gem_submit * request)
{
	struct msm_gem_submit_bo * bos = NULL;
	struct msm_gem_submit_cmd * cmds = NULL;
	uint64_t addresses[GPU_SUBMIT_CMDS];
	uint32_t words[GPU_SUBMIT_CMDS], count = 0;
	uint64_t began, nanos, again;
	IOReturn ret = kIOReturnBadArgument;

	if (request->nr_cmds == 0 || request->nr_cmds > GPU_SUBMIT_CMDS || request->nr_bos == 0 || request->nr_bos > GPU_SUBMIT_BOS) {
		if (gpuRefusalSaid()) {
			IOLog("HakiosGPU: a submission of %u command buffers in %u buffers: not taken\n", request->nr_cmds, request->nr_bos);
		}
		return kIOReturnBadArgument;
	}
	bos = IONew(struct msm_gem_submit_bo, request->nr_bos);
	cmds = IONew(struct msm_gem_submit_cmd, request->nr_cmds);
	if (bos == NULL || cmds == NULL) {
		ret = kIOReturnNoMemory;
		goto out;
	}
	if (copyin((user_addr_t) request->bos, bos, request->nr_bos * sizeof(*bos)) != 0 ||
	    copyin((user_addr_t) request->cmds, cmds, request->nr_cmds * sizeof(*cmds)) != 0) {
		ret = kIOReturnVMError;
		goto out;
	}
	IOLockLock(gGPULock);
	if (fClosing || !hakios_gpu_ready() || hakios_gpu_space_faulted(fSpace)) {
		/* (this client's work hung the GPU, which was brought back without it: hakios_gpu_recover()) */
		IOLockUnlock(gGPULock);
		ret = kIOReturnNotResponding;
		goto out;
	}
	{
		AbsoluteTime until;
		uint32_t guard;
		clock_interval_to_deadline(SCAN_GUARD_MS, kMillisecondScale, &until);

		while ((guard = __atomic_load_n(&gScanGuard, __ATOMIC_ACQUIRE)) != 0) {
			bool names = false;

			for (uint32_t i = 0; !names && i < request->nr_bos; i++) {
				struct gpu_buffer * b = buffer(bos[i].handle);

				names = b != NULL && b->surface != NULL && b->surface->sid == guard;
			}
			if (!names) {
				break;
			}
			uint64_t held = mach_absolute_time();

			IOLockUnlock(gGPULock);
			IOLockLock(gScanGuardLock);
			while (__atomic_load_n(&gScanGuard, __ATOMIC_ACQUIRE) == guard) {
				if (IOLockSleepDeadline(gScanGuardLock, &gScanGuard, until, THREAD_UNINT) == THREAD_TIMED_OUT) {
					break;
				}
			}
			IOLockUnlock(gScanGuardLock);
			IOLockLock(gGPULock);
			gGPUStat.scan_held++;
			gGPUStat.scan_holding += mach_absolute_time() - held;
			if (fClosing || !hakios_gpu_ready() || hakios_gpu_space_faulted(fSpace)) {
				IOLockUnlock(gGPULock);
				ret = kIOReturnNotResponding;
				goto out;
			}
			if (mach_absolute_time() >= until && __atomic_load_n(&gScanGuard, __ATOMIC_ACQUIRE) != 0) {
				gGPUStat.scan_gave_up++;
				IOLockUnlock(gGPULock);
				ret = kIOReturnTimeout;
				goto out;
			}
		}
	}
	/*
	 * The GPU reads memory and writes memory. What this processor's cache holds of an IOSurface
	 * (somebody has written it, or has read it, as the display's driver does, and the GPU is to
	 * draw into it again) goes out of the cache now: when the surface is said to have changed
	 * (its seed: who writes one is to lock it, and so does a program that has had the GPU draw
	 * into one: userland/src/eagl.c), and in any case once in a few milliseconds, which is once
	 * a frame and not once a submission: not everybody who draws into a surface says so (an
	 * application drawing a picture that is on the screen meanwhile). A surface this program
	 * has mapped, every time. The buffers made here need none of that, unless they are
	 * ordinary memory (gpu_cached=1).
	 */
	began = mach_absolute_time();
	nanoseconds_to_absolutetime((uint64_t)(gPushAgainMs <= 1000 ? gPushAgainMs : GPU_PUSH_AGAIN_MS) *
	    NSEC_PER_MSEC, &again);
	uint64_t wrapAgain;                     /* (no initializer: the gotos to `out` above jump past it) */

	wrapAgain = 0;
	if (gWrapAgainMs != 0) {
		nanoseconds_to_absolutetime((uint64_t) gWrapAgainMs * NSEC_PER_MSEC, &wrapAgain);
	}
	/* oosexgang/hakios-xnu-kernel d502c6c7: clean an allocation at most once per submission. */
	++fFlushes;
	for (uint32_t i = 0; i < request->nr_bos; i++) {
		struct gpu_buffer * b = buffer(bos[i].handle);

		if (b == NULL || b->flushed == fFlushes) {
			continue;
		}
		if (b->surface != NULL && b->surface->scanPhys != 0) {
			/*
			 * A surface in a scan-out slot (CoreAnimation's frames, the display's engine scans them out
			 * as they are) is write-combined wherever it is mapped (MiniIOSurface addRef()): nothing of
			 * it is ever in this processor's cache, and pushing its 11 MB out line by line on every
			 * submission was the most of the render server's time in the kernel (prof=1).
			 */
			continue;
		}
		if (b->surface != NULL) {
			/* (11-19) less the moves that said a GPU drew the pixels (MiniIOSurface.h drawn_moves, eagl.c gl_drawn_seed):
			 * no processor wrote those, nothing of them is in a cache. (Read apart, a move between the two reads only
			 * pushes once too often.) */
			uint32_t seed = b->surface->shared()->seed -
			    __atomic_load_n(&b->surface->drawn_moves, __ATOMIC_ACQUIRE);
			/* (11-19) a surface around a program's memory, a GPU buffer since gpu_wrap=1: gpu_wrap_ms's interval */
			uint64_t again_here = b->surface->client != NULL && wrapAgain != 0 ? wrapAgain : again;

			if (seed == b->seed && !b->seen && began - b->pushed < again_here &&
			    (!gPushWrite || !(bos[i].flags & MSM_SUBMIT_BO_WRITE))) {
				continue;
			}
			/*
			 * (11-19, boot-arg gpu_push_gpuonly=1) A surface said to be touched by GPUs alone (MiniIOSurface.h gpu_only: a
			 * CAMetalLayer drawable, said by libhakios.metal) has no writer that keeps quiet: the interval is for those,
			 * and is not its reason. Its seed moving and this program mapping it still are.
			 */
			if (gPushGPUOnly && __atomic_load_n(&b->surface->gpu_only, __ATOMIC_ACQUIRE) && seed == b->seed && !b->seen &&
			    (!gPushWrite || !(bos[i].flags & MSM_SUBMIT_BO_WRITE))) {
				gGPUStat.gpuonly_skips++;
				gGPUStat.gpuonly_bytes += b->size;
				continue;
			}
			/* (11-19) why, the first reason that holds: the seed moved, mapped by this program, the interval, named for
			 * writing -- for the 5-s line, to know which rule the pushes that are left come from */
			unsigned why = seed != b->seed ? 0 : b->seen ? 1 : began - b->pushed >= again_here ? 3 : 2;

			gGPUStat.push_n[why]++;
			gGPUStat.push_bytes[why] += b->size;
			b->seed = seed;
			b->pushed = began;
			gGPUStat.pushes++;
			if (b->size > gGPUStat.biggest_push) {
				gGPUStat.biggest_push = b->size;
			}
		} else if (b->client) {
			/* the client's own pages are ordinary memory: out of the cache every time, by their physical addresses */
			for (uint64_t offset = 0; offset < b->size;) {
				IOByteCount length = 0;
				addr64_t phys = b->memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);

				if (phys == 0 || length == 0) {
					break;
				}
				length = MIN(length, b->size - offset);
				flush_dcache64(phys, (unsigned) length, TRUE);
				offset += length;
			}
			gGPUStat.flushed += b->size;
			b->flushed = fFlushes;
			continue;
		} else if (!b->seen || !gGPUCached) {
			continue;
		}
		hakios_gpu_to_memory(b->kernel, b->size);
		b->flushed = fFlushes;
		gGPUStat.flushed += b->size;
	}
	hakios_gpu_to_memory(NULL, 0);                 /* (and what was written last is in memory: a barrier) */
	gGPUStat.flushing += mach_absolute_time() - began;
	gGPUStat.buffers += request->nr_bos;
	for (uint32_t i = 0; i < request->nr_cmds; i++) {
		struct gpu_buffer * b = cmds[i].submit_idx < request->nr_bos ? buffer(bos[cmds[i].submit_idx].handle) : NULL;

		if (cmds[i].type != MSM_SUBMIT_CMD_BUF) {
			continue;                               /* the other kinds are for a GPU shared between address spaces */
		}
		/* oosexgang/hakios-xnu-kernel 0afd3499: CP_INDIRECT_BUFFER has a 20-bit word count. */
		if (b == NULL || cmds[i].nr_relocs != 0 || (cmds[i].size & 3) || (cmds[i].submit_offset & 3) ||
		    cmds[i].size == 0 || cmds[i].size / 4 > 0xfffffu ||
		    (uint64_t) cmds[i].submit_offset + cmds[i].size > b->size) {
			if (gpuRefusalSaid()) {
				IOLog("HakiosGPU: command buffer %u of a submission: buffer %u, offset %u, %u bytes, %u relocations: not "
				    "taken\n", i, cmds[i].submit_idx, cmds[i].submit_offset, cmds[i].size, cmds[i].nr_relocs);
			}
			IOLockUnlock(gGPULock);
			goto out;
		}
		addresses[count] = b->address + cmds[i].submit_offset;
		words[count++] = cmds[i].size / 4;
	}
	/* oosexgang/hakios-xnu-kernel 59f53d2c: a submission needs at least one command buffer. */
	if (count == 0) {
		IOLockUnlock(gGPULock);
		goto out;
	}
	request->fence = hakios_gpu_submit_in(fSpace, addresses, words, count);
	if (request->fence != 0) {
		fLastFence = request->fence;
		gSubmissionsSinceTick++;
		if (hakios_screen_off && gGPUSleepCall != NULL) {
			uint64_t sleepAt;

			clock_interval_to_deadline(2000, kMillisecondScale, &sleepAt);
			thread_call_enter_delayed(gGPUSleepCall, sleepAt);
		}
	}
	if (gpu_log && request->fence != 0) {
		/* "tl: Q FENCE at US: N buffers, B of 4 MB or more, W words of commands": what was given (tl: q: what it took) */
		uint32_t big = 0, all_words = 0;
		uint64_t ns;

		for (uint32_t i = 0; i < request->nr_bos; i++) {
			struct gpu_buffer * b = buffer(bos[i].handle);

			big += b != NULL && b->size >= (4u << 20);
		}
		for (uint32_t i = 0; i < count; i++) {
			all_words += words[i];
		}
		absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
		hakios_tl("tl: Q %u at %llu: %u buffers, %u big, %u words\n", request->fence, ns / 1000, request->nr_bos, big, all_words);
	}
	if (request->flags & MSM_SUBMIT_FENCE_FD_OUT) {
		request->fence_fd = -1;
	}
	/*
	 * The surfaces named are being drawn into, or read, until this submission is done: the
	 * display's driver waits for that before it puts one on the panel (MiniIOSurfaceDrawn()).
	 * (freedreno names every buffer for reading and writing alike, so which it is cannot be
	 * told; the last submission of a frame names the surface the frame is drawn into.)
	 */
	for (uint32_t i = 0; request->fence != 0 && i < request->nr_bos; i++) {
		struct gpu_buffer * b = buffer(bos[i].handle);

		if (b != NULL) {
			b->fence = request->fence;
			if (b->surface != NULL) {
				b->surface->drawn = request->fence;
				if (bos[i].flags & MSM_SUBMIT_BO_WRITE) {
					b->surface->gpu_written = true;
				}
			}
			if (b->client || (b->surface != NULL && b->surface->scanPhys == 0 &&
			    (bos[i].flags & MSM_SUBMIT_BO_WRITE))) {
				gpuDirty(b->memory, b->size, request->fence);
			}
		}
	}
	reap();
	if (request->fence == 0 && !gGPUReported) {
		gGPUReported = true;
		hakios_gpu_report("the ring is full");
	}
	if (fSubmits++ < 4) {
		/* (addresses and words are only set up to `count`: with no command buffer, the first would be stack garbage) */
		IOLog("HakiosGPU: submission %u: %u command buffers, the first at %#llx, %u words\n", request->fence, count,
		    count != 0 ? addresses[0] : 0ull, count != 0 ? words[0] : 0u);
	}
	/* every five seconds in which something was submitted: how much, and what it cost here */
	gGPUStat.submissions++;
	gGPUStat.commands += count;
	if (gGPUStat.since == 0) {
		gGPUStat.since = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - gGPUStat.since, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t flushing, waiting, taking, worked;
		uint32_t timed, by[7];

		absolutetime_to_nanoseconds(gGPUStat.flushing, &flushing);
		absolutetime_to_nanoseconds(gGPUStat.waiting, &waiting);
		absolutetime_to_nanoseconds(gGPUStat.taking, &taking);
		hakios_gpu_worked(&worked, &timed, by);
		uint64_t making;

		absolutetime_to_nanoseconds(gGPUStat.making, &making);
		uint64_t invalidating;

		absolutetime_to_nanoseconds(gGPUStat.invalidating, &invalidating);
		IOLog("HakiosGPU: buffers: %u made in %llu us each, %u kept ones given again (%llu MB kept); %u surfaces out of the "
		    "cache before they were shown, in %llu us each; %u surfaces pushed for submissions, the biggest %llu KB\n",
		    gGPUStat.made, gGPUStat.made ? making / NSEC_PER_USEC / gGPUStat.made : 0, gGPUStat.given_again,
		    fKeptBytes >> 20, gGPUStat.invalidated,
		    gGPUStat.invalidated ? invalidating / NSEC_PER_USEC / gGPUStat.invalidated : 0, gGPUStat.pushes,
		    gGPUStat.biggest_push >> 10);
		/* (11-19) which rule pushed them: the seed moved / mapped by the program / gpu_push_ms's interval / named for writing */
		IOLog("HakiosGPU: surfaces pushed for: the seed moved %u (%llu MB), mapped by the program %u (%llu MB), the %u ms "
		    "interval %u (%llu MB), named for writing %u (%llu MB); interval pushes left out, GPU-only: %u (%llu MB); "
		    "surfaces around a program's memory taken as buffers: %u\n",
		    gGPUStat.push_n[0], gGPUStat.push_bytes[0] >> 20, gGPUStat.push_n[1], gGPUStat.push_bytes[1] >> 20, gPushAgainMs,
		    gGPUStat.push_n[3], gGPUStat.push_bytes[3] >> 20, gGPUStat.push_n[2], gGPUStat.push_bytes[2] >> 20,
		    gGPUStat.gpuonly_skips, gGPUStat.gpuonly_bytes >> 20, gGPUStat.wrapped);
		if (gGPUStat.freed != 0) {
			uint64_t freeing;

			absolutetime_to_nanoseconds(gGPUStat.freeing, &freeing);
			IOLog("HakiosGPU: %u buffers given back, %llu us each with the lock held (their memory let go of after it)\n",
			    gGPUStat.freed, freeing / NSEC_PER_USEC / gGPUStat.freed);
		}
		if (gGPUStat.scan_held != 0) {
			uint64_t holding;

			absolutetime_to_nanoseconds(gGPUStat.scan_holding, &holding);
			IOLog("HakiosGPU: %u submissions waited for the surface on the panel to be replaced (fb_swap_async), %llu us "
			    "each; %u gave up after %u ms\n", gGPUStat.scan_held, holding / NSEC_PER_USEC / gGPUStat.scan_held,
			    gGPUStat.scan_gave_up, SCAN_GUARD_MS);
		}
		IOLog("HakiosGPU: %u submissions in %llu ms: %u command buffers and %u buffers named, %llu KB out of the cache "
		    "in %llu us a submission; the GPU worked %llu us on each of %u (%u under 0.1 ms, %u under 0.25, %u under 0.5, "
		    "%u under 1, %u under 2, %u under 4, %u longer; %llu ms in all); %u waits of %llu us, %u over before they "
		    "began; %u IOSurfaces taken as buffers in %llu us each; %u buffers, %llu MB\n",
		    gGPUStat.submissions, nanos / NSEC_PER_MSEC, gGPUStat.commands, gGPUStat.buffers,
		    (gGPUStat.flushed >> 10) / gGPUStat.submissions, flushing / NSEC_PER_USEC / gGPUStat.submissions,
		    timed ? worked / timed : 0, timed, by[0], by[1], by[2], by[3], by[4], by[5], by[6], worked / 1000,
		    gGPUStat.waits, gGPUStat.waits ? waiting / NSEC_PER_USEC / gGPUStat.waits : 0, gGPUStat.over,
		    gGPUStat.surfaces, gGPUStat.surfaces ? taking / NSEC_PER_USEC / gGPUStat.surfaces : 0, fBufferCount,
		    fBufferBytes >> 20);
		uint64_t irqs, empty;

		hakios_gpu_irq_counts(&irqs, &empty);
		uint64_t missedLate;

		absolutetime_to_nanoseconds(gGPUStat.irq_missed_late, &missedLate);
		if (irqs != gIrqSeen || gGPUStat.irq_woken != 0 || gGPUStat.irq_timed != 0) {
			IOLog("HakiosGPU: the 3D core's interrupt: %llu arrived (%llu without a submission's end); the waits slept %u times "
			    "until it and %u times until their 2 ms look (%u of those found the fence done: interrupts lost); %u looks "
			    "0.3 ms on, for waits begun just after an interrupt, %u of them found the fence; of the lost: %u slept "
			    "through an interrupt, %u had one after the deadline (the look %llu us after it on average), %u found "
			    "the core's bit set (raised, not taken), %u neither%s\n",
			    irqs - gIrqSeen, empty - gIrqEmptySeen, gGPUStat.irq_woken, gGPUStat.irq_timed, gGPUStat.irq_missed,
			    gGPUStat.irq_soon, gGPUStat.irq_soon_done, gGPUStat.irq_missed_woke, gGPUStat.irq_missed_after,
			    gGPUStat.irq_missed ? missedLate / NSEC_PER_USEC / gGPUStat.irq_missed : 0, gGPUStat.irq_missed_raised,
			    gGPUStat.irq_missed - gGPUStat.irq_missed_woke - gGPUStat.irq_missed_after - gGPUStat.irq_missed_raised,
			    hakios_gpu_irq_ready() ? "" : "; NOW LOOKING AS BEFORE (the line was let go of)");
			gIrqSeen = irqs;
			gIrqEmptySeen = empty;
		}
		uint32_t lateN;
		uint64_t lateSched, lateLock;

		hakios_gpu_irq_late(&lateN, &lateSched, &lateLock);
		if (lateN != 0) {
			/* (11-19, census c24: those looks 1.1-3.4 ms after their deadlines) a core, or the lock? */
			absolutetime_to_nanoseconds(lateSched, &lateSched);
			absolutetime_to_nanoseconds(lateLock, &lateLock);
			IOLog("HakiosGPU: %u sleeps of the waits ran out: back on a core %llu us after the deadline, then %llu us for "
			    "the lock, on average\n", lateN, lateSched / NSEC_PER_USEC / lateN, lateLock / NSEC_PER_USEC / lateN);
		}
		bzero(&gGPUStat, sizeof(gGPUStat));
	}
	IOLockUnlock(gGPULock);
	ret = request->fence != 0 ? kIOReturnSuccess : kIOReturnTimeout;
out:
	if (bos != NULL) {
		IODelete(bos, struct msm_gem_submit_bo, request->nr_bos);
	}
	if (cmds != NULL) {
		IODelete(cmds, struct msm_gem_submit_cmd, request->nr_cmds);
	}
	return ret;
}

/* Pixels of the caller's (32 bits each, blue first) copied to the panel: for a test to show what it has drawn. */
IOReturn
HakiosGPUUserClient::show(const struct hakios_show * request)
{
	uint64_t size = (uint64_t) request->rowBytes * request->height;
	uint8_t * pixels;
	IOReturn ret = kIOReturnSuccess;

	if (request->width == 0 || request->width > 4096 || request->height == 0 || request->height > 4096 ||
	    request->rowBytes < 4 * request->width) {
		return kIOReturnBadArgument;
	}
	/* (11-16, oosexgang 7822f30) rowBytes is the caller's own number: no more than a buffer may be */
	if (size > GPU_BUFFER_MAX) {
		return kIOReturnBadArgument;
	}
	/*
	 * (gpu_fixes 0x100) Only for root: gl_test (the run's jobs, root) is the one that asks; any other program could paint
	 * what it liked over every other's on the panel -- a password prompt, say. (Upstream also bounds the copy by the
	 * panel's size; here the 4096 x 4096 and GPU_BUFFER_MAX bounds above stay.)
	 * from oosexgang/hakios-xnu-kernel common b12ed454: iokit: ... kHakiosShow is root's and bounded by the panel
	 */
	if (gpuFix(GPU_FIX_SHOW_ROOT) && clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
		static uint32_t said;

		if (said++ < 4) {
			IOLog("HakiosGPU: screen update refused for an unprivileged caller (gpu_fixes 0x100)\n");
		}
		return kIOReturnNotPrivileged;
	}
	pixels = (uint8_t *) IOMallocData(size);
	if (pixels == NULL) {
		return kIOReturnNoMemory;
	}
	if (copyin((user_addr_t) request->pixels, pixels, size) != 0) {
		ret = kIOReturnVMError;
	} else {
		MiniIOMobileFramebufferShow(pixels, request->width, request->height, request->rowBytes);
	}
	IOFreeData(pixels, size);
	return ret;
}

IOReturn
HakiosGPUUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnBadArgument;

	IOLockLock(gGPULock);
	b = buffer(type);
	if (b != NULL) {
		b->memory->retain();
		b->seen = true;
		*memory = b->memory;
		*options = 0;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gGPULock);
	return ret;
}

IOReturn
HakiosGPUUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	union {
		struct msm_param param;
		struct msm_gem_new gemNew;
		struct msm_gem_info gemInfo;
		struct msm_gem_cpu_prep cpuPrep;
		struct msm_gem_submit submit;
		struct msm_wait_fence waitFence;
		struct msm_gem_madvise madvise;
		struct msm_submitqueue queue;
		struct msm_submitqueue_query query;
		struct drm_gem_close close;
		struct hakios_surface surface;
		struct hakios_user_memory user;
		struct hakios_show show;
	} r;
	size_t size = args->structureInputSize;
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnSuccess;
	uint64_t zero = 0, patience, waitBegan;

	if (args->structureInput == NULL || size > sizeof(r) || fBuffers == NULL) {
		return kIOReturnBadArgument;
	}
	if (fClosing) {
		/*
		 * (gpu_fixes 0x08: its buffers were all given back. Read without the lock, this is only the quick answer: a call
		 * that passed it as the client closed is refused under the lock, where a buffer would go into the table: newBuffer,
		 * gemNew)
		 */
		return kIOReturnNotOpen;
	}
	if (!hakios_gpu_ready() && selector != kHakiosShow) {
		static uint32_t unready;

		if (unready++ < 8) {
			hakios_tl("HakiosGPU: request %#x while the GPU is not ready: refused\n", selector);
		}
		return kIOReturnNotReady;                       /* given back: the run is ending */
	}
	bzero(&r, sizeof(r));
	memcpy(&r, args->structureInput, size);

	switch (selector) {
	case kMsmGetParam:
		ret = hakios_gpu_parameter(r.param.param, &r.param.value) ? kIOReturnSuccess : kIOReturnBadArgument;
		break;
	case kMsmSetParam:                              /* the program's name, for Linux's lists of who uses the GPU */
	case kMsmGemCpuFini:
	case kMsmSubmitQueueClose:
		break;
	case kMsmGemNew:
		ret = gemNew(&r.gemNew);
		break;
	case kMsmGemInfo:
		ret = gemInfo(&r.gemInfo);
		break;
	case kMsmGemCpuPrep:                            /* is the GPU done with a buffer: with all it has been given, here */
		waitBegan = mach_absolute_time();
		IOLockLock(gGPULock);
		patience = (r.cpuPrep.op & MSM_PREP_NOSYNC) ? 0 : millisecondsUntil(&r.cpuPrep.timeout);
		if (!gpuWait(fLastFence, patience)) {
			ret = kIOReturnBusy;
			if (patience == 0 && !(r.cpuPrep.op & MSM_PREP_NOSYNC)) {
				waitOver(&r.cpuPrep.timeout, hakios_gpu_last());
			}
		}
		IOLockUnlock(gGPULock);
		slowWait("cpu-prep", waitBegan);
		break;
	case kMsmGemSubmit:
		ret = submit(&r.submit);
		break;
	case kMsmWaitFence:
		waitBegan = mach_absolute_time();
		IOLockLock(gGPULock);
		/* (a fence not yet given out is never reached: refused, not waited for -- the wait would end in a report) */
		if ((int32_t)(r.waitFence.fence - hakios_gpu_last()) > 0) {
			IOLockUnlock(gGPULock);
			ret = kIOReturnBadArgument;
			break;
		}
		patience = millisecondsUntil(&r.waitFence.timeout);
		if (!gpuWait(r.waitFence.fence, patience)) {
			ret = kIOReturnTimeout;
			if (patience == 0) {
				waitOver(&r.waitFence.timeout, r.waitFence.fence);
			}
		} else if (hakios_gpu_fence_failed(r.waitFence.fence)) {
			ret = kIOReturnNotResponding;   /* (lost when the hung GPU was brought back) */
		}
		IOLockUnlock(gGPULock);
		slowWait("fence", waitBegan);
		break;
	case kMsmGemMadvise:
		r.madvise.retained = 1;
		break;
	case kMsmSubmitQueueNew:
		r.queue.id = ++fNextQueue;
		break;
	case kMsmSubmitQueueQuery:                      /* how often the GPU has faulted on this client's commands */
		if (r.query.data != 0 && r.query.len >= sizeof(zero)) {
			copyout(&zero, (user_addr_t) r.query.data, sizeof(zero));
		}
		break;
	case kDrmGemClose:
		IOLockLock(gGPULock);
		b = buffer(r.close.handle);
		if (b == NULL) {
			ret = kIOReturnBadArgument;
		} else {
			freeBuffer(b);
			reap();
		}
		IOLockUnlock(gGPULock);
		break;
	case kHakiosUserMemory:
		ret = userBuffer(&r.user);
		break;
	case kHakiosSurface:
		ret = surfaceBuffer(&r.surface);
		break;
	case kHakiosShow:
		ret = show(&r.show);
		break;
	default:
		if (gpuRefusalSaid()) {
			IOLog("HakiosGPU: request %#x (%zu bytes) is not known here\n", selector, size);
		}
		ret = kIOReturnUnsupported;
		break;
	}
	if (ret != kIOReturnSuccess && selector != kMsmGemCpuPrep && selector != kMsmWaitFence) {
		static uint32_t refusals;

		/* (a refusal freedreno does not expect is a crash in the program: backboardd's fd_bo_ref(NULL), 2026-10-30) */
		if (refusals++ < 32) {
			char name[32];

			proc_selfname(name, sizeof(name));
			hakios_tl("HakiosGPU: %s: request %#x refused (%#x)%s%llu bytes, flags %#x; %u buffers, %llu MB\n", name, selector, ret,
			    selector == kMsmGemNew ? ": a new buffer of " : ": ", selector == kMsmGemNew ? (unsigned long long) r.gemNew.size : 0ULL,
			    selector == kMsmGemNew ? r.gemNew.flags : 0, fBufferCount, fBufferBytes >> 20);
		}
	}
	if (ret == kIOReturnSuccess && args->structureOutput != NULL) {
		if (args->structureOutputSize > size) {
			args->structureOutputSize = (uint32_t) size;
		}
		memcpy(args->structureOutput, &r, args->structureOutputSize);
	}
	return ret;
}
