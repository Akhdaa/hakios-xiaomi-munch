/* Ported from xiongnemo/hakios-alioth b33c5af overlays/xnu/files/iokit/Kernel/hakios.media.cpp. */
/*
 * hakios.media.cpp (2026-12-04): a USB disk and its partitions in the IOKit registry as IOMedia objects, for iOS's
 * own external-drive chain (boot-arg usb_live=1; bsd/dev/hakios.usbmsc.c publishes and removes them).
 *
 * iOS's LiveFS server, userfsd, hands each partition to its user-space file system host (UVFSService), whose
 * -[LiveFSRawDevice initDeviceWithName:andError:] finds the disk in IOKit by its BSD name (IOBSDNameMatching +
 * IOServiceGetMatchingService), watches it (IOServiceAddInterestNotification, "IOGeneralInterest") and then opens
 * /dev/r<name> itself. Without such an object it takes the name for a disk-image file and fails (run [masked]:
 * "rawDeviceInit:fileOpen ... raw:device:creation:error: EINVAL"). On an iPhone those objects come from
 * IOStorageFamily, which this kernel does not build; this class takes IOMedia's name and the properties a medium
 * carries, nothing of its I/O: the data goes through the device nodes, as before.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>

class IOMedia : public IOService
{
	OSDeclareDefaultStructors(IOMedia);
};

OSDefineMetaClassAndStructors(IOMedia, IOService);

extern "C" void *hakios_media_publish(const char *bsd_name, uint64_t bytes, uint32_t block, int whole, int writable,
    int major, int minor);
extern "C" void hakios_media_remove(void *handle);

void *
hakios_media_publish(const char *bsd_name, uint64_t bytes, uint32_t block, int whole, int writable, int major, int minor)
{
	IOMedia *media = OSTypeAlloc(IOMedia);

	if (media == NULL) {
		return NULL;
	}
	if (!media->init()) {
		media->release();
		return NULL;
	}
	media->setName(bsd_name);
	media->setProperty("BSD Name", bsd_name);
	media->setProperty("BSD Major", (unsigned long long)major, 32);
	media->setProperty("BSD Minor", (unsigned long long)minor, 32);
	media->setProperty("BSD Unit", 0ULL, 32);
	media->setProperty("Size", bytes, 64);
	media->setProperty("Preferred Block Size", (unsigned long long)block, 64);
	media->setProperty("Whole", whole ? kOSBooleanTrue : kOSBooleanFalse);
	media->setProperty("Leaf", whole ? kOSBooleanFalse : kOSBooleanTrue);
	media->setProperty("Writable", writable ? kOSBooleanTrue : kOSBooleanFalse);
	media->setProperty("Removable", kOSBooleanTrue);
	media->setProperty("Ejectable", kOSBooleanTrue);
	media->setProperty("Open", kOSBooleanFalse);
	media->setProperty("Content", "");      /* (partition types unknown here; diskarbitrationd reads the key) */
	media->setProperty("Content Hint", "");
	if (!media->attach(IOService::getResourceService())) {
		media->release();
		return NULL;
	}
	media->registerService();
	IOLog("hakios.media: %s in the IOKit registry as IOMedia (%llu MB, blocks of %u, %s)\n", bsd_name,
	    bytes >> 20, block, whole ? "the whole disk" : "a partition");
	return media;
}

void
hakios_media_remove(void *handle)
{
	IOMedia *media = (IOMedia *)handle;

	if (media == NULL) {
		return;
	}
	media->terminate();
	media->release();
}
