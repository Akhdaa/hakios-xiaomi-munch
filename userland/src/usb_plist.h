/* Pair retry and clear plist diagnostics from xiongnemo/hakios-alioth 51381d3, 0cf0d44 and 51da0a1. */
#ifndef HAKIOS_USB_PLIST_H
#define HAKIOS_USB_PLIST_H

#include <stddef.h>
#include <stdint.h>

struct usb_plist_stream {
	uint8_t size_bytes[4];
	size_t size_used;
	size_t used;
	size_t length;
	uint8_t *body;
	int opaque;
};

enum usb_pair_reply {
	USB_PAIR_NONE,
	USB_PAIR_LOCKED,
	USB_PAIR_PROMPT,
	USB_PAIR_SUCCESS,
	USB_PAIR_ERROR
};

typedef void (*usb_plist_observer)(const char *description, enum usb_pair_reply reply, void *context);

void usb_plist_feed(struct usb_plist_stream *stream, const uint8_t *bytes, size_t length,
    usb_plist_observer observer, void *context);
void usb_plist_reset(struct usb_plist_stream *stream);

struct usb_pair_retry {
	uint64_t expires;
	uint64_t next;
};

enum usb_pair_timer {
	USB_PAIR_NOT_DUE,
	USB_PAIR_NOTIFY,
	USB_PAIR_EXPIRED
};

void usb_pair_observe(struct usb_pair_retry *retry, enum usb_pair_reply reply, uint64_t now);
enum usb_pair_timer usb_pair_check(struct usb_pair_retry *retry, uint64_t now);

#endif
