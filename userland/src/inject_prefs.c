/*
 * Ported from xiongnemo/hakios-alioth a689b36 overlays/userland/src/inject_prefs.c.
 * Advertise Tap to Wake when Settings loads AccessibilityUtilities.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <string.h>
#include <sys/sysctl.h>

static IMP original_isCapabilityAvailable;

static BOOL
ax_isCapabilityAvailable(id self, SEL _cmd, id capability)
{
	if (capability != nil && CFGetTypeID((CFTypeRef)capability) == CFStringGetTypeID() &&
	    CFEqual((CFStringRef)capability, CFSTR("TapToWake"))) {
		return YES;
	}
	return original_isCapabilityAvailable != NULL ?
	    ((BOOL (*)(id, SEL, id))original_isCapabilityAvailable)(self, _cmd, capability) : NO;
}

static void
ensure_tap_to_wake_capability(void)
{
	Class cls;
	Method method;

	if (original_isCapabilityAvailable != NULL || (cls = objc_getClass("AXCapabilityManager")) == NULL) {
		return;
	}
	method = class_getInstanceMethod(cls, sel_registerName("isCapabilityAvailable:"));
	if (method != NULL) {
		original_isCapabilityAvailable = method_setImplementation(method, (IMP)ax_isCapabilityAvailable);
	}
}

static void
image_added(const struct mach_header *header, intptr_t slide)
{
	(void)header;
	(void)slide;
	ensure_tap_to_wake_capability();
}

__attribute__((constructor))
static void
prefs_init(void)
{
	char args[4096] = "";
	size_t length = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &length, NULL, 0) == 0 &&
	    strstr(args, "hw=munch") != NULL && strstr(args, "dt_buttons=0") == NULL) {
		_dyld_register_func_for_add_image(image_added);
	}
}
