/*
 * Ported from xiongnemo/hakios-alioth 2805bcf (devices/redmi-k40/overlays/userland/src/inject_pb.m), MIT.
 *
 * libhakios.pb.dylib: inside PosterBoard (etc/inject.conf), where its wallpaper store lives.
 *
 * (2026-11-25, WEEK-1121 N6b) From upstream's umi_posterboard.m (HakiOS, JopangJovan/hackios-xnu-kernel-umi c7dcce0,
 * devices/xiaomi-mi-10/overlays/userland/src; MIT, as this file): in a RAM boot PosterBoard has no container, so
 * -[PBFPosterExtensionDataStoreXPCServiceGlue _baseDataStoreURL] answers the SHARED /var/mobile/Library/Application
 * Support, and PosterBoard's store reset then deletes what other services keep there -- ScreenTimeAgent's database
 * among them ("CoreData: XPC: Can't create coordinator ... Failed to create file; code = 2" every 3 s, 081637-play.log;
 * and N6's directory made in var.skel was gone again, 11-22).
 *
 * pb_store=1  Isolate PosterBoard wallpaper data from shared Application Support on ramfs.
 *
 * With the boot argument enabled, when that answer is the shared directory, PosterBoard gets its own subdirectory of it
 * (com.apple.PosterBoard, 0700) instead; any other answer is left alone, and so is everything without the boot-arg.
 * The hook and its diagnostics are limited to ramfs. A store setup error returns no shared store URL.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

#include <fcntl.h>
#include <mach-o/dyld.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

static NSURL *(*original_base_store_url)(id, SEL);

static bool
on_ramfs(const char *path)
{
	struct statfs fs;

	return path != NULL && statfs(path, &fs) == 0 && strcmp(fs.f_fstypename, "ramfs") == 0;
}

static void
say(const char *format, ...)
{
	int console;
	char line[512];
	int k = snprintf(line, sizeof(line), "hakios: %s[%d]: ", getprogname(), getpid());
	va_list arguments;

	va_start(arguments, format);
	int body = vsnprintf(line + k, sizeof(line) - (size_t)k, format, arguments);
	va_end(arguments);
	if (body > 0) {
		k += body;
	}
	if (k > (int)sizeof(line) - 1) {
		k = (int)sizeof(line) - 1;
	}
	console = open("/dev/console", O_WRONLY);
	(void)write(console >= 0 ? console : STDERR_FILENO, line, (size_t)k);
	if (console >= 0) {
		close(console);
	}
	/*
	 * PosterBoard's console output may be absent from the kernel log, so also record the
	 * hook's diagnostics in a private file on ramfs.
	 */
	if (!on_ramfs("/var/tmp")) {
		return;
	}
	int file = open("/var/tmp/libhakios.pb.txt", O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_NONBLOCK, 0600);

	if (file >= 0) {
		struct stat status;

		if (fstat(file, &status) == 0 && S_ISREG(status.st_mode) && status.st_uid == geteuid() && status.st_nlink == 1) {
			(void)write(file, line, (size_t)k);
		}
		close(file);
	}
}

static bool
pb_store_enabled(void)
{
	char args[1100] = "";
	size_t n = sizeof(args) - 1;
	const size_t len = sizeof("pb_store=1") - 1;

	if (sysctlbyname("kern.bootargs", args, &n, NULL, 0) != 0) {
		return false;
	}
	for (char *p = strstr(args, "pb_store=1"); p != NULL; p = strstr(p + 1, "pb_store=1")) {
		if ((p == args || p[-1] == ' ') && (p[len] == ' ' || p[len] == '\0')) {
			return true;
		}
	}
	return false;
}

static NSURL *
base_store_url(id service, SEL selector)
{
	static unsigned said;
	NSURL *base = original_base_store_url(service, selector);
	NSString *path = base.path;

	if (!base.isFileURL || (![path isEqualToString:@"/var/mobile/Library/Application Support"] &&
	    ![path isEqualToString:@"/private/var/mobile/Library/Application Support"])) {
		return base;
	}
	NSURL *store = [base URLByAppendingPathComponent:@"com.apple.PosterBoard" isDirectory:YES];
	NSError *error = nil;
	struct stat status;

	if (!on_ramfs(path.fileSystemRepresentation)) {
		return nil;
	}

	if (![NSFileManager.defaultManager createDirectoryAtURL:store withIntermediateDirectories:NO
	    attributes:@{NSFilePosixPermissions: @0700} error:&error] &&
	    !(error.code == NSFileWriteFileExistsError && [error.domain isEqualToString:NSCocoaErrorDomain])) {
		say("pb_store=1: could not create the private store (error %ld)\n", (long)error.code);
		return nil;
	}
	if (lstat(store.fileSystemRepresentation, &status) != 0 || !S_ISDIR(status.st_mode) ||
	    status.st_uid != geteuid() || (status.st_mode & 0777) != 0700 || !on_ramfs(store.fileSystemRepresentation)) {
		say("pb_store=1: private store is not a mode-0700 directory owned by PosterBoard on ramfs\n");
		return nil;
	}
	if (__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED) == 0) {
		say("pb_store=1: the store base was the shared %s -> its own %s\n", path.UTF8String, store.path.UTF8String);
	}
	return store;
}

/* true once the method is replaced, or found not to be what was expected (then left alone for good) */
static bool
install(void)
{
	static bool done;

	if (done) {
		return true;
	}
	Class glue = objc_getClass("PBFPosterExtensionDataStoreXPCServiceGlue");

	if (glue == Nil) {
		return false;                           /* (its framework not loaded yet: image_added tries again) */
	}
	done = true;
	Method method = class_getInstanceMethod(glue, sel_registerName("_baseDataStoreURL"));

	if (method == NULL || strcmp(method_getTypeEncoding(method), "@16@0:8") != 0) {
		say("pb_store=1: -[PBFPosterExtensionDataStoreXPCServiceGlue _baseDataStoreURL] is not as expected: "
		    "nothing changed\n");
		return true;
	}
	original_base_store_url = (NSURL *(*)(id, SEL))method_getImplementation(method);
	method_setImplementation(method, (IMP)base_store_url);
	say("pb_store=1: the store base is checked (its own directory when it is the shared Application Support)\n");
	return true;
}

static void
image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)mh;
	(void)slide;
	(void)install();
}

__attribute__((constructor))
static void
pb_init(void)
{
	if (strcmp(getprogname(), "PosterBoard") != 0 || !pb_store_enabled() || !on_ramfs("/private/var")) {
		return;
	}
	say("pb_store=1: loaded\n");
	if (!install()) {
		say("pb_store=1: PBFPosterExtensionDataStoreXPCServiceGlue not there yet: waiting for the images to come\n");
		/* (called at once for every image already there, then for each one loaded later) */
		_dyld_register_func_for_add_image(image_added);
	}
}
