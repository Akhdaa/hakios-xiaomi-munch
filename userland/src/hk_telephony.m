/*
 * CoreTelephony compatibility service for the SDX55 port.
 * Adapted from xiongnemo/hakios-alioth. Identity is returned only to an entitled XPC peer.
 * iOS 16.5 SIM state projection follows JopangJovan/hackios-xnu-kernel-umi (MIT).
 * Dual SIM and Cellular state follow the 20F66 protocol metadata and the UMI state bridge.
 * Internet PDP projection follows JopangJovan/hackios-xnu-kernel-umi (MIT).
 * Legacy endpoint ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/userland/src/hk_telephony.m), MIT.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "gnss_bootargs.h"
#include "munch_cell_state.h"
#import <Security/Security.h>

extern NSString *const kCTSIMSupportSIMStatusReady;
extern NSString *const kCTSIMSupportSIMStatusNotReady;
extern NSString *const kCTSIMSupportSIMStatusNotInserted;
extern NSString *const kCTSIMSupportSIMStatusInserted;
extern NSString *const kCTSIMSupportSIMStatusPINLocked;
extern NSString *const kCTSIMSupportSIMStatusPUKLocked;
extern NSString *const kCTSIMSupportSIMStatusMemoryFailure;

extern const char *_Block_signature(void *block);
extern int proc_name(int pid, void *buffer, uint32_t size);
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
static BOOL radio_context, sim_profile;

static BOOL
modem_registered(void)
{
	int registered = 0;
	size_t size = sizeof(registered);

	return radio_context &&
	    sysctlbyname("kern.hakios.cellular_registered", &registered, &size, NULL, 0) == 0 && registered != 0;
}

@interface CTDataStatus : NSObject
- (void)setAttached:(BOOL)value;
- (void)setDataSim:(BOOL)value;
- (void)setCellularDataPossible:(BOOL)value;
- (void)setActiveContexts:(unsigned)value;
- (void)setTotalActiveContexts:(unsigned)value;
@end

@interface CTDataConnectionStatus : NSObject
- (void)setPdp:(NSNumber *)value;
- (void)setState:(int)value;
- (void)setInterfaceName:(NSString *)value;
- (void)setIpFamily:(int)value;
- (void)setSuspended:(BOOL)value;
- (void)setPublicNetAllowed:(BOOL)value;
@end

static BOOL data_profile;
static BOOL data_ipv6;

struct hk_cell_snapshot {
	struct munch_cell_state cell;
	BOOL live;
};

static struct hk_cell_snapshot cell_snapshot;


static BOOL
en1_address_present(void)
{
	struct ifaddrs *list;
	BOOL present = NO;

	if (getifaddrs(&list) != 0) {
		return NO;
	}
	for (const struct ifaddrs *a = list; a != NULL && !present; a = a->ifa_next) {
		if (a->ifa_addr == NULL || !(a->ifa_flags & IFF_UP) || strcmp(a->ifa_name, "en1") != 0) {
			continue;
		}
		if (!data_ipv6 && a->ifa_addr->sa_family == AF_INET) {
			present = ((const struct sockaddr_in *)a->ifa_addr)->sin_addr.s_addr != INADDR_ANY;
		} else if (data_ipv6 && a->ifa_addr->sa_family == AF_INET6) {
			const struct in6_addr *address = &((const struct sockaddr_in6 *)a->ifa_addr)->sin6_addr;

			present = !IN6_IS_ADDR_LINKLOCAL(address) && !IN6_IS_ADDR_UNSPECIFIED(address);
		}
	}
	freeifaddrs(list);
	return present;
}

static NSString *slot_label(unsigned slot);

@interface NSObject (HKSubscriptionContext)
- (NSUUID *)uuid;
- (NSInteger)slotID;
- (void)setLabel:(NSString *)label;
- (void)setLabelID:(NSString *)labelID;
@end

static NSUUID *
slot_uuid(unsigned slot)
{
	if (slot != 1 && slot != 2) return nil;
	return [[NSUUID alloc] initWithUUIDString:slot == 1 ? @"6B40A11D-0000-4000-8000-000000000001" :
	    @"6B40A11D-0000-4000-8000-000000000002"];
}

static unsigned
preferred_slot(const struct x55_sim_status *status)
{
	const struct x55_sim_line *line = munch_sim_selected(status);

	return line ? line->slot : 0;
}

static unsigned
query_slot(const struct x55_sim_status *status, id context)
{
	if (context != nil) {
		if (![context isKindOfClass:NSClassFromString(@"CTXPCServiceSubscriptionContext")] &&
		    ![context isKindOfClass:NSClassFromString(@"CTXPCContextInfo")]) return 0;
		NSInteger slot = [context slotID];
		return slot >= 1 && slot <= X55_SIM_LINES && [slot_uuid((unsigned)slot) isEqual:[context uuid]] ?
		    (unsigned)slot : 0;
	}
	unsigned selected = preferred_slot(status);
	if (selected != 0) return selected;
	for (unsigned slot = 1; slot <= X55_SIM_LINES; slot++) {
		if (status->present_mask & (1u << (slot - 1))) return slot;
	}
	return 0;
}

static NSString *
munch_ct_sim_status(const struct x55_sim_status *status, unsigned slot)
{
	if (slot == 0) {
		if (status->card[0] == X55_SIM_ERROR || status->card[1] == X55_SIM_ERROR) {
			return kCTSIMSupportSIMStatusMemoryFailure;
		}
		return status->card[0] == X55_SIM_ABSENT && status->card[1] <= X55_SIM_ABSENT ?
		    kCTSIMSupportSIMStatusNotInserted : kCTSIMSupportSIMStatusNotReady;
	}
	switch (status->card[slot - 1]) {
	case X55_SIM_READY: return kCTSIMSupportSIMStatusReady;
	case X55_SIM_PIN: return kCTSIMSupportSIMStatusPINLocked;
	case X55_SIM_PUK: return kCTSIMSupportSIMStatusPUKLocked;
	case X55_SIM_ERROR: return kCTSIMSupportSIMStatusMemoryFailure;
	case X55_SIM_ABSENT: return kCTSIMSupportSIMStatusNotInserted;
	case X55_SIM_UNKNOWN: return kCTSIMSupportSIMStatusNotReady;
	default: return kCTSIMSupportSIMStatusInserted;
	}
}

static NSString *
munch_ct_carrier(const struct x55_sim_line *line)
{
	return line && line->registered && line->operator_name[0] ?
	    [NSString stringWithUTF8String:line->operator_name] : nil;
}

static id
slot_context(const struct x55_sim_status *status, unsigned slot)
{
	Class c = NSClassFromString(@"CTXPCServiceSubscriptionContext");
	SEL init = sel_registerName("initWithUUID:andSlot:");
	if (!sim_profile) slot = 1;
	NSUUID *uuid = slot_uuid(slot);

	if (uuid == nil || ![c instancesRespondToSelector:init] ||
	    (sim_profile && !(status->present_mask & (1u << (slot - 1))))) {
		return nil;
	}
	BOOL present = sim_profile || modem_registered();
	BOOL ready = sim_profile ? status->card[slot - 1] == X55_SIM_READY : present;
	BOOL preferred = !sim_profile || slot == preferred_slot(status);
	id context = ((id (*)(id, SEL, id, NSInteger))objc_msgSend)([c alloc], init, uuid, slot);
	((void (*)(id, SEL, BOOL))objc_msgSend)(context, sel_registerName("setIsSimPresent:"), present);
	((void (*)(id, SEL, BOOL))objc_msgSend)(context, sel_registerName("setIsSimGood:"), ready);
	((void (*)(id, SEL, id))objc_msgSend)(context, sel_registerName("setUserDataPreferred:"), @(preferred));
	((void (*)(id, SEL, id))objc_msgSend)(context, sel_registerName("setUserDefaultVoice:"), @(preferred));
	if (sim_profile) {
		[context setLabel:slot_label(slot)];
		[context setLabelID:uuid.UUIDString];
	}
	return context;
}

static id
slot_info(const struct x55_sim_status *status)
{
	id info = [NSClassFromString(@"CTXPCServiceSubscriptionInfo") new];
	NSMutableArray *subscriptions = [NSMutableArray array];
	NSMutableArray *inUse = [NSMutableArray array];

	for (unsigned slot = 1; slot <= (sim_profile ? X55_SIM_LINES : 1); slot++) {
		id context = slot_context(status, slot);
		if (context == nil) continue;
		[subscriptions addObject:context];
		if (!sim_profile || status->card[slot - 1] == X55_SIM_READY) [inUse addObject:context];
	}
	/* 20F66 About indexes slot zero when the array exists and equipment count is at most one. */
	((void (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("setSubscriptions:"),
	    sim_profile && subscriptions.count == 0 ? nil : subscriptions);
	((void (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("setSubscriptionsInUse:"), inUse);
	if (!sim_profile) {
		((void (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("setSubscriptionsValid:"), subscriptions);
	}
	return info;
}

static id
slot_contexts(const struct x55_sim_status *status)
{
	Class ci = NSClassFromString(@"CTXPCContextInfo"), cs = NSClassFromString(@"CTXPCContexts");
	SEL init = sel_registerName("initWithUUID:andAccountID:andSlot:");
	id contexts = [cs new];
	NSMutableArray *subscriptions = [NSMutableArray array];

	for (unsigned slot = 1; slot <= (sim_profile ? X55_SIM_LINES : 1); slot++) {
		if (sim_profile && !(status->present_mask & (1u << (slot - 1)))) continue;
		if ([ci instancesRespondToSelector:init]) {
			id item = ((id (*)(id, SEL, id, id, NSInteger))objc_msgSend)([ci alloc], init, slot_uuid(slot), @"", slot);
			if (item != nil) {
				if (sim_profile) {
					[item setLabel:slot_label(slot)];
					[item setLabelID:slot_uuid(slot).UUIDString];
				}
				[subscriptions addObject:item];
			}
		}
	}
	NSUUID *uuid = slot_uuid(sim_profile ? preferred_slot(status) : 1);
	((void (*)(id, SEL, id))objc_msgSend)(contexts, sel_registerName("setSubscriptions:"), subscriptions);
	((void (*)(id, SEL, id))objc_msgSend)(contexts, sel_registerName("setDataPreferred:"), uuid);
	((void (*)(id, SEL, id))objc_msgSend)(contexts, sel_registerName("setVoicePreferred:"), uuid);
	return contexts;
}

@interface CTRegistrationDisplayStatus : NSObject
- (void)setRegistrationDisplayStatus:(NSString *)value;
- (void)setIsInHomeCountry:(BOOL)value;
@end

@interface CTSignalStrengthInfo : NSObject
- (void)setBars:(NSNumber *)value;
- (void)setDisplayBars:(NSNumber *)value;
- (void)setMaxDisplayBars:(NSNumber *)value;
@end

@interface CTSignalStrengthMeasurements : NSObject
- (void)setRsrp:(NSNumber *)value;
- (void)setRsrq:(NSNumber *)value;
- (void)setSnr:(NSNumber *)value;
@end

@interface CTDataConnectionAvailabilityStatus : NSObject
- (void)setAvailable:(BOOL)value;
@end

@interface CTDataSettings : NSObject
- (void)setCellularDataCapable:(BOOL)value;
- (void)setCellularDataEnabled:(BOOL)value;
- (void)setAirplaneModeEnabled:(BOOL)value;
@end

@interface CTServiceDescriptor : NSObject
+ (instancetype)descriptorWithSubscriptionContext:(id)context;
- (NSInteger)domain;
@end

@interface CTServiceDescriptorContainer : NSObject
- (instancetype)initWithDescriptors:(NSArray *)descriptors;
@end

@interface CTXPCServiceSubscriptionContext : NSObject
+ (instancetype)contextWithServiceDescriptor:(CTServiceDescriptor *)descriptor;
- (void)setLabel:(NSString *)label;
- (void)setLabelID:(NSString *)labelID;
@end

@interface CTDisplayPlanList : NSObject
- (instancetype)initWithDisplayPlans:(NSArray *)plans;
@end

@interface CTSimHardwareInfo : NSObject
- (instancetype)initWithHardwareInfo:(NSInteger)type simLocation:(NSInteger)location;
@end

@interface CTSimLabel : NSObject
- (instancetype)initWithId:(NSString *)labelID andText:(NSString *)text andDidSetup:(BOOL)setup;
@end

@protocol HKCoreTelephonyCallbacks
- (void)subscriptionInfoDidChange;
- (void)activeSubscriptionsDidChange;
- (void)dualSimCapabilityDidChange;
- (void)simStatusDidChange:(id)context status:(NSString *)status;
- (void)operatorNameChanged:(id)context name:(NSString *)name;
- (void)displayStatusChanged:(id)context status:(CTRegistrationDisplayStatus *)status;
- (void)signalStrengthChanged:(id)context info:(CTSignalStrengthInfo *)info;
- (void)preferredDataSimChanged:(id)context;
- (void)currentDataSimChanged:(id)context;
- (void)userDefaultVoiceSlotDidChange:(id)context;
- (void)dataStatus:(id)context dataStatusInfo:(CTDataStatus *)status;
- (void)connectionStateChanged:(id)context connection:(int)type dataConnectionStatusInfo:(CTDataConnectionStatus *)status;
- (void)internetConnectionStateChanged:(CTDataConnectionStatus *)status;
- (void)dataSettingsChanged:(CTDataSettings *)settings;
@end

static NSString *
slot_label(unsigned slot)
{
	return slot ? [NSString stringWithFormat:@"SIM %u", slot] : nil;
}

static enum x55_sim_roaming
line_roaming(const struct x55_sim_status *sim, const struct x55_sim_line *line)
{
	return line && line->registered ? sim->roaming[line - sim->line] : X55_SIM_ROAM_UNKNOWN;
}

static NSString *
registration_status(const struct x55_sim_line *line, enum x55_sim_roaming roaming, BOOL radioUp)
{
	if (!radioUp || !line) return @"kCTRegistrationStatusNotRegistered";
	if (line->registered) {
		switch (roaming) {
		case X55_SIM_ROAM_HOME: return @"kCTRegistrationStatusRegisteredHome";
		case X55_SIM_ROAM_AWAY: return @"kCTRegistrationStatusRegisteredRoaming";
		default: return @"kCTRegistrationStatusUnknown";
		}
	}
	if (line->registration == 2) return @"kCTRegistrationStatusSearching";
	if (line->registration == 3) return @"kCTRegistrationStatusDenied";
	return @"kCTRegistrationStatusNotRegistered";
}

static CTRegistrationDisplayStatus *
display_status(const struct x55_sim_status *sim, const struct x55_sim_line *line, BOOL radioUp)
{
	CTRegistrationDisplayStatus *status = [NSClassFromString(@"CTRegistrationDisplayStatus") new];
	enum x55_sim_roaming roaming = line_roaming(sim, line);

	[status setRegistrationDisplayStatus:registration_status(line, roaming, radioUp)];
	[status setIsInHomeCountry:roaming == X55_SIM_ROAM_HOME];
	return status;
}

static const struct x55_sim_signal *
line_signal(const struct x55_sim_line *line)
{
	if (!line || !line->registered) return NULL;
	return line->radio == 8 ? &line->lte : line->radio == 12 ? &line->nr : NULL;
}

static CTSignalStrengthInfo *
signal_info(const struct x55_sim_line *line)
{
	CTSignalStrengthInfo *info = [NSClassFromString(@"CTSignalStrengthInfo") new];
	const struct x55_sim_signal *signal = line_signal(line);

	[info setMaxDisplayBars:@4];
	if (signal && (signal->valid & X55_SIM_RSRP)) {
		[info setBars:@(line->bars)];
		[info setDisplayBars:@(line->bars)];
	}
	return info;
}

static CTSignalStrengthMeasurements *
signal_measurements(const struct x55_sim_line *line)
{
	CTSignalStrengthMeasurements *measurements = [NSClassFromString(@"CTSignalStrengthMeasurements") new];
	const struct x55_sim_signal *signal = line_signal(line);

	if (!signal) return measurements;
	if (signal->valid & X55_SIM_RSRP) [measurements setRsrp:@(signal->rsrp)];
	if (signal->valid & X55_SIM_RSRQ) [measurements setRsrq:@(signal->rsrq)];
	if (signal->valid & X55_SIM_SINR) [measurements setSnr:@(signal->sinr_tenth / 10.0)];
	return measurements;
}

static NSString *
radio_technology(const struct x55_sim_line *line, BOOL wireless)
{
	if (line && line->registered) {
		switch (line->radio) {
		case 12: return wireless ? @"kCTWirelessTechnologyNR" : @"kCTRegistrationRadioAccessTechnologyNR";
		case 8: return wireless ? @"kCTWirelessTechnologyLTE" : @"kCTRegistrationRadioAccessTechnologyLTE";
		case 5: return wireless ? @"kCTWirelessTechnologyUMTS" : @"kCTRegistrationRadioAccessTechnologyUTRAN";
		case 4: return wireless ? @"kCTWirelessTechnologyGSM" : @"kCTRegistrationRadioAccessTechnologyGSM";
		}
	}
	return wireless ? nil : @"kCTRegistrationRadioAccessTechnologyUnknown";
}

static CTServiceDescriptor *
slot_descriptor(const struct x55_sim_status *sim, unsigned slot)
{
	id context = slot_context(sim, slot);

	return context ? [NSClassFromString(@"CTServiceDescriptor") descriptorWithSubscriptionContext:context] : nil;
}

static BOOL
data_live_for_slot(const struct hk_cell_snapshot *state, unsigned slot)
{
	return slot != 0 && slot == preferred_slot(&state->cell.sim) && state->live;
}

static id
slot_data_status(NSString *className, const struct hk_cell_snapshot *state, unsigned slot, int connection)
{
	const struct x55_sim_line *line = munch_sim_line_for_slot(&state->cell.sim, slot);
	BOOL selected = slot != 0 && slot == preferred_slot(&state->cell.sim);
	BOOL live = connection == 0 && data_live_for_slot(state, slot);

	if ([className isEqualToString:@"CTDataConnectionStatus"]) {
		CTDataConnectionStatus *status = [NSClassFromString(className) new];
		if (connection == 0) [status setPdp:@0];
		if (live) {
			[status setInterfaceName:@"en1"];
			[status setState:2];
			[status setIpFamily:data_ipv6 ? 2 : 1];
		}
		[status setPublicNetAllowed:live];
		return status;
	}
	CTDataStatus *status = [NSClassFromString(className) new];
	[status setAttached:munch_cell_attached(line)];
	[status setDataSim:selected];
	[status setCellularDataPossible:selected && data_profile && munch_cell_attached(line)];
	[status setActiveContexts:live];
	[status setTotalActiveContexts:state->live];
	return status;
}

static CTDataSettings *
cell_data_settings(const struct hk_cell_snapshot *state)
{
	CTDataSettings *settings = [NSClassFromString(@"CTDataSettings") new];

	[settings setCellularDataCapable:state->cell.sim.present_mask != 0];
	[settings setCellularDataEnabled:state->cell.data_requested];
	[settings setAirplaneModeEnabled:state->cell.airplane];
	return settings;
}

static NSString *
nullable_slot_label(const struct x55_sim_status *sim, unsigned slot)
{
	return slot && (sim->present_mask & (1u << (slot - 1))) ? slot_label(slot) : nil;
}

static NSArray *
state_reply(NSString *name, const struct hk_cell_snapshot *state, unsigned slot, NSInteger detail, NSArray *request_array)
{
	const struct x55_sim_status *sim = &state->cell.sim;
	const struct x55_sim_line *line = munch_sim_line_for_slot(sim, slot);
	unsigned preferred = preferred_slot(sim);
	id none = NSNull.null;
#define IS(sel) [name isEqualToString:@sel]
#define REPLY(value) return @[(value) ?: none]

	if (IS("ping:") || IS("registerForNotifications:completion:")) return @[];
	if (IS("getSubscriptionInfo:")) REPLY(slot_info(sim));
	if (IS("getActiveContexts:")) REPLY(slot_contexts(sim));
	if (IS("getCurrentDataSubscriptionContext:") || IS("getPreferredDataSubscriptionContext:") ||
	    IS("getUserDefaultVoiceSubscriptionContext:")) {
		REPLY(slot_context(sim, preferred));
	}
	if (IS("getPreferredDataServiceDescriptor:") || IS("getCurrentDataServiceDescriptor:")) {
		REPLY(slot_descriptor(sim, preferred));
	}
	if (IS("getDescriptorsForDomain:completion:")) {
		NSMutableArray *descriptors = [NSMutableArray array];
		for (unsigned i = 1; i <= X55_SIM_LINES; i++) {
			CTServiceDescriptor *descriptor = slot_descriptor(sim, i);
			if (descriptor && [descriptor domain] == detail) [descriptors addObject:descriptor];
		}
		REPLY([[NSClassFromString(@"CTServiceDescriptorContainer") alloc] initWithDescriptors:descriptors]);
	}
	if (IS("getDualSimCapability:")) REPLY(@(sim->present_mask == 3 ? 2 : 1));
	if (IS("isAnySimReadyWithCompletion:")) REPLY(@(sim->card[0] == X55_SIM_READY || sim->card[1] == X55_SIM_READY));
	if (IS("getSIMTrayStatus:")) REPLY(sim->present_mask ? @"kCTSIMSupportSIMTrayInsertedWithSIM" :
	    @"kCTSIMSupportSIMTrayStatusUnknown");
	if (IS("getSIMStatus:completion:")) REPLY(munch_ct_sim_status(sim, slot));
	if (IS("getSimHardwareInfo:completion:")) {
		/* 20F66 uses hardware type 1 for physical and location 0 for unknown. */
		REPLY(nullable_slot_label(sim, slot) ?
		    [[NSClassFromString(@"CTSimHardwareInfo") alloc] initWithHardwareInfo:1 simLocation:0] : nil);
	}
	if (IS("getSimLabel:completion:")) {
		NSString *label = nullable_slot_label(sim, slot);
		REPLY(label ? [[NSClassFromString(@"CTSimLabel") alloc] initWithId:slot_uuid(slot).UUIDString
		    andText:label andDidSetup:YES] : nil);
	}
	if (IS("getShortLabel:completion:") || IS("copyLabel:completion:") ||
	    IS("getSubscriptionUserFacingName:completion:")) REPLY(nullable_slot_label(sim, slot));
	if (IS("getPhoneNumberWithCompletion:completion:")) REPLY([NSClassFromString(@"CTPhoneNumberInfo") new]);
	if (IS("copySIMIdentity:completion:") || IS("copyRejectCauseCode:completion:") ||
	    IS("getIMSRegistrationStatus:completion:") || IS("getActivationPolicyState:")) REPLY(none);
	if (IS("copyOperatorName:completion:") || IS("copyLocalizedOperatorName:completion:") ||
	    IS("copyAbbreviatedOperatorName:completion:")) REPLY(munch_ct_carrier(line));
	if (IS("copyRegistrationStatus:completion:")) REPLY(registration_status(line, line_roaming(sim, line),
	    state->cell.radio_up));
	if (IS("copyRegistrationDisplayStatus:completion:")) REPLY(display_status(sim, line, state->cell.radio_up));
	if (IS("copyIsInHomeCountry:completion:")) REPLY(@(line_roaming(sim, line) == X55_SIM_ROAM_HOME));
	if (IS("copyIsDataAttached:completion:")) REPLY(@(munch_cell_attached(line)));
	if (IS("copyRadioAccessTechnology:completion:") || IS("getCurrentRat:completion:")) REPLY(radio_technology(line, NO));
	if (IS("copyWirelessTechnology:completion:")) REPLY(radio_technology(line, YES));
	if (IS("getSignalStrengthInfo:completion:") || IS("getPublicSignalStrength:completion:")) REPLY(signal_info(line));
	if (IS("getSignalStrengthMeasurements:completion:") || IS("getSignalStrengthMeasurementsAsync:completion:")) {
		REPLY(signal_measurements(line));
	}
	if (IS("getDataStatus:completion:")) REPLY(slot_data_status(@"CTDataStatus", state, slot, 0));
	if (IS("getConnectionState:connectionType:completion:")) {
		REPLY(slot_data_status(@"CTDataConnectionStatus", state, slot, (int)detail));
	}
	if (IS("getConnectionAvailability:connectionType:completion:")) {
		CTDataConnectionAvailabilityStatus *status = [NSClassFromString(@"CTDataConnectionAvailabilityStatus") new];
		[status setAvailable:detail == 0 && preferred != 0 && preferred == slot && data_profile && munch_cell_attached(line)];
		REPLY(status);
	}
	if (IS("getActiveConnections:completion:")) {
		id status = slot_data_status(@"CTDataConnectionStatus", state, slot, 0);
		REPLY(data_live_for_slot(state, slot) && status ? @[status] : @[]);
	}
	if (IS("getPacketContextCount:")) REPLY(@(state->live));
	if (IS("checkRadioBootHealth:")) REPLY(@(state->cell.radio_up));
	if (IS("isEmbeddedSIMOnlyConfig:") || IS("supportsEmbeddedSIMWithCompletion:") ||
	    IS("needToLaunchSetUpeSIMWithCompletion:") || IS("supportsHydraWithCompletion:") ||
	    IS("usingBootstrapDataServiceWithCompletion:") || IS("getSupportDynamicDataSimSwitch:") ||
	    IS("getInternationalDataAccess:completion:") || IS("isNetworkSelectionMenuAvailable:completion:") ||
	    IS("isTetheringEditingSupported:completion:") || IS("isAnyPlanTransferableFromThisDeviceWithCompletion:") ||
	    IS("isAnyPlanOfTransferCapability:availableForThisDeviceWithCompletion:")) REPLY(@NO);
	if (IS("copyCarrierBundleLocation:completion:") || IS("copyCarrierBundleVersion:completion:") ||
	    IS("copyBundleIdentifier:bundleType:completion:") || IS("copyBundleLocation:bundleType:completion:") ||
	    IS("copyBundleVersion:bundleType:completion:") || IS("copyCarrierBundleValue:key:bundleType:completion:") ||
	    IS("copyCarrierBundleValue:keyHierarchy:bundleType:completion:") ||
	    IS("copyCarrierBundleValueWithCountryBundleLookup:keyHierarchy:matchingInfo:completion:")) REPLY(none);
	if (IS("copyCarrierBundleValueWithDefault:keyHierarchy:bundleType:completion:")) {
		/* About's SettingsCellularUI cache reads the single CarrierName key. */
		REPLY([request_array isEqualToArray:@[@"CarrierName"]] &&
		    line_roaming(sim, line) == X55_SIM_ROAM_HOME ? munch_ct_carrier(line) : nil);
	}
	if (IS("copyCarrierBundleValueWithDefault:key:bundleType:completion:")) REPLY(none);
	if (IS("copyCarrierBundleValues:keys:defaultValues:bundleType:withFallbackBundleCheck:completion:") ||
	    IS("copyCarrierBundleValues:keyHierarchies:defaultValues:bundleType:withFallbackBundleCheck:completion:")) {
		REPLY(request_array);
	}
	if (IS("getCarrierSetupWithCompletion:") || IS("plansPendingInstallWithCompletion:") || IS("hiddenTransferPlans:")) {
		REPLY([[NSClassFromString(@"CTDisplayPlanList") alloc] initWithDisplayPlans:@[]]);
	}
	if (IS("getTransferPlansWithCompletion:") || IS("getTransferPlanListWithCompletion:") ||
	    IS("getRemoteDevicesForTransferWithCompletion:") || IS("getRemoteDevices:")) REPLY(none);
#undef REPLY
#undef IS
	return nil;
}

static NSArray *
carrier_space_reply(NSString *name)
{
	if ([name isEqualToString:@"getCapabilities:"]) {
		return @[[NSClassFromString(@"CTCarrierSpaceCapabilities") new] ?: NSNull.null];
	}
	static NSSet<NSString *> *queries;
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		queries = [NSSet setWithArray:@[@"ping:", @"fetchPlansInfo:completion:", @"fetchUsageInfo:completion:",
		    @"fetchDataPlanMetrics:", @"fetchAppsInfo:completion:", @"getUserConsentFlowInfo:",
		    @"refreshPlansInfo:", @"refreshUsageInfo:", @"refreshAppsInfo:", @"refreshAllInfo:"]];
	});
	return [queries containsObject:name] ? @[] : nil;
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
@property (nonatomic, copy) NSString *clientName;
@property (atomic) BOOL observing;
@property (nonatomic) BOOL carrierSpace;
@property (nonatomic, unsafe_unretained) Protocol *proto;
@end

@implementation HKAnswer

static Protocol *
method_protocol(Protocol *p, SEL selector)
{
	unsigned count = 0;
	Protocol *__unsafe_unretained *children = protocol_copyProtocolList(p, &count);
	Protocol *result = nil;
	for (unsigned i = 0; i < count && result == nil; i++) {
		result = method_protocol(children[i], selector);
	}
	free(children);
	if (result != nil) return result;
	return protocol_getMethodDescription(p, selector, YES, YES).types ||
	    protocol_getMethodDescription(p, selector, NO, YES).types ? p : nil;
}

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

- (id)equipmentInfo:(NSString *)imei slot:(unsigned)slot
{
	id info = [NSClassFromString(@"CTMobileEquipmentInfo") new];

	if (info == nil) {
		return nil;
	}
	((void (*)(id, SEL, id))objc_msgSend)(info, sel_registerName("setIMEI:"), imei);
	if ([info respondsToSelector:sel_registerName("setSlotId:")]) {
		((void (*)(id, SEL, NSInteger))objc_msgSend)(info, sel_registerName("setSlotId:"), slot);
	}
	return info;
}

- (id)equipmentInfoList:(const struct x55_sim_status *)sim
{
	id list = [NSClassFromString(@"CTMobileEquipmentInfoList") new];
	NSMutableArray *entries = [NSMutableArray array];

	/* About uses equipment count and slot IDs to lay out the Network and SIM rows. */
	for (unsigned slot = 1; slot <= X55_SIM_LINES; slot++) {
		if (!(sim->present_mask & (1u << (slot - 1)))) continue;
		NSString *imei = slot == 1 && self.identity ? modem_imei() : nil;
		id info = [self equipmentInfo:imei slot:slot];
		if (info) [entries addObject:info];
	}
	((void (*)(id, SEL, id))objc_msgSend)(list, sel_registerName("setMeInfoList:"), entries);
	return list;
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
	proto = method_protocol(proto, selector);
	if (proto == nil) return nil;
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
- (BOOL)answer:(id)block for:(NSString *)name which:(unsigned)which payload:(NSArray *)payload
{
	NSArray<NSString *> *classes = block_classes(self.proto, NSSelectorFromString(name), which);
	const char *signature = _Block_signature((__bridge void *)block);
	NSMethodSignature *s;
	NSInvocation *call;
	BOOL gave = payload != nil, gave_slot = NO, plain = self.plain || plain_no(name);
	BOOL sim_query = [name hasPrefix:@"getSIMStatus:"];
	BOOL operator_query = [name hasPrefix:@"copyOperatorName:"] || [name hasPrefix:@"copyLocalizedOperatorName:"] ||
	    [name hasPrefix:@"copyAbbreviatedOperatorName:"] || [name hasPrefix:@"getOperatorName:"] ||
	    [name hasPrefix:@"getLocalizedOperatorName:"];
	struct x55_sim_status sim = {0};
	unsigned slot = 1;
	NSString *imei = nil;
	NSError *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:ENXIO userInfo:nil];

	if (signature == NULL || (s = [NSMethodSignature signatureWithObjCTypes:signature]) == nil) {
		return NO;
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

		if (payload != nil) {
			if (i - 1 >= payload.count) continue;
			keep = payload[i - 1];
			if (keep == NSNull.null) continue;
			if (type[0] == '@') {
				value = keep;
				[call setArgument:&value atIndex:(NSInteger)i];
				[call retainArguments];
			} else if (type[0] == 'B') {
				BOOL number = [keep boolValue];
				[call setArgument:&number atIndex:(NSInteger)i];
			} else if (type[0] == 'i' || type[0] == 'I') {
				int number = [keep intValue];
				[call setArgument:&number atIndex:(NSInteger)i];
			} else if (type[0] == 'q' || type[0] == 'Q') {
				long long number = [keep longLongValue];
				[call setArgument:&number atIndex:(NSInteger)i];
			}
			continue;
		}

		if ([cls isEqualToString:@"CTMobileEquipmentInfoList"] || [cls isEqualToString:@"CTMobileEquipmentInfo"]) {
			if (!self.identity || sim_profile) {
				continue;
			}
			imei = imei ?: modem_imei();
			if (imei == nil) {
				continue;
			}
			id info = [self equipmentInfo:imei slot:1];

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
		} else if ((radio_context || sim_profile) && operator_query &&
		    ([cls isEqualToString:@"NSString"] || (sim_profile && i == 1 && type[0] == '@'))) {
			if (!sim_profile) {
				char carrier[40] = {0};
				size_t size = sizeof(carrier) - 1;
				if (modem_registered() && sysctlbyname("kern.hakios.cellular_operator", carrier, &size, NULL, 0) == 0) {
					keep = [NSString stringWithUTF8String:carrier];
				}
			}
			value = keep;
			[call retainArguments];
			[call setArgument:&value atIndex:(NSInteger)i];
			gave_slot = keep != nil;
		} else if (!sim_profile && ([cls isEqualToString:@"CTXPCServiceSubscriptionContext"] ||
		    [cls isEqualToString:@"CTXPCServiceSubscriptionInfo"] || [cls isEqualToString:@"CTXPCContexts"] ||
		    (sim_query && ([cls isEqualToString:@"NSString"] || (sim_profile && i == 1 && type[0] == '@'))))) {
			keep = [cls isEqualToString:@"CTXPCServiceSubscriptionInfo"] ? slot_info(&sim) :
			    [cls isEqualToString:@"CTXPCContexts"] ? slot_contexts(&sim) :
			    sim_query ? (sim_profile ? munch_ct_sim_status(&sim, slot) : modem_registered() ?
			    kCTSIMSupportSIMStatusReady : kCTSIMSupportSIMStatusNotInserted) : slot_context(&sim, slot);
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
	return gave || gave_slot || plain;
}

- (void)logSelector:(NSString *)name answered:(BOOL)answered
{
	if (!sim_profile || self.plain) return;
	static NSMutableSet<NSString *> *seen;
	static dispatch_once_t once;

	dispatch_once(&once, ^{ seen = [NSMutableSet new]; });
	@synchronized (seen) {
		if ([seen containsObject:name]) return;
		[seen addObject:name];
		int fd = open("/dev/console", O_WRONLY);
		if (fd >= 0) {
			dprintf(fd, "hk_telephony: %s %s %s\n", name.UTF8String, self.clientName.UTF8String,
			    answered ? "answered" : "ENXIO");
			close(fd);
		}
	}
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
	NSMethodSignature *s = invocation.methodSignature;
	NSString *name = NSStringFromSelector(invocation.selector);
	BOOL answered = NO;
	NSArray *payload = nil;
	if (sim_profile && !self.plain) {
		if (self.carrierSpace) {
			payload = carrier_space_reply(name);
		} else {
			struct hk_cell_snapshot state;
			@synchronized (HKAnswer.class) { state = cell_snapshot; }
			__unsafe_unretained id context = nil;
			if (s.numberOfArguments > 2 && strcmp([s getArgumentTypeAtIndex:2], "@") == 0) {
				[invocation getArgument:&context atIndex:2];
			}
			if ([context isKindOfClass:NSClassFromString(@"CTServiceDescriptor")]) {
				context = [NSClassFromString(@"CTXPCServiceSubscriptionContext") contextWithServiceDescriptor:context];
			}
			if (context && ![context isKindOfClass:NSClassFromString(@"CTXPCServiceSubscriptionContext")] &&
			    ![context isKindOfClass:NSClassFromString(@"CTXPCContextInfo")]) context = nil;
			unsigned slot = query_slot(&state.cell.sim, context);
			NSInteger detail = 0;
			if ([name isEqualToString:@"getDescriptorsForDomain:completion:"]) {
				[invocation getArgument:&detail atIndex:2];
			} else if ([name isEqualToString:@"getConnectionState:connectionType:completion:"] ||
			    [name isEqualToString:@"getConnectionAvailability:connectionType:completion:"]) {
				int connection;
				[invocation getArgument:&connection atIndex:3];
				detail = connection;
			}
			__unsafe_unretained NSArray *request_array = nil;
			if ([name hasPrefix:@"copyCarrierBundleValues:"]) {
				[invocation getArgument:&request_array atIndex:4];
			} else if ([name isEqualToString:@"copyCarrierBundleValueWithDefault:keyHierarchy:bundleType:completion:"]) {
				[invocation getArgument:&request_array atIndex:3];
			}
			if ([name isEqualToString:@"copyMobileEquipmentInfo:"]) {
				payload = @[[self equipmentInfoList:&state.cell.sim] ?: NSNull.null];
			} else {
				payload = state_reply(name, &state, slot, detail, request_array);
			}
			if ([name isEqualToString:@"registerForNotifications:completion:"]) self.observing = YES;
		}
	}
	for (NSUInteger i = 2, blocks = 0; i < s.numberOfArguments; i++) {
		if (strncmp([s getArgumentTypeAtIndex:i], "@?", 2) == 0) {
			__unsafe_unretained id block = nil;

			[invocation getArgument:&block atIndex:(NSInteger)i];
			if (block != nil) {
				answered |= [self answer:block for:name which:(unsigned)blocks payload:payload];
			}
			blocks++;
		}
	}
	[self logSelector:name answered:answered];
}

@end

@interface HKListener : NSObject <NSXPCListenerDelegate>
@property (nonatomic, unsafe_unretained) Protocol *proto;
@property (nonatomic) BOOL plain, carrierSpace;
@property (nonatomic, strong) NSMutableSet<NSXPCConnection *> *connections;
- (void)poll;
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
	answer.carrierSpace = self.carrierSpace;
	if (sim_profile && !self.plain) {
		char process[64] = {0};

		proc_name(c.processIdentifier, process, sizeof(process) - 1);
		answer.clientName = [NSString stringWithUTF8String:process];
		if (answer.clientName.length == 0) answer.clientName = @"unknown";
	}
	c.exportedInterface = [NSXPCInterface interfaceWithProtocol:self.proto];
	c.exportedObject = answer;
	if (self.connections != nil) {
		Protocol *proxy = NSProtocolFromString(@"CoreTelephonyClientDelegateProxyInterface");
		if (proxy != nil) c.remoteObjectInterface = [NSXPCInterface interfaceWithProtocol:proxy];
		[c.exportedInterface setClasses:[NSSet setWithArray:@[NSArray.class, NSString.class, NSNumber.class]]
		    forSelector:sel_registerName("registerForNotifications:completion:") argumentIndex:0 ofReply:NO];
		__weak HKListener *listener = self;
		__weak NSXPCConnection *connection = c;
		c.invalidationHandler = ^{
			HKListener *owner = listener;
			NSXPCConnection *peer = connection;
			@synchronized (owner) {
				if (peer != nil) [owner.connections removeObject:peer];
			}
		};
		@synchronized (self) { [self.connections addObject:c]; }
	}

	[c resume];
	return YES;
}

/* The main-queue timer publishes a complete snapshot before sending delegate messages. */
- (void)poll
{
	struct hk_cell_snapshot now = {
		.cell = munch_cell_read(data_profile),
	};
	now.live = now.cell.data_state == MUNCH_DATA_ON && munch_sim_selected(&now.cell.sim) && en1_address_present();
	struct hk_cell_snapshot previous;
	@synchronized (HKAnswer.class) {
		previous = cell_snapshot;
		cell_snapshot = now;
	}

	const struct x55_sim_status *old = &previous.cell.sim, *sim = &now.cell.sim;
	unsigned selected = preferred_slot(sim);
	BOOL selectionChanged = preferred_slot(old) != selected;
	BOOL cardsChanged = old->present_mask != sim->present_mask || memcmp(old->card, sim->card, sizeof(sim->card)) != 0;
	BOOL dataChanged = previous.cell.data_state != now.cell.data_state || previous.live != now.live ||
	    previous.cell.data_requested != now.cell.data_requested;
	BOOL radioChanged = previous.cell.radio_up != now.cell.radio_up || previous.cell.airplane != now.cell.airplane;

	if (!selectionChanged && !cardsChanged && !dataChanged && !radioChanged &&
	    memcmp(old->line, sim->line, sizeof(sim->line)) == 0 &&
	    memcmp(old->roaming, sim->roaming, sizeof(sim->roaming)) == 0) return;

	NSArray<NSXPCConnection *> *connections;
	@synchronized (self) { connections = self.connections.allObjects; }
	for (NSXPCConnection *connection in connections) {
		HKAnswer *answer = connection.exportedObject;
		if (!answer.observing || connection.remoteObjectInterface == nil) continue;
		id<HKCoreTelephonyCallbacks> client = [connection remoteObjectProxyWithErrorHandler:^(__unused NSError *error) {}];
		if (cardsChanged || selectionChanged) {
			[client subscriptionInfoDidChange];
			[client activeSubscriptionsDidChange];
		}
		if ((old->present_mask == 3) != (sim->present_mask == 3)) [client dualSimCapabilityDidChange];
		if (selectionChanged) {
			id context = slot_context(sim, selected);
			[client preferredDataSimChanged:context];
			[client currentDataSimChanged:context];
			[client userDefaultVoiceSlotDidChange:context];
		}
		if (dataChanged || radioChanged) [client dataSettingsChanged:cell_data_settings(&now)];

		for (unsigned slot = 1; slot <= X55_SIM_LINES; slot++) {
			id context = slot_context(sim, slot) ?: slot_context(old, slot);
			if (!context) continue;
			const struct x55_sim_line empty = {0};
			const struct x55_sim_line *before = munch_sim_line_for_slot(old, slot) ?: &empty;
			const struct x55_sim_line *line = munch_sim_line_for_slot(sim, slot) ?: &empty;
			if (old->card[slot - 1] != sim->card[slot - 1]) {
				[client simStatusDidChange:context status:munch_ct_sim_status(sim, slot)];
			}
			if (strcmp(before->operator_name, line->operator_name) != 0) {
				[client operatorNameChanged:context name:munch_ct_carrier(line)];
			}
			if (radioChanged || before->registration != line->registration || before->registered != line->registered ||
			    before->radio != line->radio || line_roaming(old, before) != line_roaming(sim, line)) {
				[client displayStatusChanged:context status:display_status(sim, line, now.cell.radio_up)];
			}
			if (before->bars != line->bars || before->registered != line->registered || before->radio != line->radio ||
			    memcmp(&before->lte, &line->lte, sizeof(line->lte)) != 0 ||
			    memcmp(&before->nr, &line->nr, sizeof(line->nr)) != 0) {
				[client signalStrengthChanged:context info:signal_info(line)];
			}
			BOOL bearerChanged = selectionChanged || (dataChanged && slot == selected);
			if (bearerChanged || munch_cell_attached(before) != munch_cell_attached(line)) {
				[client dataStatus:context dataStatusInfo:slot_data_status(@"CTDataStatus", &now, slot, 0)];
			}
			if (bearerChanged) {
				[client connectionStateChanged:context connection:0
				    dataConnectionStatusInfo:slot_data_status(@"CTDataConnectionStatus", &now, slot, 0)];
			}
		}
		if (selectionChanged || dataChanged) {
			[client internetConnectionStateChanged:slot_data_status(@"CTDataConnectionStatus", &now, selected, 0)];
		}
	}
}

@end


/* Alioth's raw CTServerConnection endpoint, extended for the 20F66 radio and data requests. */
typedef void *hk_xpc_t;
extern const char _xpc_type_dictionary, _xpc_type_connection, _xpc_type_bool, _xpc_error_connection_invalid;
extern const void *xpc_get_type(hk_xpc_t);
extern hk_xpc_t xpc_connection_create_mach_service(const char *, dispatch_queue_t, uint64_t);
extern void xpc_connection_set_target_queue(hk_xpc_t, dispatch_queue_t);
extern void xpc_connection_set_event_handler(hk_xpc_t, void (^)(hk_xpc_t));
extern void xpc_connection_resume(hk_xpc_t);
extern void xpc_connection_send_message(hk_xpc_t, hk_xpc_t);
extern pid_t xpc_connection_get_pid(hk_xpc_t);
extern void xpc_connection_get_audit_token(hk_xpc_t, audit_token_t *);
extern void xpc_connection_cancel(hk_xpc_t);
extern hk_xpc_t xpc_dictionary_create_reply(hk_xpc_t);
extern const char *xpc_dictionary_get_string(hk_xpc_t, const char *);
extern hk_xpc_t xpc_dictionary_get_value(hk_xpc_t, const char *);
extern void xpc_dictionary_set_bool(hk_xpc_t, const char *, bool);
extern void xpc_dictionary_set_int64(hk_xpc_t, const char *, int64_t);
extern void xpc_dictionary_set_uint64(hk_xpc_t, const char *, uint64_t);
extern void xpc_dictionary_set_string(hk_xpc_t, const char *, const char *);
extern bool xpc_bool_get_value(hk_xpc_t);
extern hk_xpc_t xpc_retain(hk_xpc_t);
extern void xpc_release(hk_xpc_t);

static void
old_request(hk_xpc_t peer, hk_xpc_t message, BOOL canSetData)
{
	if (xpc_get_type(message) != &_xpc_type_dictionary) {
		return;
	}
	hk_xpc_t reply = xpc_dictionary_create_reply(message);
	if (reply == NULL) {
		return;
	}
	const char *request = xpc_dictionary_get_string(message, "kRequest");

	if (request != NULL && strcmp(request, "kRadioModuleGetProperty") == 0) {
		if (xpc_dictionary_get_value(message, "kRadioModuleIsDead") != NULL) {
			xpc_dictionary_set_bool(reply, "kRadioModuleIsDead", sim_profile && !cell_snapshot.cell.radio_up);
		}
		if (sim_profile && xpc_dictionary_get_value(message, "kRadioModuleValid") != NULL) {
			xpc_dictionary_set_bool(reply, "kRadioModuleValid", cell_snapshot.cell.sim.active);
		}
		if (sim_profile && xpc_dictionary_get_value(message, "kRadioModuleFirmwareVersion") != NULL) {
			char revision[129] = {0};
			size_t length = sizeof(revision);
			BOOL available = sysctlbyname("kern.hakios.munch_modem_revision", revision, &length, NULL, 0) == 0 &&
			    length > 1 && length <= sizeof(revision) && revision[length - 1] == '\0';
			/* The 20F66 client checks Valid before reading the firmware string. */
			xpc_dictionary_set_bool(reply, "kRadioModuleValid", available);
			if (available) xpc_dictionary_set_string(reply, "kRadioModuleFirmwareVersion", revision);
		}
	} else if (sim_profile && request != NULL) {
		if (strcmp(request, "kPacketGetProperty") == 0) {
			xpc_dictionary_set_bool(reply, "kEnableCellularData", cell_snapshot.cell.data_requested);
			xpc_dictionary_set_bool(reply, "kEnableCellularDataEx", cell_snapshot.cell.data_requested);
			xpc_dictionary_set_bool(reply, "kCellularDataEnabled", cell_snapshot.cell.data_requested);
			xpc_dictionary_set_bool(reply, "kCellularDataCapable", cell_snapshot.cell.sim.present_mask != 0);
			xpc_dictionary_set_bool(reply, "kCellularDataDisallow", !data_profile);
			xpc_dictionary_set_bool(reply, "kAirplaneMode", cell_snapshot.cell.airplane);
		} else if (strcmp(request, "kPacketSetPropertyWithReply") == 0) {
			hk_xpc_t setting = xpc_dictionary_get_value(message, "kEnableCellularData");
			if (setting == NULL) setting = xpc_dictionary_get_value(message, "kEnableCellularDataEx");
			int error = ENXIO;
			if (data_profile && canSetData && setting != NULL && xpc_get_type(setting) == &_xpc_type_bool) {
				int enabled = xpc_bool_get_value(setting);
				error = sysctlbyname(MUNCH_DATA_REQUEST, NULL, NULL, &enabled, sizeof(enabled)) == 0 ? 0 : errno;
			}
			xpc_dictionary_set_int64(reply, "kError", error);
		} else if (strcmp(request, "kRadioModuleGetRadioState") == 0) {
			/* 20F66 radioStateAsString: Online = 0, Offline = 2. */
			xpc_dictionary_set_uint64(reply, "kRadioState", cell_snapshot.cell.radio_up ? 0 : 2);
		} else if (strcmp(request, "kSubscriberGetDualSimCapability") == 0) {
			xpc_dictionary_set_uint64(reply, "kSubscriberDualSimCapabilityKey",
			    cell_snapshot.cell.sim.present_mask == 3 ? 2 : 1);
		}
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
		if (strcmp(who, "Preferences") != 0 && (!sim_profile || strcmp(who, "SpringBoard") != 0)) {
			xpc_connection_set_event_handler(peer, ^(__unused hk_xpc_t event) {});
			xpc_connection_resume(peer);
			xpc_connection_cancel(peer);
			return;
		}
		BOOL canSetData = NO;
		if (sim_profile && data_profile) {
			audit_token_t token;
			xpc_connection_get_audit_token(peer, &token);
			NSString *identifier = platform_identifier(token);
			canSetData = [identifier isEqualToString:@"com.apple.Preferences"] ||
			    [identifier isEqualToString:@"com.apple.springboard"];
		}
		xpc_retain(peer);
		xpc_connection_set_event_handler(peer, ^(hk_xpc_t message) {
			if (message == &_xpc_error_connection_invalid) {
				xpc_release(peer);
				return;
			}
			old_request(peer, message, canSetData);
		});
		xpc_connection_resume(peer);
	});
	xpc_connection_resume(listener);
}

#if HAKIOS_MUNCH_VOICE
/*
 * Licensed under the Apple Public Source License 2.0, see LICENSE.APSL.
 * dekefake/hackios-op8pro 37f3812: publish the compatibility daemon as the
 * CallKit telephony provider. JopangJovan/hackios-xnu-kernel-umi:
 * keypad handoff, CallKit transactions and IMS-aware modem voice state.
 */
#import <CallKit/CallKit.h>
#import "munch_voice_client.h"
#include "../../xnu/files/bsd/sys/hakios.voice.h"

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

@interface HKCallDelegate : NSObject <CXProviderDelegate, MunchVoiceClient, NSXPCListenerDelegate>
@property (nonatomic, strong) CXProvider *provider;
@property (nonatomic, strong) CXCallController *controller;
@property (nonatomic, strong) NSUUID *requestedCall;
@property (nonatomic, strong) dispatch_queue_t control;
@property (nonatomic, strong) NSUUID *call;
@property (nonatomic) uint8_t callId;
@property (nonatomic) BOOL incoming, connected, starting;
@property (nonatomic) NSTimeInterval waitUntil;
@end

@implementation HKCallDelegate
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
			fprintf(stderr, "munch-voice: CallKit start transaction status %ld\n", (long)error.code);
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
	delegate.controller = [CXCallController new];
	[delegate.provider setDelegate:delegate queue:dispatch_get_main_queue()];
	static NSXPCListener *voice_listener;
	voice_listener = mach_listener(MUNCH_VOICE_SERVICE);
	voice_listener.delegate = delegate;
	[voice_listener resume];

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
		BOOL voice = NO;
		BOOL ram_root = strncmp(args, "root_apfs=", 10) != 0 && strstr(args, " root_apfs=") == NULL;
		sim_profile = have_args && ram_root && boot_arg_number(args, "munch_modem_sim=") == 1 &&
		    boot_arg_number_default(args, "munch_modem=", 0) >= 7;
		data_profile = sim_profile && boot_arg_number(args, "munch_modem_data=") == 1;
		data_ipv6 = data_profile && boot_arg_number(args, "munch_modem_ipv6=") == 1;
		BOOL sms = data_profile && boot_arg_number(args, "munch_modem_sms=") == 1;
		voice = sms && boot_arg_number(args, "munch_modem_voice=") == 1 && gnss_ram_var(args);
		radio_context = data_profile || voice || sms;

		__attribute__((objc_precise_lifetime)) HKListener *carrier = nil;
		__attribute__((objc_precise_lifetime)) NSXPCListener *carrier_listener = nil;
		static dispatch_source_t cell_timer;
		if (sim_profile) {
			core.connections = [NSMutableSet new];
			[core poll];
			cell_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
			dispatch_source_set_timer(cell_timer, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
			    DISPATCH_TIME_FOREVER, 0);
			dispatch_source_set_event_handler(cell_timer, ^{
				[core poll];
				dispatch_source_set_timer(cell_timer, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
				    DISPATCH_TIME_FOREVER, 0);
			});
			dispatch_activate(cell_timer);

			(void)dlopen("/System/Library/PrivateFrameworks/CTCarrierSpace.framework/CTCarrierSpace", RTLD_LAZY);
			carrier = [HKListener new];
			carrier.proto = NSProtocolFromString(@"CTCarrierSpaceServiceInterface");
			carrier.carrierSpace = YES;
			if (carrier.proto != nil) {
				carrier_listener = mach_listener(@"com.apple.commcenter.carrierspace.xpc");
				carrier_listener.delegate = carrier;
				[carrier_listener resume];
			}
		}

		core_listener.delegate = core;
		plan_listener.delegate = plans;
		[core_listener resume];
		[plan_listener resume];
		if (sim_profile || (have_args && boot_arg_number(args, "tel_old=") == 1)) {
			old_service();
		}
#if HAKIOS_MUNCH_VOICE
		start_call_provider(voice);
#endif
		[NSRunLoop.mainRunLoop run];
	}
	return 0;
}
