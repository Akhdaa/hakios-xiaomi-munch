/*
 * Give lockdownd the same local synthetic UDID as the USB serial.
 * This library is loaded only by the usb=3 launchd wrapper.
 */
#include <CoreFoundation/CoreFoundation.h>
#include "usb_identity.h"

extern CFTypeRef MGCopyAnswer(CFStringRef key);

static CFTypeRef
usb_copy_answer(CFStringRef key)
{
	if (key != NULL && CFEqual(key, CFSTR("UniqueDeviceID"))) {
		char udid[HAKIOS_USB_UDID_LEN + 1];

		if (hakios_usb_read_udid(udid) != 0) {
			return NULL;
		}
		return CFStringCreateWithCString(kCFAllocatorDefault, udid, kCFStringEncodingASCII);
	}
	return MGCopyAnswer(key);
}

__attribute__((used, section("__DATA,__interpose")))
static const struct {
	CFTypeRef (*replacement)(CFStringRef);
	CFTypeRef (*original)(CFStringRef);
} usb_identity_interpose = { usb_copy_answer, MGCopyAnswer };
