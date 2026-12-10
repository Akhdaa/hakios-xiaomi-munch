/*
 * Ported from xiongnemo/hakios-alioth a689b36 overlays/userland/src/inject_prefs.c.
 * Advertise Tap to Wake when Settings loads AccessibilityUtilities.
 * With munch_dsds=1, open Settings > Messages on its real controller (alioth d2a040b / 895af81, f3e0454).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int prefs_console_fd = -1;

static void
prefs_say(const char *format, ...)
{
	char buffer[512];
	va_list arguments;
	int length;

	va_start(arguments, format);
	length = vsnprintf(buffer, sizeof(buffer), format, arguments);
	va_end(arguments);
	if (length <= 0) {
		return;
	}
	if ((size_t)length > sizeof(buffer) - 1) {
		length = (int)(sizeof(buffer) - 1);
	}
	if (prefs_console_fd < 0) {
		prefs_console_fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	if (prefs_console_fd >= 0) {
		(void)write(prefs_console_fd, buffer, (size_t)length);
	}
	(void)write(2, buffer, (size_t)length);
}

/* munch_dsds=N, whole word; 0 without it */
static int
prefs_dsds_level(const char *args)
{
	for (const char *p = args; (p = strstr(p, "munch_dsds=")) != NULL; p += 11) {
		if (p == args || p[-1] == ' ') {
			return (int)strtol(p + 11, NULL, 0);
		}
	}
	return 0;
}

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

/*
 * Settings > Messages opened as an empty page: the row's bundle (SMSPreferences) answers settingsClassName =
 * CKSettingsMessagesController, which nothing had loaded. On the Messages row, load the bundle (or
 * CommunicationsSetupUI) and hand back that controller. alioth turns it on with dualsim=1; here munch_dsds=1.
 * From xiongnemo/hakios-alioth f3e0454 (d2a040b, 895af81: pm_controller_for_spec_fn), MIT; the dualsim=2
 * probes around it are not taken.
 */
static IMP original_controllerForSpecifier;
static int messages_page_wanted, messages_page_hooked;

static const char *
prefs_text(id object)
{
	const char *text;

	if (object == NULL || !((BOOL (*)(id, SEL, SEL))objc_msgSend)(object, sel_registerName("respondsToSelector:"),
	    sel_registerName("UTF8String"))) {
		return "";
	}
	text = ((const char *(*)(id, SEL))objc_msgSend)(object, sel_registerName("UTF8String"));
	return text != NULL ? text : "";
}

static id
prefs_controllerForSpecifier(id self, SEL _cmd, id specifier)
{
	id bundle = specifier != NULL ? ((id (*)(id, SEL, id))objc_msgSend)(specifier,
	    sel_registerName("propertyForKey:"), (id)CFSTR("bundle")) : NULL;
	id answer = original_controllerForSpecifier != NULL ?
	    ((id (*)(id, SEL, id))original_controllerForSpecifier)(self, _cmd, specifier) : NULL;

	if (bundle != NULL && strcmp(prefs_text(bundle), "SMSPreferences") == 0) {
		Class cls = objc_getClass("CKSettingsMessagesController");
		id made = NULL;

		if (cls == NULL) {
			(void)dlopen("/System/Library/PreferenceBundles/SMSPreferences.bundle/SMSPreferences",
			    RTLD_NOW | RTLD_GLOBAL);
			cls = objc_getClass("CKSettingsMessagesController");
		}
		if (cls == NULL) {
			(void)dlopen("/System/Library/PrivateFrameworks/CommunicationsSetupUI.framework/"
			    "CommunicationsSetupUI", RTLD_NOW);
			cls = objc_getClass("CKSettingsMessagesController");
		}
		if (cls != NULL) {
			made = ((id (*)(id, SEL))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)((id)cls,
			    sel_registerName("alloc")), sel_registerName("init"));
		}
		if (made != NULL) {
			prefs_say("hakios-prefs: substituted CKSettingsMessagesController for the Messages row\n");
			return made;
		}
		prefs_say("hakios-prefs: CKSettingsMessagesController substitution failed\n");
	}
	return answer;
}

static void
ensure_messages_page(void)
{
	Class cls;
	Method method;

	if (!messages_page_wanted || messages_page_hooked || (cls = objc_getClass("PSListController")) == NULL) {
		return;
	}
	messages_page_hooked = 1;
	method = class_getInstanceMethod(cls, sel_registerName("controllerForSpecifier:"));
	if (method == NULL) {
		prefs_say("hakios-prefs: no -[PSListController controllerForSpecifier:]\n");
		return;
	}
	if (method_getImplementation(method) == (IMP)prefs_controllerForSpecifier) {
		return;         /* (one hook per slot: hooked twice it would call itself) */
	}
	original_controllerForSpecifier = method_setImplementation(method, (IMP)prefs_controllerForSpecifier);
	prefs_say("hakios-prefs: Settings > Messages opens CKSettingsMessagesController (munch_dsds)\n");
}

static int tap_to_wake_wanted;

static void
image_added(const struct mach_header *header, intptr_t slide)
{
	(void)header;
	(void)slide;
	if (tap_to_wake_wanted) {
		ensure_tap_to_wake_capability();
	}
	ensure_messages_page();
}

__attribute__((constructor))
static void
prefs_init(void)
{
	char args[4096] = "";
	size_t length = sizeof(args) - 1;
	const char *program = getprogname();

	if (sysctlbyname("kern.bootargs", args, &length, NULL, 0) != 0 || strstr(args, "hw=munch") == NULL) {
		return;
	}
	args[length < sizeof(args) ? length : sizeof(args) - 1] = 0;
	tap_to_wake_wanted = strstr(args, "dt_buttons=0") == NULL;
	messages_page_wanted = prefs_dsds_level(args) >= 1 && program != NULL && strcmp(program, "Preferences") == 0;
	if (tap_to_wake_wanted || messages_page_wanted) {
		_dyld_register_func_for_add_image(image_added);
	}
}
