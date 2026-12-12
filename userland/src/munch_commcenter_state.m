/*
 * SPDX-License-Identifier: MIT
 * Adapted from JopangJovan/hackios-xnu-kernel-umi, umi_commcenter_state.m.
 * The 20F66 firmware reply follows the legacy request in hk_telephony.m;
 * SDX55 software version reporting follows dekefake/hackios-op8pro.
 * Signal object and notification projection follow the Munch telephony provider.
 *
 * Copyright (c) 2025-2026 the HakiOS authors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
/* Project the active SDX55 subscription and Internet bearer into 20F66 CommCenter. */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/sysctl.h>
#include <sys/hakios.munch_commcenter.h>
#include <sys/hakios.munch_data.h>
#include "munch_commcenter_slots.h"

__attribute__((visibility("hidden"))) void munch_commcenter_console(const char *message);
__attribute__((visibility("hidden"))) int munch_dsds_enabled(void);

/* stderr goes nowhere in CommCenter: format into the console helper instead. */
#define cc_log(...) do { char cc_line_[200]; snprintf(cc_line_, sizeof(cc_line_), __VA_ARGS__); \
    munch_commcenter_console(cc_line_); } while (0)

extern int proc_name(int pid, void *buffer, uint32_t size);

/* Name the client process behind a query, for the bounded traces below. */
static const char *peer_name(int pid, char name[64])
{
    name[0] = 0;
    if (pid <= 0 || proc_name(pid, name, 64) <= 0) strlcpy(name, "?", 64);
    return name;
}

static const char *current_peer(char name[64])
{
    NSXPCConnection *peer = [NSXPCConnection currentConnection];
    return peer_name(peer ? [peer processIdentifier] : 0, name);
}

@interface CTXPCServiceSubscriptionContext : NSObject <NSCopying>
+ (instancetype)contextWithSlot:(NSInteger)slot;
- (NSInteger)slotID;
- (NSUUID *)uuid;
- (void)setIsSimPresent:(BOOL)present;
- (void)setIsSimGood:(BOOL)ready;
- (void)setUserDataPreferred:(NSNumber *)preferred;
- (void)setUserDefaultVoice:(NSNumber *)preferred;
@end

@interface CTXPCServiceSubscriptionInfo : NSObject <NSCopying>
- (NSArray *)subscriptions;
- (void)setSubscriptions:(NSArray *)subscriptions;
- (void)setSubscriptionsInUse:(NSArray *)subscriptions;
- (void)setSubscriptionsValid:(NSNumber *)valid;
@end

@interface CTXPCContexts : NSObject <NSCopying>
- (NSArray *)subscriptions;
- (void)setSubscriptions:(NSArray *)subscriptions;
- (void)setDataPreferred:(NSUUID *)preferred;
- (void)setVoicePreferred:(NSUUID *)preferred;
@end

@interface CTXPCContextInfo : NSObject
+ (instancetype)contextWithUUID:(NSUUID *)uuid andAccountID:(NSString *)account andSlot:(NSInteger)slot;
- (NSInteger)slotID;
- (NSUUID *)uuid;
@end

@interface CTDataConnectionStatus : NSObject <NSCopying>
- (void)setPdp:(NSNumber *)pdp;
- (void)setState:(int)state;
- (void)setInterfaceName:(NSString *)name;
- (void)setApnName:(NSString *)name;
- (void)setIpFamily:(int)family;
- (void)setSuspended:(BOOL)suspended;
- (void)setPublicNetAllowed:(BOOL)allowed;
@end

@interface CTDataStatus : NSObject <NSCopying>
- (void)setAttached:(BOOL)attached;
- (void)setDataSim:(BOOL)dataSim;
- (void)setCellularDataPossible:(BOOL)possible;
- (void)setActiveContexts:(unsigned)active;
- (void)setTotalActiveContexts:(unsigned)active;
@end

extern NSString *const kCTSIMSupportSIMStatusReady;
extern NSString *const kCTSIMSupportSIMStatusInserted;
extern NSString *const kCTSIMSupportSIMStatusPINLocked;
extern NSString *const kCTSIMSupportSIMStatusPUKLocked;
extern NSString *const kCTSIMSupportSIMStatusMemoryFailure;

@interface CTRegistrationDisplayStatus : NSObject <NSCopying>
- (void)setRegistrationDisplayStatus:(NSString *)status;
- (void)setIsInHomeCountry:(BOOL)home;
@end

@interface CTSignalStrengthInfo : NSObject
- (void)setBars:(NSNumber *)bars;
- (void)setDisplayBars:(NSNumber *)bars;
- (void)setMaxDisplayBars:(NSNumber *)bars;
@end

@interface CTMobileEquipmentInfo : NSObject
- (NSString *)IMEI;
- (void)setIMEI:(NSString *)imei;
- (NSInteger)slotId;
- (void)setSlotId:(NSInteger)slot;
@end

@interface CTMobileEquipmentInfoList : NSObject
- (NSArray<CTMobileEquipmentInfo *> *)meInfoList;
- (void)setMeInfoList:(NSArray<CTMobileEquipmentInfo *> *)entries;
@end

@interface NSXPCConnection (MunchIdentityEntitlement)
- (id)valueForEntitlement:(NSString *)entitlement;
@end

@interface NSObject (MunchSignalNotifications)
- (id)notificationProxy;
- (void)signalStrengthChanged:(CTXPCServiceSubscriptionContext *)context info:(CTSignalStrengthInfo *)info;
@end

enum {
    internetContext = 0,
    activeContext = 2,
    ipv4Context = 1,
};

typedef void (^Result)(id value, NSError *error);
typedef void (*ContextMethod)(id self, SEL name, id context, Result result);

/* The iOS 16.5 SDK does not ship the XPC headers. These are the same
 * libSystem entry points the legacy provider uses. */
typedef void *MunchXPC;
extern const char _xpc_type_dictionary, _xpc_type_bool, _xpc_type_uint64;
extern uint64_t xpc_uint64_get_value(void *);
extern bool xpc_bool_get_value(void *);
extern void xpc_dictionary_set_uint64(void *, const char *, uint64_t);
extern const void *xpc_get_type(MunchXPC);
extern MunchXPC xpc_dictionary_create_reply(MunchXPC);
extern const char *xpc_dictionary_get_string(MunchXPC, const char *);
extern MunchXPC xpc_dictionary_get_value(MunchXPC, const char *);
extern bool xpc_dictionary_get_bool(MunchXPC, const char *);
extern void xpc_dictionary_set_value(MunchXPC, const char *, MunchXPC);
extern void xpc_dictionary_set_bool(MunchXPC, const char *, bool);
extern void xpc_dictionary_set_string(MunchXPC, const char *, const char *);
extern void xpc_connection_send_message(MunchXPC, MunchXPC);
extern MunchXPC xpc_dictionary_get_remote_connection(MunchXPC);
extern int xpc_connection_get_pid(MunchXPC);

extern void xpc_dictionary_handoff_reply(MunchXPC, dispatch_queue_t, dispatch_block_t);

static const char firmware_key[] = "kRadioModuleFirmwareVersion";
static const char valid_key[] = "kRadioModuleValid";
static const char firmware_reply_key[] = "com.hakios.munch.firmware-reply";

static const char dual_reply_key[] = "com.hakios.munch.dual-reply";
static const char packet_reply_key[] = "com.hakios.munch.packet-reply";
static const char packet_error_key[] = "com.hakios.munch.packet-error";

/* munch_commcenter=0: the kernel runs the data bearer and stock CommCenter never brings its own
 * radio up, so its legacy Cellular Data answers (Settings' switch, Control Center's) say "not
 * capable" and its setter goes nowhere. While the kernel owns the bearer, answer kPacketGetProperty
 * from munch_data_request and hand kPacketSetProperty[WithReply]'s kEnableCellularData to it. */
static int read_int_sysctl(const char *name, int fallback)
{
    int value = 0;
    size_t size = sizeof(value);
    return sysctlbyname(name, &value, &size, NULL, 0) || size != sizeof(value) ? fallback : value;
}

static bool kernel_owns_data(void)
{
    return read_int_sysctl(MUNCH_DATA_OWNER, 0) == 1;
}

/* 0 when done, else the errno for the legacy reply's kError. */
static int apply_data_setting(MunchXPC request)
{
    MunchXPC setting = xpc_dictionary_get_value(request, "kEnableCellularData");
    if (!setting) setting = xpc_dictionary_get_value(request, "kEnableCellularDataEx");
    if (!setting || xpc_get_type(setting) != &_xpc_type_bool) return EINVAL;
    int enabled = xpc_bool_get_value(setting);
    int error = sysctlbyname(MUNCH_DATA_REQUEST, NULL, NULL, &enabled, sizeof(enabled)) ? errno : 0;
    cc_log("Munch CC state: cellular data %s from the legacy switch rc=%d\n", enabled ? "on" : "off", error);
    return error;
}

static void supply_packet(MunchXPC reply)
{
    MunchXPC marker = xpc_dictionary_get_value(reply, packet_error_key);
    if (marker && xpc_get_type(marker) == &_xpc_type_uint64) {
        xpc_dictionary_set_uint64(reply, "kError", xpc_uint64_get_value(marker));
        xpc_dictionary_set_value(reply, packet_error_key, NULL);
        return;
    }
    int status = read_int_sysctl(MUNCH_DATA_STATUS, MUNCH_DATA_UNAVAILABLE);
    bool requested = read_int_sysctl(MUNCH_DATA_REQUEST, 0) != 0;
    bool capable = status != MUNCH_DATA_UNAVAILABLE;
    xpc_dictionary_set_bool(reply, "kEnableCellularData", requested);
    xpc_dictionary_set_bool(reply, "kEnableCellularDataEx", requested);
    xpc_dictionary_set_bool(reply, "kCellularDataEnabled", requested);
    xpc_dictionary_set_bool(reply, "kCellularDataCapable", capable);
    xpc_dictionary_set_bool(reply, "kCellularDataDisallow", !capable);
    static unsigned traced;
    if (__atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) < 6)
        cc_log("Munch CC state: legacy cellular data enabled %d capable %d (data state %d)\n",
            requested, capable, status);
}

static bool take_packet_marker(MunchXPC reply)
{
    if (!reply || xpc_get_type(reply) != &_xpc_type_dictionary ||
        !xpc_dictionary_get_bool(reply, packet_reply_key)) return false;
    xpc_dictionary_set_value(reply, packet_reply_key, NULL);
    return true;
}

/* kPacketSetProperty has no reply, so it never passes xpc_dictionary_create_reply: catch it
 * where the legacy dispatcher reads the request name. Setting the same value twice is harmless. */
static const char *track_request_name(MunchXPC message, const char *key)
{
    const char *value = xpc_dictionary_get_string(message, key);
    if (value && key && !strcmp(key, "kRequest") && !strcmp(value, "kPacketSetProperty") && kernel_owns_data())
        (void)apply_data_setting(message);
    return value;
}

/* Trace the distinct legacy kRequest names CommCenter answers (names only). */
static void trace_legacy_request(const char *name)
{
    static char seen[24][48];
    static unsigned count;
    static dispatch_once_t once;
    static dispatch_queue_t queue;
    dispatch_once(&once, ^{ queue = dispatch_queue_create("munch.cc.legacy-trace", NULL); });
    NSString *copy = [NSString stringWithUTF8String:name];
    dispatch_async(queue, ^{
        const char *text = copy.UTF8String;
        if (!text) return;
        for (unsigned i = 0; i < count; i++) if (!strncmp(seen[i], text, sizeof(seen[0]) - 1)) return;
        if (count >= sizeof(seen) / sizeof(seen[0])) return;
        strlcpy(seen[count++], text, sizeof(seen[0]));
        cc_log("Munch CC state: legacy request %.47s\n", text);
    });
}

static MunchXPC track_firmware_reply(MunchXPC request)
{
    MunchXPC reply = xpc_dictionary_create_reply(request);
    const char *request_name = reply ? xpc_dictionary_get_string(request, "kRequest") : NULL;
    if (request_name) {
        trace_legacy_request(request_name);
        /* Settings asks through _CTServerConnectionCopyDualSimCapability, not the
         * CTXPCClientHandler selector. Mark the reply and fill it after the stock handler. */
        if (!strcmp(request_name, "kSubscriberGetDualSimCapability")) {
            xpc_dictionary_set_bool(reply, dual_reply_key, true);
        }
        if (!strcmp(request_name, "kPacketGetProperty") && kernel_owns_data()) {
            xpc_dictionary_set_bool(reply, packet_reply_key, true);
        } else if (!strcmp(request_name, "kPacketSetPropertyWithReply") && kernel_owns_data()) {
            xpc_dictionary_set_uint64(reply, packet_error_key, (uint64_t)apply_data_setting(request));
            xpc_dictionary_set_bool(reply, packet_reply_key, true);
        }
    }
    if (reply && xpc_dictionary_get_value(request, firmware_key)) {
        const char *name = xpc_dictionary_get_string(request, "kRequest");
        static unsigned seen;
        if (__atomic_fetch_add(&seen, 1, __ATOMIC_RELAXED) < 6) {
            char line[160];
            MunchXPC remote = xpc_dictionary_get_remote_connection(request);
            char who[64];
            snprintf(line, sizeof(line), "Munch CC state: firmware request %.80s from %.40s\n",
                name ? name : "(no kRequest)", peer_name(remote ? xpc_connection_get_pid(remote) : 0, who));
            munch_commcenter_console(line);
        }
        if (name && !strcmp(name, "kRadioModuleGetProperty")) {
            xpc_dictionary_set_bool(reply, firmware_reply_key, true);
        }
    }
    return reply;
}

static bool take_firmware_marker(MunchXPC reply)
{
    if (!reply || xpc_get_type(reply) != &_xpc_type_dictionary ||
        !xpc_dictionary_get_bool(reply, firmware_reply_key)) return false;
    xpc_dictionary_set_value(reply, firmware_reply_key, NULL);
    return true;
}

static void supply_firmware_version(MunchXPC reply)
{
    /* Wait for the stock handler to populate the radio reply. Leave error
     * replies from the dispatcher and all other requests on their stock paths. */
    static unsigned failures;
    MunchXPC valid = xpc_dictionary_get_value(reply, valid_key);
    if (!valid || xpc_get_type(valid) != &_xpc_type_bool) {
        if (__atomic_fetch_add(&failures, 1, __ATOMIC_RELAXED) < 4)
            munch_commcenter_console(valid ? "Munch CC state: firmware reply valid key not a bool\n" :
                "Munch CC state: firmware reply without kRadioModuleValid\n");
        return;
    }
    char revision[MUNCH_MODEM_REVISION_MAX + 1];
    size_t length = sizeof(revision);
    if (sysctlbyname(MUNCH_MODEM_REVISION, revision, &length, NULL, 0) ||
        length < 2 || length > sizeof(revision) || revision[length - 1] ||
        strnlen(revision, length) != length - 1) {
        if (__atomic_fetch_add(&failures, 1, __ATOMIC_RELAXED) < 4) {
            char line[120];
            snprintf(line, sizeof(line), "Munch CC state: firmware sysctl failed errno %d length %zu\n", errno, length);
            munch_commcenter_console(line);
        }
        return;
    }

    xpc_dictionary_set_string(reply, firmware_key, revision);
    xpc_dictionary_set_bool(reply, valid_key, true);
    static unsigned reported;
    if (!__atomic_exchange_n(&reported, 1, __ATOMIC_RELAXED)) {
        munch_commcenter_console("Munch CC state: answered 20F66 modem firmware query\n");
    }
}

static bool take_dual_marker(MunchXPC reply)
{
    if (!reply || xpc_get_type(reply) != &_xpc_type_dictionary ||
        !xpc_dictionary_get_bool(reply, dual_reply_key)) return false;
    xpc_dictionary_set_value(reply, dual_reply_key, NULL);
    return true;
}

static BOOL read_cell(struct x55_sim_status *cell);

/* 20F66 kCTServerConnectionDualSimCapability: 1 single SIM, 2 dual SIM (the legacy provider's
 * hk_telephony.m answer). Report dual only with munch_dsds=1 and while both X55 cards are ready. */
static void supply_dual_capability(MunchXPC reply)
{
    struct x55_sim_status cell;
    if (!munch_dsds_enabled()) return;
    MunchXPC stock = xpc_dictionary_get_value(reply, "kSubscriberDualSimCapabilityKey");
    uint64_t stock_value = stock && xpc_get_type(stock) == &_xpc_type_uint64 ? xpc_uint64_get_value(stock) : 99;
    BOOL dual = read_cell(&cell) && munch_cc_slots(&cell, true).physical[1] == 2;
    if (dual) xpc_dictionary_set_uint64(reply, "kSubscriberDualSimCapabilityKey", 2);
    static unsigned traced;
    if (__atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) < 6) {
        cc_log("Munch CC state: legacy dual SIM capability stock %llu reported %llu\n",
            (unsigned long long)stock_value, (unsigned long long)(dual ? 2 : stock_value));
    }
}

static void send_firmware_reply(MunchXPC peer, MunchXPC reply)
{
    if (take_packet_marker(reply)) supply_packet(reply);
    if (take_firmware_marker(reply)) supply_firmware_version(reply);
    if (take_dual_marker(reply)) supply_dual_capability(reply);
    xpc_connection_send_message(peer, reply);
}

static void handoff_firmware_reply(MunchXPC reply, dispatch_queue_t queue, dispatch_block_t handler)
{
    if (take_packet_marker(reply)) {
        id retained_packet = (__bridge id)reply;
        xpc_dictionary_handoff_reply(reply, queue, ^{
            handler();
            supply_packet((__bridge MunchXPC)retained_packet);
        });
        return;
    }
    if (take_dual_marker(reply)) {
        id retained_dual = (__bridge id)reply;
        xpc_dictionary_handoff_reply(reply, queue, ^{
            handler();
            supply_dual_capability((__bridge MunchXPC)retained_dual);
        });
        return;
    }
    if (!take_firmware_marker(reply)) {
        xpc_dictionary_handoff_reply(reply, queue, handler);
        return;
    }
    /* The legacy dispatcher hands this reply to libxpc. Its block runs the
     * stock radio handler synchronously. Keep the dictionary alive through
     * the update, before libxpc sends the handed-off reply. */
    id retained_reply = (__bridge id)reply;
    xpc_dictionary_handoff_reply(reply, queue, ^{
        handler();
        supply_firmware_version((__bridge MunchXPC)retained_reply);
    });
}

__attribute__((used, section("__DATA,__interpose"))) static const struct {
    const void *replacement, *original;
} firmware_interposes[] = {
    {track_firmware_reply, xpc_dictionary_create_reply},
    {send_firmware_reply, xpc_connection_send_message},
    {handoff_firmware_reply, xpc_dictionary_handoff_reply},
    {track_request_name, xpc_dictionary_get_string},
};

static BOOL read_cell(struct x55_sim_status *cell)
{
    size_t length = sizeof(*cell);
    return !sysctlbyname(X55_SIM_STATUS_SYSCTL, cell, &length, NULL, 0) &&
        length == sizeof(*cell) && cell->version == X55_SIM_STATUS_VERSION && cell->active;
}

static void (*original_equipment)(id self, SEL name, Result result);

static void report_equipment(id self, SEL name, Result result)
{
    NSXPCConnection *peer = [NSXPCConnection currentConnection];
    if (!result || ![peer respondsToSelector:@selector(valueForEntitlement:)]) {
        original_equipment(self, name, result);
        return;
    }
    id fine = [peer valueForEntitlement:@"com.apple.CommCenter.fine-grained"];
    id get = [peer valueForEntitlement:@"com.apple.coretelephony.Identity.get"];
    BOOL allowed = ([fine isKindOfClass:NSArray.class] && [fine containsObject:@"identity"]) ||
        ([get isKindOfClass:NSNumber.class] && [get boolValue]);
    static unsigned traced;
    if (__atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) < 12) {
        char who[64];
        cc_log("Munch CC state: equipment identity query from %s, entitled %d\n", current_peer(who), allowed);
    }
    if (!allowed) {
        original_equipment(self, name, result);
        return;
    }

    original_equipment(self, name, ^(id value, NSError *error) {
        CTMobileEquipmentInfoList *stock = value;
        Class list_class = NSClassFromString(@"CTMobileEquipmentInfoList");
        Class entry_class = NSClassFromString(@"CTMobileEquipmentInfo");
        if (error || (stock && ![stock isKindOfClass:list_class]) ||
            ![list_class instancesRespondToSelector:@selector(meInfoList)] ||
            ![list_class instancesRespondToSelector:@selector(setMeInfoList:)] ||
            ![entry_class instancesRespondToSelector:@selector(slotId)] ||
            ![entry_class instancesRespondToSelector:@selector(setSlotId:)] ||
            ![entry_class instancesRespondToSelector:@selector(IMEI)] ||
            ![entry_class instancesRespondToSelector:@selector(setIMEI:)]) {
            result(stock, error);
            return;
        }
        /* DMS Get Serial Numbers returns a device identity. Fill only the
         * first equipment entry and retain any stock per-slot data. */
        NSArray *stock_entries = [stock meInfoList];
        NSUInteger first = NSNotFound;
        CTMobileEquipmentInfo *entry = nil;
        for (CTMobileEquipmentInfo *candidate in stock_entries) {
            if ([candidate isKindOfClass:entry_class] && [candidate slotId] == 1) {
                first = [stock_entries indexOfObjectIdenticalTo:candidate];
                entry = candidate;
                break;
            }
        }
        if (![entry IMEI].length) {
            /* Keep the stock reply and anything it caches free of our
             * identity. Only the entitled connection gets a fresh list. */
            CTMobileEquipmentInfo *private_entry = entry && [entry conformsToProtocol:@protocol(NSCopying)] ?
                [(id<NSCopying>)entry copyWithZone:NULL] : entry ? nil : [entry_class new];
            if (!private_entry || private_entry == entry) {
                result(stock, error);
                return;
            }
            char digits[15];
            size_t length = sizeof(digits);
            NSString *imei = nil;
            int status = sysctlbyname("kern.hakios.munch_imei", digits, &length, NULL, 0);
            int read_error = status == 0 ? 0 : errno;
            if (status == 0 && length == sizeof(digits)) {
                imei = [[NSString alloc] initWithBytes:digits length:length encoding:NSASCIIStringEncoding];
            }
            memset_s(digits, sizeof(digits), 0, sizeof(digits));
            if (imei) {
                CTMobileEquipmentInfoList *list = [list_class new];
                NSMutableArray *entries = [stock_entries mutableCopy] ?: [NSMutableArray array];
                [private_entry setSlotId:1];
                [private_entry setIMEI:imei];
                if (first == NSNotFound) [entries addObject:private_entry];
                else entries[first] = private_entry;
                [list setMeInfoList:entries];
                stock = list;
                static unsigned reported;
                if (!__atomic_exchange_n(&reported, 1, __ATOMIC_RELAXED)) {
                    munch_commcenter_console("Munch CC state: answered 20F66 equipment identity query\n");
                }
            } else {
                static unsigned reported_unavailable;
                if (!__atomic_exchange_n(&reported_unavailable, 1, __ATOMIC_RELAXED)) {
                    munch_commcenter_console(read_error == EPERM || read_error == EACCES ?
                        "Munch CC state: equipment identity read denied\n" :
                        "Munch CC state: equipment identity unavailable\n");
                }
            }
        }
        result(stock, error);
    });
}

static CTXPCServiceSubscriptionContext *service_context(unsigned slot)
{
    Class cls = NSClassFromString(@"CTXPCServiceSubscriptionContext");
    if (![cls respondsToSelector:@selector(contextWithSlot:)]) return nil;
    @try {
        CTXPCServiceSubscriptionContext *value = [cls contextWithSlot:slot];
        return [value slotID] == (NSInteger)slot && [value uuid] ? value : nil;
    } @catch (__unused NSException *exception) {
        return nil;
    }
}

static CTXPCContextInfo *active_context(CTXPCServiceSubscriptionContext *service)
{
    Class cls = NSClassFromString(@"CTXPCContextInfo");
    SEL make = @selector(contextWithUUID:andAccountID:andSlot:);
    if (!service || ![cls respondsToSelector:make]) return nil;
    @try {
        CTXPCContextInfo *value = [cls contextWithUUID:[service uuid] andAccountID:nil andSlot:[service slotID]];
        return [value slotID] == [service slotID] && [[value uuid] isEqual:[service uuid]] ? value : nil;
    } @catch (__unused NSException *exception) {
        return nil;
    }
}

static struct munch_cc_slots mapped_slots(const struct x55_sim_status *cell)
{
    BOOL dual = NO;
    if (cell->card[0] == X55_SIM_READY && cell->card[1] == X55_SIM_READY) {
        CTXPCServiceSubscriptionContext *first = service_context(1);
        CTXPCServiceSubscriptionContext *second = service_context(2);
        dual = first && second && ![[first uuid] isEqual:[second uuid]] &&
            active_context(first) && active_context(second);
        static unsigned reported;
        unsigned bit = dual ? 1u : 2u;
        if (!(__atomic_fetch_or(&reported, bit, __ATOMIC_RELAXED) & bit)) {
            cc_log("Munch CC state: two ready SIMs, %s\n",
                dual ? "two distinct 20F66 contexts" : "single line because the 20F66 contexts did not validate");
        }
    }
    return munch_cc_slots(cell, dual);
}

static BOOL has_internet_bearer(const struct x55_sim_status *cell)
{
    struct munch_commcenter_pdp pdp;
    size_t size = sizeof(pdp);
    if (!cell->selected || sysctlbyname(MUNCH_COMMCENTER_PDP, &pdp, &size, NULL, 0) ||
        size != sizeof(pdp) || pdp.family != 4 || pdp.subscription != cell->selected) return NO;
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list)) return NO;
    BOOL live = NO;
    for (struct ifaddrs *entry = list; entry; entry = entry->ifa_next) {
        if (strcmp(entry->ifa_name, "en1") || !(entry->ifa_flags & IFF_UP) ||
            !entry->ifa_addr || entry->ifa_addr->sa_family != AF_INET) continue;
        uint32_t address = ntohl(((struct sockaddr_in *)entry->ifa_addr)->sin_addr.s_addr);
        if (address && (address >> 16) != 0xa9fe) {
            live = YES;
            break;
        }
    }
    freeifaddrs(list);
    return live;
}

static unsigned maps_line(id context, const struct munch_cc_slots *slots)
{
    if (!context) return slots->preferred ? slots->preferred : 1;
    Class cls = NSClassFromString(@"CTXPCServiceSubscriptionContext");
    if (![context isKindOfClass:cls]) return 0;
    NSInteger slot = [context slotID];
    if (slot < 1 || slot > X55_SIM_LINES || !slots->physical[slot - 1]) return 0;
    return [[context uuid] isEqual:[service_context((unsigned)slot) uuid]] ? (unsigned)slot : 0;
}

static NSArray *reported_subscriptions(NSArray *existing, const struct x55_sim_status *cell,
    const struct munch_cc_slots *slots)
{
    if (existing && ![existing isKindOfClass:NSArray.class]) return existing;
    NSMutableArray *reported = [NSMutableArray arrayWithCapacity:X55_SIM_LINES];
    for (unsigned slot = 1; slot <= X55_SIM_LINES; slot++) {
        unsigned physical = slots->physical[slot - 1];
        if (!physical) continue;
        CTXPCServiceSubscriptionContext *context = service_context(slot);
        if (!context) return existing;
        for (id candidate in existing) {
            if (maps_line(candidate, slots) == slot) {
                context = [candidate copy] ?: context;
                break;
            }
        }
        [context setIsSimPresent:YES];
        [context setIsSimGood:cell->card[physical - 1] == X55_SIM_READY];
        [context setUserDefaultVoice:@(slots->preferred == slot)];
        [context setUserDataPreferred:@(slots->preferred == slot)];
        [reported addObject:context];
    }
    return reported.count ? reported : existing;
}

static id (*original_info)(id, SEL);
static id report_info(id self, SEL name)
{
    CTXPCServiceSubscriptionInfo *stock = original_info(self, name);
    Class cls = NSClassFromString(@"CTXPCServiceSubscriptionInfo");
    struct x55_sim_status cell;
    if ((stock && ![stock isKindOfClass:cls]) || !read_cell(&cell)) return stock;
    struct munch_cc_slots slots = mapped_slots(&cell);
    NSArray *existing = [stock subscriptions];
    NSArray *lines = reported_subscriptions(existing, &cell, &slots);
    if (lines == existing) return stock;
    CTXPCServiceSubscriptionInfo *value = [stock copy] ?: [cls new];
    [value setSubscriptions:lines];
    if ([value respondsToSelector:@selector(setSubscriptionsInUse:)]) {
        NSMutableArray *ready = [NSMutableArray arrayWithCapacity:lines.count];
        for (CTXPCServiceSubscriptionContext *context in lines) {
            unsigned physical = slots.physical[[context slotID] - 1];
            if (cell.card[physical - 1] == X55_SIM_READY) [ready addObject:context];
        }
        [value setSubscriptionsInUse:ready];
    }
    [value setSubscriptionsValid:@YES];
    return value;
}

static id (*original_active)(id, SEL);
static id report_active(id self, SEL name)
{
    CTXPCContexts *stock = original_active(self, name);
    struct x55_sim_status cell;
    Class cls = NSClassFromString(@"CTXPCContexts");
    if ((stock && ![stock isKindOfClass:cls]) || !read_cell(&cell)) return stock;
    struct munch_cc_slots slots = mapped_slots(&cell);
    NSMutableArray *contexts = [NSMutableArray arrayWithCapacity:X55_SIM_LINES];
    NSUUID *preferred = nil;
    for (unsigned slot = 1; slot <= X55_SIM_LINES; slot++) {
        unsigned physical = slots.physical[slot - 1];
        if (!physical || cell.card[physical - 1] != X55_SIM_READY) continue;
        /* 20F66 decodes ContextInfo here and ServiceSubscriptionContext in SubscriptionInfo. */
        CTXPCContextInfo *context = active_context(service_context(slot));
        if (!context) return stock;
        [contexts addObject:context];
        if (slot == slots.preferred) preferred = [context uuid];
    }
    if (!contexts.count) return stock;
    CTXPCContexts *value = [stock copy] ?: [cls new];
    [value setSubscriptions:contexts];
    [value setDataPreferred:preferred];
    [value setVoicePreferred:preferred];
    return value;
}

static unsigned read_line(id context, struct x55_sim_status *cell, struct munch_cc_slots *slots)
{
    if (!read_cell(cell)) return 0;
    *slots = mapped_slots(cell);
    unsigned slot = maps_line(context, slots);
    return slot && slots->physical[slot - 1] ? slot : 0;
}

static ContextMethod original_sim;
static void report_sim(id self, SEL name, id context, Result result)
{
    if (!result) { original_sim(self, name, context, result); return; }
    original_sim(self, name, context, ^(id value, NSError *error) {
        struct x55_sim_status cell;
        struct munch_cc_slots slots;
        unsigned slot = read_line(context, &cell, &slots);
        if (!error && slot) {
            switch (cell.card[slots.physical[slot - 1] - 1]) {
            case X55_SIM_READY: value = kCTSIMSupportSIMStatusReady; break;
            case X55_SIM_PIN: value = kCTSIMSupportSIMStatusPINLocked; break;
            case X55_SIM_PUK: value = kCTSIMSupportSIMStatusPUKLocked; break;
            case X55_SIM_ERROR: value = kCTSIMSupportSIMStatusMemoryFailure; break;
            default: value = kCTSIMSupportSIMStatusInserted; break;
            }
        }
        result(value, error);
    });
}

static ContextMethod original_operator, original_localized_operator, original_short_operator;
static void report_operator(id self, SEL name, id context, Result result)
{
    ContextMethod original = original_operator;
    if (name == @selector(copyLocalizedOperatorName:completion:)) original = original_localized_operator;
    if (name == @selector(copyAbbreviatedOperatorName:completion:)) original = original_short_operator;
    if (!result) { original(self, name, context, result); return; }
    char who[64];
    current_peer(who);
    NSString *caller = [NSString stringWithUTF8String:who];
    original(self, name, context, ^(id value, NSError *error) {
        struct x55_sim_status cell;
        struct munch_cc_slots slots;
        unsigned slot = read_line(context, &cell, &slots);
        id stock = value;
        if (!error && slot) {
            int index = munch_cc_nas_index(&cell, slots.physical[slot - 1]);
            const struct x55_sim_line *line = index < 0 ? NULL : &cell.line[index];
            value = line && line->registered && line->operator_name[0] ?
                [[NSString alloc] initWithBytes:line->operator_name
                    length:strnlen(line->operator_name, sizeof(line->operator_name))
                    encoding:NSUTF8StringEncoding] : nil;
        }
        static unsigned traced;
        if (__atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) < 24) {
            cc_log("Munch CC state: %s slot %u from %s: stock \"%.40s\" reported \"%.40s\"\n",
                sel_getName(name), slot, caller.UTF8String,
                [stock isKindOfClass:NSString.class] ? [stock UTF8String] : "-",
                [value isKindOfClass:NSString.class] ? [value UTF8String] : "-");
        }
        result(value, error);
    });
}

/* About's Carrier row reads CarrierName from the SIM's carrier bundle. Stock
 * CommCenter has no SIM home network here, so the lookup comes back empty.
 * Name the home operator only when the line is registered at home. */
static void (*original_bundle_value)(id, SEL, id, id, id, Result);
static void report_bundle_value(id self, SEL name, id context, id keys, id type, Result result)
{
    static unsigned keys_traced;
    if (__atomic_fetch_add(&keys_traced, 1, __ATOMIC_RELAXED) < 40) {
        char who[64];
        NSString *joined = [keys isKindOfClass:NSArray.class] ? [keys componentsJoinedByString:@"/"] : @"?";
        cc_log("Munch CC state: bundle key %.80s from %s\n", joined.UTF8String, current_peer(who));
    }
    /* No carrier bundle matches the X55 SIMs, so Settings hides the APN entry
     * (Cellular Data Network). Allow editing whatever the bundle says. */
    if (result && [keys isKindOfClass:NSArray.class] && [keys isEqualToArray:@[@"AllowEDGEEditing"]]) {
        original_bundle_value(self, name, context, keys, type, ^(id value, NSError *error) {
            BOOL stock = [value respondsToSelector:@selector(boolValue)] && [value boolValue];
            static unsigned traced;
            if (__atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) < 4) {
                cc_log("Munch CC state: AllowEDGEEditing stock %s error %ld, reported yes\n",
                    value ? (stock ? "yes" : "no") : "unset", (long)error.code);
            }
            result(@YES, nil);
        });
        return;
    }
    if (!result || ![keys isKindOfClass:NSArray.class] || ![keys isEqualToArray:@[@"CarrierName"]]) {
        original_bundle_value(self, name, context, keys, type, result);
        return;
    }
    original_bundle_value(self, name, context, keys, type, ^(id value, NSError *error) {
        struct x55_sim_status cell;
        struct munch_cc_slots slots;
        unsigned slot = read_line(context, &cell, &slots);
        BOOL empty = !value || value == NSNull.null || ([value isKindOfClass:NSString.class] && ![value length]);
        if (empty && slot) {
            int index = munch_cc_nas_index(&cell, slots.physical[slot - 1]);
            const struct x55_sim_line *line = index < 0 ? NULL : &cell.line[index];
            if (line && line->registered && line->operator_name[0] && cell.roaming[index] == X55_SIM_ROAM_HOME) {
                value = [[NSString alloc] initWithBytes:line->operator_name
                    length:strnlen(line->operator_name, sizeof(line->operator_name))
                    encoding:NSUTF8StringEncoding];
                error = nil;
            }
        }
        static unsigned traced;
        if (__atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) < 8) {
            cc_log("Munch CC state: CarrierName slot %u stock %s, reported \"%.40s\"\n", slot,
                empty ? "empty" : "set", [value isKindOfClass:NSString.class] ? [value UTF8String] : "-");
        }
        result(value, error);
    });
}

/* Trace only: what stock CommCenter answers for the dual SIM capability. */
static void (*original_dual_capability)(id, SEL, Result);
/* getDualSimCapability: answers its completion with a plain integer (the capability enum), not an
 * object: wrapping the block and touching that value as an id (retain, -description) faulted at
 * address 0x4 and crashed CommCenter in a loop from run127 on. Only note the caller and pass the
 * completion through untouched; Settings' legacy kSubscriberGetDualSimCapability answer is
 * supply_dual_capability()'s job. */
static void report_dual_capability(id self, SEL name, Result result)
{
    static unsigned traced;
    if (result && __atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) < 8) {
        char who[64];
        current_peer(who);
        cc_log("Munch CC state: dual SIM capability asked by %s\n", who);
    }
    original_dual_capability(self, name, result);
}

/* The dialer sends *#06# to CommCenter as a CallKit MMI action, and 20F66 CommCenter
 * passes it to the baseband as a USSD string. The SDX55 does not answer it locally, so
 * show the device identity from DMS here and fulfil the action. Never log the digits. */
typedef SInt32 (*DisplayNotice)(CFTimeInterval timeout, CFOptionFlags flags, CFURLRef icon, CFURLRef sound,
    CFURLRef localization, CFStringRef header, CFStringRef message, CFStringRef button);

/* Show the DMS device identity for a *#06# action. Returns NO when the caller should run
 * the stock action (another code, or no identity yet). */
static BOOL show_device_identity(id action, BOOL start_call, NSString *code)
{
    BOOL identity = [code isKindOfClass:NSString.class] && [code isEqualToString:@"*#06#"];
    static unsigned traced;
    if (__atomic_fetch_add(&traced, 1, __ATOMIC_RELAXED) < 12) {
        cc_log("Munch CC state: %s action, %lu characters, device identity code %d\n",
            start_call ? "start call" : "MMI code",
            (unsigned long)([code isKindOfClass:NSString.class] ? code.length : 0), identity);
    }
    SEL finish = start_call ? @selector(fail) : @selector(fulfill);
    if (!identity || ![action respondsToSelector:finish]) return NO;
    char digits[15];
    size_t length = sizeof(digits);
    NSString *imei = nil;
    if (!sysctlbyname("kern.hakios.munch_imei", digits, &length, NULL, 0) && length == sizeof(digits)) {
        imei = [[NSString alloc] initWithBytes:digits length:length encoding:NSASCIIStringEncoding];
    }
    memset_s(digits, sizeof(digits), 0, sizeof(digits));
    if (!imei) {
        munch_commcenter_console("Munch CC state: device identity code without a DMS identity\n");
        return NO;
    }
    /* A start-call action for *#06# places no call: fail it, as the stock manufacturer MMI path does. */
    ((void (*)(id, SEL))objc_msgSend)(action, finish);
    /* CFUserNotification is SPI on iOS; 20F66 CommCenter already links and uses it. */
    DisplayNotice display = (DisplayNotice)dlsym(RTLD_DEFAULT, "CFUserNotificationDisplayNotice");
    if (!display) {
        munch_commcenter_console("Munch CC state: device identity notice unavailable\n");
        return YES;
    }
    NSString *message = [@"IMEI: " stringByAppendingString:imei];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        SInt32 status = display(0, 0, NULL, NULL, NULL, CFSTR("Device Info"), (__bridge CFStringRef)message, CFSTR("OK"));
        cc_log("Munch CC state: device identity notice status %d\n", (int)status);
    });
    return YES;
}

static void (*original_mmi_action)(id, SEL, id, id);
static void report_mmi_action(id self, SEL name, id provider, id action)
{
    id code = [action respondsToSelector:@selector(code)] ? [action valueForKey:@"code"] : nil;
    if (!show_device_identity(action, NO, code)) original_mmi_action(self, name, provider, action);
}

static void (*original_start_call)(id, SEL, id, id);
static void report_start_call(id self, SEL name, id provider, id action)
{
    id handle = [action respondsToSelector:@selector(handle)] ? [action valueForKey:@"handle"] : nil;
    id value = [handle respondsToSelector:@selector(value)] ? [handle valueForKey:@"value"] : nil;
    if (!show_device_identity(action, YES, value)) original_start_call(self, name, provider, action);
}

/* These 20F66 NAS selectors and states also appear in the earlier Munch provider. */
static NSString *registration_status(const struct x55_sim_line *line, uint8_t roaming)
{
    if (line && line->registered) {
        if (roaming == X55_SIM_ROAM_HOME) return @"kCTRegistrationStatusRegisteredHome";
        if (roaming == X55_SIM_ROAM_AWAY) return @"kCTRegistrationStatusRegisteredRoaming";
        return @"kCTRegistrationStatusUnknown";
    }
    if (line && line->registration == 2) return @"kCTRegistrationStatusSearching";
    if (line && line->registration == 3) return @"kCTRegistrationStatusDenied";
    return @"kCTRegistrationStatusNotRegistered";
}

static ContextMethod original_registration, original_display_registration;
static void report_registration(id self, SEL name, id context, Result result)
{
    BOOL display = name == @selector(copyRegistrationDisplayStatus:completion:);
    ContextMethod original = display ? original_display_registration : original_registration;
    if (!result) { original(self, name, context, result); return; }
    original(self, name, context, ^(id value, NSError *error) {
        struct x55_sim_status cell;
        struct munch_cc_slots slots;
        unsigned slot = read_line(context, &cell, &slots);
        if (!error && slot) {
            int index = munch_cc_nas_index(&cell, slots.physical[slot - 1]);
            uint8_t roaming = index < 0 ? X55_SIM_ROAM_UNKNOWN : cell.roaming[index];
            NSString *registration = registration_status(index < 0 ? NULL : &cell.line[index], roaming);
            if (display) {
                Class cls = NSClassFromString(@"CTRegistrationDisplayStatus");
                if ([value isKindOfClass:cls]) {
                    CTRegistrationDisplayStatus *status = [value copy];
                    [status setRegistrationDisplayStatus:registration];
                    [status setIsInHomeCountry:roaming == X55_SIM_ROAM_HOME];
                    value = status;
                }
            } else {
                value = registration;
            }
        }
        result(value, error);
    });
}

static ContextMethod original_data;
static void report_data(id self, SEL name, id context, Result result)
{
    if (!result) { original_data(self, name, context, result); return; }
    original_data(self, name, context, ^(id value, NSError *error) {
        struct x55_sim_status cell;
        struct munch_cc_slots slots;
        unsigned slot = read_line(context, &cell, &slots);
        if (!error && slot && [value isKindOfClass:NSClassFromString(@"CTDataStatus")]) {
            CTDataStatus *status = [value copy];
            int index = munch_cc_nas_index(&cell, slots.physical[slot - 1]);
            const struct x55_sim_line *line = index < 0 ? NULL : &cell.line[index];
            BOOL preferred = slot == slots.preferred;
            BOOL live = preferred && has_internet_bearer(&cell);
            [status setAttached:live || (line && line->ps_attach == 1)];
            [status setDataSim:preferred];
            [status setCellularDataPossible:line && line->radio != 0];
            [status setActiveContexts:live];
            [status setTotalActiveContexts:live];
            value = status;
        }
        result(value, error);
    });
}

static void (*original_connection)(id, SEL, id, int, Result);
static void report_connection(id self, SEL name, id context, int type, Result result)
{
    if (!result || type != internetContext) {
        original_connection(self, name, context, type, result);
        return;
    }
    original_connection(self, name, context, type, ^(id value, NSError *error) {
        struct x55_sim_status cell;
        struct munch_cc_slots slots;
        unsigned slot = read_line(context, &cell, &slots);
        if (!error && slot && [value isKindOfClass:NSClassFromString(@"CTDataConnectionStatus")]) {
            BOOL live = slot == slots.preferred && has_internet_bearer(&cell);
            CTDataConnectionStatus *status = [value copy];
            [status setPdp:@(internetContext)];
            [status setInterfaceName:live ? @"en1" : nil];
            [status setApnName:nil];
            [status setState:live ? activeContext : 0];
            [status setIpFamily:live ? ipv4Context : 0];
            [status setSuspended:NO];
            [status setPublicNetAllowed:live];
            value = status;
        }
        result(value, error);
    });
}

static CTSignalStrengthInfo *signal_info(unsigned bars)
{
    CTSignalStrengthInfo *info = [NSClassFromString(@"CTSignalStrengthInfo") new];
    [info setBars:@(bars)];
    [info setDisplayBars:@(bars)];
    [info setMaxDisplayBars:@4];
    return info;
}

static ContextMethod original_signal, original_public_signal;
static void report_signal(id self, SEL name, id context, Result result)
{
    ContextMethod original = name == @selector(getPublicSignalStrength:completion:) ?
        original_public_signal : original_signal;
    if (!result) { original(self, name, context, result); return; }
    original(self, name, context, ^(id value, NSError *error) {
        struct x55_sim_status cell;
        struct munch_cc_slots slots;
        unsigned slot = read_line(context, &cell, &slots);
        if (!error && slot) {
            int index = munch_cc_nas_index(&cell, slots.physical[slot - 1]);
            unsigned bars = index >= 0 && cell.line[index].registered ? cell.line[index].bars : 0;
            value = signal_info(bars) ?: value;
        }
        result(value, error);
    });
}

static void (*original_server_start)(id, SEL);
static void start_signal_notifications(id self, SEL name)
{
    original_server_start(self, name);
    static dispatch_source_t timer;
    static dispatch_once_t once;
    __weak id server = self;
    dispatch_once(&once, ^{
        timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
            dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 0), NSEC_PER_SEC, NSEC_PER_SEC / 4);
        __block struct {
            unsigned bars[X55_SIM_LINES];
            unsigned physical[X55_SIM_LINES];
        } previous = {0};
        dispatch_source_set_event_handler(timer, ^{
            struct x55_sim_status cell = {0};
            struct munch_cc_slots slots = {0};
            if (read_cell(&cell)) slots = mapped_slots(&cell);
            id proxy = [server notificationProxy];
            if (![proxy methodSignatureForSelector:@selector(signalStrengthChanged:info:)]) return;
            for (unsigned i = 0; i < X55_SIM_LINES; i++) {
                unsigned physical = slots.physical[i];
                int index = munch_cc_nas_index(&cell, physical);
                unsigned bars = index >= 0 && cell.line[index].registered ? cell.line[index].bars : 0;
                if (physical == previous.physical[i] && bars == previous.bars[i]) continue;
                if (bars || previous.bars[i]) {
                    CTXPCServiceSubscriptionContext *context = service_context(i + 1);
                    CTSignalStrengthInfo *info = signal_info(bars);
                    if (!context || !info) continue;
                    [proxy signalStrengthChanged:context info:info];
                    if (bars) {
                        BOOL coarse = (cell.coarse_mask & (1u << index)) != 0;
                        cc_log("Munch CC state: slot %u signal %u/4 (%s)\n",
                            i + 1, bars, coarse ? "coarse NAS 0x20 RSSI" : "RSRP");
                    }
                }
                previous.physical[i] = physical;
                previous.bars[i] = bars;
            }
        });
        dispatch_resume(timer);
    });
}

void munch_commcenter_install_state_bridge(void)
{
    Class server = NSClassFromString(@"CTXPCServer");
    Class client = NSClassFromString(@"CTXPCClientHandler");
    Method equipment = class_getInstanceMethod(client, sel_registerName("copyMobileEquipmentInfo:"));
    if (equipment && !strcmp(method_getTypeEncoding(equipment), "v24@0:8@?16")) {
        original_equipment = (void (*)(id, SEL, Result))method_setImplementation(equipment, (IMP)report_equipment);
    } else {
        munch_commcenter_console("Munch CC state: equipment identity method unavailable\n");
    }
    const struct {
        Class cls;
        const char *name, *encoding;
        IMP replacement;
        IMP *original;
    } hooks[] = {
        {server, "subscriptionInfo", "@16@0:8", (IMP)report_info, (IMP *)&original_info},
        {server, "activeSubscriptions", "@16@0:8", (IMP)report_active, (IMP *)&original_active},
        {client, "getSIMStatus:completion:", "v32@0:8@16@?24", (IMP)report_sim, (IMP *)&original_sim},
        {client, "copyOperatorName:completion:", "v32@0:8@16@?24", (IMP)report_operator, (IMP *)&original_operator},
        {client, "copyLocalizedOperatorName:completion:", "v32@0:8@16@?24", (IMP)report_operator, (IMP *)&original_localized_operator},
        {client, "copyAbbreviatedOperatorName:completion:", "v32@0:8@16@?24", (IMP)report_operator, (IMP *)&original_short_operator},
        {client, "getDataStatus:completion:", "v32@0:8@16@?24", (IMP)report_data, (IMP *)&original_data},
        {client, "getConnectionState:connectionType:completion:", "v36@0:8@16i24@?28", (IMP)report_connection, (IMP *)&original_connection},
    };
    Method methods[sizeof(hooks) / sizeof(hooks[0])];
    for (size_t i = 0; i < sizeof(hooks) / sizeof(hooks[0]); i++) {
        methods[i] = class_getInstanceMethod(hooks[i].cls, sel_registerName(hooks[i].name));
        if (!methods[i] || strcmp(method_getTypeEncoding(methods[i]), hooks[i].encoding)) {
            cc_log("Munch CC state: 20F66 method mismatch %s\n", hooks[i].name);
            return;
        }
    }
    for (size_t i = 0; i < sizeof(hooks) / sizeof(hooks[0]); i++) {
        *hooks[i].original = method_setImplementation(methods[i], hooks[i].replacement);
    }
    const char *nas_names[] = {"copyRegistrationStatus:completion:", "copyRegistrationDisplayStatus:completion:"};
    ContextMethod *nas_originals[] = {&original_registration, &original_display_registration};
    for (unsigned i = 0; i < sizeof(nas_names) / sizeof(nas_names[0]); i++) {
        Method method = class_getInstanceMethod(client, sel_registerName(nas_names[i]));
        if (method && !strcmp(method_getTypeEncoding(method), "v32@0:8@16@?24")) {
            *nas_originals[i] = (ContextMethod)method_setImplementation(method, (IMP)report_registration);
        } else {
            cc_log("Munch CC state: NAS method unavailable %s\n", nas_names[i]);
        }
    }
    Method bundle = class_getInstanceMethod(client,
        sel_registerName("copyCarrierBundleValueWithDefault:keyHierarchy:bundleType:completion:"));
    if (bundle && !strcmp(method_getTypeEncoding(bundle), "v48@0:8@16@24@32@?40")) {
        original_bundle_value = (void (*)(id, SEL, id, id, id, Result))
            method_setImplementation(bundle, (IMP)report_bundle_value);
    } else {
        cc_log("Munch CC state: carrier bundle method unavailable %s\n",
            bundle ? method_getTypeEncoding(bundle) : "(none)");
    }
    Method dual = class_getInstanceMethod(client, sel_registerName("getDualSimCapability:"));
    if (dual && !strcmp(method_getTypeEncoding(dual), "v24@0:8@?16")) {
        original_dual_capability = (void (*)(id, SEL, Result))method_setImplementation(dual, (IMP)report_dual_capability);
    } else {
        cc_log("Munch CC state: dual SIM capability method %s\n", dual ? method_getTypeEncoding(dual) : "(none)");
    }
    Class telephony_provider = NSClassFromString(@"TelephonyProviderDelegate");
    Method mmi = class_getInstanceMethod(telephony_provider, sel_registerName("provider:performSendMMIOrUSSDCodeAction:"));
    if (mmi && !strcmp(method_getTypeEncoding(mmi), "v32@0:8@16@24")) {
        original_mmi_action = (void (*)(id, SEL, id, id))method_setImplementation(mmi, (IMP)report_mmi_action);
    } else {
        cc_log("Munch CC state: MMI action method %s\n", mmi ? method_getTypeEncoding(mmi) : "(none)");
    }
    Method start_call = class_getInstanceMethod(telephony_provider, sel_registerName("provider:performStartCallAction:"));
    if (start_call && !strcmp(method_getTypeEncoding(start_call), "v32@0:8@16@24")) {
        original_start_call = (void (*)(id, SEL, id, id))method_setImplementation(start_call, (IMP)report_start_call);
    } else {
        cc_log("Munch CC state: start call method %s\n", start_call ? method_getTypeEncoding(start_call) : "(none)");
    }
    const char *signal_names[] = {"getSignalStrengthInfo:completion:", "getPublicSignalStrength:completion:"};
    ContextMethod *signal_originals[] = {&original_signal, &original_public_signal};
    for (unsigned i = 0; i < sizeof(signal_names) / sizeof(signal_names[0]); i++) {
        Method method = class_getInstanceMethod(client, sel_registerName(signal_names[i]));
        if (method && !strcmp(method_getTypeEncoding(method), "v32@0:8@16@?24")) {
            *signal_originals[i] = (ContextMethod)method_setImplementation(method, (IMP)report_signal);
        } else {
            cc_log("Munch CC state: signal method unavailable %s\n", signal_names[i]);
        }
    }
    Method start = class_getInstanceMethod(server, @selector(start));
    Method proxy = class_getInstanceMethod(server, @selector(notificationProxy));
    if (start && !strcmp(method_getTypeEncoding(start), "v16@0:8") &&
        proxy && !strcmp(method_getTypeEncoding(proxy), "@16@0:8")) {
        original_server_start = (void (*)(id, SEL))method_setImplementation(start, (IMP)start_signal_notifications);
    } else {
        cc_log("Munch CC state: signal notification methods unavailable\n");
    }
    cc_log("Munch CC state: SDX55 subscription and Internet PDP queries installed\n");
}
