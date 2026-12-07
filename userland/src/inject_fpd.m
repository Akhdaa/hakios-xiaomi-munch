/*
 * Ported from xiongnemo/hakios-alioth 309861a overlays/userland/src/inject_fpd.m.
 * Make the local HFS+ or RAMFS home volume eligible for the File Provider library.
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
#include <sys/mount.h>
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
	int f = open("/private/var/tmp/hakios-fpd.log", O_WRONLY | O_CREAT | O_APPEND, 0644);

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

static BOOL (*apple_eligible)(id, SEL, const struct statfs *);

static BOOL
eligible(id volume, SEL selector, const struct statfs *fs)
{
	static unsigned said;
	BOOL apple = apple_eligible(volume, selector, fs);

	if (apple || fs == NULL) {
		return apple;
	}
	if ((strcmp(fs->f_fstypename, "hfs") == 0 || strcmp(fs->f_fstypename, "ramfs") == 0) &&
	    strcmp(fs->f_mntonname, "/private/var") == 0 &&
	    ((fs->f_flags & MNT_LOCAL) != 0 || strcmp(fs->f_fstypename, "ramfs") == 0) && (fs->f_flags & MNT_RDONLY) == 0) {
		if (said++ < 3) {
			say("fpd_hfs: %s (%s) eligible for the file provider library\n", fs->f_mntonname, fs->f_fstypename);
		}
		return YES;
	}
	return NO;
}

/* true once done (or found not as expected: left alone for good) */
static bool
install(void)
{
	static bool done;

	if (done) {
		return true;
	}
	Class volume = objc_getClass("FPDVolume");

	if (volume == Nil) {
		return false;                   /* (FileProviderDaemon not loaded yet: image_added tries again) */
	}
	done = true;
	/* (an instance method: -[FPDVolume initWithVolumeInfo:knownRole:volumeManager:] asks itself) */
	Method m = class_getInstanceMethod(volume, sel_registerName("isEligibleForFPFS:"));
	static const char expect[] = "B24@0:8r^{statfs=IiQQQQQ{fsid=[2i]}IIII[16c][1024c][1024c]I[7I]}16";

	if (m == NULL) {
		say("fpd_hfs: -[FPDVolume isEligibleForFPFS:] not there: left alone\n");
		return true;
	}
	if (strcmp(method_getTypeEncoding(m), expect) != 0) {
		say("fpd_hfs: -[FPDVolume isEligibleForFPFS:] is %s, not %s: left alone\n", method_getTypeEncoding(m), expect);
		return true;
	}
	apple_eligible = (BOOL (*)(id, SEL, const struct statfs *))method_setImplementation(m, (IMP)eligible);
	say("fpd_hfs: the HFS+ or RAM data volume can hold the file provider library (fpd_hfs=0: as before)\n");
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
fpd_init(void)
{
	if (strcmp(getprogname(), "fileproviderd") != 0 || !boot_arg_on("fpd_hfs", true)) {
		return;
	}
	if (!install()) {
		_dyld_register_func_for_add_image(image_added);
	}
}
