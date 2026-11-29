/*
 * CoreAnimation diagnostics adapted from xiongnemo/hakios-alioth.
 * ca_probe=N requests N read-only snapshots in the window server.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void (*say)(const char *format, ...);
static unsigned looks;

/* Query selectors through their declared return ABI. */
static bool
show_number(id object, const char *name)
{
	SEL selector = sel_registerName(name);
	Method method = object != nil ? class_getInstanceMethod(object_getClass(object), selector) : NULL;
	char type[16];
	double number;

	if (method == NULL || method_getNumberOfArguments(method) != 2) {
		return false;
	}
	method_getReturnType(method, type, sizeof(type));
	switch (type[0]) {
	case 'd': number = ((double (*)(id, SEL))objc_msgSend)(object, selector); break;
	case 'f': number = ((float (*)(id, SEL))objc_msgSend)(object, selector); break;
	case 'q': number = ((long long (*)(id, SEL))objc_msgSend)(object, selector); break;
	case 'Q': number = ((unsigned long long (*)(id, SEL))objc_msgSend)(object, selector); break;
	case 'i': number = ((int (*)(id, SEL))objc_msgSend)(object, selector); break;
	case 'I': number = ((unsigned int (*)(id, SEL))objc_msgSend)(object, selector); break;
	default: return false;
	}
	say("ca-probe: %s = %.9g\n", name, number);
	return true;
}

static id
object_result(id object, const char *name)
{
	SEL selector = sel_registerName(name);
	Method method = object != nil ? class_getInstanceMethod(object_getClass(object), selector) : NULL;
	char type[16];

	if (method == NULL || method_getNumberOfArguments(method) != 2) {
		return nil;
	}
	method_getReturnType(method, type, sizeof(type));
	return type[0] == '@' ? ((id (*)(id, SEL))objc_msgSend)(object, selector) : nil;
}

static void
show_display(unsigned index, id display)
{
	id mode = object_result(display, "currentMode");

	say("ca-probe: display %u\n", index);
	show_number(display, "refreshRate");
	show_number(display, "minimumFrameDuration");
	show_number(display, "maximumFramesPerSecond");
	if (mode != nil) {
		say("ca-probe: current mode\n");
		show_number(mode, "refreshRate");
		show_number(mode, "width");
		show_number(mode, "height");
	}
}

static void *
probe(void *unused)
{
	(void)unused;
	Class window_server = objc_getClass("CAWindowServer");
	id (*pool_push)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "objc_autoreleasePoolPush");
	void (*pool_pop)(id) = (void (*)(id))dlsym(RTLD_DEFAULT, "objc_autoreleasePoolPop");
	bool (*no_minimum)(void) = (bool (*)(void))dlsym(RTLD_DEFAULT, "CADeviceDisableMinimumFrameDuration");

	sleep(10);
	for (unsigned i = 0; i < looks; i++) {
		id pool = pool_push != NULL && pool_pop != NULL ? pool_push() : nil;
		id server = object_result((id)window_server, "serverIfRunning");
		CFArrayRef list = (CFArrayRef)object_result(server, "displays");

		say("ca-probe: look %u\n", i + 1);
		if (no_minimum != NULL) {
			say("ca-probe: CADeviceDisableMinimumFrameDuration = %d\n", no_minimum());
		}
		if (list != NULL && CFGetTypeID(list) == CFArrayGetTypeID()) {
			CFIndex count = CFArrayGetCount(list);

			for (CFIndex display = 0; display < count; display++) {
				show_display((unsigned)display, (id)CFArrayGetValueAtIndex(list, display));
			}
		} else {
			say("ca-probe: display list unavailable\n");
		}
		if (pool != nil) {
			pool_pop(pool);
		}
		if (i + 1 < looks) {
			sleep(5);
		}
	}
	return NULL;
}

void
ca_probe_start(const char *arguments, void (*printer)(const char *format, ...))
{
	const size_t key_length = sizeof("ca_probe=") - 1;
	const char *at = strstr(arguments, "ca_probe=");
	const char *program = getprogname();
	pthread_t thread;

	if (program == NULL || strcmp(program, "backboardd") != 0) {
		return;
	}
	while (at != NULL) {
		if (at == arguments || at[-1] == ' ' || at[-1] == '\t') {
			char *end;
			unsigned long count = strtoul(at + key_length, &end, 10);

			if (at[key_length] < '0' || at[key_length] > '9' ||
			    (*end != '\0' && *end != ' ' && *end != '\t') || count == 0 || count > UINT32_MAX) {
				return;
			}
			looks = (unsigned)count;
			say = printer;
			if (pthread_create(&thread, NULL, probe, NULL) == 0) {
				pthread_detach(thread);
			}
			return;
		}
		at = strstr(at + key_length, "ca_probe=");
	}
}
