#ifndef HAKIOS_USB_IDENTITY_H
#define HAKIOS_USB_IDENTITY_H

#include <stdio.h>
#include <sys/sysctl.h>

#define HAKIOS_USB_UDID_LEN 40

static inline int
hakios_usb_read_udid(char *out)
{
	FILE *file = fopen("/redwood/fw/usb-udid", "r");

	if (file == NULL) {
		return -1;
	}
	const size_t n = fread(out, 1, HAKIOS_USB_UDID_LEN, file);
	const int newline = fgetc(file);
	const int end = fgetc(file);
	const int failed = ferror(file);
	fclose(file);
	if (failed || n != HAKIOS_USB_UDID_LEN || newline != '\n' || end != EOF) {
		return -1;
	}
	for (size_t i = 0; i < n; i++) {
		if (!((out[i] >= '0' && out[i] <= '9') || (out[i] >= 'a' && out[i] <= 'f'))) {
			return -1;
		}
	}
	out[n] = '\0';
	return 0;
}

static inline int
hakios_usb_mode(void)
{
	int mode;
	size_t size = sizeof(mode);

	return sysctlbyname("kern.hakios.usb_mode", &mode, &size, NULL, 0) == 0 &&
	       size == sizeof(mode) ? mode : 0;
}

#endif
