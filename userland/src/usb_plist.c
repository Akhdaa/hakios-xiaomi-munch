/* Pair retry and clear plist diagnostics from xiongnemo/hakios-alioth 51381d3, 0cf0d44 and 51da0a1. */
#include "usb_plist.h"

#include <libxml/parser.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PLAIN_PLIST 16384
#define PAIR_RETRY_INTERVAL 10
#define PAIR_RETRY_LIMIT 600

/*
 * Both the keys and their values come from fixed protocol vocabularies in the log.
 * A key alone does not make arbitrary text from a USB peer safe to print.
 */
static const char *const requests[] = {
	"QueryType", "GetValue", "SetValue", "RemoveValue", "Pair", "ValidatePair",
	"Unpair", "PairingStatus", "StartSession", "StopSession", "StartService", "Goodbye", NULL,
};
static const char *const services[] = {
	"com.apple.afc", "com.apple.mobile.installation_proxy",
	"com.apple.mobile.notification_proxy", "com.apple.mobile.insecure_notification_proxy",
	"com.apple.mobile.diagnostics_relay", "com.apple.mobile.screenshotr",
	"com.apple.syslog_relay", NULL,
};
static const char *const errors[] = {
	"PasswordProtected", "PairingDialogResponsePending", "UserDeniedPairing",
	"InvalidHostID", "InvalidPairRecord", "InvalidService", "InvalidRequest",
	"MissingValue", "GetProhibited", "SetProhibited", "ServiceLimit",
	"SessionInactive", "InvalidSessionID", NULL,
};
static const char *const keys[] = {
	"DeviceName", "ProductType", "ProductVersion", "BuildVersion", "DeviceClass", "HardwareModel",
	"CPUArchitecture", "ActivationState", "UniqueDeviceID", "SerialNumber", "WiFiAddress", NULL,
};
static const char *const domains[] = {
	"com.apple.mobile.lockdown", "com.apple.mobile.iTunes", "com.apple.mobile.battery", NULL,
};
static const char *const commands[] = {
	"ObserveNotification", "RelayNotification", "PostNotification", "Shutdown", NULL,
};
static const char *const names[] = {
	"com.apple.mobile.lockdown.request_pair", "com.apple.mobile.lockdown.trusted_host_attached", NULL,
};

static const xmlChar *
plain_text(xmlNodePtr node, const char *tag)
{
	if (!node || !xmlStrEqual(node->name, BAD_CAST tag) || !node->children ||
	    node->children->type != XML_TEXT_NODE || node->children->next) {
		return NULL;
	}
	return node->children->content;
}

static void
observe_xml(const uint8_t *body, size_t length, usb_plist_observer observer, void *context)
{
	static const struct {
		const char *key;
		const char *const *allowed;
	} fields[] = {
		{ "Request", requests }, { "Service", services }, { "Error", errors },
		{ "Key", keys }, { "Domain", domains }, { "Command", commands }, { "Name", names },
	};
	const char *accepted[sizeof(fields) / sizeof(fields[0])] = { 0 };
	unsigned int visited = 0;
	xmlNodePtr root, dict;
	char description[256] = "";
	size_t used = 0;
	enum usb_pair_reply reply = USB_PAIR_NONE;
	xmlDocPtr doc = xmlReadMemory((const char *)body, (int)length, NULL, NULL,
	    XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);

	if (!doc) {
		return;
	}
	root = xmlDocGetRootElement(doc);
	dict = root ? xmlFirstElementChild(root) : NULL;
	if (!root || !xmlStrEqual(root->name, BAD_CAST "plist") || !dict ||
	    !xmlStrEqual(dict->name, BAD_CAST "dict") || xmlNextElementSibling(dict) ||
	    (doc->intSubset && doc->intSubset->children)) {
		goto out;
	}
	for (xmlNodePtr node = xmlFirstElementChild(dict); node; ) {
		const xmlChar *key = plain_text(node, "key");
		xmlNodePtr value = xmlNextElementSibling(node);

		if (!key || !value) {
			goto out;
		}
		for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
			if (!xmlStrEqual(key, BAD_CAST fields[i].key)) {
				continue;
			}
			if (visited & (1u << i)) {
				goto out;
			}
			visited |= 1u << i;
			const xmlChar *word = plain_text(value, "string");
			for (const char *const *allowed = fields[i].allowed; *allowed; allowed++) {
				if (word && xmlStrEqual(word, BAD_CAST *allowed)) {
					accepted[i] = *allowed;
					break;
				}
			}
			break;
		}
		node = xmlNextElementSibling(value);
	}
	if (accepted[0] && strcmp(accepted[0], "Pair") == 0) {
		reply = !(visited & (1u << 2)) ? USB_PAIR_SUCCESS : USB_PAIR_ERROR;
		if (accepted[2] && strcmp(accepted[2], "PasswordProtected") == 0) {
			reply = USB_PAIR_LOCKED;
		} else if (accepted[2] && strcmp(accepted[2], "PairingDialogResponsePending") == 0) {
			reply = USB_PAIR_PROMPT;
		}
	}
	for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		if (accepted[i]) {
			int n = snprintf(description + used, sizeof(description) - used, "%s%s=%s",
			    used ? ", " : "", fields[i].key, accepted[i]);
			if (n < 0 || (size_t)n >= sizeof(description) - used) {
				break;
			}
			used += (size_t)n;
		}
	}
	if (used) {
		observer(description, reply, context);
	}
out:
	xmlFreeDoc(doc);
}

void
usb_plist_reset(struct usb_plist_stream *stream)
{
	free(stream->body);
	memset(stream, 0, sizeof(*stream));
}

/*
 * Plain lockdown and notification proxy messages have a big-endian length.
 * Each side is framed independently. A non-plist stream (including TLS) becomes
 * opaque for the remainder of its connection.
 */
void
usb_plist_feed(struct usb_plist_stream *stream, const uint8_t *bytes, size_t length,
    usb_plist_observer observer, void *context)
{
	while (length && !stream->opaque) {
		if (stream->size_used < sizeof(stream->size_bytes)) {
			stream->size_bytes[stream->size_used++] = *bytes++;
			length--;
			if (stream->size_used != sizeof(stream->size_bytes)) {
				continue;
			}
			const uint8_t *p = stream->size_bytes;
			stream->length = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
			    (uint32_t)p[2] << 8 | p[3];
			if (stream->length < 6 || stream->length > MAX_PLAIN_PLIST) {
				stream->opaque = 1;
				return;
			}
			stream->body = malloc(stream->length);
			if (!stream->body) {
				stream->opaque = 1;
				return;
			}
		}
		size_t take = stream->length - stream->used;
		if (take > length) {
			take = length;
		}
		memcpy(stream->body + stream->used, bytes, take);
		stream->used += take;
		bytes += take;
		length -= take;
		if (stream->used == stream->length) {
			int plain = memcmp(stream->body, "<?xml", 5) == 0 ||
			    memcmp(stream->body, "<plist", 6) == 0;
			if (plain) {
				observe_xml(stream->body, stream->length, observer, context);
			}
			usb_plist_reset(stream);
			stream->opaque = !plain;
		}
	}
}

void
usb_pair_observe(struct usb_pair_retry *retry, enum usb_pair_reply reply, uint64_t now)
{
	if (reply == USB_PAIR_LOCKED && now >= retry->expires) {
		retry->expires = now + PAIR_RETRY_LIMIT;
		retry->next = now + PAIR_RETRY_INTERVAL;
	} else if (reply != USB_PAIR_NONE && reply != USB_PAIR_LOCKED) {
		*retry = (struct usb_pair_retry){ 0 };
	}
}

enum usb_pair_timer
usb_pair_check(struct usb_pair_retry *retry, uint64_t now)
{
	if (!retry->next || now < retry->next) {
		return USB_PAIR_NOT_DUE;
	}
	if (now >= retry->expires) {
		retry->next = 0;
		return USB_PAIR_EXPIRED;
	}
	retry->next = now + PAIR_RETRY_INTERVAL;
	return USB_PAIR_NOTIFY;
}
