/* Ported from xiongnemo/hakios-alioth 6fd3064, 7c7c2ae and 5fe68aa. */
#ifndef HAKIOS_USBFS_H
#define HAKIOS_USBFS_H

#include <sys/vnode.h>

enum hakios_usbfs_type {
	HAKIOS_USBFS_NONE,
	HAKIOS_USBFS_FAT,
	HAKIOS_USBFS_NTFS,
	HAKIOS_USBFS_EXFAT,
};

void hakios_fs_init(void);
enum hakios_usbfs_type hakios_fs_usb_type(const char *name);
int hakios_fs_check_device(enum hakios_usbfs_type type, vnode_t devvp, int flags);

#endif
