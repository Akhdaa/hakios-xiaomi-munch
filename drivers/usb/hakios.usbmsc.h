/* USB mass storage port from xiongnemo/hakios-alioth ff55025 and b7c8300. */
#ifndef HAKIOS_USBMSC_H
#define HAKIOS_USBMSC_H

#include <stdbool.h>
#include <sys/types.h>

bool hakios_usbmsc_serve(void);
void hakios_usbmsc_stop(void);
bool hakios_usbmsc_is_device(dev_t dev, bool writable);

#endif
