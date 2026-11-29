/*
 * CoreTelephony compatibility service for the SDX55 port.
 * Adapted from xiongnemo/hakios-alioth. Identity is returned only to an entitled XPC peer.
 * Legacy endpoint ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/userland/src/hk_telephony.m), MIT.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <errno.h>
#include <string.h>
#include <sys/sysctl.h>
#include "gnss_bootargs.h"

extern const char *_Block_signature(void *block);

/* (in Foundation on iOS too, only not in the SDK's headers: what system daemons serve their services with) */
@interface NSXPCConnection (HKPrivate)
- (id)valueForEntitlement:(NSString *)entitlement;
@end

static NSXPCListener *
mach_listener(NSString *name)
{
	SEL init = sel_registerName("initWithMachServiceName:");
	NSXPCListener *l = [NSXPCListener alloc];

	return [l respondsToSelector:init] ? ((NSXPCListener * (*)(id, SEL, NSString *))objc_msgSend)(l, init, name) : nil;
}

/* The opt-in call and SMS clients use the registered physical SIM context. */
static BOOL radio_context;

static BOOL
modem_registered(void)
{
	int registered = 0;
	size_t size = sizeof(registered);

	return radio_context &&
	    sysctlbyname("kern.hakios.cellular_registered", &registered, &size, NULL, 0) == 0 && registered != 0;
}

static id
slot_context(void)
{
	Class c = NSClassFromString(@"CTXPCServiceSubscriptionContext");
	NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:@"6B40A11D-0000-4000-8000-000000000001"];
	SEL init = sel_registerName("initWithUUID:andSlot:");

	if (c == Nil || ![c instancesRespondToSelector:init]) {
		return nil;
	}
	BOOL present = modem_registered();
	id context = ((id (*)(id, SEL, id, long long))objc_msgSend)([c alloc], init, uuid, 1);
	((void (*)(id, SEL, BOOL))objc_msgSend)(context, sel_registerName("setIsSimPresent:"), present);
	((void (*)(id, SEL, BOOL))objc_msgSend)(context, sel_registerName("setIsSimGood:"), present);
	((void (*)(id, SEL, id))objc_msgSend)(context, sel_registerName("setUserDataPreferred:"), @YES);
	((void (*)(id, SEL, id))objc_msgSend)(context, sel_registerName("setUserDefaultVoice:"), @YES);
	return context;
}

static id
slot_info(void)
{
	id context = slot_context();
	id info = context ? [NSClassFromString(@"CTXPCServiceSubscriptionInfo") new] : nil;

	if (info != nil) {
		((void (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("setSubscriptions:"), @[ context ]);
		((void (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("setSubscriptionsInUse:"), @[ context ]);
		((void (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("setSubscriptionsValid:"), @[ context ]);
	}
	return info;
}

/*
 * (round 43: About showed the IMEI; the Cellular pane stayed empty -- Settings asked getActiveContexts:, answered
 * nil.) The active contexts: the one slot as a context too (CTXPCContextInfo: our UUID, no account, slot 1), the
 * preferred one for data and voice.
 */
static id
slot_contexts(void)
{
	static id contexts;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		Class ci = NSClassFromString(@"CTXPCContextInfo"), cs = NSClassFromString(@"CTXPCContexts");
		SEL init = sel_registerName("initWithUUID:andAccountID:andSlot:");
		id context = slot_context();
		NSUUID *uuid = context ? ((NSUUID * (*)(id, SEL))objc_msgSend)(context, sel_registerName("uuid")) : nil;
		id info;

		if (ci == Nil || cs == Nil || uuid == nil || ![ci instancesRespondToSelector:init]) {
			return;
		}
		info = ((id (*)(id, SEL, id, id, long long))objc_msgSend)([ci alloc], init, uuid, @"", 1);
		contexts = [cs new];
		((void (*)(id, SEL, id))objc_msgSend)(contexts, sel_registerName("setSubscriptions:"), info ? @[ info ] : @[]);
		((void (*)(id, SEL, id))objc_msgSend)(contexts, sel_registerName("setDataPreferred:"), uuid);
		((void (*)(id, SEL, id))objc_msgSend)(contexts, sel_registerName("setVoicePreferred:"), uuid);
	});
	return contexts;
}

/* the IMEI the modem gave the kernel, or nil (no modem session, not read yet) */
static NSString *
modem_imei(void)
{
	char imei[16] = {0};
	size_t n = sizeof(imei) - 1;
	NSString *identity = nil;

	if (sysctlbyname("kern.hakios.munch_imei", imei, &n, NULL, 0) == 0 && n == sizeof(imei) - 1) {
		identity = [[NSString alloc] initWithBytes:imei length:n encoding:NSASCIIStringEncoding];
	}
	memset_s(imei, sizeof(imei), 0, sizeof(imei));
	return identity;
}

static NSString *
class_named(const char *type)
{
	/* an extended type: @"ClassName" (or @"ClassName<Protocol>") */
	const char *a = strchr(type, '"'), *b = a ? strpbrk(a + 1, "\"<") : NULL;

	return a && b ? [[NSString alloc] initWithBytes:a + 1 length:(NSUInteger)(b - a - 1) encoding:NSUTF8StringEncoding] : nil;
}

/*
 * (2026-11-14, round 69: the Cellular pane stayed empty) Settings' last questions there, both answered ENXIO until
 * now -- and SettingsCellularUI logs "Embedded SIM config error: %@" / "Error with checking setup eSIM: %@" / "No
 * cellular plans shown". The true answers are a plain NO with no error: this phone has a SIM slot and no eSIM, and
 * there is no eSIM to set up.
 */
static BOOL
plain_no(NSString *name)
{
	return [name isEqualToString:@"isEmbeddedSIMOnlyConfig:"] || [name isEqualToString:@"needToLaunchSetUpeSIMWithCompletion:"];
}

@interface HKAnswer : NSObject
@property (nonatomic) BOOL identity;    /* the client may have the IMEI */
@property (nonatomic) BOOL plain;       /* the plan service: empty collections, NO, and no error */
@property (nonatomic, unsafe_unretained) Protocol *proto;
@end

@implementation HKAnswer

static const char *
types_for(Protocol *p, SEL selector)
{
	struct objc_method_description d = protocol_getMethodDescription(p, selector, YES, YES);

	if (d.types == NULL) {
		d = protocol_getMethodDescription(p, selector, NO, YES);
	}
	return d.types;
}

- (BOOL)respondsToSelector:(SEL)selector
{
	return [super respondsToSelector:selector] || types_for(self.proto, selector) != NULL;
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector
{
	NSMethodSignature *s = [super methodSignatureForSelector:selector];
	const char *types;

	if (s != nil) {
		return s;
	}
	types = types_for(self.proto, selector);
	return types ? [NSMethodSignature signatureWithObjCTypes:types] : nil;
}

/* the equipment information: one entry (slot 1) with the IMEI */
- (id)equipmentInfo:(NSString *)imei
{
	id info = [NSClassFromString(@"CTMobileEquipmentInfo") new];

	if (info == nil) {
		return nil;
	}
	((void (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("setIMEI:"), imei);
	if ([info respondsToSelector:sel_registerName("setSlotId:")]) {
		((void (*)(id, SEL, long long))objc_msgSend)(info, sel_registerName("setSlotId:"), 1);
	}
	return info;
}

/*
 * The class names of the arguments of the `which`-th block of a method, from the protocol's EXTENDED type encoding
 * (round 40: a reply block's own signature has a bare "@" for each object, so the equipment list was never
 * recognised): ... @?<v@?@"CTMobileEquipmentInfoList"@"NSError"> ... -> [CTMobileEquipmentInfoList, NSError];
 * "" for an argument that is not a named object.
 */
extern const char *_protocol_getMethodTypeEncoding(Protocol *p, SEL selector, BOOL required, BOOL instance);

static NSArray<NSString *> *
block_classes(Protocol *proto, SEL selector, unsigned which)
{
	const char *ext = _protocol_getMethodTypeEncoding(proto, selector, YES, YES), *p;
	NSMutableArray<NSString *> *out = [NSMutableArray array];
	int arg = -1;

	if (ext == NULL) {
		ext = _protocol_getMethodTypeEncoding(proto, selector, NO, YES);
	}
	if (ext == NULL) {
		return nil;
	}
	p = ext;
	for (unsigned k = 0;; k++) {
		p = strstr(p, "@?<");
		if (p == NULL) {
			return nil;
		}
		if (k == which) {
			break;
		}
		p += 3;
	}
	p += 3;
	while (*p != 0 && *p != '>') {
		const char *q = p;
		NSString *cls = @"";

		while (*q != 0 && strchr("rnNoORVA", *q) != NULL) {
			q++;
		}
		if (q[0] == '@' && q[1] == '"') {
			const char *e = strchr(q + 2, '"'), *lt;

			if (e == NULL) {
				break;
			}
			lt = memchr(q + 2, '<', (size_t)(e - q - 2));
			cls = [[NSString alloc] initWithBytes:q + 2 length:(NSUInteger)((lt ? lt : e) - q - 2)
			    encoding:NSUTF8StringEncoding] ?: @"";
			p = e + 1;
		} else if (q[0] == '@' && q[1] == '?') {
			p = q + 2;
			if (*p == '<') {
				int depth = 1;

				for (p++; *p != 0 && depth > 0; p++) {
					depth += *p == '<' ? 1 : *p == '>' ? -1 : 0;
				}
			}
		} else if (*q == '{' || *q == '(' || *q == '[') {
			char open = *q, close = open == '{' ? '}' : open == '(' ? ')' : ']';
			int depth = 0;

			p = q;
			do {
				depth += *p == open ? 1 : *p == close ? -1 : 0;
				p++;
			} while (*p != 0 && depth > 0);
		} else if (*q == '^') {
			p = q + 1;
			if (p[0] == '@' && p[1] == '"') {
				const char *e = strchr(p + 2, '"');

				p = e ? e + 1 : p + 1;
			} else if (*p != 0) {
				p++;
			}
		} else {
			p = *q ? q + 1 : q;
		}
		while (*p >= '0' && *p <= '9') {
			p++;
		}
		if (arg >= 1) {
			[out addObject:cls];
		}
		arg++;
	}
	return out;
}

/* a reply block called with what its signature asks for */
- (void)answer:(id)block for:(NSString *)name which:(unsigned)which
{
	NSArray<NSString *> *classes = block_classes(self.proto, NSSelectorFromString(name), which);
	const char *signature = _Block_signature((__bridge void *)block);
	NSMethodSignature *s;
	NSInvocation *call;
	BOOL gave = NO, gave_slot = NO, plain = self.plain || plain_no(name);
	NSString *imei = nil;
	NSError *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:ENXIO userInfo:nil];

	if (signature == NULL || (s = [NSMethodSignature signatureWithObjCTypes:signature]) == nil) {
		return;
	}
	call = [NSInvocation invocationWithMethodSignature:s];
	call.target = block;
	/* (the arguments start zeroed; objects are set where a class is named) */
	for (NSUInteger i = 1; i < s.numberOfArguments; i++) {
		const char *type = [s getArgumentTypeAtIndex:i];
		NSString *cls = type[0] != '@' ? nil : i - 1 < classes.count && classes[i - 1].length ? classes[i - 1] :
		    class_named(type);
		__unsafe_unretained id value = nil;
		if (type[0] == '@') {
			[call setArgument:&value atIndex:(NSInteger)i];
		} else {
			NSUInteger size = 0;
			NSGetSizeAndAlignment(type, &size, NULL);
			NSMutableData *zero = [NSMutableData dataWithLength:size];
			[call setArgument:zero.mutableBytes atIndex:(NSInteger)i];
		}
		id keep = nil;          /* (strong, to the end of this argument: round 41 crashed on a list freed too soon) */

		if ([cls isEqualToString:@"CTMobileEquipmentInfoList"] || [cls isEqualToString:@"CTMobileEquipmentInfo"]) {
			if (!self.identity) {
				continue;
			}
			imei = imei ?: modem_imei();
			if (imei == nil) {
				continue;
			}
			id info = [self equipmentInfo:imei];

			if ([cls isEqualToString:@"CTMobileEquipmentInfoList"]) {
				id list = [NSClassFromString(@"CTMobileEquipmentInfoList") new];

				((void (*)(id, SEL, id))objc_msgSend)(list, sel_registerName("setMeInfoList:"), info ? @[ info ] : @[]);
				keep = list;
			} else {
				keep = info;
			}
			value = keep;
			[call retainArguments];
			gave = value != nil;
			[call setArgument:&value atIndex:(NSInteger)i];
		} else if (radio_context && [cls isEqualToString:@"NSString"] &&
		    ([name hasPrefix:@"getOperatorName:"] || [name hasPrefix:@"getLocalizedOperatorName:"])) {
			char carrier[40] = {0};
			size_t size = sizeof(carrier) - 1;
			if (modem_registered() && sysctlbyname("kern.hakios.cellular_operator", carrier, &size, NULL, 0) == 0) {
				keep = [NSString stringWithUTF8String:carrier];
			}
			value = keep;
			[call retainArguments];
			[call setArgument:&value atIndex:(NSInteger)i];
			gave_slot = keep != nil;
		} else if (([cls isEqualToString:@"CTXPCServiceSubscriptionContext"] ||
		    [cls isEqualToString:@"CTXPCServiceSubscriptionInfo"] || [cls isEqualToString:@"CTXPCContexts"] ||
		    ([cls isEqualToString:@"NSString"] && [name hasPrefix:@"getSIMStatus:"]))) {
			keep = [cls isEqualToString:@"CTXPCServiceSubscriptionInfo"] ? slot_info() :
			    [cls isEqualToString:@"CTXPCContexts"] ? slot_contexts() :
			    [cls isEqualToString:@"NSString"] ? (modem_registered() ? @"kCTSIMSupportSIMStatusReady" :
			    @"kCTSIMSupportSIMStatusNotInserted") : slot_context();
			value = keep;
			[call retainArguments];
			[call setArgument:&value atIndex:(NSInteger)i];
			gave_slot = keep != nil;
		} else if (self.plain && ([cls isEqualToString:@"NSArray"] || [cls isEqualToString:@"NSDictionary"] ||
		    [cls isEqualToString:@"NSSet"])) {
			/* (no plans: an empty list, not none) */
			keep = [cls isEqualToString:@"NSArray"] ? @[] : [cls isEqualToString:@"NSDictionary"] ? @{} : [NSSet set];
			value = keep;
			[call retainArguments];
			[call setArgument:&value atIndex:(NSInteger)i];
		} else if ([cls isEqualToString:@"NSError"] && !gave && !gave_slot && !plain) {
			value = error;
			[call setArgument:&value atIndex:(NSInteger)i];
		}
	}
	[call retainArguments];
	[call invoke];
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
	NSMethodSignature *s = invocation.methodSignature;
	NSString *name = NSStringFromSelector(invocation.selector);
	for (NSUInteger i = 2, blocks = 0; i < s.numberOfArguments; i++) {
		if (strncmp([s getArgumentTypeAtIndex:i], "@?", 2) == 0) {
			__unsafe_unretained id block = nil;

			[invocation getArgument:&block atIndex:(NSInteger)i];
			if (block != nil) {
				[self answer:block for:name which:(unsigned)blocks];
			}
			blocks++;
		}
	}
}

@end

@interface HKListener : NSObject <NSXPCListenerDelegate>
@property (nonatomic, unsafe_unretained) Protocol *proto;
@property (nonatomic) BOOL plain;
@end

@implementation HKListener

static BOOL
has_identity(NSXPCConnection *c)
{
	if (![c respondsToSelector:@selector(valueForEntitlement:)]) {
		return NO;
	}
	id fine = [c valueForEntitlement:@"com.apple.CommCenter.fine-grained"];
	id get = [c valueForEntitlement:@"com.apple.coretelephony.Identity.get"];

	return ([fine isKindOfClass:NSArray.class] && [fine containsObject:@"identity"]) ||
	    ([get isKindOfClass:NSNumber.class] && [get boolValue]);
}

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)c
{
	(void)listener;
	if (self.proto == nil) {
		return NO;
	}
	HKAnswer *answer = [HKAnswer new];
	answer.identity = !self.plain && has_identity(c);
	answer.proto = self.proto;
	answer.plain = self.plain;
	c.exportedInterface = [NSXPCInterface interfaceWithProtocol:self.proto];
	c.exportedObject = answer;
	[c resume];
	return YES;
}

@end


/*
 * Legacy CTServerConnection uses raw XPC. Preferences receives the radio
 * property reply and empty replies for unknown requests. Other peers receive
 * a connection error so SpringBoard can continue its existing fallback.
 */
typedef void *hk_xpc_t;
extern const char _xpc_type_dictionary, _xpc_type_connection, _xpc_error_connection_invalid;
extern const void *xpc_get_type(hk_xpc_t);
extern hk_xpc_t xpc_connection_create_mach_service(const char *, dispatch_queue_t, uint64_t);
extern void xpc_connection_set_target_queue(hk_xpc_t, dispatch_queue_t);
extern void xpc_connection_set_event_handler(hk_xpc_t, void (^)(hk_xpc_t));
extern void xpc_connection_resume(hk_xpc_t);
extern void xpc_connection_send_message(hk_xpc_t, hk_xpc_t);
extern pid_t xpc_connection_get_pid(hk_xpc_t);
extern void xpc_connection_cancel(hk_xpc_t);
extern hk_xpc_t xpc_dictionary_create_reply(hk_xpc_t);
extern const char *xpc_dictionary_get_string(hk_xpc_t, const char *);
extern hk_xpc_t xpc_dictionary_get_value(hk_xpc_t, const char *);
extern void xpc_dictionary_set_bool(hk_xpc_t, const char *, bool);
extern hk_xpc_t xpc_retain(hk_xpc_t);
extern void xpc_release(hk_xpc_t);
extern int proc_name(int pid, void *buffer, uint32_t size);

static void
old_request(hk_xpc_t peer, hk_xpc_t message)
{
	if (xpc_get_type(message) != &_xpc_type_dictionary) {
		return;
	}
	hk_xpc_t reply = xpc_dictionary_create_reply(message);
	if (reply == NULL) {
		return;
	}
	const char *request = xpc_dictionary_get_string(message, "kRequest");

	if (request != NULL && strcmp(request, "kRadioModuleGetProperty") == 0 &&
	    xpc_dictionary_get_value(message, "kRadioModuleIsDead") != NULL) {
		xpc_dictionary_set_bool(reply, "kRadioModuleIsDead", false);
	}
	xpc_connection_send_message(peer, reply);
	xpc_release(reply);
}

static void
old_service(void)
{
	const uint64_t listener_flag = 1;
	hk_xpc_t listener = xpc_connection_create_mach_service("com.apple.commcenter.xpc",
	    dispatch_get_main_queue(), listener_flag);

	if (listener == NULL) {
		return;
	}
	xpc_connection_set_event_handler(listener, ^(hk_xpc_t peer) {
		char who[64] = "";

		if (xpc_get_type(peer) != &_xpc_type_connection) {
			return;
		}
		xpc_connection_set_target_queue(peer, dispatch_get_main_queue());
		proc_name(xpc_connection_get_pid(peer), who, sizeof(who));
		if (strcmp(who, "Preferences") != 0) {
			xpc_connection_set_event_handler(peer, ^(__unused hk_xpc_t event) {});
			xpc_connection_resume(peer);
			xpc_connection_cancel(peer);
			return;
		}
		xpc_retain(peer);
		xpc_connection_set_event_handler(peer, ^(hk_xpc_t message) {
			if (message == &_xpc_error_connection_invalid) {
				xpc_release(peer);
				return;
			}
			old_request(peer, message);
		});
		xpc_connection_resume(peer);
	});
	xpc_connection_resume(listener);
}

#if HAKIOS_MUNCH_VOICE
/*
 * Licensed under the Apple Public Source License 2.0, see LICENSE.APSL.
 * dekefake/hackios-op8pro 37f3812: publish the compatibility daemon as the
 * CallKit telephony provider, with CS call state and control from the X55.
 */
#import <CallKit/CallKit.h>
#include "../../xnu/files/bsd/sys/hakios.voice.h"

static BOOL
voice_status(struct hakios_voice_status *status)
{
	size_t size = sizeof(*status);

	return sysctlbyname("kern.hakios.munch_voice_status", status, &size, NULL, 0) == 0 && size == sizeof(*status);
}

static int
voice_request(uint8_t operation, uint8_t id, const char *number, size_t length)
{
	struct hakios_voice_request request = { .operation = operation, .id = id, .length = (uint8_t)length };

	if (length > sizeof(request.number)) {
		return EINVAL;
	}
	if (length != 0) {
		memcpy(request.number, number, length);
	}
	int result = sysctlbyname("kern.hakios.munch_voice_request", NULL, NULL, &request, sizeof(request)) == 0 ? 0 : errno;
	memset_s(&request, sizeof(request), 0, sizeof(request));
	return result;
}

@interface HKCallDelegate : NSObject <CXProviderDelegate>
@property (nonatomic, strong) CXProvider *provider;
@property (nonatomic, strong) dispatch_queue_t control;
@property (nonatomic, strong) NSUUID *call;
@property (nonatomic) uint8_t callId;
@property (nonatomic) BOOL incoming, connected, starting;
@property (nonatomic) NSTimeInterval waitUntil;
@end

@implementation HKCallDelegate
- (void)clearCall
{
	self.call = nil;
	self.callId = 0;
	self.incoming = self.connected = self.starting = NO;
	self.waitUntil = 0;
}

- (void)poll
{
	struct hakios_voice_status state;
	if (self.starting || !voice_status(&state)) {
		return;
	}
	if (state.state == HAKIOS_VOICE_IDLE || (self.call && self.incoming != (BOOL)state.incoming)) {
		if (self.call && NSProcessInfo.processInfo.systemUptime >= self.waitUntil) {
			CXCallEndedReason reason = self.connected ? CXCallEndedReasonRemoteEnded :
			    self.incoming ? CXCallEndedReasonUnanswered : CXCallEndedReasonFailed;
			[self.provider reportCallWithUUID:self.call endedAtDate:nil reason:reason];
			[self clearCall];
		}
		return;
	}
	if (self.call == nil && state.ready && state.incoming && state.state == HAKIOS_VOICE_RINGING) {
		NSUUID *call = [NSUUID UUID];
		CXCallUpdate *update = [CXCallUpdate new];
		update.localizedCallerName = @"Incoming cellular call";
		self.call = call;
		self.callId = state.id;
		self.incoming = YES;
		[self.provider reportNewIncomingCallWithUUID:call update:update completion:^(NSError *error) {
			if (error != nil) {
				dispatch_async(dispatch_get_main_queue(), ^{
					if ([self.call isEqual:call]) {
						[self clearCall];
						dispatch_async(self.control, ^{
							(void)voice_request(HAKIOS_VOICE_END, state.id, NULL, 0);
						});
					}
				});
			}
		}];
	}
	if (self.call != nil && self.incoming == (BOOL)state.incoming) {
		self.callId = state.id;
		self.waitUntil = 0;
		if (!self.connected && state.state == HAKIOS_VOICE_CONNECTED) {
			self.connected = YES;
			if (!self.incoming) {
				[self.provider reportOutgoingCallWithUUID:self.call connectedAtDate:nil];
			}
		}
	}
}

- (void)providerDidReset:(CXProvider *)provider
{
	(void)provider;
	BOOL hadCall = self.call != nil;
	[self clearCall];
	if (hadCall) {
		dispatch_async(self.control, ^{
			struct hakios_voice_status status;
			if (voice_status(&status) && status.state != HAKIOS_VOICE_IDLE) {
				(void)voice_request(HAKIOS_VOICE_END, status.id, NULL, 0);
			}
		});
	}
}

- (void)provider:(CXProvider *)provider performStartCallAction:(CXStartCallAction *)action
{
	NSData *number = [action.handle.value dataUsingEncoding:NSASCIIStringEncoding];
	if (self.call != nil || action.handle.type != CXHandleTypePhoneNumber || number.length == 0 ||
	    number.length > HAKIOS_VOICE_NUMBER_MAX) {
		[action fail];
		return;
	}
	self.call = action.callUUID;
	self.starting = YES;
	dispatch_async(self.control, ^{
		int error = voice_request(HAKIOS_VOICE_DIAL, 0, number.bytes, number.length);
		dispatch_async(dispatch_get_main_queue(), ^{
			if (![self.call isEqual:action.callUUID]) {
				[action fail];
				return;
			}
			self.starting = NO;
			if (error == 0 || error == EINPROGRESS) {
				self.waitUntil = NSProcessInfo.processInfo.systemUptime + 8;
				[provider reportOutgoingCallWithUUID:self.call startedConnectingAtDate:nil];
				[action fulfill];
			} else {
				[self clearCall];
				[action fail];
			}
		});
	});
}

- (void)performControl:(CXCallAction *)action operation:(uint8_t)operation
{
	if (![self.call isEqual:action.callUUID]) {
		[action fail];
		return;
	}
	uint8_t callId = self.callId;
	BOOL incoming = self.incoming;
	dispatch_async(self.control, ^{
		struct hakios_voice_status state;
		int error = ENOTCONN;
		if (voice_status(&state) && state.incoming == (uint8_t)incoming &&
		    (callId == 0 || callId == state.id) && state.state != HAKIOS_VOICE_IDLE) {
			error = voice_request(operation, state.id, NULL, 0);
		} else if (operation == HAKIOS_VOICE_END && voice_status(&state) && state.state == HAKIOS_VOICE_IDLE) {
			error = 0;
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			if (error != 0) {
				[action fail];
			} else {
				[action fulfill];
				if (operation == HAKIOS_VOICE_END && [self.call isEqual:action.callUUID]) {
					[self clearCall];
				}
			}
		});
	});
}

- (void)provider:(CXProvider *)provider performAnswerCallAction:(CXAnswerCallAction *)action
{
	(void)provider;
	[self performControl:action operation:HAKIOS_VOICE_ANSWER];
}

- (void)provider:(CXProvider *)provider performEndCallAction:(CXEndCallAction *)action
{
	(void)provider;
	[self performControl:action operation:HAKIOS_VOICE_END];
}
@end

static void
start_call_provider(BOOL enabled)
{
	if (!enabled) {
		return;
	}
	CXProviderConfiguration *configuration = [CXProviderConfiguration new];
	configuration.maximumCallGroups = 1;
	configuration.maximumCallsPerCallGroup = 1;
	configuration.supportedHandleTypes = [NSSet setWithObject:@(CXHandleTypePhoneNumber)];
	HKCallDelegate *delegate = [HKCallDelegate new];
	delegate.control = dispatch_queue_create("com.hakios.telephony.voice", DISPATCH_QUEUE_SERIAL);
	delegate.provider = [[CXProvider alloc] initWithConfiguration:configuration];
	[delegate.provider setDelegate:delegate queue:dispatch_get_main_queue()];

	static dispatch_source_t source;
	source = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(source, DISPATCH_TIME_NOW, NSEC_PER_SEC / 2, NSEC_PER_SEC / 10);
	dispatch_source_set_event_handler(source, ^{ [delegate poll]; });
	dispatch_activate(source);
}
#endif

int
main(void)
{
	@autoreleasepool {
		__attribute__((objc_precise_lifetime)) HKListener *core = [HKListener new];
		__attribute__((objc_precise_lifetime)) HKListener *plans = [HKListener new];
		__attribute__((objc_precise_lifetime)) NSXPCListener *core_listener = mach_listener(@"com.apple.commcenter.coretelephony.xpc");
		__attribute__((objc_precise_lifetime)) NSXPCListener *plan_listener = mach_listener(@"com.apple.CellularPlanDaemon.xpc");

		(void)dlopen("/System/Library/Frameworks/CoreTelephony.framework/CoreTelephony", RTLD_LAZY);
		core.proto = NSProtocolFromString(@"CTXPCServiceInterface");
		if (core.proto == nil || core_listener == nil) {
			return 1;
		}
		(void)dlopen("/System/Library/PrivateFrameworks/CellularPlanManager.framework/CellularPlanManager", RTLD_LAZY);
		plans.proto = NSProtocolFromString(@"CTCellularPlanClient");
		plans.plain = YES;

		char args[4096] = {0};
		size_t length = sizeof(args) - 1;
		BOOL have_args = sysctlbyname("kern.bootargs", args, &length, NULL, 0) == 0;
		BOOL voice = have_args && boot_arg_number(args, "munch_modem_voice=") == 1;
		radio_context = voice || (have_args && boot_arg_number(args, "munch_modem_sms=") == 1);

		core_listener.delegate = core;
		plan_listener.delegate = plans;
		[core_listener resume];
		[plan_listener resume];
		if (have_args && boot_arg_number(args, "tel_old=") == 1) {
			old_service();
		}
#if HAKIOS_MUNCH_VOICE
		start_call_provider(voice);
#endif
		[NSRunLoop.mainRunLoop run];
	}
	return 0;
}
