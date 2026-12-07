/*
 * Metal registration and allow-list adapted from xiongnemo/hakios-alioth
 * 6ea1b8090f88, devices/redmi-k40/overlays/userland/src/inject_ui.c.
 * MediaRemoteUI opt-in from xiongnemo/hakios-alioth 62a484f, MIT.
 * mrui_metal=1   Enable the experimental MediaRemoteUI Metal path (default off).
 * The private entry check uses the same tree's metal_test.m and 20F66 addresses.
 *
 * metal=1              Register a Metal device inside eligible installed apps (Munch default).
 * metal_driver=alioth  Select Alioth app Metal by default or the Hakios accelerator plug-in explicitly.
 * metal_apps=*         Allow all installed apps by default. A comma-separated list selects bundle IDs.
 * metal_flutter=1     Allow apps with an embedded Flutter framework outside the allow-list.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define METAL_FRAMEWORK "/System/Library/Frameworks/Metal.framework/Metal"
#define METAL_DRIVER "/redwood/lib/libhakios.metal.dylib"
#define METAL_APPS_FILE "/redwood/etc/metal-apps"

extern const void *_dyld_get_shared_cache_range(size_t *length);

static char args[1024];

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

static bool
alioth_enabled(void)
{
	const char *driver = boot_arg("metal_driver");
	const char *level = boot_arg("metal");
	char *end;

	if (level == NULL || *level == ' ' || *level == '\t' ||
	    (driver != NULL && !arg_equals(driver, "alioth"))) {
		return false;
	}
	errno = 0;
	long value = strtol(level, &end, 0);

	return errno == 0 && value != 0 && end != level && (*end == '\0' || *end == ' ' || *end == '\t');
}

static bool
metal_listed(const char *want, const char *list, char separator)
{
	size_t n = strlen(want);

	for (const char *p = list; *p != '\0';) {
		const char *end = strchr(p, separator);
		size_t len = end != NULL ? (size_t)(end - p) : strlen(p);

		while (len != 0 && (*p == ' ' || *p == '\t')) {
			p++;
			len--;
		}
		while (len != 0 && strchr(" \t\r\n", p[len - 1]) != NULL) {
			len--;
		}
		if (len == n && strncmp(p, want, n) == 0) {
			return true;
		}
		if (end == NULL) {
			break;
		}
		p = end + 1;
	}
	return false;
}

static bool
installed_app(char path[PATH_MAX])
{
	static const char containers[] = "/private/var/containers/Bundle/Application/";
	static const char legacy[] = "/private/var/mobile/Containers/Bundle/Application/";
	char executable[PATH_MAX];
	uint32_t size = sizeof(executable);
	const char *slash;

	if (_NSGetExecutablePath(executable, &size) != 0 || realpath(executable, path) == NULL) {
		return false;
	}
	/*
	 * System Check is the one app the image puts under /Applications (alioth installs it as an IPA, into a container):
	 * its Metal tab only means something with the device apps get. metal.device failed and metal.compute was skipped.
	 */
	if (strncmp(path, "/Applications/SystemCheck.app/", sizeof("/Applications/SystemCheck.app/") - 1) == 0) {
		return true;
	}
	if (strncmp(path, containers, sizeof(containers) - 1) != 0 &&
	    strncmp(path, legacy, sizeof(legacy) - 1) != 0) {
		return false;
	}
	slash = strrchr(path, '/');
	return slash != NULL && slash - path >= 4 && strncmp(slash - 4, ".app", 4) == 0 &&
	    strstr(path, ".appex/") == NULL;
}

static bool
metal_allowed(const char *path, const char *bundle_id)
{
	char apps[sizeof(args)] = "*";
	char file[4096] = "";
	char refused[257];
	const char *value = boot_arg("metal_apps");
	int fd = open(METAL_APPS_FILE, O_RDONLY | O_CLOEXEC);

	if (value != NULL) {
		size_t length = strcspn(value, " \t");

		memcpy(apps, value, length);
		apps[length] = '\0';
	}
	if (fd >= 0) {
		ssize_t got = read(fd, file, sizeof(file) - 1);

		if (got > 0) {
			file[got] = '\0';
		}
		close(fd);
	}
	snprintf(refused, sizeof(refused), "-%s", bundle_id);
	if (metal_listed(refused, apps, ',') || metal_listed(refused, file, '\n')) {
		return false;
	}
	if (metal_listed("*", apps, ',') || metal_listed("*", file, '\n') ||
	    metal_listed(bundle_id, apps, ',') || metal_listed(bundle_id, file, '\n')) {
		return true;
	}
	if (arg_equals(boot_arg("metal_flutter"), "1")) {
		char framework[PATH_MAX];
		const char *slash = strrchr(path, '/');
		int n = snprintf(framework, sizeof(framework), "%.*s/Frameworks/Flutter.framework/Flutter",
		    (int)(slash - path), path);

		return n > 0 && (size_t)n < sizeof(framework) && access(framework, F_OK) == 0;
	}
	return false;
}

static bool
application_id(char *bundle_id, CFIndex length)
{
	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_NOW);
	CFBundleRef (*main_bundle)(void) = cf ? dlsym(cf, "CFBundleGetMainBundle") : NULL;
	CFStringRef (*identifier)(CFBundleRef) = cf ? dlsym(cf, "CFBundleGetIdentifier") : NULL;
	Boolean (*get_string)(CFStringRef, char *, CFIndex, CFStringEncoding) = cf ? dlsym(cf, "CFStringGetCString") : NULL;
	CFBundleRef bundle = main_bundle ? main_bundle() : NULL;
	CFStringRef value = bundle && identifier ? identifier(bundle) : NULL;

	return value != NULL && get_string != NULL && get_string(value, bundle_id, length, kCFStringEncodingUTF8);
}

typedef id (*default_device_fn)(void);
typedef void (*add_device_fn)(id);

/* Some Metal images export the entry. On Munch's 20F66 cache, check the image and bytes before using its address. */
static add_device_fn
metal_add_device(void *metal, default_device_fn system_default)
{
	static const uintptr_t default_offset = 0x1a34b3c;
	static const uintptr_t add_offset = 0x1a1875c;
	static const unsigned char instructions[] = {
		0xff, 0x03, 0x02, 0xd1, 0xf4, 0x4f, 0x06, 0xa9, 0xfd, 0x7b, 0x07, 0xa9, 0xfd, 0xc3, 0x01, 0x91,
		0xe8, 0xc3, 0x00, 0x91, 0xff, 0x23, 0x03, 0xa9, 0x88, 0x09, 0x00, 0x90, 0x00, 0xd9, 0x41, 0xfd,
	};
	add_device_fn exported = (add_device_fn)dlsym(metal, "MTLAddDevice");
	size_t length = 0;
	uintptr_t cache;
	const void *entry;
	Dl_info public_info, private_info;

	if (exported != NULL) {
		return exported;
	}
	cache = (uintptr_t)_dyld_get_shared_cache_range(&length);
	if (cache == 0 || length < add_offset + sizeof(instructions) ||
	    (uintptr_t)system_default - cache != default_offset) {
		return NULL;
	}
	entry = (const void *)(cache + add_offset);
	if (!dladdr((const void *)system_default, &public_info) || !dladdr(entry, &private_info) ||
	    public_info.dli_fbase != private_info.dli_fbase ||
	    strcmp(public_info.dli_fname, METAL_FRAMEWORK) != 0 ||
	    memcmp(entry, instructions, sizeof(instructions)) != 0) {
		return NULL;
	}
	return (add_device_fn)entry;
}

static void
say(const char *bundle_id, const char *message, const char *detail)
{
	char line[512];
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);

	snprintf(line, sizeof(line), "metal: alioth: %s: %s%s\n", bundle_id, message, detail);
	(void)write(fd >= 0 ? fd : STDERR_FILENO, line, strlen(line));
	if (fd >= 0) {
		close(fd);
	}
}

__attribute__((constructor))
static void
register_alioth_metal(void)
{
	char path[PATH_MAX], bundle_id[256];
	size_t size = sizeof(args) - 1;
	void *metal, *driver, *iokit;
	CFMutableDictionaryRef (*matching)(const char *);
	io_service_t (*matching_service)(mach_port_t, CFDictionaryRef);
	kern_return_t (*release_service)(io_object_t);
	default_device_fn system_default;
	add_device_fn add;
	Class device_class;
	io_service_t service;
	id device, found;
	Protocol *public_protocol, *spi_protocol;
	BOOL (*conforms)(id, SEL, Protocol *) = (BOOL (*)(id, SEL, Protocol *))objc_msgSend;
	void (*release)(id, SEL) = (void (*)(id, SEL))objc_msgSend;
	SEL release_selector;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || !alioth_enabled()) {
		return;
	}
	bool mrui = getprogname() != NULL && strcmp(getprogname(), "MediaRemoteUI") == 0;

	if (mrui ? !arg_equals(boot_arg("mrui_metal"), "1") : !installed_app(path)) {
		return;
	}
	release_selector = sel_registerName("release");
	if (!application_id(bundle_id, sizeof(bundle_id))) {
		say(getprogname(), "no bundle identifier", "");
		return;
	}
	if (mrui) {
		say(bundle_id, "mrui_metal=1, enabling MediaRemoteUI Metal experiment", "");
	} else if (!metal_allowed(path, bundle_id)) {
		say(bundle_id, "excluded by the app allow-list", "");
		return;
	}
	metal = dlopen(METAL_FRAMEWORK, RTLD_NOW);
	system_default = metal != NULL ? (default_device_fn)dlsym(metal, "MTLCreateSystemDefaultDevice") : NULL;
	add = system_default != NULL ? metal_add_device(metal, system_default) : NULL;
	if (add == NULL) {
		say(bundle_id, "no compatible MTLAddDevice entry", "");
		return;
	}
	/* Metal creates its device array during discovery. MTLAddDevice requires it. */
	found = system_default();
	if (found != nil) {
		say(bundle_id, "leaving the existing Metal device ", object_getClassName(found));
		release(found, release_selector);
		return;
	}
	driver = dlopen(METAL_DRIVER, RTLD_NOW);
	if (driver == NULL) {
		say(bundle_id, "could not load " METAL_DRIVER ": ", dlerror());
		return;
	}
	device_class = objc_getClass("AliothMetalDevice");
	if (device_class == Nil) {
		say(bundle_id, "AliothMetalDevice class is missing", "");
		return;
	}
	iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
	matching = iokit ? dlsym(iokit, "IOServiceMatching") : NULL;
	matching_service = iokit ? dlsym(iokit, "IOServiceGetMatchingService") : NULL;
	release_service = iokit ? dlsym(iokit, "IOObjectRelease") : NULL;
	if (matching == NULL || matching_service == NULL || release_service == NULL) {
		say(bundle_id, "IOKit's matching calls are missing", "");
		return;
	}
	service = matching_service(0, matching("IOAcceleratorES"));
	if (service == IO_OBJECT_NULL) {
		say(bundle_id, "IOAcceleratorES service is missing", "");
		return;
	}
	device = ((id (*)(id, SEL))objc_msgSend)((id)device_class, sel_registerName("alloc"));
	device = ((id (*)(id, SEL, io_service_t))objc_msgSend)(device, sel_registerName("initWithAcceleratorPort:"), service);
	(void)release_service(service);
	if (device == nil) {
		say(bundle_id, "device initialization failed", "");
		return;
	}
	public_protocol = objc_getProtocol("MTLDevice");
	spi_protocol = objc_getProtocol("MTLDeviceSPI");
	if (public_protocol == NULL || spi_protocol == NULL ||
	    !conforms(device, sel_registerName("conformsToProtocol:"), public_protocol) ||
	    !conforms(device, sel_registerName("conformsToProtocol:"), spi_protocol)) {
		say(bundle_id, "device is missing its Metal protocols", "");
		release(device, release_selector);
		return;
	}
	add(device);
	found = system_default();
	if (found == device) {
		say(bundle_id, "registered default device ", object_getClassName(found));
	} else {
		say(bundle_id, "registration returned a different default device: ",
		    found != nil ? object_getClassName(found) : "nil");
	}
	release(found, release_selector);
	release(device, release_selector);
}
