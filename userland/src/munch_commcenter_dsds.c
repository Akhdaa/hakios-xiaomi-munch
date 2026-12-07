/*
 * Dual-SIM (DSDS) + 5G NR personality shim for the stock 20F66 CommCenter, linked into
 * libhakios.munch-commcenter.dylib.
 * SPDX-License-Identifier: MIT
 * Ported from printlndarling/hakios-thyme a9a4b98, userland/src/inject_commcenter.c.
 * munch: boot-arg munch_dsds=0 leaves CommCenter untouched (default on); the GOT is only patched when it holds
 * the expected 20F66 address, so another build is left alone.
 *
 * Leave MobileGestalt's ProductType/HWModelStr untouched (iPhone10,3/D22AP) so
 * AppleBasebandManager finds the matching Mav17 firmware directory cleanly.
 * Interpose RegionInfo -> CH/A (for dual physical SIM policy) and patch CommCenter's
 * GOT entry for GsmRadioPersonality::create(registry, hwModel, productType) to call
 * GsmRadioPersonality::create(registry, HardwareConfiguration=28, hwModel, productType)
 * (D53gAP / SDX55M: supportsGemini=1, supports5G=1).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ucontext.h>
#include <unistd.h>
#include <sys/sysctl.h>

extern CFTypeRef MGCopyAnswer(CFStringRef key);
extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE                     0x180000000UL
#define CC_CREATE_3ARG_VA              0x1ef78276cUL
#define CC_CREATE_4ARG_VA              0x1ef7827b8UL
#define CC_PERSONALITY_CREATE_GOT_OFF  0x15170e8UL
#define HW_CONFIG_D53GAP_GEMINI_5G     28

void *real_create_with_hw;
static uintptr_t dsc_slide;
static uintptr_t cc_base;

/* munch_dsds=0 in the boot-args turns the shim off. */
static int
dsds_enabled(void)
{
	static int cached = -1;
	if (cached >= 0) return cached;
	char args[1024] = "";
	size_t len = sizeof(args) - 1;
	cached = 1;
	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0) {
		args[len < sizeof(args) ? len : sizeof(args) - 1] = 0;
		for (char *p = strstr(args, "munch_dsds="); p; p = strstr(p + 1, "munch_dsds="))
			if (p == args || p[-1] == ' ') cached = p[11] != '0';
	}
	return cached;
}

__attribute__((visibility("hidden"))) void munch_commcenter_console(const char *message);

/* CommCenter's stderr goes nowhere: lines go to the console, or to the
 * kernel log through munch_commcenter_boot.c's trace. */
static void
say_raw(const char *msg)
{
	munch_commcenter_console(msg);
}

static void
report_fault(int sig, siginfo_t *info, void *opaque)
{
	ucontext_t *ctx = opaque;
	uintptr_t vals[5] = {
		(uintptr_t)sig,
		(uintptr_t)(info ? info->si_addr : NULL),
		(uintptr_t)ctx->uc_mcontext->__ss.__pc - dsc_slide,
		(uintptr_t)ctx->uc_mcontext->__ss.__pc - cc_base,
		(uintptr_t)ctx->uc_mcontext->__ss.__lr - dsc_slide,
	};
	char line[200] = "hakios.commcenter: FAULT sig/addr/pc-dsc/pc-cc/lr-dsc";
	size_t len = strlen(line);
	static const char hex[] = "0123456789abcdef";

	for (unsigned i = 0; i < 5; i++) {
		line[len++] = ' ';
		for (int s = (int)sizeof(uintptr_t) * 8 - 4; s >= 0; s -= 4) {
			line[len++] = hex[(vals[i] >> s) & 15];
		}
	}
	line[len++] = '\n';
	(void)write(STDERR_FILENO, line, len);
	kill(getpid(), sig);
}

static void
log_once(int *flag, const char *msg)
{
	if (__atomic_exchange_n(flag, 1, __ATOMIC_RELAXED) == 0) {
		say_raw(msg);
	}
}

static CFTypeRef
my_MGCopyAnswer(CFStringRef key)
{
	static int logged_ri;

	if (key != NULL && dsds_enabled() && CFEqual(key, CFSTR("RegionInfo"))) {
		log_once(&logged_ri, "hakios.commcenter: RegionInfo -> CH/A\n");
		return CFRetain(CFSTR("CH/A"));
	}
	return MGCopyAnswer(key);
}

__attribute__((used)) static struct {
	const void *ours, *theirs;
} commcenter_mg_interpose __attribute__((section("__DATA,__interpose"))) = {
	(const void *)my_MGCopyAnswer, (const void *)MGCopyAnswer
};

__attribute__((naked)) static void
my_create_trampoline(void)
{
	__asm__ volatile(
	    "mov x3, x2\n"
	    "mov x2, x1\n"
	    "mov w1, #28\n"
	    "adrp x16, _real_create_with_hw@PAGE\n"
	    "ldr x16, [x16, _real_create_with_hw@PAGEOFF]\n"
	    "br x16\n"
	);
}

__attribute__((constructor)) static void
hook_personality_create(void)
{
	const struct mach_header_64 *header = NULL;

	if (!dsds_enabled()) {
		say_raw("hakios.commcenter: munch_dsds=0, CommCenter left as it is\n");
		return;
	}

	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const struct mach_header *cand = _dyld_get_image_header(i);
		if (cand != NULL && cand->filetype == MH_EXECUTE) {
			header = (const struct mach_header_64 *)cand;
			break;
		}
	}
	if (header == NULL || header->magic != MH_MAGIC_64) {
		say_raw("hakios.commcenter: no MH_EXECUTE header\n");
		return;
	}
	cc_base = (uintptr_t)header;

	size_t cache_len = 0;
	const void *cache_base = _dyld_get_shared_cache_range(&cache_len);
	if (cache_base == NULL || cache_len == 0) {
		say_raw("hakios.commcenter: no dyld shared cache\n");
		return;
	}
	dsc_slide = (uintptr_t)cache_base - CACHE_BASE;

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = report_fault;
	sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);

	uintptr_t orig_create = CC_CREATE_3ARG_VA + dsc_slide;
	real_create_with_hw = (void *)(CC_CREATE_4ARG_VA + dsc_slide);

	uintptr_t *slot = (uintptr_t *)(cc_base + CC_PERSONALITY_CREATE_GOT_OFF);
	if (*slot != orig_create) {
		char buf[128];
		snprintf(buf, sizeof(buf),
		    "hakios.commcenter: GOT %#lx holds %#lx, expected %#lx; left alone\n",
		    (unsigned long)(uintptr_t)slot, (unsigned long)*slot, (unsigned long)orig_create);
		say_raw(buf);
		return;
	}

	vm_address_t page = (vm_address_t)slot & ~(vm_address_t)(vm_page_size - 1);
	kern_return_t kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		char buf[96];
		snprintf(buf, sizeof(buf), "hakios.commcenter: vm_protect rw failed (%d)\n", kr);
		say_raw(buf);
		return;
	}
	*slot = (uintptr_t)&my_create_trampoline;
	(void)vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	say_raw("hakios.commcenter: hooked GsmRadioPersonality::create -> hwConfig=28\n");
}
