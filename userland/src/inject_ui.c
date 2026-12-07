/*
 * MediaRemoteUI compatibility from xiongnemo/hakios-alioth 62a484f and abaad16, MIT.
 * mrui_nobackdrop=1  Show Now Playing without the Metal cover backdrop (Munch RAM default).
 * App frame pacing and diagnostics from xiongnemo/hakios-alioth's inject_ui.c.
 * Munch's Metal and motion injectors handle metal_flutter and motion_hook.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <IOKit/IOReturn.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/utsname.h>
#include <unistd.h>
#include "ram_log.h"

extern const void *_dyld_get_shared_cache_range(size_t *length);

static char args[4096];
static bool mrui_wanted;

static void
say(const char *format, ...)
{
	char text[768];
	va_list values;

	va_start(values, format);
	int length = vsnprintf(text, sizeof(text), format, values);
	va_end(values);
	if (length > 0) {
		size_t count = (size_t)length < sizeof(text) ? (size_t)length : sizeof(text) - 1;

		(void)write(STDERR_FILENO, text, count);
		if (mrui_wanted) {
			ram_log("hakios-mrui.txt", text, count, false);
		}
	}
}

static const char *
boot_arg(const char *name)
{
	const char *value = NULL;
	const size_t length = strlen(name);
	const char *p = args;

	while (*(p += strspn(p, " \t")) != '\0') {
		size_t word = strcspn(p, " \t");

		if (word > length && p[length] == '=' && strncmp(p, name, length) == 0) {
			value = p + length + 1;
		}
		p += word;
	}
	return value;
}

static bool
arg_equals(const char *value, const char *expected)
{
	size_t length = strlen(expected);

	return value != NULL && strcspn(value, " \t") == length && strncmp(value, expected, length) == 0;
}

static uint32_t
main_image(void)
{
	for (uint32_t i = 0, n = _dyld_image_count(); i < n; i++) {
		const struct mach_header *header = _dyld_get_image_header(i);

		if (header != NULL && header->filetype == MH_EXECUTE) {
			return i;
		}
	}
	return UINT32_MAX;
}

/*
 * Programs told another model in hw.machine (sysctlbyname, sysctl, uname) -- the program's own calls only, the
 * system's libraries in it still see the iPhone X. Minecraft 1.2 lays its controls out for the iPhone X's notch
 * when it sees iPhone10,3 or 10,6, and cuts its top row off doing so on a real iPhone X too (Mojang's MCPE-30223,
 * MCPE-31058): as an iPhone 8 Plus (the same A11) it lays them out on the whole screen. Boot-arg appmodel=0: none.
 */
static const struct {
	const char *program, *model;
} models[] = {
	{ "minecraftpe", "iPhone10,2" },
};

static const char *model_given;         /* this program's, or NULL */
static uintptr_t model_text, model_text_size;   /* where the program's own code is */

static void
model_decide(void)
{
	uint32_t image = main_image();
	const struct mach_header_64 *header = image == UINT32_MAX ? NULL :
	    (const struct mach_header_64 *)_dyld_get_image_header(image);
	const struct load_command *command;
	const char *model = NULL;

	for (size_t i = 0; i < sizeof(models) / sizeof(models[0]); i++) {
		if (getprogname() != NULL && strcmp(getprogname(), models[i].program) == 0) {
			model = models[i].model;
		}
	}
	if (model == NULL || header == NULL || header->magic != MH_MAGIC_64) {
		return;
	}
	if (arg_equals(boot_arg("appmodel"), "0")) {
		say("hw.machine: as it is, with appmodel=0\n");
		return;
	}
	command = (const struct load_command *)(header + 1);
	for (uint32_t i = 0; i < header->ncmds; i++) {
		const struct segment_command_64 *segment = (const struct segment_command_64 *)command;

		if (command->cmd == LC_SEGMENT_64 && strncmp(segment->segname, "__TEXT", sizeof(segment->segname)) == 0) {
			model_text = (uintptr_t)header;
			model_text_size = segment->vmsize;
		}
		command = (const struct load_command *)((const char *)command + command->cmdsize);
	}
	if (model_text_size != 0) {
		model_given = model;
		say("hw.machine: %s for the program's own code (its iPhone X layout does not fit)\n", model);
	}
}

static bool
model_for(const void *caller)
{
	return model_given != NULL && (uintptr_t)caller - model_text < model_text_size;
}

static int
model_answer(void *old, size_t *oldlen)
{
	size_t need = strlen(model_given) + 1;

	if (oldlen == NULL) {
		errno = EINVAL;
		return -1;
	}
	if (old != NULL && *oldlen < need) {
		*oldlen = need;
		errno = ENOMEM;
		return -1;
	}
	if (old != NULL) {
		memcpy(old, model_given, need);
	}
	*oldlen = need;
	return 0;
}

static int
model_sysctlbyname(const char *name, void *old, size_t *oldlen, void *new, size_t newlen)
{
	if (new == NULL && name != NULL && strcmp(name, "hw.machine") == 0 && model_for(__builtin_return_address(0))) {
		return model_answer(old, oldlen);
	}
	return sysctlbyname(name, old, oldlen, new, newlen);
}

static int
model_sysctl(int *mib, u_int count, void *old, size_t *oldlen, void *new, size_t newlen)
{
	if (new == NULL && mib != NULL && count == 2 && mib[0] == CTL_HW && mib[1] == HW_MACHINE && model_for(__builtin_return_address(0))) {
		return model_answer(old, oldlen);
	}
	return sysctl(mib, count, old, oldlen, new, newlen);
}

static int
model_uname(struct utsname *name)
{
	int result = uname(name);

	if (result == 0 && model_for(__builtin_return_address(0))) {
		strlcpy(name->machine, model_given, sizeof(name->machine));
	}
	return result;
}

/* (dyld's interposing: this library is inserted, DYLD_INSERT_LIBRARIES) */
__attribute__((used, section("__DATA,__interpose"))) static const struct {
	const void *replacement, *original;
} interposed[] = {
	{ (const void *)model_sysctlbyname, (const void *)sysctlbyname },
	{ (const void *)model_sysctl, (const void *)sysctl },
	{ (const void *)model_uname, (const void *)uname },
};

/*
 * Frame-rate requests (boot-arg fr_log=1: said; fr_min=N: UIKit's raised to at least N, in every application;
 * fr_min_all=1: the applications' own too). After a home-screen swipe the page settles at 30 Hz for 0.25-1.5 s (logs/040002-catriple.log:
 * ~190 intervals of 32-35 ms) while finger-down scrolling is at 120 Hz -- and halving CoreAnimation's beat changed
 * nothing (logs/030653-vrrR1.log): the 30 is asked for in frames per second, not in beats. Who asks it, and with what
 * range, is said once per caller and range (again at the 10th, 100th, 1000th time). fr_min=N lifts a range whose
 * maximum is under N to a maximum of N (a set preferred rate under N to N), its minimum left: with fr_min=120 the
 * settling's 20-30 is 20-120 and 99% of the after-lift intervals are under 12 ms, none 30-36 ms
 * (logs/033942-homeFR120.log). A game that asks for 30 on purpose (its timing may count on it) is left alone unless
 * fr_min_all=1. Nothing is hooked without fr_log or fr_min.
 */
typedef struct { float minimum, maximum, preferred; } fr_range;
static IMP fr_link_range_original, fr_link_fps_original, fr_link_interval_original, fr_animation_range_original;
static unsigned fr_min;
static bool fr_log;
static os_unfair_lock fr_lock = OS_UNFAIR_LOCK_INIT;

static void
fr_say(const char *what, void *caller, double a, double b, double c)
{
	static struct { void *caller; float a, b, c; unsigned n; } seen[128];
	Dl_info info;
	const char *image = "?", *function = "?";
	unsigned i, n = 0;

	os_unfair_lock_lock(&fr_lock);
	for (i = 0; i < 128 && seen[i].n != 0; i++) {
		if (seen[i].caller == caller && seen[i].a == (float)a && seen[i].b == (float)b && seen[i].c == (float)c) {
			break;
		}
	}
	if (i < 128) {
		if (seen[i].n == 0) {
			seen[i].caller = caller;
			seen[i].a = (float)a, seen[i].b = (float)b, seen[i].c = (float)c;
		}
		n = ++seen[i].n;
	}
	os_unfair_lock_unlock(&fr_lock);
	if (n != 1 && n != 10 && n != 100 && n != 1000) {
		return;
	}
	if (dladdr(caller, &info) != 0) {
		image = info.dli_fname != NULL && strrchr(info.dli_fname, '/') != NULL ? strrchr(info.dli_fname, '/') + 1 : "?";
		function = info.dli_sname != NULL ? info.dli_sname : "?";
	}
	say("framerate: %s: %s %g %g %g from %s %s (time %u)\n", getprogname(), what, a, b, c, image, function, n);
}

/* UIKit lowers some display links while scrolling comes to rest. App requests opt in separately. */
static bool fr_all;

static bool
fr_from_uikit(void *caller)
{
	Dl_info info;

	if (fr_all) {
		return true;
	}
	return dladdr(caller, &info) != 0 && info.dli_fname != NULL && strstr(info.dli_fname, "/UIKitCore.framework/") != NULL;
}

static fr_range
fr_raise(fr_range r, void *caller)
{
	if (fr_min != 0 && r.maximum > 0 && r.maximum < (float)fr_min && fr_from_uikit(caller)) {
		r.maximum = (float)fr_min;
		r.preferred = r.preferred != 0 && r.preferred < (float)fr_min ? (float)fr_min : r.preferred;
	}
	return r;
}

static void
fr_link_range(id self, SEL c, fr_range r)
{
	void *caller = __builtin_return_address(0);

	if (fr_log) {
		fr_say("-[CADisplayLink setPreferredFrameRateRange:]", caller, r.minimum, r.maximum, r.preferred);
	}
	((void (*)(id, SEL, fr_range))fr_link_range_original)(self, c, fr_raise(r, caller));
}

static void
fr_animation_range(id self, SEL c, fr_range r)
{
	void *caller = __builtin_return_address(0);

	if (fr_log) {
		fr_say("-[CAAnimation setPreferredFrameRateRange:]", caller, r.minimum, r.maximum, r.preferred);
	}
	((void (*)(id, SEL, fr_range))fr_animation_range_original)(self, c, fr_raise(r, caller));
}

static void
fr_link_fps(id self, SEL c, long fps)
{
	void *caller = __builtin_return_address(0);

	if (fr_log) {
		fr_say("-[CADisplayLink setPreferredFramesPerSecond:]", caller, (double)fps, 0, 0);
	}
	if (fr_min != 0 && fps > 0 && fps < (long)fr_min && fr_from_uikit(caller)) {
		fps = (long)fr_min;
	}
	((void (*)(id, SEL, long))fr_link_fps_original)(self, c, fps);
}

static void
fr_link_interval(id self, SEL c, long interval)
{
	if (fr_log) {
		fr_say("-[CADisplayLink setFrameInterval:]", __builtin_return_address(0), (double)interval, 0, 0);
	}
	((void (*)(id, SEL, long))fr_link_interval_original)(self, c, interval);
}

static void
install_method(Class cls, const char *name, IMP replacement, IMP *original)
{
	Method method = class_getInstanceMethod(cls, sel_registerName(name));

	if (method != NULL) {
		*original = method_getImplementation(method);
		method_setImplementation(method, replacement);
	}
}

static void
fr_hooks(void)
{
	static bool done;
	Class link = objc_getClass("CADisplayLink"), animation = objc_getClass("CAAnimation");

	if (done || (!fr_log && fr_min == 0) || link == Nil || animation == Nil) {
		return;
	}
	done = true;
	install_method(link, "setPreferredFrameRateRange:", (IMP)fr_link_range, &fr_link_range_original);
	install_method(link, "setPreferredFramesPerSecond:", (IMP)fr_link_fps, &fr_link_fps_original);
	install_method(link, "setFrameInterval:", (IMP)fr_link_interval, &fr_link_interval_original);
	install_method(animation, "setPreferredFrameRateRange:", (IMP)fr_animation_range, &fr_animation_range_original);
	say("framerate: %s: log=%d floor=%u all=%d\n", getprogname(), fr_log, fr_min, fr_all);
}

/*
 * layercheck=NAME samples layer IOSurfaces for programs whose name starts with NAME.
 * An all-zero surface helps distinguish missing rendering from failed presentation.
 */
static IMP lc_set_contents_original;
static _Atomic unsigned lc_seen;
static bool lc_wanted;

static void
lc_check(IOSurfaceRef surface, unsigned sample_index)
{
	unsigned nonzero = 0, samples = 0;

	if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
		const uint8_t *pixels = IOSurfaceGetBaseAddress(surface);
		size_t size = IOSurfaceGetAllocSize(surface);
		for (size_t offset = 0; pixels != NULL && offset + sizeof(uint32_t) <= size; offset += 4096) {
			uint32_t pixel;
			memcpy(&pixel, pixels + offset, sizeof(pixel));
			nonzero += pixel != 0;
			samples++;
		}
		IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
		say("layercheck: surface %u (%zux%zu, %zu bytes per row): %u of %u samples nonzero (contents %u)\n",
		    IOSurfaceGetID(surface), IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface),
		    IOSurfaceGetBytesPerRow(surface), nonzero, samples, sample_index);
	}
	CFRelease(surface);
}

static void
lc_set_contents(id self, SEL selector, id contents)
{
	((void (*)(id, SEL, id))lc_set_contents_original)(self, selector, contents);
	if (contents == nil || CFGetTypeID(contents) != IOSurfaceGetTypeID()) {
		return;
	}
	unsigned index = atomic_fetch_add_explicit(&lc_seen, 1, memory_order_relaxed) + 1;
	if (index <= 8 || index % 60 == 0) {
		IOSurfaceRef surface = (IOSurfaceRef)CFRetain(contents);
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
			lc_check(surface, index);
		});
	}
}

static void
lc_hooks(void)
{
	Class layer = objc_getClass("CALayer");

	if (lc_wanted && lc_set_contents_original == NULL && layer != Nil) {
		install_method(layer, "setContents:", (IMP)lc_set_contents, &lc_set_contents_original);
	}
}

static void
mrui_backdrop_load_view(id self, SEL _cmd)
{
	static unsigned said;

	if (said++ < 3) {
		say("mrui_nobackdrop=1: -[%s loadView]: an empty view\n", object_getClassName(self));
	}
	(void)_cmd;
	id view = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("UIView"), sel_registerName("new"));

	((void (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("setView:"), view);
	((void (*)(id, SEL))objc_msgSend)(view, sel_registerName("release"));
}

/*
 * Its artworkView, which LockScreenCoordinator asks it for (observes it, gives it the artwork): Swift's getter
 * reads it out of the view cast with as! (a second trap, run 135246: 0x100008b38). Here one of MediaControls' own
 * MRUArtworkView, never on screen, kept with the controller; the coordinator gets its callbacks as before.
 */
struct mrui_rect {
	double x, y, width, height;
};
static char mrui_artwork_key;

static id
mrui_backdrop_artwork_view(id self, SEL _cmd)
{
	(void)_cmd;
	id view = objc_getAssociatedObject(self, &mrui_artwork_key);
	Class artwork = objc_getClass("MRUArtworkView");

	if (view == nil && artwork != Nil) {
		struct mrui_rect zero = { 0, 0, 0, 0 };

		view = ((id (*)(id, SEL, struct mrui_rect))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)((id)artwork,
		    sel_registerName("alloc")), sel_registerName("initWithFrame:"), zero);
		if (view != nil) {
			objc_setAssociatedObject(self, &mrui_artwork_key, view, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
			((void (*)(id, SEL))objc_msgSend)(view, sel_registerName("release"));
		}
		say("mrui_nobackdrop=1: -artworkView: %s\n", view != nil ? "an MRUArtworkView off screen" : "none could be made");
	}
	return view;
}

/*
 * ... and the rest of its ArtworkContainer methods (the class's MediaRemoteUI category), which read the view cast with
 * as! as well (a third trap, run 141234: -setArtworkVisible:, 0x100008c10): nothing to do without a backdrop.
 */
static long
mrui_backdrop_zero(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return 0;
}

static void
mrui_backdrop_ignore_bool(id self, SEL selector, bool value)
{
	(void)self;
	(void)selector;
	(void)value;
}

static void
mrui_backdrop_ignore_object(id self, SEL selector, id value)
{
	(void)self;
	(void)selector;
	(void)value;
}

static void
mrui_backdrop_ignore_long(id self, SEL selector, long value)
{
	(void)self;
	(void)selector;
	(void)value;
}

static IMP
mrui_container_imp(const char *encoding)
{
	if (encoding == NULL || *encoding == '\0') {
		return NULL;
	}
	if (strcmp(encoding + 1, "16@0:8") == 0 && strchr("qQiIlL@B", encoding[0]) != NULL) {
		return (IMP)mrui_backdrop_zero;
	}
	if (strcmp(encoding, "v20@0:8B16") == 0) {
		return (IMP)mrui_backdrop_ignore_bool;
	}
	if (strcmp(encoding, "v24@0:8@16") == 0) {
		return (IMP)mrui_backdrop_ignore_object;
	}
	if (strcmp(encoding, "v24@0:8q16") == 0) {
		return (IMP)mrui_backdrop_ignore_long;
	}
	return NULL;
}

/* Keep the controller's interface for the coordinator, and avoid its Swift backdrop casts. */
static void
mrui_hooks(void)
{
	static bool checked;
	static const char *const callbacks[] = {
		"viewDidLoad", "viewWillAppear:", "viewDidDisappear:", "traitCollectionDidChange:",
	};
	static const char *const container[] = {
		"layout", "setArtworkVisible:", "invalidateAllTimelinesForReason:",
	};
	Class vc = objc_getClass("_TtC13MediaRemoteUI34CoverSheetBackgroundViewController");
	Class base = objc_getClass("UIViewController");
	SEL load = sel_registerName("loadView"), artwork = sel_registerName("artworkView");
	Method view = vc != Nil ? class_getInstanceMethod(vc, load) : NULL;
	Method image = vc != Nil ? class_getInstanceMethod(vc, artwork) : NULL;
	Method methods[sizeof(container) / sizeof(*container)];
	IMP replacements[sizeof(container) / sizeof(*container)];
	unsigned replaced = 0;

	if (checked || vc == Nil || base == Nil) {
		return;
	}
	checked = true;
	if (view == NULL || image == NULL || strcmp(method_getTypeEncoding(view), "v16@0:8") != 0 ||
	    strcmp(method_getTypeEncoding(image), "@16@0:8") != 0) {
		say("mrui_nobackdrop=1: incompatible backdrop controller methods\n");
		return;
	}
	for (size_t i = 0; i < sizeof(container) / sizeof(*container); i++) {
		methods[i] = class_getInstanceMethod(vc, sel_registerName(container[i]));
		replacements[i] = mrui_container_imp(methods[i] != NULL ? method_getTypeEncoding(methods[i]) : NULL);
		if (replacements[i] == NULL) {
			say("mrui_nobackdrop=1: incompatible backdrop method %s\n", container[i]);
			return;
		}
	}
	for (size_t i = 0; i < sizeof(callbacks) / sizeof(*callbacks); i++) {
		SEL selector = sel_registerName(callbacks[i]);
		Method own = class_getInstanceMethod(vc, selector);
		Method fallback = class_getInstanceMethod(base, selector);

		if (own != NULL && fallback != NULL && own != fallback &&
		    method_getImplementation(own) != method_getImplementation(fallback)) {
			class_replaceMethod(vc, selector, method_getImplementation(fallback), method_getTypeEncoding(own));
			replaced++;
		}
	}
	for (size_t i = 0; i < sizeof(container) / sizeof(*container); i++) {
		class_replaceMethod(vc, method_getName(methods[i]), replacements[i], method_getTypeEncoding(methods[i]));
	}
	class_replaceMethod(vc, artwork, (IMP)mrui_backdrop_artwork_view, method_getTypeEncoding(image));
	class_replaceMethod(vc, load, (IMP)mrui_backdrop_load_view, method_getTypeEncoding(view));
	say("mrui_nobackdrop=1: installed backdrop fallback with %u view callbacks\n", replaced);
}



static uintptr_t image_cache_start, image_cache_end;
static bool app_images;

static void
image_said(const struct mach_header *header, intptr_t image_slide)
{
	Dl_info info;

	(void)image_slide;
	if ((uintptr_t)header >= image_cache_start && (uintptr_t)header < image_cache_end) {
		return;
	}
	if (dladdr(header, &info) != 0 && info.dli_fname != NULL) {
		say("image %#lx %s\n", (unsigned long)(uintptr_t)header, info.dli_fname);
	}
}

static void
ui_image_added(const struct mach_header *header, intptr_t image_slide)
{
	if (mrui_wanted) {
		mrui_hooks();
	}
	fr_hooks();
	lc_hooks();
	if (app_images) {
		image_said(header, image_slide);
	}
}

__attribute__((constructor))
static void
hakios_ui_init(void)
{
	size_t size = sizeof(args) - 1;
	const char *value;

	bool read_args = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0;

	if (!read_args) {
		args[0] = '\0';
	}
	if (read_args && getprogname() != NULL && strcmp(getprogname(), "MediaRemoteUI") == 0) {
		const char *save = boot_arg("var_store");

		mrui_wanted = !arg_equals(boot_arg("mrui_nobackdrop"), "0") &&
		    !arg_equals(boot_arg("mrui_metal"), "1") && (save == NULL || arg_equals(save, "0")) &&
		    boot_arg("var_hfs") == NULL && boot_arg("root_apfs") == NULL;
		if (mrui_wanted) {
			say("mrui_nobackdrop=1: waiting for the backdrop controller\n");
		}
	}
	model_decide();
	fr_log = arg_equals(boot_arg("fr_log"), "1");
	fr_all = arg_equals(boot_arg("fr_min_all"), "1");
	value = boot_arg("fr_min");
	if (value != NULL && value[0] >= '0' && value[0] <= '9') {
		char *end;
		unsigned long rate = strtoul(value, &end, 10);

		if (*end == '\0' || *end == ' ' || *end == '\t') {
			fr_min = rate > 240 ? 240 : (unsigned)rate;
		}
	}
	value = boot_arg("layercheck");
	if (value != NULL && getprogname() != NULL) {
		size_t length = strcspn(value, " \t");

		lc_wanted = length != 0 && strncmp(getprogname(), value, length) == 0;
	}
	app_images = arg_equals(boot_arg("app_images"), "1");
	if (app_images) {
		size_t length = 0;

		image_cache_start = (uintptr_t)_dyld_get_shared_cache_range(&length);
		image_cache_end = image_cache_start + length;
	}
	if (app_images || fr_log || fr_min != 0 || lc_wanted || mrui_wanted) {
		_dyld_register_func_for_add_image(ui_image_added);
	}
}
