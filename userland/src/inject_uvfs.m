/* Ported from xiongnemo/hakios-alioth 803ca79 overlays/userland/src/inject_uvfs.m. */
/*
 * libhakios.uvfs.dylib: inside UVFSService (etc/inject.conf) -- a USB disk as its own Location in the Files app
 * (2026-12-04, LIVEFS=1 test images; boot-arg usb_live=1, off: as Apple has it).
 *
 * UVFSService is userfsd's per-disk host: it opens the disk's raw device (through userfs_helper), loads the user-space
 * file system (UserFS.framework/PlugIns: msdos, exfat, ntfs, hfs, apfs) and serves the volume's metadata over LiveFS.
 * Run [masked] got that far with our USB disk (/dev/rdisk9s2, msdos plugin selected and reading) and then
 * -[userFSVolume grantLIFSKextAccessToFD] failed -- "openFileDescriptorForKernel() failed, status: -536870911"
 * (kIOReturnError): it hands the device's descriptor to lifs.kext, the closed kernel half of LiveFS that this kernel
 * has not got, for lifs's own in-kernel I/O on its mount. Without lifs there is no lifs mount to do that I/O (the file
 * data is our kernel's read-only mount of the same partition, linked in by our stand-in livefileproviderd), so the
 * grant -- and its revoke -- are answered "done" (nil, no error) here, said once each; the volume is then made from the
 * plugin as on an iPhone.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <os/log.h>

#include <fcntl.h>
#include <mach-o/dyld.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	char line[512];
	int k = snprintf(line, sizeof(line), "hakios: %s[%d]: ", getprogname(), getpid());
	va_list arguments;

	va_start(arguments, format);
	k += vsnprintf(line + k, sizeof(line) - (size_t)k, format, arguments);
	va_end(arguments);
	if (k > (int)sizeof(line) - 1) {
		k = (int)sizeof(line) - 1;
	}
	int console = open("/dev/console", O_WRONLY);

	if (console >= 0) {
		(void)write(console, line, (size_t)k);
		close(console);
	}
	os_log(OS_LOG_DEFAULT, "%{public}s", line);
	int f = open("/private/var/tmp/hakios-uvfs.log", O_WRONLY | O_CREAT | O_APPEND, 0644);

	if (f >= 0) {
		(void)write(f, line, (size_t)k);
		close(f);
	}
}

static bool
boot_arg_on(const char *name, bool otherwise)
{
	char args[1100] = "";
	size_t n = sizeof(args) - 1, len = strlen(name);

	if (sysctlbyname("kern.bootargs", args, &n, NULL, 0) != 0) {
		return otherwise;
	}
	for (char *p = strstr(args, name); p != NULL; p = strstr(p + 1, name)) {
		if ((p == args || p[-1] == ' ') && p[len] == '=') {
			return p[len + 1] != '0';
		}
	}
	return otherwise;
}

static id
grant(id volume, SEL selector)
{
	static unsigned said;

	(void)volume;
	if (said++ < 3) {
		say("usb_live: %s answered done (no lifs.kext here; the data is our kernel's mount)\n", sel_getName(selector));
	}
	return nil;
}

static bool
install(void)
{
	static bool done;

	if (done) {
		return true;
	}
	Class volume = objc_getClass("userFSVolume");

	if (volume == Nil) {
		return false;
	}
	done = true;
	const char *names[] = { "grantLIFSKextAccessToFD", "revokeLIFSKextAccessToFD" };

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		Method m = class_getInstanceMethod(volume, sel_registerName(names[i]));

		if (m == NULL) {
			say("usb_live: -[userFSVolume %s] not there: left alone\n", names[i]);
			continue;
		}
		if (strcmp(method_getTypeEncoding(m), "@16@0:8") != 0) {
			say("usb_live: -[userFSVolume %s] is %s, not @16@0:8: left alone\n", names[i], method_getTypeEncoding(m));
			continue;
		}
		method_setImplementation(m, (IMP)grant);
	}
	say("usb_live: userFSVolume's lifs.kext grant/revoke answered here (usb_live=0: as Apple has it)\n");
	return true;
}

static void
image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh, (void)slide;
	(void)install();
}

__attribute__((constructor))
static void
uvfs_init(void)
{
	if (strcmp(getprogname(), "UVFSService") != 0 || !boot_arg_on("usb_live", false)) {
		return;
	}
	if (!install()) {
		_dyld_register_func_for_add_image(image_added);
	}
}
