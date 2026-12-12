/* munch: from buhuo666/xiaomi-pad5-nabu-ipad-os userland/common-mainline/nabu_icloud16.m (MIT, (c) 2026 buhuo666 and project contributors; see src/appleid/LICENSE.nabu). */
/* SPDX-License-Identifier: MIT
 * Nabu 20F66 Common Mainline iCloud compatibility shim (cdpd + cloudd).
 *  - In cdpd: short-circuits non-SEP interactive CDP/Octagon UI prompts and
 *    follow-up banners while preserving non-interactive queries & sign-out.
 *    Toggleable via /private/var/nabu_auth/cdpd_guard.txt ("0" = native passthrough).
 *  - In cloudd: disables HTTP/3 (QUIC) specifically for *.icloud-content.com
 *    to avoid PPPoE/IPv6 PMTU -1001 timeouts.
 */
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "nabu_common_auth_policy.h"

static bool g_is_cdpd = false;
static bool g_is_cloudd = false;

static bool cdpdGuardEnabled(void) {
    int fd = open("/private/var/nabu_auth/cdpd_guard.txt", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return true;
    char buf[32];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return true;
    buf[n] = '\0';
    return nabu_parse_toggle_flag(buf, (size_t)n);
}

static bool swizzleInstance(const char *clsName, const char *selName, IMP replacement, IMP *origOut) {
    Class cls = objc_getClass(clsName);
    if (!cls) return false;
    Method m = class_getInstanceMethod(cls, sel_registerName(selName));
    if (!m) return false;
    IMP prev = method_setImplementation(m, replacement);
    if (origOut) *origOut = prev;
    return prev != NULL;
}

/* --- cdpd hooks --- */
typedef void (*cdp_state_fn)(id, SEL, id, id, void (^)(BOOL, BOOL, NSError *));
typedef void (*cdp_bool_fn)(id, SEL, id, BOOL, void (^)(BOOL, NSError *));
typedef void (*cdp_followup_fn)(id, SEL, id, void (^)(BOOL, NSError *));
typedef BOOL (*cdp_enroll_fn)(id, SEL);

static cdp_state_fn orig_cdp_handle_state = NULL;
static cdp_state_fn orig_cdp_repair_state = NULL;
static cdp_bool_fn orig_cdp_should_repair = NULL;
static cdp_bool_fn orig_cdp_should_silent_escrow = NULL;
static cdp_followup_fn orig_cdp_post_followup = NULL;
static cdp_enroll_fn orig_cdp_allow_enroll = NULL;

static void hook_cdp_handle_state(id self, SEL _cmd, id ctx, id uiProvider, void (^completion)(BOOL, BOOL, NSError *)) {
    if (g_is_cdpd && uiProvider != nil && cdpdGuardEnabled()) {
        if (completion) completion(YES, NO, nil);
        return;
    }
    if (orig_cdp_handle_state) orig_cdp_handle_state(self, _cmd, ctx, uiProvider, completion);
}

static void hook_cdp_repair_state(id self, SEL _cmd, id ctx, id uiProvider, void (^completion)(BOOL, BOOL, NSError *)) {
    if (g_is_cdpd && uiProvider != nil && cdpdGuardEnabled()) {
        if (completion) completion(YES, NO, nil);
        return;
    }
    if (orig_cdp_repair_state) orig_cdp_repair_state(self, _cmd, ctx, uiProvider, completion);
}

static void hook_cdp_should_repair(id self, SEL _cmd, id ctx, BOOL forceFetch, void (^completion)(BOOL, NSError *)) {
    if (g_is_cdpd && cdpdGuardEnabled()) {
        if (completion) completion(NO, nil);
        return;
    }
    if (orig_cdp_should_repair) orig_cdp_should_repair(self, _cmd, ctx, forceFetch, completion);
}

static void hook_cdp_should_silent_escrow(id self, SEL _cmd, id ctx, BOOL usingCache, void (^completion)(BOOL, NSError *)) {
    if (g_is_cdpd && cdpdGuardEnabled()) {
        if (completion) completion(NO, nil);
        return;
    }
    if (orig_cdp_should_silent_escrow) orig_cdp_should_silent_escrow(self, _cmd, ctx, usingCache, completion);
}

static void hook_cdp_post_followup(id self, SEL _cmd, id ctx, void (^completion)(BOOL, NSError *)) {
    if (g_is_cdpd && cdpdGuardEnabled()) {
        if (completion) completion(YES, nil);
        return;
    }
    if (orig_cdp_post_followup) orig_cdp_post_followup(self, _cmd, ctx, completion);
}

static BOOL hook_cdp_allow_enroll(id self, SEL _cmd) {
    if (g_is_cdpd && cdpdGuardEnabled()) return NO;
    return orig_cdp_allow_enroll ? orig_cdp_allow_enroll(self, _cmd) : NO;
}

/* --- cloudd C2 HTTP/3 opt-out for *.icloud-content.com --- */
typedef id (*c2_obj_fn)(id, SEL, id);
static c2_obj_fn orig_c2_session_cfg = NULL;
static c2_obj_fn orig_c2_copy_req = NULL;
static c2_obj_fn orig_c2_decorate_task = NULL;

static bool requestTargetsIcloudContent(id req) {
    if (!req || ![req respondsToSelector:@selector(URL)]) return false;
    NSURL *url = ((NSURL *(*)(id, SEL))objc_msgSend)(req, @selector(URL));
    if (![url isKindOfClass:[NSURL class]] || !url.host.length) return false;
    return nabu_host_is_icloud_content(url.host.UTF8String);
}

static void disableHttp3OnObject(id obj) {
    if (!obj) return;
    SEL setH3 = sel_registerName("set_allowsHTTP3:");
    if ([obj respondsToSelector:setH3]) {
        ((void (*)(id, SEL, BOOL))objc_msgSend)(obj, setH3, NO);
    }
    SEL setAssumesH3 = sel_registerName("setAssumesHTTP3Capable:");
    if ([obj respondsToSelector:setAssumesH3]) {
        ((void (*)(id, SEL, BOOL))objc_msgSend)(obj, setAssumesH3, NO);
    }
}

static id hook_c2_session_cfg(id self, SEL _cmd, id name) {
    id cfg = orig_c2_session_cfg ? orig_c2_session_cfg(self, _cmd, name) : nil;
    if (g_is_cloudd && cfg && [name isKindOfClass:[NSString class]]) {
        if (strstr(((NSString *)name).UTF8String, "icloud-content.com") != NULL) {
            disableHttp3OnObject(cfg);
        }
    }
    return cfg;
}

static id hook_c2_copy_req(id self, SEL _cmd, id req) {
    id decorated = orig_c2_copy_req ? orig_c2_copy_req(self, _cmd, req) : nil;
    if (g_is_cloudd && decorated && (requestTargetsIcloudContent(decorated) || requestTargetsIcloudContent(req))) {
        disableHttp3OnObject(decorated);
    }
    return decorated;
}

static id hook_c2_decorate_task(id self, SEL _cmd, id task) {
    id ret = orig_c2_decorate_task ? orig_c2_decorate_task(self, _cmd, task) : nil;
    if (g_is_cloudd && task) {
        id req = [task respondsToSelector:@selector(originalRequest)]
                     ? ((id (*)(id, SEL))objc_msgSend)(task, @selector(originalRequest))
                     : nil;
        if (requestTargetsIcloudContent(req)) {
            disableHttp3OnObject(task);
        }
    }
    return ret;
}

__attribute__((constructor))
static void nabu_icloud16_init(void) {
    const char *prog = getprogname();
    if (!prog) return;
    g_is_cdpd = (strcmp(prog, "cdpd") == 0);
    g_is_cloudd = (strcmp(prog, "cloudd") == 0);

    if (g_is_cdpd) {
        swizzleInstance("CDPDClientHandler", "handleCloudDataProtectionStateWithContext:uiProvider:completion:",
                        (IMP)hook_cdp_handle_state, (IMP *)&orig_cdp_handle_state);
        swizzleInstance("CDPDClientHandler", "repairCloudDataProtectionStateWithContext:uiProvider:completion:",
                        (IMP)hook_cdp_repair_state, (IMP *)&orig_cdp_repair_state);
        swizzleInstance("CDPDClientHandler", "shouldPerformRepairForContext:forceFetch:completion:",
                        (IMP)hook_cdp_should_repair, (IMP *)&orig_cdp_should_repair);
        swizzleInstance("CDPDClientHandler", "shouldPerformSilentEscrowRecordRepairWithContext:usingCache:completion:",
                        (IMP)hook_cdp_should_silent_escrow, (IMP *)&orig_cdp_should_silent_escrow);
        swizzleInstance("CDPDClientHandler", "postFollowUpWithContext:completion:",
                        (IMP)hook_cdp_post_followup, (IMP *)&orig_cdp_post_followup);
        swizzleInstance("CDPDStateMachine", "shouldAllowCDPEnrollment",
                        (IMP)hook_cdp_allow_enroll, (IMP *)&orig_cdp_allow_enroll);
    }

    if (g_is_cloudd) {
        swizzleInstance("C2RequestOptions", "sessionConfigurationWithName:",
                        (IMP)hook_c2_session_cfg, (IMP *)&orig_c2_session_cfg);
        swizzleInstance("C2RequestOptions", "copyAndDecorateRequest:",
                        (IMP)hook_c2_copy_req, (IMP *)&orig_c2_copy_req);
        swizzleInstance("C2RequestOptions", "decorateTask:",
                        (IMP)hook_c2_decorate_task, (IMP *)&orig_c2_decorate_task);
    }
}
