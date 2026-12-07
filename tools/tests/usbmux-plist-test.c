/*
 * Host replay for the clear-plist observer and pairing notification timer.
 * Port requirements from xiongnemo/hakios-alioth 51381d3 0cf0d44 51da0a1.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "usb_plist.h"

static unsigned observations;
static struct {
	enum usb_pair_reply reply;
	char logged[256];
} seen_plists[4];

static void
seen(const char *description, enum usb_pair_reply result, void *unused)
{
	(void)unused;
	assert(observations < sizeof(seen_plists) / sizeof(seen_plists[0]));
	seen_plists[observations].reply = result;
	snprintf(seen_plists[observations].logged, sizeof(seen_plists[0].logged), "%s", description);
	observations++;
}

static size_t
frame(uint8_t *bytes, const char *body)
{
	const char prefix[] = "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>";
	const char suffix[] = "</dict></plist>";
	size_t length = strlen(prefix) + strlen(body) + strlen(suffix);

	bytes[0] = bytes[1] = 0;
	bytes[2] = (uint8_t)(length >> 8);
	bytes[3] = (uint8_t)length;
	memcpy(bytes + 4, prefix, strlen(prefix));
	memcpy(bytes + 4 + strlen(prefix), body, strlen(body));
	memcpy(bytes + 4 + strlen(prefix) + strlen(body), suffix, strlen(suffix));
	return length + 4;
}

int
main(void)
{
	struct usb_plist_stream stream = { 0 };
	struct usb_pair_retry retry = { 0 };
	uint8_t bytes[2048];
	const char *locked = "<key>Request</key><string>Pair</string>"
	    "<key>Error</key><string>PasswordProtected</string>"
	    "<key>PairRecord</key><dict><key>Name</key><string>nested-secret</string></dict>";
	size_t first = frame(bytes, locked);
	size_t second = frame(bytes + first, "<key>Request</key><string>PairingStatus</string>"
	    "<key>Name</key><string>private-value</string>");

	usb_plist_feed(&stream, bytes, 2, seen, NULL);
	usb_plist_feed(&stream, bytes + 2, first - 3, seen, NULL);
	assert(observations == 0);
	usb_plist_feed(&stream, bytes + first - 1, 1 + second, seen, NULL);
	assert(observations == 2);
	assert(seen_plists[0].reply == USB_PAIR_LOCKED);
	assert(strcmp(seen_plists[0].logged, "Request=Pair, Error=PasswordProtected") == 0);
	assert(seen_plists[1].reply == USB_PAIR_NONE);
	assert(strcmp(seen_plists[1].logged, "Request=PairingStatus") == 0);

	first = frame(bytes, "<key>Request</key><string>Pair</string>"
	    "<key>Error</key><string>PairingDialogResponsePending</string>");
	usb_plist_feed(&stream, bytes, first, seen, NULL);
	assert(observations == 3 && seen_plists[2].reply == USB_PAIR_PROMPT);
	first = frame(bytes, "<key>Command</key><string>ObserveNotification</string>"
	    "<key>Name</key><string>com.apple.mobile.lockdown.request_pair</string>"
	    "<key>Key</key><string>WiFiAddress</string><key>Value</key><string>private-value</string>");
	usb_plist_feed(&stream, bytes, first, seen, NULL);
	assert(observations == 4 && seen_plists[3].reply == USB_PAIR_NONE);
	assert(!strstr(seen_plists[3].logged, "private-value"));
	assert(strstr(seen_plists[3].logged, "Name=com.apple.mobile.lockdown.request_pair"));
	usb_plist_reset(&stream);

	const uint8_t encrypted[] = { 0x16, 0x03, 0x03, 0x00 };
	usb_plist_feed(&stream, encrypted, sizeof(encrypted), seen, NULL);
	first = frame(bytes, locked);
	usb_plist_feed(&stream, bytes, first, seen, NULL);
	assert(observations == 4);
	usb_plist_reset(&stream);

	assert(usb_pair_check(&retry, 100) == USB_PAIR_NOT_DUE);
	usb_pair_observe(&retry, USB_PAIR_LOCKED, 100);
	assert(usb_pair_check(&retry, 109) == USB_PAIR_NOT_DUE);
	assert(usb_pair_check(&retry, 110) == USB_PAIR_NOTIFY);
	assert(usb_pair_check(&retry, 110) == USB_PAIR_NOT_DUE);
	usb_pair_observe(&retry, USB_PAIR_LOCKED, 119);
	assert(usb_pair_check(&retry, 120) == USB_PAIR_NOTIFY);
	assert(usb_pair_check(&retry, 700) == USB_PAIR_EXPIRED);
	assert(usb_pair_check(&retry, 701) == USB_PAIR_NOT_DUE);
	usb_pair_observe(&retry, USB_PAIR_LOCKED, 701);
	assert(usb_pair_check(&retry, 710) == USB_PAIR_NOT_DUE);
	assert(usb_pair_check(&retry, 711) == USB_PAIR_NOTIFY);
	usb_pair_observe(&retry, USB_PAIR_PROMPT, 731);
	usb_pair_observe(&retry, USB_PAIR_LOCKED, 732);
	assert(usb_pair_check(&retry, 742) == USB_PAIR_NOTIFY);
	usb_pair_observe(&retry, USB_PAIR_SUCCESS, 743);
	assert(usb_pair_check(&retry, 800) == USB_PAIR_NOT_DUE);
	puts("usbmux clear-plist and trust timer replay passed");
	return 0;
}
