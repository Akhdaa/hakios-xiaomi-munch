/*
 * Native QMUX selection from printlndarling/hakios-thyme f5561db8bb58df6254cf0570761bdfd64f24319e.
 * SPDX-License-Identifier: APSL-2.0
 * Standalone variant of Munch's existing CallKit provider. CallKit handoff
 * follows JopangJovan/hackios-xnu-kernel-umi and dekefake/hackios-op8pro.
 */
#import <CallKit/CallKit.h>
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#import <objc/message.h>
#include "gnss_bootargs.h"
#include "munch_voice_client.h"
#include "../../xnu/files/bsd/sys/hakios.munch_commcenter.h"
#include "../../xnu/files/bsd/sys/hakios.voice.h"

typedef struct __SecTask *SecTaskRef;
extern SecTaskRef SecTaskCreateWithAuditToken(CFAllocatorRef, audit_token_t);
extern CFStringRef SecTaskCopySigningIdentifier(SecTaskRef, CFErrorRef *);
extern uint32_t SecTaskGetCodeSignStatus(SecTaskRef);

static NSString *
platform_identifier(audit_token_t token)
{
	SecTaskRef peer = SecTaskCreateWithAuditToken(kCFAllocatorDefault, token);
	if (peer == NULL) return nil;
	const uint32_t platform_binary = 0x04000000u;
	NSString *identifier = (SecTaskGetCodeSignStatus(peer) & platform_binary) != 0 ?
	    CFBridgingRelease(SecTaskCopySigningIdentifier(peer, NULL)) : nil;
	CFRelease(peer);
	return identifier;
}

typedef NSXPCListener *(*voice_listener_init)(id __attribute__((ns_consumed)), SEL,
    NSString *) __attribute__((ns_returns_retained));

static NSXPCListener *
mach_listener(NSString *name)
{
	SEL init = sel_registerName("initWithMachServiceName:");
	NSXPCListener *l = [NSXPCListener alloc];

	return [l respondsToSelector:init] ? ((voice_listener_init)objc_msgSend)(l, init, name) : nil;
}

/* The 20F66 Foundation and Security interfaces expose the peer's code signature. */
@interface NSXPCConnection (MunchVoicePeer)
- (audit_token_t)auditToken;
@end
static BOOL
voice_status(struct hakios_voice_status *status)
{
	size_t size = sizeof(*status);

	return sysctlbyname("kern.hakios.munch_voice_status", status, &size, NULL, 0) == 0 && size == sizeof(*status);
}

static void
voice_log(const char *event, int status)
{
	FILE *console = fopen("/dev/console", "w");
	if (console) {
		fprintf(console, "munch-voice: %s %d\n", event, status);
		fclose(console);
	}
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

@interface MunchCallDelegate : NSObject <CXProviderDelegate, MunchVoiceClient, NSXPCListenerDelegate>
@property (nonatomic, strong) CXProvider *provider;
@property (nonatomic, strong) CXCallController *controller;
@property (nonatomic, strong) NSUUID *requestedCall;
@property (nonatomic, strong) dispatch_queue_t control;
@property (nonatomic, strong) NSUUID *call;
@property (nonatomic) uint8_t callId;
@property (nonatomic) BOOL incoming, connected, starting;
@property (nonatomic) NSTimeInterval waitUntil;
@end

@implementation MunchCallDelegate
- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection
{
	(void)listener;
	if (![connection respondsToSelector:@selector(auditToken)]) return NO;
	if (![platform_identifier([connection auditToken]) isEqualToString:@"com.apple.mobilephone"]) return NO;
	connection.exportedInterface = [NSXPCInterface interfaceWithProtocol:@protocol(MunchVoiceClient)];
	connection.exportedObject = self;
	[connection resume];
	return YES;
}

- (void)requestStart:(CXStartCallAction *)action retries:(unsigned)retries reply:(void (^)(int))reply
{
	[self.controller requestTransaction:[[CXTransaction alloc] initWithAction:action] completion:^(NSError *error) {
		dispatch_async(dispatch_get_main_queue(), ^{
			if (error != nil && retries != 0 && [error.domain isEqualToString:CXErrorDomainRequestTransaction] &&
			    error.code == CXErrorCodeRequestTransactionErrorMaximumCallGroupsReached &&
			    [self.requestedCall isEqual:action.callUUID]) {
				dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 600 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
					if (![self.requestedCall isEqual:action.callUUID]) { reply(ECANCELED); return; }
					CXStartCallAction *retry = [[CXStartCallAction alloc] initWithCallUUID:action.callUUID handle:action.handle];
					[self requestStart:retry retries:retries - 1 reply:reply];
				});
				return;
			}
			if (error != nil && [self.requestedCall isEqual:action.callUUID]) self.requestedCall = nil;
			voice_log("CallKit start transaction status", (int)error.code);
			reply(error == nil ? 0 : EIO);
		});
	}];
}

- (void)startCall:(NSString *)dialString reply:(void (^)(int))reply
{
	dispatch_async(dispatch_get_main_queue(), ^{
		struct hakios_voice_status state;
		if (self.call || self.requestedCall || !voice_status(&state) || !state.ready || state.state != HAKIOS_VOICE_IDLE) {
			reply(EBUSY);
			return;
		}
		NSUInteger length = dialString.length;
		if (length == 0 || length > HAKIOS_VOICE_NUMBER_MAX) { reply(EINVAL); return; }
		NSUInteger first = [dialString hasPrefix:@"+"] ? 1 : 0;
		if (first == length) { reply(EINVAL); return; }
		for (NSUInteger i = first; i < length; i++) {
			unichar ch = [dialString characterAtIndex:i];
			if (ch < '0' || ch > '9') { reply(EINVAL); return; }
		}
		self.requestedCall = [NSUUID UUID];
		CXHandle *handle = [[CXHandle alloc] initWithType:CXHandleTypePhoneNumber value:dialString];
		CXStartCallAction *action = [[CXStartCallAction alloc] initWithCallUUID:self.requestedCall handle:handle];
		[self requestStart:action retries:3 reply:reply];
		NSUUID *call = self.requestedCall;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			if ([self.requestedCall isEqual:call]) self.requestedCall = nil;
		});
	});
}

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
			voice_log("CallKit reported call ended, reason", (int)reason);
			[self clearCall];
		}
		return;
	}
	if (self.call == nil && self.requestedCall == nil && state.ready && state.incoming && state.state == HAKIOS_VOICE_RINGING) {
		NSUUID *call = [NSUUID UUID];
		CXCallUpdate *update = [CXCallUpdate new];
		update.localizedCallerName = @"Incoming cellular call";
		update.supportsDTMF = NO;
		update.supportsHolding = NO;
		update.supportsGrouping = NO;
		update.supportsUngrouping = NO;
		self.call = call;
		self.callId = state.id;
		self.incoming = YES;
		[self.provider reportNewIncomingCallWithUUID:call update:update completion:^(NSError *error) {
			voice_log("CallKit incoming report status", (int)error.code);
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
			voice_log("modem call connected, incoming", self.incoming);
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
	self.requestedCall = nil;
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
	if (self.call != nil || ![self.requestedCall isEqual:action.callUUID] ||
	    action.handle.type != CXHandleTypePhoneNumber || number.length == 0 ||
	    number.length > HAKIOS_VOICE_NUMBER_MAX) {
		[action fail];
		return;
	}
	self.requestedCall = nil;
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
				[action fulfill];
				[provider reportOutgoingCallWithUUID:self.call startedConnectingAtDate:nil];
				CXCallUpdate *update = [CXCallUpdate new];
				update.remoteHandle = action.handle;
				update.supportsDTMF = NO;
				update.supportsHolding = NO;
				update.supportsGrouping = NO;
				update.supportsUngrouping = NO;
				[provider reportCallWithUUID:self.call updated:update];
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

- (void)provider:(CXProvider *)provider performSetMutedCallAction:(CXSetMutedCallAction *)action
{
	(void)provider;
	if (![self.call isEqual:action.callUUID] || !self.connected) {
		[action fail];
		return;
	}
	uint8_t callId = self.callId;
	dispatch_async(self.control, ^{
		char muted = action.muted;
		int result = voice_request(HAKIOS_VOICE_MUTE, callId, &muted, sizeof(muted));
		dispatch_async(dispatch_get_main_queue(), ^{
			if (result == 0) [action fulfill];
			else [action fail];
		});
	});
}
@end

static BOOL
start_call_provider(void)
{
	static NSXPCListener *voice_listener;
	voice_listener = mach_listener(MUNCH_VOICE_SERVICE);
	if (voice_listener == nil) {
		voice_log("CallKit provider listener unavailable", ENXIO);
		return NO;
	}
	CXProviderConfiguration *configuration = [CXProviderConfiguration new];
	configuration.maximumCallGroups = 1;
	configuration.maximumCallsPerCallGroup = 1;
	configuration.supportedHandleTypes = [NSSet setWithObject:@(CXHandleTypePhoneNumber)];
	MunchCallDelegate *delegate = [MunchCallDelegate new];
	delegate.control = dispatch_queue_create("com.hakios.munch.voice", DISPATCH_QUEUE_SERIAL);
	delegate.provider = [[CXProvider alloc] initWithConfiguration:configuration];
	delegate.controller = [CXCallController new];
	[delegate.provider setDelegate:delegate queue:dispatch_get_main_queue()];
	voice_listener.delegate = delegate;
	[voice_listener resume];
	voice_log("CallKit provider listening", 0);

	static dispatch_source_t source;
	source = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(source, DISPATCH_TIME_NOW, NSEC_PER_SEC / 2, NSEC_PER_SEC / 10);
	dispatch_source_set_event_handler(source, ^{ @autoreleasepool { [delegate poll]; } });
	dispatch_activate(source);
	return YES;
}

int
main(void)
{
	@autoreleasepool {
		char args[4096] = {0};
		size_t length = sizeof(args) - 1;
		if (sysctlbyname("kern.bootargs", args, &length, NULL, 0) ||
		    boot_arg_number(args, "munch_commcenter=") != 1 || boot_arg_number(args, "munch_modem_impl=") == 2 ||
		    boot_arg_number(args, "munch_modem_sms=") != 1 ||
		    boot_arg_number(args, "munch_modem_voice=") != 1 || !gnss_ram_var(args)) return 0;
		/* Check in while the modem starts. The kernel gates voice requests
		 * until the native profile is online, and poll will retry. */
		if (!start_call_provider()) return 1;
		dispatch_main();
	}
}
