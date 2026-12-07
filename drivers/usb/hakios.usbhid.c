/* Ported from xiongnemo/hakios-alioth 4a893b6, bb63813, 56bc8b9, d16cafe and 97e8827. */
/*
 * USB keyboards and mice in host mode (otg=3, hakios.usbhost.c): the HID class driver of the libpayload stack there
 * (its usb_hid_init()), written for this port. (2026-12-01)
 *
 * Boot protocol only, which every keyboard and mouse has (HID 1.11 appendix B): SET_PROTOCOL(boot) and SET_IDLE(0),
 * then the interrupt IN endpoint polled through libpayload's interrupt queue. A keyboard's report: modifier bits, a
 * reserved byte, up to six key usages (page 7); a mouse's: buttons, X, Y and, with most mice, a wheel byte.
 *
 * What reaches iOS goes the way the input queue: records of
 * /dev/hakios-touch that libhakios.dylib in backboardd makes keyboard and pointer events of (inject.c send_usb_input):
 *   a key:      BUTTON_DOWN / BUTTON_UP, finger 0x11000000 | page << 16 | usage
 *   the pointer: BUTTON_DOWN, finger 0x12000000 | buttons, x = 32768 + dX, y = 32768 + dY
 *   the wheel:  BUTTON_DOWN, finger 0x13000000, x = 32768 + pan, y = 32768 + wheel
 *   how many:   BUTTON_UP, finger 0x14000000 | 1 (keyboards) or 2 (mice), x = how many of them are in now -- at each
 *               one's start and end, so that iOS's service goes when the last one does (12-01, the owner: with the
 *               keyboard unplugged iOS still had one, and Notes gave no software keyboard)
 * Wired keyboard and mouse events go to services specific to USB.
 * The lock lights: iOS's (inject.c writes them as HAKIOS_OUTPUT records: hakios_usbhid_set_leds()), sent to each
 * keyboard with SET_REPORT(Output) by the host thread; Num Lock on (iOS has no Num Lock: the keypad types digits).
 * Until iOS has said any, Caps Lock's light follows the key here.
 * The log counts reports and keys and never says which keys.
 */
#include <stdarg.h>
#include <sys/systm.h>
#include <sys/hakios.input.h>

#include "hakios.lp.usb.h"

void hakios_usbhost_counts(uint64_t *reports, uint64_t *keys, uint64_t *moves);

#define HID_SET_REPORT          0x09
#define HID_SET_IDLE            0x0a
#define HID_SET_PROTOCOL        0x0b
#define HID_PROTOCOL_BOOT       0
#define HID_REPORT_OUTPUT       2
#define KEY_PAGE                7u
#define USAGE_CAPS_LOCK         0x39
#define LED_NUM_LOCK            0x01
#define LED_CAPS_LOCK           0x02
#define KEY_RECORD(usage)       (HAKIOS_USB_KEY | KEY_PAGE << 16 | (usage))
#define POINTER_RECORD(buttons) (HAKIOS_USB_POINTER | ((buttons) & 0xffffu))
#define SCROLL_RECORD           (HAKIOS_USB_SCROLL)
#define PRESENCE_RECORD(kind)   (HAKIOS_USB_PRESENCE | (uint32_t)(kind))
#define QUEUE_REPORTS           8

enum kind { KEYBOARD = 1, MOUSE = 2 };

/*
 * (2026-12-01) A keyboard's further HID interfaces, read in report protocol: its media keys (volume, play/pause, next/
 * previous: the Consumer page) and keys of the Keyboard page beyond the boot report's six. Their report descriptor
 * parsed as inject_bthid.c parses a Bluetooth device's (the same rules: report IDs, array and variable fields).
 */
#define EXTRA_MAX               2
#define FIELDS_MAX              32
#define HELD_MAX                16
#define REPORT_IDS_MAX          16
#define REPORT_DESC_MAX         512
#define PAGE_KEYBOARD           0x07
#define PAGE_CONSUMER           0x0c
#define DT_HID                  0x21
#define DT_HID_REPORT           0x22
#define GET_DESCRIPTOR          6
#define PAGE_KEY_RECORD(page, usage) (HAKIOS_USB_KEY | ((page) & 0xffu) << 16 | ((usage) & 0xffffu))

struct field {
	u8 id;
	u16 offset, size, count, page;
	bool variable, is_signed;
	s32 logical_min;
	u32 usage_min, usage_max;       /* an array's (or a variable field's) range of usages... */
	u32 usages[16];                 /* ... or its list (page in the high half where the item said so) */
	unsigned nusages;
};

struct held {
	u8 id;
	u16 page, usage;
};

struct extra {
	int interface;
	endpoint_t *in;
	void *queue;
	int size;
	bool ids;                       /* its reports begin with a report ID */
	struct field fields[FIELDS_MAX];
	unsigned nfields;
	struct held held[HELD_MAX];
	unsigned nheld;
};

struct hid {
	enum kind kind;
	endpoint_t *in;
	void *queue;
	int size;
	int interface;
	int leds_sent;          /* the lights this keyboard was last sent; -1: none yet */
	bool leds_refused;
	u8 last[8];             /* the keyboard's previous report */
	struct extra *extra[EXTRA_MAX];
	unsigned nextra;
};

/* ---- report protocol (the further interfaces) ------------------------------------------------------------------ */

static u32
item_value(const u8 *data, unsigned size)
{
	return size == 1 ? data[0] : size == 2 ? (u32)(data[0] | data[1] << 8) :
	    size == 4 ? (u32)(data[0] | data[1] << 8 | data[2] << 16 | (u32)data[3] << 24) : 0;
}

static s32
item_signed(const u8 *data, unsigned size)
{
	return size == 1 ? (s8)data[0] : size == 2 ? (s16)(data[0] | data[1] << 8) : size == 4 ? (s32)item_value(data, 4) : 0;
}

/* the Input fields of a report descriptor (inject_bthid.c parse_descriptor()) */
static void
parse_report_descriptor(struct extra *e, const u8 *p, size_t length)
{
	struct { u16 page; s32 logical_min; u16 size, count; u8 id; } global = { 0 }, stack[4];
	unsigned depth = 0, nusages = 0;
	u32 usages[16], usage_min = 0, usage_max = 0;
	bool have_min = false, have_max = false;
	u16 offsets[REPORT_IDS_MAX + 1] = { 0 };       /* bits so far, per report ID */
	const u8 *end = p + length;

	while (p < end) {
		u8 prefix = *p++;
		unsigned size = prefix & 3, type = (prefix >> 2) & 3, tag = prefix >> 4;

		if (prefix == 0xfe) {                   /* a long item: skipped */
			if (p + 2 > end) {
				break;
			}
			p += 2 + p[0];
			continue;
		}
		size = size == 3 ? 4 : size;
		if (p + size > end) {
			break;
		}
		u32 value = item_value(p, size);
		s32 signed_value = item_signed(p, size);

		if (type == 1) {                        /* global */
			switch (tag) {
			case 0: global.page = (u16)value; break;
			case 1: global.logical_min = signed_value; break;
			case 7: global.size = (u16)value; break;
			case 8: global.id = (u8)value; e->ids = true; break;
			case 9: global.count = (u16)value; break;
			case 10: if (depth < 4) { stack[depth++] = global; } break;
			case 11: if (depth > 0) { global = stack[--depth]; } break;
			}
		} else if (type == 2) {                 /* local */
			u32 usage = size == 4 ? value : value | (u32)global.page << 16;

			switch (tag) {
			case 0: if (nusages < 16) { usages[nusages++] = usage; } break;
			case 1: usage_min = usage; have_min = true; break;
			case 2: usage_max = usage; have_max = true; break;
			}
		} else if (type == 0) {                 /* main */
			if (tag == 8) {                 /* Input */
				unsigned slot = global.id <= REPORT_IDS_MAX ? global.id : REPORT_IDS_MAX;
				u32 bits = (u32)global.size * global.count;

				if (!(value & 1) && e->nfields < FIELDS_MAX && global.size > 0 && global.size <= 32) {
					struct field *f = &e->fields[e->nfields++];

					memset(f, 0, sizeof(*f));
					f->id = global.id;
					f->offset = offsets[slot];
					f->size = global.size;
					f->count = global.count;
					f->page = global.page;
					f->variable = (value & 2) != 0;
					f->logical_min = global.logical_min;
					f->is_signed = global.logical_min < 0;
					if (have_min && have_max) {
						f->usage_min = usage_min;
						f->usage_max = usage_max;
					}
					memcpy(f->usages, usages, sizeof(usages));
					f->nusages = nusages;
				}
				offsets[slot] = (u16)(offsets[slot] + bits);
			}
			if (tag == 8 || tag == 9 || tag == 10 || tag == 11) {   /* the locals go with any main item */
				nusages = 0;
				have_min = have_max = false;
			}
		}
		p += size;
	}
}

static u32
bits_at(const u8 *report, size_t length, unsigned offset, unsigned size)
{
	u64 value = 0;

	for (unsigned i = 0; i < size; i++) {
		unsigned bit = offset + i;

		if (bit / 8 >= length) {
			break;
		}
		value |= (u64)((report[bit / 8] >> (bit % 8)) & 1) << i;
	}
	return (u32)value;
}

static s32
field_value(const struct field *f, const u8 *report, size_t length, unsigned index)
{
	u32 raw = bits_at(report, length, f->offset + index * f->size, f->size);

	if (f->is_signed && f->size < 32 && (raw & (1u << (f->size - 1)))) {
		return (s32)(raw | ~((1u << f->size) - 1));
	}
	return (s32)raw;
}

static u32
variable_usage(const struct field *f, unsigned index)
{
	u32 usage;

	if (f->nusages > 0) {
		usage = f->usages[index < f->nusages ? index : f->nusages - 1];
	} else if (f->usage_max >= f->usage_min && f->usage_max != 0) {
		usage = f->usage_min + index;
	} else {
		return 0;
	}
	return usage > 0xffff ? usage : usage | (u32)f->page << 16;
}

static u32
array_usage(const struct field *f, s32 value)
{
	s32 i = value - f->logical_min;
	u32 usage;

	if (i < 0) {
		return 0;
	}
	if (f->nusages > 0) {
		if ((unsigned)i >= f->nusages) {
			return 0;
		}
		usage = f->usages[i];
	} else {
		usage = f->usage_min + (u32)i;
		if (usage > f->usage_max) {
			return 0;
		}
	}
	if ((usage & 0xffff) == 0) {
		return 0;
	}
	return usage > 0xffff ? usage : usage | (u32)f->page << 16;
}

static bool
key_page(u16 page)
{
	return page == PAGE_KEYBOARD || page == PAGE_CONSUMER;
}

/* a report of a further interface: its keys down now against those held (inject_bthid.c handle(), keys only) */
static void
extra_report(struct extra *e, const u8 *report, size_t length)
{
	struct held now[HELD_MAX];
	unsigned nnow = 0;
	bool keys = false;
	u8 id = 0;

	if (e->ids) {
		if (length < 1) {
			return;
		}
		id = report[0];
		report++;
		length--;
	}
	for (unsigned i = 0; i < e->nfields; i++) {
		const struct field *f = &e->fields[i];

		if (f->id != id) {
			continue;
		}
		if (!f->variable) {                     /* an array: the usages held now */
			u32 first = f->nusages > 0 ? f->usages[0] : f->usage_min;

			keys |= key_page(first > 0xffff ? (u16)(first >> 16) : f->page);
			for (unsigned j = 0; j < f->count; j++) {
				u32 usage = array_usage(f, field_value(f, report, length, j));
				u16 page = (u16)(usage >> 16);

				if (usage == 0 || !key_page(page)) {
					continue;
				}
				if (page == PAGE_KEYBOARD && (usage & 0xffff) <= 3) {
					return;                 /* ErrorRollOver and the like: nothing to learn */
				}
				keys = true;
				if (nnow < HELD_MAX) {
					now[nnow++] = (struct held){ id, page, (u16)usage };
				}
			}
			continue;
		}
		for (unsigned j = 0; j < f->count; j++) {
			u32 usage = variable_usage(f, j);
			u16 page = (u16)(usage >> 16);

			if (key_page(page)) {
				keys = true;
				if (field_value(f, report, length, j) != 0 && nnow < HELD_MAX) {
					now[nnow++] = (struct held){ id, page, (u16)usage };
				}
			}
		}
	}
	if (!keys) {
		return;
	}
	for (unsigned i = 0; i < e->nheld;) {           /* released: held before (from this report ID), not now */
		bool still = false;

		for (unsigned j = 0; j < nnow; j++) {
			still |= now[j].page == e->held[i].page && now[j].usage == e->held[i].usage;
		}
		if (e->held[i].id == id && !still) {
			hakios_touch_post(HAKIOS_BUTTON_UP, PAGE_KEY_RECORD(e->held[i].page, e->held[i].usage), 0, 0);
			e->held[i] = e->held[--e->nheld];
		} else {
			i++;
		}
	}
	for (unsigned j = 0; j < nnow; j++) {           /* pressed: down now, not held before */
		bool was = false;

		for (unsigned i = 0; i < e->nheld; i++) {
			was |= e->held[i].page == now[j].page && e->held[i].usage == now[j].usage;
		}
		if (!was && e->nheld < HELD_MAX) {
			e->held[e->nheld++] = now[j];
			hakios_touch_post(HAKIOS_BUTTON_DOWN, PAGE_KEY_RECORD(now[j].page, now[j].usage), 0, 0);
		}
	}
}

static uint64_t count_reports, count_keys, count_moves, count_devices;
static unsigned present[3];                     /* how many keyboards ([1]) and mice ([2]) are in */
static volatile uint32_t leds_wanted = LED_NUM_LOCK;
static volatile bool leds_from_ios;             /* iOS has said its lights: Caps Lock no longer toggled here */

/* (HAKIOS_OUTPUT_USB_LEDS from inject.c, any thread: the host thread sends them, in hid_poll) */
void
hakios_usbhid_set_leds(uint32_t leds)
{
	leds_from_ios = true;
	leds_wanted = (leds & 0x1f) | LED_NUM_LOCK;
}

static void
say_present(enum kind kind)
{
	hakios_touch_post(HAKIOS_BUTTON_UP, PRESENCE_RECORD(kind), present[kind], 0);
}

void
hakios_usbhost_counts(uint64_t *reports, uint64_t *keys, uint64_t *moves)
{
	*reports = count_reports;
	*keys = count_keys;
	*moves = count_moves;
}

static bool
held(const u8 *report, u8 usage)
{
	for (int i = 2; i < 8; i++) {
		if (report[i] == usage) {
			return true;
		}
	}
	return false;
}

static void
keyboard_report(struct hid *h, const u8 *r)
{
	/* (1: "rollover": more keys than the report has room for -- nothing to read in it) */
	if (r[2] == 1) {
		return;
	}
	for (int bit = 0; bit < 8; bit++) {
		bool was = h->last[0] & (1u << bit), now = r[0] & (1u << bit);

		if (was != now) {
			hakios_touch_post(now ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, KEY_RECORD(0xe0u + (unsigned)bit), 0, 0);
			count_keys += now;
		}
	}
	for (int i = 2; i < 8; i++) {
		if (h->last[i] > 3 && !held(r, h->last[i])) {
			hakios_touch_post(HAKIOS_BUTTON_UP, KEY_RECORD(h->last[i]), 0, 0);
		}
	}
	for (int i = 2; i < 8; i++) {
		if (r[i] > 3 && !held(h->last, r[i])) {
			hakios_touch_post(HAKIOS_BUTTON_DOWN, KEY_RECORD(r[i]), 0, 0);
			count_keys++;
			if (r[i] == USAGE_CAPS_LOCK && !leds_from_ios) {
				leds_wanted ^= LED_CAPS_LOCK;   /* (until iOS says its own: see the top) */
			}
		}
	}
	memcpy(h->last, r, 8);
}

/* the lock lights to a keyboard: SET_REPORT(Output, report 0), one byte (the boot protocol's) */
static void
send_leds(usbdev_t *dev, struct hid *h)
{
	u8 leds = (u8)leds_wanted;
	dev_req_t dr = {
		.bmRequestType = gen_bmRequestType(host_to_device, class_type, iface_recp),
		.bRequest = HID_SET_REPORT,
		.wValue = HID_REPORT_OUTPUT << 8,
		.wIndex = (unsigned short)h->interface,
		.wLength = 1,
	};

	h->leds_sent = leds;    /* (once per change, answered or not: a keyboard without lights may refuse it) */
	if (dev->controller->control(dev, OUT, sizeof(dr), &dr, 1, &leds) < 0 && !h->leds_refused) {
		h->leds_refused = true;
		lp_say("usbhid: device %d: its lights refused (SET_REPORT)\n", dev->address);
	}
}

static void
mouse_report(struct hid *h, const u8 *r)
{
	int dx = (s8)r[1], dy = (s8)r[2], wheel = (s8)r[3];        /* (0 where a mouse sends three bytes) */

	hakios_touch_post(HAKIOS_BUTTON_DOWN, POINTER_RECORD(r[0] & 0x1f), (uint32_t)(32768 + dx), (uint32_t)(32768 + dy));
	count_moves++;
	if (wheel != 0) {
		hakios_touch_post(HAKIOS_BUTTON_DOWN, SCROLL_RECORD, 32768, (uint32_t)(32768 + wheel));
	}
}

static void
hid_poll(usbdev_t *dev)
{
	struct hid *h = dev->data;
	const u8 *report;

	if (h == NULL || h->queue == NULL) {
		return;
	}
	while ((report = dev->controller->poll_intr_queue(h->queue)) != NULL) {
		count_reports++;
		if (h->kind == KEYBOARD) {
			keyboard_report(h, report);
		} else {
			mouse_report(h, report);
		}
	}
	for (unsigned i = 0; i < h->nextra; i++) {
		struct extra *e = h->extra[i];

		while ((report = dev->controller->poll_intr_queue(e->queue)) != NULL) {
			count_reports++;
			extra_report(e, report, (size_t)e->size);
		}
	}
	if (h->kind == KEYBOARD && h->leds_sent != (int)leds_wanted) {
		send_leds(dev, h);
	}
}

static void
hid_destroy(usbdev_t *dev)
{
	struct hid *h = dev->data;

	if (h == NULL) {
		return;
	}
	if (h->kind == KEYBOARD) {
		/* keys still down when it went: let go of them, or iOS keeps repeating one */
		u8 none[8] = { 0 };

		keyboard_report(h, none);
	} else {
		/* buttons still down: let go of them (no motion) */
		hakios_touch_post(HAKIOS_BUTTON_DOWN, POINTER_RECORD(0), 32768, 32768);
	}
	if (h->queue != NULL) {
		dev->controller->destroy_intr_queue(h->in, h->queue);
	}
	for (unsigned i = 0; i < h->nextra; i++) {
		struct extra *e = h->extra[i];

		for (unsigned k = 0; k < e->nheld; k++) {       /* media keys still down: let go of them */
			hakios_touch_post(HAKIOS_BUTTON_UP, PAGE_KEY_RECORD(e->held[k].page, e->held[k].usage), 0, 0);
		}
		dev->controller->destroy_intr_queue(e->in, e->queue);
		free(e);
	}
	h->nextra = 0;
	if (present[h->kind] > 0) {
		present[h->kind]--;
	}
	say_present(h->kind);
	lp_say("usbhid: device %d (a %s) gone; %u %s left\n", dev->address, h->kind == KEYBOARD ? "keyboard" : "mouse",
	    present[h->kind], h->kind == KEYBOARD ? "keyboards" : "mice");
	free(h);
	dev->data = NULL;
}

static int
class_request(usbdev_t *dev, int request, int value, int interface)
{
	dev_req_t dr = {
		.bmRequestType = gen_bmRequestType(host_to_device, class_type, iface_recp),
		.bRequest = (unsigned char)request,
		.wValue = (unsigned short)value,
		.wIndex = (unsigned short)interface,
		.wLength = 0,
	};

	return dev->controller->control(dev, OUT, sizeof(dr), &dr, 0, NULL);
}

/* a report descriptor's fields: how many, how many with keys, how many of the Consumer page (media keys) */
static void
count_fields(usbdev_t *dev, int interface, unsigned length, unsigned *fields, unsigned *keys, unsigned *consumer, bool *ids)
{
	struct extra *e = length > 0 && length <= REPORT_DESC_MAX ? calloc(1, sizeof(*e)) : NULL;
	u8 *desc = e != NULL ? malloc(length) : NULL;
	dev_req_t dr = {
		.bmRequestType = gen_bmRequestType(device_to_host, standard_type, iface_recp),
		.bRequest = GET_DESCRIPTOR,
		.wValue = DT_HID_REPORT << 8,
		.wIndex = (unsigned short)interface,
		.wLength = (unsigned short)length,
	};
	int got = desc != NULL ? dev->controller->control(dev, IN, sizeof(dr), &dr, (int)length, desc) : -1;

	*fields = *keys = *consumer = 0;
	*ids = false;
	if (got > 0) {
		parse_report_descriptor(e, desc, (size_t)got);
		*fields = e->nfields;
		*ids = e->ids;
		for (unsigned i = 0; i < e->nfields; i++) {
			u32 usage = e->fields[i].nusages > 0 ? e->fields[i].usages[0] : e->fields[i].usage_min;
			u16 page = usage > 0xffff ? (u16)(usage >> 16) : e->fields[i].page;

			*keys += key_page(page);
			*consumer += page == PAGE_CONSUMER;
		}
	}
	if (desc != NULL) {
		free(desc);
	}
	if (e != NULL) {
		free(e);
	}
}

/* (12-01, media keys: where a keyboard has them) each interface of the configuration, said once */
static void
say_interfaces(usbdev_t *dev)
{
	configuration_descriptor_t *cd = dev->configuration;
	const u8 *p = (const u8 *)cd, *end = p + cd->wTotalLength;
	char line[200] = "";
	size_t n = 0;
	int number = -1;

	for (p += cd->bLength; p + 2 <= end && p[0] != 0 && p + p[0] <= end; p += p[0]) {
		if (p[1] == DT_INTF && p[0] >= sizeof(interface_descriptor_t)) {
			const interface_descriptor_t *it = (const interface_descriptor_t *)p;

			if (number >= 0) {
				lp_say("usbhid: device %d: %s\n", dev->address, line);
			}
			number = it->bInterfaceNumber;
			n = (size_t)snprintf(line, sizeof(line), "interface %d (alt %d): class %u/%u/%u", number, it->bAlternateSetting,
			    it->bInterfaceClass, it->bInterfaceSubClass, it->bInterfaceProtocol);
		} else if (number >= 0 && p[1] == DT_HID && p[0] >= 9 && p[6] == DT_HID_REPORT && n < sizeof(line)) {
			unsigned length = (unsigned)(p[7] | p[8] << 8), fields, keys, consumer;
			bool ids;

			count_fields(dev, number, length, &fields, &keys, &consumer, &ids);
			n += (size_t)snprintf(line + n, sizeof(line) - n, ", report descriptor %u bytes: %u fields, %u with keys, %u "
			    "Consumer%s", length, fields, keys, consumer, ids ? ", report IDs" : "");
		} else if (number >= 0 && p[1] == DT_ENDP && p[0] >= 7 && n < sizeof(line)) {
			n += (size_t)snprintf(line + n, sizeof(line) - n, ", endpoint %#x (%u bytes)", p[2], (unsigned)(p[4] | p[5] << 8));
		}
	}
	if (number >= 0) {
		lp_say("usbhid: device %d: %s\n", dev->address, line);
	}
}

/*
 * A keyboard's further HID interfaces (their endpoints gathered with the first's: wsl/lp-port.py's change to
 * set_address): for each, its report descriptor (the length from its HID descriptor), SET_IDLE(0), an interrupt queue.
 * Only those with keys in them (the Keyboard or the Consumer page).
 */
static void
setup_extras(usbdev_t *dev, struct hid *h)
{
	configuration_descriptor_t *cd = dev->configuration;
	const u8 *p = (const u8 *)cd, *end = p + cd->wTotalLength;
	const interface_descriptor_t *intf = NULL;
	unsigned report_length = 0, ep_address = 0;
	bool first = true;

	for (p += cd->bLength; p + 2 <= end && p[0] != 0 && p + p[0] <= end; p += p[0]) {
		bool last = p + p[0] + 2 > end || p[p[0]] == 0 || p[p[0] + 1] == DT_INTF;

		if (p[1] == DT_INTF && p[0] >= sizeof(interface_descriptor_t)) {
			const interface_descriptor_t *it = (const interface_descriptor_t *)p;

			intf = it->bInterfaceClass == 3 && it->bAlternateSetting == 0 && it->bInterfaceNumber != h->interface &&
			    !first ? it : NULL;
			first = false;
			report_length = ep_address = 0;
		} else if (intf != NULL && p[1] == DT_HID && p[0] >= 9 && p[6] == DT_HID_REPORT) {
			report_length = (unsigned)(p[7] | p[8] << 8);
		} else if (intf != NULL && p[1] == DT_ENDP && p[0] >= 7 && (p[2] & 0x80) && (p[3] & 3) == 3 && ep_address == 0) {
			ep_address = p[2];
		}
		if (!last || intf == NULL || ep_address == 0 || report_length == 0 || h->nextra >= EXTRA_MAX) {
			continue;
		}
		/* (the interface's descriptors end here: set it up) */
		endpoint_t *in = NULL;
		for (int i = 1; i < dev->num_endp; i++) {
			if (dev->endpoints[i].endpoint == (int)ep_address) {
				in = &dev->endpoints[i];
			}
		}
		struct extra *e = in != NULL ? calloc(1, sizeof(*e)) : NULL;
		u8 *desc = e != NULL && report_length <= REPORT_DESC_MAX ? malloc(report_length) : NULL;
		dev_req_t dr = {
			.bmRequestType = gen_bmRequestType(device_to_host, standard_type, iface_recp),
			.bRequest = GET_DESCRIPTOR,
			.wValue = DT_HID_REPORT << 8,
			.wIndex = intf->bInterfaceNumber,
			.wLength = (unsigned short)report_length,
		};
		int got = desc != NULL ? dev->controller->control(dev, IN, sizeof(dr), &dr, (int)report_length, desc) : -1;
		unsigned keys = 0;

		if (got > 0 && e != NULL) {
			parse_report_descriptor(e, desc, (size_t)got);
			for (unsigned i = 0; i < e->nfields; i++) {
				u32 usage = e->fields[i].nusages > 0 ? e->fields[i].usages[0] : e->fields[i].usage_min;

				keys += key_page(usage > 0xffff ? (u16)(usage >> 16) : e->fields[i].page);
			}
		}
		if (desc != NULL) {
			free(desc);
		}
		if (e != NULL && keys > 0) {
			e->interface = intf->bInterfaceNumber;
			e->in = in;
			e->size = in->maxpacketsize > 64 ? 64 : in->maxpacketsize < 8 ? 8 : in->maxpacketsize;
			(void)class_request(dev, HID_SET_IDLE, 0, e->interface);
			e->queue = dev->controller->create_intr_queue(in, e->size, QUEUE_REPORTS, in->interval);
		}
		if (e != NULL && keys > 0 && e->queue != NULL) {
			h->extra[h->nextra++] = e;
			lp_say("usbhid: device %d: interface %d in report protocol too (%u fields, %u with keys%s) from endpoint %#x\n",
			    dev->address, e->interface, e->nfields, keys, e->ids ? ", report IDs" : "", ep_address);
		} else if (e != NULL) {
			lp_say("usbhid: device %d: interface %d left alone (%s)\n", dev->address, intf->bInterfaceNumber,
			    got <= 0 ? "no report descriptor" : keys == 0 ? "no keys in it" : "no interrupt queue");
			free(e);
		}
		intf = NULL;
	}
}

void
usb_hid_init(usbdev_t *dev)
{
	configuration_descriptor_t *cd = dev->configuration;
	const u8 *p = (const u8 *)cd, *end;
	const interface_descriptor_t *intf = NULL;
	struct hid *h;
	enum kind kind;

	dev->init = usb_nop_init;
	dev->destroy = hid_destroy;
	dev->poll = hid_poll;
	dev->data = NULL;
	if (cd == NULL) {
		return;
	}
	/* (the interface libpayload chose: the first of the configuration) */
	for (end = p + cd->wTotalLength, p += cd->bLength; p + 2 <= end && p[0] != 0 && p + p[0] <= end; p += p[0]) {
		if (p[1] == DT_INTF && p[0] >= sizeof(interface_descriptor_t)) {
			intf = (const interface_descriptor_t *)p;
			break;
		}
	}
	if (intf == NULL || intf->bInterfaceClass != 3) {
		lp_say("usbhid: device %d: no HID interface found\n", dev->address);
		return;
	}
	if (intf->bInterfaceSubClass != 1 || (intf->bInterfaceProtocol != 1 && intf->bInterfaceProtocol != 2)) {
		lp_say("usbhid: device %d (%04x:%04x): a HID without the boot protocol (subclass %u, protocol %u): not "
		    "driven here\n", dev->address, dev->descriptor->idVendor, dev->descriptor->idProduct,
		    intf->bInterfaceSubClass, intf->bInterfaceProtocol);
		return;
	}
	kind = intf->bInterfaceProtocol == 1 ? KEYBOARD : MOUSE;
	if ((h = calloc(1, sizeof(*h))) == NULL) {
		return;
	}
	h->kind = kind;
	h->interface = intf->bInterfaceNumber;
	h->leds_sent = -1;
	for (int i = 1; i < dev->num_endp; i++) {
		if (dev->endpoints[i].type == INTERRUPT && dev->endpoints[i].direction == IN) {
			h->in = &dev->endpoints[i];
			break;
		}
	}
	if (h->in == NULL) {
		lp_say("usbhid: device %d: no interrupt IN endpoint\n", dev->address);
		free(h);
		return;
	}
	if (class_request(dev, HID_SET_PROTOCOL, HID_PROTOCOL_BOOT, intf->bInterfaceNumber) < 0) {
		lp_say("usbhid: device %d: SET_PROTOCOL(boot) refused; going on with what it sends\n", dev->address);
	}
	if (kind == KEYBOARD) {
		(void)class_request(dev, HID_SET_IDLE, 0, intf->bInterfaceNumber);      /* (a report on changes only) */
	}
	/*
	 * A transfer of the endpoint's whole packet: a device that ignores SET_PROTOCOL and sends a longer report than the
	 * boot one would otherwise overrun a shorter one (babble). Only its first bytes are read; libpayload zeroes what
	 * did not come.
	 */
	h->size = h->in->maxpacketsize > 64 ? 64 : h->in->maxpacketsize;
	if (h->size < 8) {
		h->size = 8;
	}
	h->queue = dev->controller->create_intr_queue(h->in, h->size, QUEUE_REPORTS, h->in->interval);
	if (h->queue == NULL) {
		lp_say("usbhid: device %d: its interrupt queue could not be made\n", dev->address);
		free(h);
		return;
	}
	dev->data = h;
	if (kind == KEYBOARD) {
		if (lp_debugging) {
			say_interfaces(dev);    /* (otg_debug=1: each interface and what its reports have) */
		}
		setup_extras(dev, h);           /* (its media keys; a mouse's further interfaces are left alone) */
	}
	count_devices++;
	present[kind]++;
	say_present(kind);              /* (iOS's service now, not at the first key: the software keyboard goes at once) */
	lp_say("usbhid: device %d (%04x:%04x, %s speed): a %s, reports of %d bytes from endpoint %#x\n", dev->address,
	    dev->descriptor->idVendor, dev->descriptor->idProduct,
	    dev->speed == LOW_SPEED ? "low" : dev->speed == FULL_SPEED ? "full" : dev->speed == HIGH_SPEED ? "high" : "super",
	    kind == KEYBOARD ? "keyboard" : "mouse", h->size, h->in->endpoint);
}
