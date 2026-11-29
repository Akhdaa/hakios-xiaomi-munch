#ifndef HAKIOS_EAGL_DRAWN_SEED_H
#define HAKIOS_EAGL_DRAWN_SEED_H

#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <IOKit/IOReturn.h>
#include <stdbool.h>
#include <stdint.h>

/* GPU-write seed notification adapted from xiongnemo/hakios-alioth. */
static inline void
eagl_seed_drawn(IOSurfaceRef surface, bool enabled, IOSurfaceLockOptions options)
{
	static int32_t notice;

	if (enabled) {
		int32_t value = __atomic_add_fetch(&notice, 1, __ATOMIC_RELAXED);
		CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &value);

		if (number != NULL) {
			IOSurfaceSetValue(surface, CFSTR("HakiosGPUDrawn"), number);
			CFRelease(number);
			return;
		}
	}
	if (IOSurfaceLock(surface, options, NULL) == kIOReturnSuccess) {
		IOSurfaceUnlock(surface, options, NULL);
	}
}

#endif
