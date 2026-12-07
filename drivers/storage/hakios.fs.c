/*
 * Ported from xiongnemo/hakios-alioth 6fd3064, 7c7c2ae and 5fe68aa.
 * Register FAT, NTFS and exFAT after VFS initialization, with usbmsc=1.
 * They take their mount device from VFS. Validate that device before mounting
 * or updating a USB disk filesystem, including mounts initiated outside usbmount.
 */
#include <sys/hakios.usbfs.h>
#include <sys/mount.h>
#include <sys/systm.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include "hakios.usbmsc.h"
#include "hakios.exfat.h"

#if MSDOSFS
extern int msdosfs_module_start(kmod_info_t *ki, void *data);
#endif
#if NTFS
extern kern_return_t ntfs_module_start(kmod_info_t *ki, void *data);
#endif

enum hakios_usbfs_type
hakios_fs_usb_type(const char *name)
{
	if (strcmp(name, "msdos") == 0) {
		return HAKIOS_USBFS_FAT;
	}
	if (strcmp(name, "ntfs") == 0) {
		return HAKIOS_USBFS_NTFS;
	}
	if (strcmp(name, "exfat") == 0) {
		return HAKIOS_USBFS_EXFAT;
	}
	return HAKIOS_USBFS_NONE;
}

int
hakios_fs_check_device(enum hakios_usbfs_type type, vnode_t devvp, int flags)
{
	dev_t dev;

	if (devvp == NULLVP || vnode_vtype(devvp) != VBLK) {
		return ENOTBLK;
	}
	dev = vnode_specrdev(devvp);
	if (!hakios_usbmsc_is_device(dev, false)) {
		return ENXIO;
	}
	if (flags & MNT_RDONLY) {
		return 0;
	}
	if (type == HAKIOS_USBFS_EXFAT) {
		return EROFS;
	}
	if (type == HAKIOS_USBFS_NTFS) {
		int ntfs_write = 0;

		if (!(flags & MNT_DONTBROWSE) ||
			!PE_parse_boot_argn("ntfs_write", &ntfs_write, sizeof(ntfs_write)) ||
			ntfs_write != 1) {
			return EROFS;
		}
	}
	return hakios_usbmsc_is_device(dev, true) ? 0 : EROFS;
}

void
hakios_fs_init(void)
{
	int usbmsc = 0;

	if (!PE_parse_boot_argn("usbmsc", &usbmsc, sizeof(usbmsc)) || usbmsc != 1) {
		return;
	}
#if MSDOSFS
	int fat_result = msdosfs_module_start(NULL, NULL);
	if (fat_result != KERN_SUCCESS) {
		printf("hakios.fs: FAT (msdosfs) did not start (%d)\n", fat_result);
	} else {
		printf("hakios.fs: FAT (msdosfs) registered (usbmsc=1)\n");
	}
#else
	printf("hakios.fs: FAT (msdosfs) unavailable in this kernel\n");
#endif
#if NTFS
	kern_return_t ntfs_result = ntfs_module_start(NULL, NULL);
	if (ntfs_result != KERN_SUCCESS) {
		printf("hakios.fs: NTFS did not start (%d)\n", ntfs_result);
	} else {
		printf("hakios.fs: NTFS registered (usbmsc=1)\n");
	}
#else
	printf("hakios.fs: NTFS unavailable in this kernel\n");
#endif
	int exfat_error = hakios_exfat_register();
	if (exfat_error != 0) {
		printf("hakios.fs: exFAT did not start (%d)\n", exfat_error);
	} else {
		printf("hakios.fs: exFAT registered read only (usbmsc=1)\n");
	}
}
