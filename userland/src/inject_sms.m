/*
 * Licensed under the Apple Public Source License 2.0, see LICENSE.APSL.
 * dekefake/hackios-op8pro befec8d and 37f3812: 3GPP SMS over WMS and the
 * documented imagent send callback. JopangJovan/hackios-xnu-kernel-umi
 * informed the WMS subscription and reception lease. The imagent bridge uses the iOS 16.5 ABI.
 */
#import <Foundation/Foundation.h>
#import <mach-o/dyld.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include "gnss_bootargs.h"
#include "../../xnu/files/bsd/sys/hakios.sms.h"

static const unichar gsm[] = {
	0x40, 0xa3, 0x24, 0xa5, 0xe8, 0xe9, 0xf9, 0xec, 0xf2, 0xc7, 10, 0xd8, 0xf8, 13, 0xc5, 0xe5,
	0x394, '_', 0x3a6, 0x393, 0x39b, 0x3a9, 0x3a0, 0x3a8, 0x3a3, 0x398, 0x39e, 0, 0xc6, 0xe6, 0xdf, 0xc9,
	' ', '!', '"', '#', 0xa4, '%', '&', '\'', '(', ')', '*', '+', ',', '-', '.', '/',
	'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', ':', ';', '<', '=', '>', '?',
	0xa1, 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O',
	'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z', 0xc4, 0xd6, 0xd1, 0xdc, 0xa7,
	0xbf, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o',
	'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z', 0xe4, 0xf6, 0xf1, 0xfc, 0xe0,
};
static const unichar gsm_ext[128] = {
	[0x0a] = 12, [0x14] = '^', [0x28] = '{', [0x29] = '}', [0x2f] = '\\',
	[0x3c] = '[', [0x3d] = '~', [0x3e] = ']', [0x40] = '|', [0x65] = 0x20ac,
};

static NSArray<NSData *> *
encode_sms(NSString *number, NSString *text)
{
	BOOL international = [number hasPrefix:@"+"], seven_bit = YES;
	NSString *digits = international ? [number substringFromIndex:1] : number;
	uint8_t septets[1024];
	size_t count = 0;

	if (digits.length == 0 || digits.length > 20 || text.length == 0 || text.length > 512 ||
	    [digits rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@"0123456789"].invertedSet].location != NSNotFound) {
		return nil;
	}
	for (NSUInteger i = 0; i < text.length; i++) {
		unichar ch = [text characterAtIndex:i];
		unsigned at = 0;
		while (at < 128 && (gsm[at] != ch || ch == 0)) {
			at++;
		}
		if (at < 128) {
			septets[count++] = (uint8_t)at;
			continue;
		}
		at = 0;
		while (at < 128 && (gsm_ext[at] != ch || ch == 0)) {
			at++;
		}
		if (at == 128) {
			seven_bit = NO;
			count = text.length;
			break;
		}
		septets[count++] = 0x1b;
		septets[count++] = (uint8_t)at;
	}
	size_t max_single = seven_bit ? 160 : 70;
	size_t max_part = count <= max_single ? max_single : seven_bit ? 153 : 67;
	NSMutableArray<NSData *> *parts = [NSMutableArray array];
	uint8_t reference = (uint8_t)arc4random();
	/* Count the parts after adjusting each split around escapes and surrogates. */
	size_t end[8], position = 0;
	unsigned total = 0;
	while (position < count && total < sizeof(end) / sizeof(end[0])) {
		size_t stop = MIN(count, position + max_part);
		if (stop < count && (seven_bit ? septets[stop - 1] == 0x1b :
		    CFStringIsSurrogateHighCharacter([text characterAtIndex:stop - 1]))) {
			stop--;
		}
		end[total++] = stop;
		position = stop;
	}
	if (position != count) {
		return nil;
	}
	for (unsigned part = 0; part < total; part++) {
		struct hakios_sms_pdu pdu = {0};
		uint8_t *p = pdu.bytes;
		size_t start = part == 0 ? 0 : end[part - 1], units = end[part] - start;

		*p++ = 0;                 /* use the modem's SMSC */
		*p++ = total > 1 ? 0x41 : 0x01;
		*p++ = 0;                 /* message reference assigned by the modem */
		*p++ = (uint8_t)digits.length;
		*p++ = international ? 0x91 : 0x81;
		for (NSUInteger i = 0; i < digits.length; i += 2) {
			uint8_t lo = (uint8_t)([digits characterAtIndex:i] - '0');
			uint8_t hi = i + 1 < digits.length ? (uint8_t)([digits characterAtIndex:i + 1] - '0') : 15;

			*p++ = (uint8_t)(lo | hi << 4);
		}
		*p++ = 0;                 /* protocol identifier */
		*p++ = seven_bit ? 0 : 8;
		*p++ = (uint8_t)((seven_bit ? units : units * 2) + (total > 1 ? seven_bit ? 7 : 6 : 0));
		if (total > 1) {
			const uint8_t header[] = { 5, 0, 3, reference, (uint8_t)total, (uint8_t)(part + 1) };
			memcpy(p, header, sizeof(header));
		}
		if (seven_bit) {
			size_t bit = total > 1 ? 49 : 0;
			for (size_t i = start; i < end[part]; i++, bit += 7) {
				uint16_t v = (uint16_t)septets[i] << (bit % 8);

				p[bit / 8] |= (uint8_t)v;
				if (bit % 8 > 1) {
					p[bit / 8 + 1] |= (uint8_t)(v >> 8);
				}
			}
			p += (bit + 7) / 8;
		} else {
			p += total > 1 ? 6 : 0;
			for (size_t i = start; i < end[part]; i++) {
				unichar ch = [text characterAtIndex:i];
				*p++ = (uint8_t)(ch >> 8);
				*p++ = (uint8_t)ch;
			}
		}
		pdu.length = (uint16_t)(p - pdu.bytes);
		[parts addObject:[NSData dataWithBytes:&pdu length:sizeof(pdu)]];
	}
	return parts;
}

static NSString *
unpack7(const uint8_t *p, size_t bytes, size_t bit, size_t septets)
{
	unichar chars[160];
	size_t count = 0;
	BOOL escape = NO;

	if (septets > 160 || bit + septets * 7 > bytes * 8) {
		return nil;
	}
	for (size_t i = 0; i < septets; i++, bit += 7) {
		unsigned v = p[bit / 8] >> (bit % 8);
		if (bit % 8 > 1) {
			v |= (unsigned)p[bit / 8 + 1] << (8 - bit % 8);
		}
		v &= 0x7f;
		if (!escape && v == 0x1b) {
			escape = YES;
			continue;
		}
		unichar ch = escape ? gsm_ext[v] : gsm[v];
		chars[count++] = ch != 0 ? ch : 0xfffd;
		escape = NO;
	}
	return [[NSString alloc] initWithCharacters:chars length:count];
}

@interface SMSParts : NSObject
@property (nonatomic) NSTimeInterval expires;
@property (nonatomic, strong) NSMutableArray<id> *pieces;
@end
@implementation SMSParts
@end

static NSString *
assemble_sms(NSString *sender, unsigned ref, unsigned total, unsigned part, NSString *text, bool *buffered)
{
	static NSMutableDictionary<NSArray *, SMSParts *> *pending;
	NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;

	if (text.length == 0 || total == 0 || total > 8 || part == 0 || part > total) {
		return nil;
	}
	if (total == 1) {
		return text;
	}
	if (pending == nil) {
		pending = [NSMutableDictionary dictionary];
	}
	for (NSArray *key in pending.allKeys) {
		if (pending[key].expires <= now) {
			[pending removeObjectForKey:key];
		}
	}
	NSArray *key = @[sender, @(ref), @(total)];
	SMSParts *batch = pending[key];
	if (batch == nil) {
		if (pending.count >= 8) {
			return nil;
		}
		batch = [SMSParts new];
		batch.expires = now + 180;
		batch.pieces = [NSMutableArray arrayWithCapacity:total];
		for (unsigned i = 0; i < total; i++) {
			[batch.pieces addObject:NSNull.null];
		}
		pending[key] = batch;
	}
	batch.pieces[part - 1] = text;
	if ([batch.pieces containsObject:NSNull.null]) {
		*buffered = true;
		return nil;
	}
	[pending removeObjectForKey:key];
	return [batch.pieces componentsJoinedByString:@""];
}

static NSString *
decode_sms(const struct hakios_sms_pdu *pdu, NSString **sender, bool *buffered)
{
	const uint8_t *p = pdu->bytes;
	size_t length = pdu->length;

	if (length < 13 || length > sizeof(pdu->bytes) || p[0] >= length - 3) {
		return nil;
	}
	const uint8_t *end = p + length;
	p += 1 + p[0];
	uint8_t first = *p++, digits = *p++, type = *p++;
	size_t address_bytes = (digits + 1) / 2;

	if ((first & 3) != 0 || digits == 0 || address_bytes > (size_t)(end - p) ||
	    (size_t)(end - p) - address_bytes < 10) {
		return nil;
	}
	if ((type & 0x70) == 0x50) {
		*sender = unpack7(p, address_bytes, 0, digits * 4 / 7);
	} else {
		NSMutableString *number = [NSMutableString stringWithString:(type & 0x70) == 0x10 ? @"+" : @""];
		for (unsigned i = 0; i < digits; i++) {
			unsigned digit = p[i / 2] >> (4 * (i % 2)) & 15;
			if (digit > 9) {
				return nil;
			}
			[number appendFormat:@"%c", (int)('0' + digit)];
		}
		*sender = number;
	}
	p += address_bytes + 1;      /* address and protocol identifier */
	uint8_t dcs = *p++;
	p += 7;                      /* service-centre timestamp */
	size_t units = *p++;
	bool seven_bit = (dcs & 0x0c) == 0;

	if ((*sender).length == 0 || (dcs & 0xe0) != 0 || (!seven_bit && (dcs & 0x0c) != 8)) {
		return nil;
	}
	size_t bytes = seven_bit ? (units * 7 + 7) / 8 : units, header = 0;
	unsigned ref = 0, total = 1, part = 1;

	if (bytes == 0 || bytes > 140 || bytes > (size_t)(end - p)) {
		return nil;
	}
	if (first & 0x40) {
		header = p[0] + 1u;
		if (header > bytes) {
			return nil;
		}
		for (size_t at = 1; at < header;) {
			if (header - at < 2 || p[at + 1] > header - at - 2) {
				return nil;
			}
			uint8_t kind = p[at], size = p[at + 1];
			const uint8_t *value = p + at + 2;
			if (kind == 0 && size == 3) {
				ref = value[0]; total = value[1]; part = value[2];
			} else if (kind == 8 && size == 4) {
				ref = 0x10000u | (unsigned)value[0] << 8 | value[1];
				total = value[2]; part = value[3];
			}
			at += 2 + size;
		}
	}
	NSString *text;
	if (seven_bit) {
		size_t skip = (header * 8 + 6) / 7;
		text = skip <= units ? unpack7(p, bytes, skip * 7, units - skip) : nil;
	} else {
		text = (bytes - header) % 2 == 0 ? [[NSString alloc] initWithBytes:p + header length:bytes - header
		    encoding:NSUTF16BigEndianStringEncoding] : nil;
	}
	return assemble_sms(*sender, ref, total, part, text, buffered);
}

static __weak id sms_session;
static id incoming_message;
static unsigned incoming_id;
static dispatch_queue_t sms_send_queue;
static void (*original_send)(id, SEL, id, id, id, uint8_t);
static id (*original_incoming)(id, SEL, unsigned);
typedef id (*sms_init_method)(id __attribute__((ns_consumed)), SEL, id, id) __attribute__((ns_returns_retained));
static sms_init_method original_init;
static void (*original_active)(id, SEL);

static id
get_object(id object, const char *name)
{
	SEL selector = sel_registerName(name);
	return [object respondsToSelector:selector] ? ((id (*)(id, SEL))objc_msgSend)(object, selector) : nil;
}

static id
subscription(void)
{
	Class cls = NSClassFromString(@"CTXPCServiceSubscriptionContext");
	SEL selector = sel_registerName("contextWithSlot:");
	return [cls respondsToSelector:selector] ? ((id (*)(id, SEL, long long))objc_msgSend)(cls, selector, 1) : nil;
}

static void
send_sms(id self, SEL sel, id item, id chat, id identifier, uint8_t style)
{
	SEL make_id = sel_registerName("_generateMessageIDForMessageGUID:completionBlock:failureBlock:");
	SEL originated = sel_registerName("_addOriginatedMessage:");
	SEL completed = sel_registerName("postSMSMessageSent:success:messageID:err1:err2:");
	id participants = get_object(chat, "participants");
	id number = get_object(chat, "chatIdentifier");
	id text = get_object(item, "plainBody");
	id guid = get_object(item, "guid");
	id context = subscription();
	NSArray<NSData *> *parts = nil;

	if (NSThread.isMainThread && [participants respondsToSelector:@selector(count)] && [participants count] == 1 &&
	    [number isKindOfClass:NSString.class] && [text isKindOfClass:NSString.class] &&
	    [guid isKindOfClass:NSString.class] && [guid length] && context != nil &&
	    [get_object(item, "subject") length] == 0 && [get_object(item, "fileTransferGUIDs") count] == 0 &&
	    [self respondsToSelector:make_id] && [self respondsToSelector:originated] && [self respondsToSelector:completed]) {
		parts = encode_sms(number, text);
	}
	if (parts == nil) {
		original_send(self, sel, item, chat, identifier, style);
		return;
	}
	unsigned message_id = ((unsigned (*)(id, SEL, id, id, id))objc_msgSend)(self, make_id, guid, nil, nil);
	if (message_id == 0) {
		original_send(self, sel, item, chat, identifier, style);
		return;
	}
	((void (*)(id, SEL, id))objc_msgSend)(self, originated, guid);
	dispatch_async(sms_send_queue, ^{
		int error = 0;

		for (NSData *part in parts) {
			if (sysctlbyname("kern.hakios.munch_sms_submit", NULL, NULL, (void *)part.bytes, part.length) != 0) {
				error = errno;
				break;
			}
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			((void (*)(id, SEL, id, BOOL, long long, long long, long long))objc_msgSend)(self, completed,
			    context, error == 0, message_id, error, 0);
		});
	});
}

static id
fetch_message(id self, SEL sel, unsigned message_id)
{
	if (NSThread.isMainThread && incoming_message != nil && message_id == incoming_id) {
		return incoming_message;
	}
	return original_incoming(self, sel, message_id);
}

static id __attribute__((ns_returns_retained))
session_init(id __attribute__((ns_consumed)) self, SEL sel, id account, id service)
{
	id session = original_init(self, sel, account, service);
	sms_session = session;
	return session;
}

static void
session_active(id self, SEL sel)
{
	sms_session = self;
	original_active(self, sel);
}

static bool
receive_sms(id session, const struct hakios_sms_pdu *pdu)
{
	SEL receive = sel_registerName("smsMessageReceived:msgID:");
	SEL phone = sel_registerName("phoneNumberWithDigits:countryCode:");
	Class phone_class = NSClassFromString(@"CTPhoneNumber");
	id context = subscription();
	NSString *sender = nil;
	if (context == nil || ![phone_class respondsToSelector:phone] || ![session respondsToSelector:receive]) {
		return false;
	}
	bool buffered = false;
	NSString *text = decode_sms(pdu, &sender, &buffered);
	if (text.length == 0) {
		return buffered;
	}
	id message = [NSClassFromString(@"CTMessage") new];
	id address = ((id (*)(id, SEL, id, id))objc_msgSend)(phone_class, phone, sender, nil);
	SEL set_sender = sel_registerName("setSender:"), set_type = sel_registerName("setMessageType:");
	SEL set_id = sel_registerName("setMessageId:"), add = sel_registerName("addText:");
	if (address == nil || ![message respondsToSelector:set_sender] || ![message respondsToSelector:set_type] ||
	    ![message respondsToSelector:set_id] || ![message respondsToSelector:add]) {
		return false;
	}
	incoming_id = (arc4random() & 0x3fffffffu) | 0x40000000u;
	((void (*)(id, SEL, id))objc_msgSend)(message, set_sender, address);
	((void (*)(id, SEL, int))objc_msgSend)(message, set_type, 1);
	((void (*)(id, SEL, unsigned))objc_msgSend)(message, set_id, incoming_id);
	(void)((id (*)(id, SEL, id))objc_msgSend)(message, add, text);
	incoming_message = message;
	((void (*)(id, SEL, id, long long))objc_msgSend)(session, receive, context, incoming_id);
	incoming_message = nil;
	incoming_id = 0;
	return true;
}

static void
install_sms(void)
{
	if (original_send != NULL) {
		return;
	}
	Class session = NSClassFromString(@"SMSServiceSession");
	Class center = NSClassFromString(@"CTMessageCenter");
	Method send = class_getInstanceMethod(session, sel_registerName("sendCTMessageFromIMMessageItem:forChat:chat:style:"));
	Method incoming = class_getInstanceMethod(center, sel_registerName("incomingMessageWithId:"));
	Method init = class_getInstanceMethod(session, sel_registerName("initWithAccount:service:"));
	Method active = class_getInstanceMethod(session, sel_registerName("sessionDidBecomeActive"));
	if (send == NULL || incoming == NULL || init == NULL || active == NULL) {
		return;
	}
	original_incoming = (id (*)(id, SEL, unsigned))method_setImplementation(incoming, (IMP)fetch_message);
	original_init = (sms_init_method)method_setImplementation(init, (IMP)session_init);
	original_active = (void (*)(id, SEL))method_setImplementation(active, (IMP)session_active);
	original_send = (void (*)(id, SEL, id, id, id, uint8_t))method_setImplementation(send, (IMP)send_sms);
}

static void
image_added(__unused const struct mach_header *header, __unused intptr_t slide)
{
	/* The plugin can be loaded after imagent starts. */
	if (NSThread.isMainThread) {
		install_sms();
	}
}

__attribute__((constructor)) static void
init_sms(void)
{
	char args[4096] = {0};
	size_t length = sizeof(args) - 1;

	if (![NSProcessInfo.processInfo.processName isEqualToString:@"imagent"] ||
	    sysctlbyname("kern.bootargs", args, &length, NULL, 0) != 0) {
		return;
	}
	if (boot_arg_number(args, "munch_modem=") < 7 || boot_arg_number(args, "munch_modem_sim=") != 1 ||
	    boot_arg_number(args, "munch_modem_data=") != 1 || boot_arg_number(args, "munch_modem_sms=") != 1 ||
	    !gnss_ram_var(args)) {
		return;
	}
	sms_send_queue = dispatch_queue_create("com.hakios.sms.send", DISPATCH_QUEUE_SERIAL);
	_dyld_register_func_for_add_image(image_added);
	static dispatch_source_t poll;
	poll = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(poll, DISPATCH_TIME_NOW, NSEC_PER_SEC / 2, NSEC_PER_SEC / 10);
	dispatch_source_set_event_handler(poll, ^{
		install_sms();
		id session = sms_session;
		if (session == nil || original_incoming == NULL) {
			return;
		}
		static struct hakios_sms_disposition disposition;
		struct hakios_sms_delivery delivery = {0};
		size_t size = sizeof(delivery);

		if (sysctlbyname("kern.hakios.munch_sms_fetch", &delivery, &size, NULL, 0) == 0 && size == sizeof(delivery)) {
			if (disposition.cookie != delivery.cookie) {
				bool delivered = receive_sms(session, &delivery.pdu);
				fprintf(stderr, "munch-sms: PDU bytes %u, accepted by Messages bridge %u\n", delivery.pdu.length, delivered);
				disposition.cookie = delivery.cookie;
				disposition.result = delivered ? HAKIOS_SMS_DELIVERED : HAKIOS_SMS_REJECTED;
			}
			(void)sysctlbyname("kern.hakios.munch_sms_disposition", NULL, NULL, &disposition, sizeof(disposition));
		}
		memset_s(&delivery, sizeof(delivery), 0, sizeof(delivery));
	});
	dispatch_activate(poll);
}
