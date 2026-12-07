/* Reconcile SpringBoard's cached authentication after a real MKB lock event.
 * JopangJovan/hackios-xnu-kernel-umi 0afc2bf
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>

static bool
responds(id object, SEL selector)
{
	return object && class_respondsToSelector(object_getClass(object), selector);
}

static id
property(id object, const char *name)
{
	SEL selector = sel_registerName(name);
	return responds(object, selector) ? ((id (*)(id, SEL))objc_msgSend)(object, selector) : nil;
}

static int
boolean(id object, const char *name)
{
	SEL selector = sel_registerName(name);
	return responds(object, selector) ? !!((BOOL (*)(id, SEL))objc_msgSend)(object, selector) : -1;
}

static void
reconcile_lock(void)
{
	id app = property((id)objc_getClass("UIApplication"), "sharedApplication");
	id auth = property(app, "authenticationController");
	id bag = property((id)objc_getClass("SBFMobileKeyBag"), "sharedInstance");
	id state = property(bag, "extendedState");
	if (boolean(auth, "hasPasscodeSet") != 1 || boolean(state, "isEffectivelyLocked") != 1 ||
	    boolean(auth, "isAuthenticated") != 1) return;

	SEL invalidate = sel_registerName("_invalidateCachedPasscodeLockState");
	SEL update = sel_registerName("_updateAuthenticationStateAndDateForLockState:");
	if (!responds(auth, invalidate) || !responds(auth, update)) {
		dprintf(2, "passcode: SpringBoard relock API unavailable\n");
		return;
	}
	((void (*)(id, SEL))objc_msgSend)(auth, invalidate);
	((void (*)(id, SEL, id))objc_msgSend)(auth, update, state);
	dprintf(2, "passcode: SpringBoard reconciled lock (authenticated=%d secure_display=%d)\n",
	    boolean(auth, "isAuthenticated"), boolean(auth, "inSecureDisplayMode"));
}

__attribute__((constructor)) static void
start_relock(void)
{
	/* Loaded by libhakios.sb only on an enabled boot. */
	void *mkb = dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag", RTLD_LAZY);
	void *(*register_events)(dispatch_queue_t, void (^)(int, CFTypeRef)) =
	    mkb ? dlsym(mkb, "MKBEventsRegister") : NULL;
	static void *registration;
	if (register_events) {
		registration = register_events(dispatch_get_main_queue(), ^(int event, CFTypeRef payload) {
			(void)payload;
			/* The original event gives a state change, not lock vs unlock. */
			if (event == 1) dispatch_async(dispatch_get_main_queue(), ^{ reconcile_lock(); });
		});
	}
	dprintf(2, "passcode: SpringBoard relock event registration=%d\n", registration != NULL);
}
