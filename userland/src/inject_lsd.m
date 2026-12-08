/*
 * Ported from xiongnemo/hakios-alioth b651072 (devices/redmi-k40/overlays/userland/src/inject_lsd.m), MIT.
 * munch: mobileactivationd never answers here either (mad_fast logs it in every run).
 */
/*
 * libhakios.lsd.dylib: inside lsd (etc/inject.conf), LaunchServices' daemon -- the clipboard and every
 * "identifier for vendor" that hung for good (2026-12-03, run 010908, the owner: "all the clipboards are broken").
 *
 * Found with the debugger, one process after the other (logs/dbg-hang-0126*.txt): an app whose text field takes the
 * keyboard waits in -[UIKeyboardImpl uncachedDelegateSupportsImagePaste] for pasted (a synchronous XPC); pasted waits,
 * in a dispatch_once, in -[LSApplicationWorkspace deviceIdentifierForVendor] for lsd; and lsd's serial queue
 * com.apple.launchservices.deviceidentifiers waits in -[_LSDeviceIdentifierCache getIdentifierOfType:...] ->
 * +[LSHRNSupport deviceConfiguredForHRN] -> MobileActivation's copyActivationRecord for mobileactivationd -- which on
 * this port crashes every ten seconds (an old one: its corpse in every run's log) and never answers. So nothing asking
 * lsd for an identifier ever got one: the clipboard of every app, the keyboard in IPA Installer's URL field, apps and
 * games that read UIDevice's identifierForVendor at launch (Terraria, Amperfy).
 *
 * HRN asks the activation record whether the device is set up for a particular mode before an identifier is made.
 * Here the answer is the one of an ordinary device: NO, at once -- the activation record is not read, nothing is said
 * about activation itself (the port fakes no activation: alioth-no-activation-bypass). lsd_hrn=0 leaves the method
 * as it is (the old hang).
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <os/log.h>

#include <fcntl.h>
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
	/* (and a file: a daemon's console lines reach no log here) */
	int f = open("/private/var/tmp/hakios-lsd.log", O_WRONLY | O_CREAT | O_APPEND, 0644);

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

static BOOL
device_configured_for_hrn(id class_, SEL selector)
{
	static unsigned said;

	(void)class_;
	(void)selector;
	if (said++ < 2) {
		say("lsd_hrn: +[LSHRNSupport deviceConfiguredForHRN]: NO, without asking mobileactivationd (it never answers here)\n");
	}
	return NO;
}

__attribute__((constructor))
static void
lsd_init(void)
{
	if (strcmp(getprogname(), "lsd") != 0 || !boot_arg_on("lsd_hrn", true)) {
		return;
	}
	Class hrn = objc_getClass("LSHRNSupport");
	Method method = hrn != Nil ? class_getClassMethod(hrn, sel_registerName("deviceConfiguredForHRN")) : NULL;

	if (method == NULL || strcmp(method_getTypeEncoding(method), "B16@0:8") != 0) {
		say("lsd_hrn: +[LSHRNSupport deviceConfiguredForHRN] not found as expected (%s): nothing changed\n",
		    method != NULL ? method_getTypeEncoding(method) : "absent");
		return;
	}
	method_setImplementation(method, (IMP)device_configured_for_hrn);
	say("lsd_hrn: identifiers for vendor no longer wait for mobileactivationd (lsd_hrn=0: as before)\n");
}
