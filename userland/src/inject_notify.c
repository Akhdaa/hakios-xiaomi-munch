/*
 * Notification authorization hooks from xiongnemo/hakios-alioth's inject_ui.c.
 * Third-party apps get the result of "Don't Allow" because the RAM data volume
 * loses the user's choice between boots.
 *
 * notify_ask=1  Restore native notification authorization prompts (default 0).
 */
#include <dispatch/dispatch.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

static bool
boot_arg(const char *name)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	size_t length = strlen(name);
	bool enabled = false;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return false;
	}
	for (const char *p = args; *(p += strspn(p, " \t")) != '\0';) {
		size_t word = strcspn(p, " \t");

		if (word > length && p[length] == '=' && strncmp(p, name, length) == 0) {
			enabled = word == length + 2 && p[length + 1] == '1';
		}
		p += word;
	}
	return enabled;
}

static bool
third_party(void)
{
	char path[1024];
	uint32_t size = sizeof(path);

	return _NSGetExecutablePath(path, &size) == 0 && strstr(path, ".app/") != NULL &&
	    strncmp(path, "/Applications/", sizeof("/Applications/") - 1) != 0 &&
	    strncmp(path, "/System/", sizeof("/System/") - 1) != 0 &&
	    strncmp(path, "/usr/", sizeof("/usr/") - 1) != 0;
}

static void
notify_request(id self, SEL selector, unsigned long options, void (^completion)(BOOL, id))
{
	(void)self;
	(void)selector;
	(void)options;

	if (completion != NULL) {
		dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
			completion(NO, nil);
		});
	}
}

static void
notify_register(id self, SEL selector, id settings)
{
	id delegate = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("delegate"));
	SEL callback = sel_registerName("application:didRegisterUserNotificationSettings:");
	Class kind = objc_getClass("UIUserNotificationSettings");

	(void)selector;
	(void)settings;
	if (delegate == nil || kind == Nil ||
	    !((BOOL (*)(id, SEL, SEL))objc_msgSend)(delegate, sel_registerName("respondsToSelector:"), callback)) {
		return;
	}
	id none = ((id (*)(Class, SEL, unsigned long, id))objc_msgSend)(kind,
	    sel_registerName("settingsForTypes:categories:"), 0, nil);

	dispatch_async(dispatch_get_main_queue(), ^{
		((void (*)(id, SEL, id, id))objc_msgSend)(delegate, callback, self, none);
	});
}

static void
notify_hooks(const struct mach_header *header, intptr_t slide)
{
	static bool center_done, app_done;
	Method method;

	(void)header;
	(void)slide;
	if (!center_done && (method = class_getInstanceMethod(objc_getClass("UNUserNotificationCenter"),
	    sel_registerName("requestAuthorizationWithOptions:completionHandler:"))) != NULL) {
		center_done = true;
		method_setImplementation(method, (IMP)notify_request);
	}
	if (!app_done && (method = class_getInstanceMethod(objc_getClass("UIApplication"),
	    sel_registerName("registerUserNotificationSettings:"))) != NULL) {
		app_done = true;
		method_setImplementation(method, (IMP)notify_register);
	}
}

__attribute__((constructor))
static void
notify_init(void)
{
	if (third_party() && !boot_arg("notify_ask")) {
		_dyld_register_func_for_add_image(notify_hooks);
	}
}
