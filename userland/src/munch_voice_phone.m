/*
 * Native QMUX selection from printlndarling/hakios-thyme f5561db8bb58df6254cf0570761bdfd64f24319e.
 * SPDX-License-Identifier: MIT
 * iOS 16.5 keypad selectors from JopangJovan/hackios-xnu-kernel-umi,
 * umi_voice_phone.m. The Munch telephony provider owns CallKit and the modem.
 */
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include "gnss_bootargs.h"
#include "munch_voice_client.h"
#include "../../xnu/files/bsd/sys/hakios.voice.h"

@interface UIViewController (MunchDialer)
- (id)dialerView;
@end

@interface UIView (MunchDialerView)
- (UIView *)lcdView;
- (UIControl *)callButton;
- (NSString *)text;
@end

@interface NSObject (MunchRecentCall)
- (NSString *)serviceProvider;
- (NSInteger)mediaType;
- (NSInteger)handleType;
- (NSSet *)validRemoteParticipantHandles;
- (NSString *)callerId;
@end

typedef NSXPCConnection *(*voice_connection_init)(id __attribute__((ns_consumed)), SEL, NSString *,
    NSUInteger) __attribute__((ns_returns_retained));

static void (*stock_dial)(UIViewController *, SEL, UIControl *);
static void (*stock_update)(UIViewController *, SEL, id);
static void (*stock_redial)(id, SEL, id);

static NSString *
dialable_number(NSString *text)
{
	if (![text isKindOfClass:NSString.class]) return nil;

	NSCharacterSet *spacing = [NSCharacterSet characterSetWithCharactersInString:
	    @" ()-\u00a0\u2007\u202f\u200e\u200f\u202a\u202b\u202c\u202d\u202e\u2066\u2067\u2068\u2069"];
	NSString *digits = [[text componentsSeparatedByCharactersInSet:spacing] componentsJoinedByString:@""];
	NSUInteger count = digits.length;
	if (count == 0 || count > HAKIOS_VOICE_NUMBER_MAX) return nil;
	NSUInteger first = [digits hasPrefix:@"+"] ? 1 : 0;
	for (NSUInteger i = first; i < count; i++) {
		unichar ch = [digits characterAtIndex:i];
		if (ch < '0' || ch > '9') return nil;
	}
	return count > first ? digits : nil;
}

static NSString *
dial_string(UIViewController *controller)
{
	UIView *lcd = [[controller dialerView] lcdView];
	return [lcd respondsToSelector:@selector(text)] ? dialable_number([lcd text]) : nil;
}

static void
show_failure(UIViewController *controller, int status)
{
	if (status == 0 || !controller.viewIfLoaded.window || controller.presentedViewController) return;
	UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Call unavailable"
	    message:@"The modem could not start this call." preferredStyle:UIAlertControllerStyleAlert];
	[alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
	[controller presentViewController:alert animated:YES completion:nil];
}

static void
start_phone_call(UIViewController *controller, NSString *digits)
{
	SEL init = sel_registerName("initWithMachServiceName:options:");
	NSXPCConnection *connection = [NSXPCConnection alloc];
	if (![connection respondsToSelector:init]) {
		show_failure(controller, ENOSYS);
		return;
	}
	connection = ((voice_connection_init)objc_msgSend)(connection, init, MUNCH_VOICE_SERVICE, 0);
	if (connection == nil) {
		show_failure(controller, ENXIO);
		return;
	}
	connection.remoteObjectInterface = [NSXPCInterface interfaceWithProtocol:@protocol(MunchVoiceClient)];
	[connection resume];
	__weak UIViewController *presenter = controller;
	void (^complete)(int) = ^(int result) {
		[connection invalidate];
		dispatch_async(dispatch_get_main_queue(), ^{ show_failure(presenter, result); });
	};
	id<MunchVoiceClient> proxy = [connection remoteObjectProxyWithErrorHandler:^(__unused NSError *error) { complete(ENXIO); }];
	[proxy startCall:digits reply:complete];
}

static void
dial_button(UIViewController *controller, SEL cmd, UIControl *sender)
{
	NSString *digits = dial_string(controller);
	if (digits && sender && sender == [[controller dialerView] callButton] && controller.viewIfLoaded.window) {
		start_phone_call(controller, digits);
		return;
	}
	stock_dial(controller, cmd, sender);
}

/* The private CallHistory values and Recents selector are the 20F66 UMI ones. */
static void
redial_recent_call(id controller, SEL cmd, id call)
{
	const NSInteger audio = 1, phone_number = 2;
	if (NSThread.isMainThread && [call isKindOfClass:NSClassFromString(@"CHRecentCall")] &&
	    [call mediaType] == audio && [call handleType] == phone_number &&
	    [[call validRemoteParticipantHandles] count] <= 1) {
		NSString *provider = [call serviceProvider];
		if ([provider isEqualToString:@"com.apple.mobilephone"] || [provider isEqualToString:@"com.apple.Telephony"]) {
			NSString *digits = dialable_number([call callerId]);
			for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
				if (!digits || ![scene isKindOfClass:UIWindowScene.class] ||
				    scene.activationState != UISceneActivationStateForegroundActive) continue;
				UIWindow *window = ((UIWindowScene *)scene).keyWindow;
				UIViewController *presenter = window.rootViewController;
				if (window && !window.hidden && presenter.viewIfLoaded.window) {
					start_phone_call(presenter, digits);
					return;
				}
			}
		}
	}
	stock_redial(controller, cmd, call);
}

static void
update_button(UIViewController *controller, SEL cmd, id sender)
{
	stock_update(controller, cmd, sender);
	if (dial_string(controller) != nil) {
		[[[controller dialerView] callButton] setEnabled:YES];
	}
}

static BOOL
visual_voicemail(__unused id phone, __unused SEL cmd)
{
	return NO;
}

__attribute__((constructor)) static void
install_voice_phone(void)
{
	char args[4096] = {0};
	size_t size = sizeof(args) - 1;

	if (strcmp(getprogname(), "MobilePhone") != 0 || sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 ||
	    (boot_arg_number(args, "munch_modem_impl=") == 2 && boot_arg_number(args, "munch_commcenter=") == 1) ||
	    boot_arg_number(args, "munch_modem=") < 7 || boot_arg_number(args, "munch_modem_sim=") != 1 ||
	    boot_arg_number(args, "munch_modem_data=") != 1 || boot_arg_number(args, "munch_modem_sms=") != 1 ||
	    boot_arg_number(args, "munch_modem_voice=") != 1 || !gnss_ram_var(args)) {
		return;
	}
	Class phone = objc_lookUpClass("MobilePhoneApplication");
	SEL voicemail = sel_registerName("showsPhoneVoicemail");
	Method vvm = class_getInstanceMethod(phone, voicemail);
	if (vvm && method_getNumberOfArguments(vvm) == 2) {
		class_replaceMethod(phone, voicemail, (IMP)visual_voicemail, method_getTypeEncoding(vvm));
	}
	BOOL native = boot_arg_number(args, "munch_commcenter=") == 1;
	dispatch_async(dispatch_get_main_queue(), ^{
		if (native) {
			Class recents = NSClassFromString(@"PHRecentsController");
			SEL redial = sel_registerName("performDialRequestForRecentCall:");
			Method method = class_getInstanceMethod(recents, redial);
			if (method && method_getNumberOfArguments(method) == 3) {
				stock_redial = (void *)method_getImplementation(method);
				class_replaceMethod(recents, redial, (IMP)redial_recent_call, method_getTypeEncoding(method));
			}
		}
		Class dialer = NSClassFromString(@"DialerController");
		SEL dial = sel_registerName("_callButtonPressed:"), update = sel_registerName("_updateCallButtonEnabledState:");
		Method press = class_getInstanceMethod(dialer, dial), refresh = class_getInstanceMethod(dialer, update);
		if (!press || !refresh || method_getNumberOfArguments(press) != 3 || method_getNumberOfArguments(refresh) != 3) {
			fputs("munch-phone: keypad selectors unavailable\n", stderr);
			return;
		}
		stock_dial = (void *)method_getImplementation(press);
		stock_update = (void *)method_getImplementation(refresh);
		class_replaceMethod(dialer, dial, (IMP)dial_button, method_getTypeEncoding(press));
		class_replaceMethod(dialer, update, (IMP)update_button, method_getTypeEncoding(refresh));
		fputs("munch-phone: keypad connected to CallKit provider\n", stderr);
	});
}
