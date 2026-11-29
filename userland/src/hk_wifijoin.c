/*
 * Saved-network association follows dekefake/hackios-op8pro c479cc57.
 * This implementation uses the iOS 16.5 MobileWiFi client, leaving credential
 * lookup and association with wifid.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <stdbool.h>
#include <unistd.h>
#include "gnss_bootargs.h"

typedef const struct __WiFiManager *WiFiManagerRef;
typedef const struct __WiFiDeviceClient *WiFiDeviceClientRef;
typedef const struct __WiFiNetwork *WiFiNetworkRef;

extern WiFiManagerRef WiFiManagerClientCreate(CFAllocatorRef, int);
extern CFArrayRef WiFiManagerClientCopyDevices(WiFiManagerRef);
extern CFArrayRef WiFiManagerClientCopyNetworks(WiFiManagerRef);
extern void WiFiManagerClientScheduleWithRunLoop(WiFiManagerRef, CFRunLoopRef, CFStringRef);
extern CFStringRef WiFiDeviceClientGetInterfaceName(WiFiDeviceClientRef);
extern int WiFiDeviceClientGetPower(WiFiDeviceClientRef);
extern WiFiNetworkRef WiFiDeviceClientCopyCurrentNetwork(WiFiDeviceClientRef);
extern Boolean WiFiNetworkIsAutoJoinDisabledUntilFirstUserJoin(WiFiNetworkRef);
extern CFTypeRef WiFiNetworkGetProperty(WiFiNetworkRef, CFStringRef);
extern int WiFiDeviceClientAssociateAsync(WiFiDeviceClientRef, WiFiNetworkRef,
    void (*)(WiFiDeviceClientRef, WiFiNetworkRef, CFDictionaryRef, void *, void *), CFDictionaryRef);

static WiFiDeviceClientRef pending_device;
static WiFiNetworkRef pending_network;

static void
joined(WiFiDeviceClientRef device, WiFiNetworkRef network, CFDictionaryRef details, void *error, void *context)
{
	(void)network;
	(void)details;
	(void)error;
	(void)context;
	if (device == pending_device) {
		CFRelease(pending_network);
		CFRelease(pending_device);
		pending_network = NULL;
		pending_device = NULL;
	}
}

static bool
network_allowed(WiFiNetworkRef network)
{
	CFTypeRef auto_join = WiFiNetworkGetProperty(network, CFSTR("AutoJoin"));
	CFTypeRef disabled = WiFiNetworkGetProperty(network, CFSTR("AutoJoinDisabled"));

	return (auto_join == NULL || !CFEqual(auto_join, kCFBooleanFalse)) &&
	       (disabled == NULL || !CFEqual(disabled, kCFBooleanTrue)) &&
	       !WiFiNetworkIsAutoJoinDisabledUntilFirstUserJoin(network);
}

static void
try_join(CFRunLoopTimerRef timer, void *context)
{
	static CFIndex next;
	WiFiManagerRef manager = context;
	WiFiDeviceClientRef device = NULL;
	(void)timer;

	if (pending_device != NULL) {
		return;
	}
	CFArrayRef devices = WiFiManagerClientCopyDevices(manager);
	if (devices == NULL) {
		return;
	}
	for (CFIndex i = 0; i < CFArrayGetCount(devices); i++) {
		WiFiDeviceClientRef candidate = CFArrayGetValueAtIndex(devices, i);
		CFStringRef name = WiFiDeviceClientGetInterfaceName(candidate);
		if (name != NULL && CFEqual(name, CFSTR("en0"))) {
			device = candidate;
			break;
		}
	}
	if (device != NULL && WiFiDeviceClientGetPower(device) > 0) {
		WiFiNetworkRef current = WiFiDeviceClientCopyCurrentNetwork(device);
		if (current != NULL) {
			CFRelease(current);
			next = 0;
		} else {
			CFArrayRef known = WiFiManagerClientCopyNetworks(manager);
			CFIndex count = known != NULL ? CFArrayGetCount(known) : 0;

			for (CFIndex i = 0; i < count; i++) {
				next %= count;
				WiFiNetworkRef network = CFArrayGetValueAtIndex(known, next++);
				if (!network_allowed(network)) {
					continue;
				}
				pending_device = CFRetain(device);
				pending_network = CFRetain(network);
				if (WiFiDeviceClientAssociateAsync(device, network, joined, NULL) != 0) {
					joined(device, network, NULL, NULL, NULL);
				}
				break;
			}
			if (known != NULL) {
				CFRelease(known);
			}
		}
	}
	CFRelease(devices);
}

int
main(void)
{
	char args[4096] = "";
	size_t size = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 ||
	    boot_arg_number(args, "munch_wifi_autojoin=") != 1 ||
	    boot_arg_number(args, "wifi=") != 1) {
		return 0;
	}
	WiFiManagerRef manager = NULL;
	for (unsigned i = 0; i < 12 && manager == NULL; i++) {
		if (i != 0) {
			sleep(5);
		}
		manager = WiFiManagerClientCreate(kCFAllocatorDefault, 0);
	}
	if (manager == NULL) {
		return 1;
	}
	CFRunLoopRef loop = CFRunLoopGetCurrent();
	CFRunLoopTimerContext context = { .info = (void *)manager };
	CFRunLoopTimerRef timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 10, 20, 0, 0, try_join, &context);
	if (timer == NULL) {
		CFRelease(manager);
		return 1;
	}
	WiFiManagerClientScheduleWithRunLoop(manager, loop, kCFRunLoopDefaultMode);
	CFRunLoopAddTimer(loop, timer, kCFRunLoopDefaultMode);
	CFRunLoopRun();
	CFRelease(timer);
	CFRelease(manager);
	return 0;
}
