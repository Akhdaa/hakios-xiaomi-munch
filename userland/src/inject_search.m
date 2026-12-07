/* Ported from xiongnemo/hakios-alioth 367a1f6 (devices/redmi-k40/overlays/userland/src/inject_search.m), MIT. */
/* Missing-model behavior documented by xiongnemo/hakios-alioth 76e9302. */
/*
 * libhakios.search.dylib: inside searchd (etc/inject.conf), Spotlight's search daemon.
 *
 * SPDX-License-Identifier: MIT
 *
 * searchd aborted (SIGABRT) on the first Spotlight query of every boot, and again on the
 * next one after launchd restarted it. Its ranking models are Trial assets a phone downloads once it is set up; this
 * one never is, so -[PRSModelManager updateModelsAccordingToHierarchy:...] falls back to -loadCannedModels, which tries
 * the "canned" models (type 0, 1, 2) one after the other and goes on to the next whenever one comes back with an
 * error. Each comes to -[SSCoreMLInterface initSpecificModel:error:], which asks SpotlightServices.framework's bundle
 * for -pathForResource:NAME ofType:@"mlmodelc" and hands the answer to +[NSURL fileURLWithPath:] unchecked -- and
 * iOS 16.5's image has no spotlight_l2.mlmodelc (nor any canned model), so the answer is nil and NSURL throws
 * "-[NSURL initFileURLWithPath:]: nil string parameter" (srch run 014609: searchd's own log, then the throw's stack
 * symbolicated against the 16.5 shared cache: initSpecificModel:error: <- loadCannedModelWithType:error: <-
 * loadCannedModels <- updateModelsAccordingToHierarchy:updateEnabled:disablePendingUpdates: <- -[PRSModelManager init]).
 *
 * search_model=1   Return a file error when a canned Spotlight model is missing (default on for Munch, off elsewhere).
 * search_model=0   Bypass the hook on either board.
 *
 * With this boot argument, when that resource is not there, the method answers nil with an NSError instead
 * (what it answers for a model file CoreML cannot load), and -loadCannedModels takes the road it already has for
 * that. Where the resource exists, the original initializer still runs.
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

/* (built without ARC: an init method consumes its receiver, so the receiver is released here when nil is answered) */
typedef id (*init_model_imp)(id, SEL, id, NSError **);
static init_model_imp original_init_model;

static void
say(const char *format, ...)
{
	char line[512];
	int k = snprintf(line, sizeof(line), "hakios: %s[%d]: ", getprogname(), getpid());
	va_list arguments;

	if (k < 0 || (size_t)k >= sizeof(line)) {
		return;
	}
	va_start(arguments, format);
	int length = vsnprintf(line + k, sizeof(line) - (size_t)k, format, arguments);
	va_end(arguments);
	if (length < 0) {
		return;
	}
	k += length;
	if (k > (int)sizeof(line) - 1) {
		k = (int)sizeof(line) - 1;
	}
	int console = open("/dev/console", O_WRONLY);

	if (console >= 0) {
		(void)write(console, line, (size_t)k);
		close(console);
	}
	/* (and its own log: a sandboxed daemon's console writes may not reach the kernel's log -- inject_pb.m) */
	os_log(OS_LOG_DEFAULT, "%{public}s", line);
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
		if ((p == args || p[-1] == ' ' || p[-1] == '\t') && p[len] == '=') {
			return p[len + 1] != '0';
		}
	}
	/* The loader supplies hw= before payload arguments, including on kit boots. */
	for (const char *p = strstr(args, "hw="); p != NULL; p = strstr(p + 1, "hw=")) {
		if (p == args || p[-1] == ' ' || p[-1] == '\t') {
			return otherwise || (strncmp(p + 3, "munch", 5) == 0 && (p[8] == 0 || p[8] == ' ' || p[8] == '\t'));
		}
	}
	return otherwise;
}

static id
init_model(id interface, SEL selector, id name, NSError **error)
{
	static unsigned said;
	NSString *path = nil;

	if ([name isKindOfClass:[NSString class]]) {
		path = [[NSBundle bundleForClass:[interface class]] pathForResource:name ofType:@"mlmodelc"];
	}
	if (path != nil) {
		return original_init_model(interface, selector, name, error);
	}
	if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 3) {
		say("search_model=1: missing canned SpotlightServices model, returning a file error\n");
	}
	if (error != NULL) {
		*error = [NSError errorWithDomain:NSCocoaErrorDomain code:NSFileReadNoSuchFileError
		    userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"no canned model %@.mlmodelc", name]}];
	}
	[interface release];
	return nil;
}

/* true once the method is replaced, or found not to be what was expected (then left alone for good) */
static bool
install(void)
{
	static bool done;

	if (done) {
		return true;
	}
	Class interface = objc_getClass("SSCoreMLInterface");

	if (interface == Nil) {
		return false;                           /* (SpotlightServices not loaded yet: image_added tries again) */
	}
	done = true;
	Method method = class_getInstanceMethod(interface, sel_registerName("initSpecificModel:error:"));

	if (method == NULL || strcmp(method_getTypeEncoding(method), "@32@0:8@16^@24") != 0) {
		say("search_model=1: -[SSCoreMLInterface initSpecificModel:error:] is not as expected: nothing changed\n");
		return true;
	}
	original_init_model = (init_model_imp)method_getImplementation(method);
	method_setImplementation(method, (IMP)init_model);
	say("search_model=1: a missing canned Spotlight model is an error, not an abort\n");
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
search_init(void)
{
	if (strcmp(getprogname(), "searchd") != 0 || !boot_arg_on("search_model", false)) {
		return;
	}
	if (!install()) {
		/* (called at once for every image already there, then for each one loaded later) */
		_dyld_register_func_for_add_image(image_added);
	}
}
