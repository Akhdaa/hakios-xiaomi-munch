/* munch: from buhuo666/xiaomi-pad5-nabu-ipad-os userland/common-mainline/nabu_apns16.m (MIT, (c) 2026 buhuo666 and project contributors; see src/appleid/LICENSE.nabu). */
/* SPDX-License-Identifier: MIT
 * Nabu 20F66 Common Mainline standalone APNs P12 identity loader (apsd only).
 *  - Loads /private/var/nabu_auth/apns_identity.p12 (fallback:
 *    /private/var/mobile/Library/ApplePushService/apns_identity.p12) in-memory
 *    via SecPKCS12Import with strict 0600 permission & O_NOFOLLOW checks.
 *  - Optional sibling apns_identity.pass (same strict 0600 check; default empty).
 *  - Zero impact (100% native passthrough) when no valid P12 file is present.
 *  - Dynamically hooks any APS* class implementing _copyClientIdentityFromKeychain:
 *    (verified present in 20F66 apsd) plus optional APSIdentityUtilities BAA gates.
 */
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <errno.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "nabu_common_auth_policy.h"

static bool g_is_apsd = false;
static pthread_mutex_t g_apsd_mu = PTHREAD_MUTEX_INITIALIZER;
static SecIdentityRef g_apsd_identity = NULL;
static bool g_apsd_tried = false;

static void secureZero(void *buf, size_t len) {
    volatile unsigned char *p = (volatile unsigned char *)buf;
    for (size_t i = 0; i < len; ++i) p[i] = 0;
}

static bool readStrictSecret(const char *path, uint8_t *buf, size_t cap, size_t *outLen) {
    *outLen = 0;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || !nabu_apns_validate_secret_stat((uint32_t)st.st_mode, (int64_t)st.st_size, (int64_t)cap)) {
        close(fd);
        return false;
    }
    size_t got = 0;
    while (got < (size_t)st.st_size) {
        ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            secureZero(buf, cap);
            return false;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    close(fd);
    if (got != (size_t)st.st_size) {
        secureZero(buf, cap);
        return false;
    }
    *outLen = got;
    return true;
}

static SecIdentityRef loadIdentityOnce(void) {
    pthread_mutex_lock(&g_apsd_mu);
    if (g_apsd_identity) {
        SecIdentityRef ret = (SecIdentityRef)CFRetain(g_apsd_identity);
        pthread_mutex_unlock(&g_apsd_mu);
        return ret;
    }
    if (g_apsd_tried) {
        pthread_mutex_unlock(&g_apsd_mu);
        return NULL;
    }
    g_apsd_tried = true;

    static const char *const kP12Paths[] = {
        "/private/var/nabu_auth/apns_identity.p12",
        "/private/var/mobile/Library/ApplePushService/apns_identity.p12",
    };
    static const char *const kPassPaths[] = {
        "/private/var/nabu_auth/apns_identity.pass",
        "/private/var/mobile/Library/ApplePushService/apns_identity.pass",
    };

    uint8_t p12Buf[65536];
    uint8_t passBuf[256];
    size_t p12Len = 0;
    size_t passLen = 0;
    int matchedIdx = -1;

    for (int i = 0; i < 2; ++i) {
        if (readStrictSecret(kP12Paths[i], p12Buf, sizeof(p12Buf), &p12Len)) {
            matchedIdx = i;
            break;
        }
    }

    if (matchedIdx >= 0) {
        NSString *passStr = @"";
        if (readStrictSecret(kPassPaths[matchedIdx], passBuf, sizeof(passBuf) - 1, &passLen)) {
            while (passLen > 0 && (passBuf[passLen - 1] == '\n' || passBuf[passLen - 1] == '\r')) --passLen;
            passBuf[passLen] = '\0';
            passStr = [NSString stringWithUTF8String:(const char *)passBuf] ?: @"";
        }
        NSData *p12Data = [NSData dataWithBytes:p12Buf length:p12Len];
        NSDictionary *opts = @{ (__bridge id)kSecImportExportPassphrase : passStr };
        CFArrayRef items = NULL;
        OSStatus st = SecPKCS12Import((__bridge CFDataRef)p12Data, (__bridge CFDictionaryRef)opts, &items);
        if (st == errSecSuccess && items && CFArrayGetCount(items) > 0) {
            CFDictionaryRef dict = (CFDictionaryRef)CFArrayGetValueAtIndex(items, 0);
            SecIdentityRef ident = (SecIdentityRef)CFDictionaryGetValue(dict, kSecImportItemIdentity);
            if (ident) {
                g_apsd_identity = (SecIdentityRef)CFRetain(ident);
            }
        }
        if (items) CFRelease(items);
    }

    secureZero(p12Buf, sizeof(p12Buf));
    secureZero(passBuf, sizeof(passBuf));

    SecIdentityRef ret = g_apsd_identity ? (SecIdentityRef)CFRetain(g_apsd_identity) : NULL;
    pthread_mutex_unlock(&g_apsd_mu);
    return ret;
}

typedef void (*copy_id_fn)(id, SEL, SecIdentityRef *);
typedef BOOL (*bool_fn)(id, SEL);

static copy_id_fn orig_copy_id = NULL;
static bool_fn orig_has_changed = NULL;
static bool_fn orig_baa_enabled = NULL;
static bool_fn orig_use_multi = NULL;
static bool_fn orig_dev_supported = NULL;

static void hook_copy_id(id self, SEL _cmd, SecIdentityRef *outIdentity) {
    if (g_is_apsd && outIdentity) {
        SecIdentityRef ident = loadIdentityOnce();
        if (ident) {
            *outIdentity = ident;
            return;
        }
    }
    if (orig_copy_id) orig_copy_id(self, _cmd, outIdentity);
}

static BOOL hook_has_changed(id self, SEL _cmd) {
    if (g_is_apsd) {
        SecIdentityRef ident = loadIdentityOnce();
        if (ident) {
            CFRelease(ident);
            return NO;
        }
    }
    return orig_has_changed ? orig_has_changed(self, _cmd) : NO;
}

static BOOL hook_return_no_if_p12(id self, SEL _cmd, bool_fn orig) {
    if (g_is_apsd) {
        SecIdentityRef ident = loadIdentityOnce();
        if (ident) {
            CFRelease(ident);
            return NO;
        }
    }
    return orig ? orig(self, _cmd) : NO;
}

static BOOL hook_baa_enabled(id self, SEL _cmd) { return hook_return_no_if_p12(self, _cmd, orig_baa_enabled); }
static BOOL hook_use_multi(id self, SEL _cmd) { return hook_return_no_if_p12(self, _cmd, orig_use_multi); }
static BOOL hook_dev_supported(id self, SEL _cmd) { return hook_return_no_if_p12(self, _cmd, orig_dev_supported); }

__attribute__((constructor))
static void nabu_apns16_init(void) {
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "apsd") != 0) return;
    g_is_apsd = true;

    SEL selCopy = sel_registerName("_copyClientIdentityFromKeychain:");
    SEL selChanged = sel_registerName("hasUnderlyingIdentityChanged");
    unsigned int count = 0;
    Class *classes = objc_copyClassList(&count);
    for (unsigned int i = 0; i < count; ++i) {
        const char *name = class_getName(classes[i]);
        if (!name || strncmp(name, "APS", 3) != 0) continue;
        Method m = class_getInstanceMethod(classes[i], selCopy);
        if (m && !orig_copy_id) {
            orig_copy_id = (copy_id_fn)method_setImplementation(m, (IMP)hook_copy_id);
        }
        Method mc = class_getInstanceMethod(classes[i], selChanged);
        if (mc && !orig_has_changed) {
            orig_has_changed = (bool_fn)method_setImplementation(mc, (IMP)hook_has_changed);
        }
    }
    free(classes);

    Class utilCls = objc_getClass("APSIdentityUtilities");
    if (utilCls) {
        Method m;
        if ((m = class_getInstanceMethod(utilCls, sel_registerName("baaPushIdentityEnabled"))))
            orig_baa_enabled = (bool_fn)method_setImplementation(m, (IMP)hook_baa_enabled);
        if ((m = class_getInstanceMethod(utilCls, sel_registerName("useMultiIdentityProvider"))))
            orig_use_multi = (bool_fn)method_setImplementation(m, (IMP)hook_use_multi);
        if ((m = class_getInstanceMethod(utilCls, sel_registerName("deviceIdentitySupported"))))
            orig_dev_supported = (bool_fn)method_setImplementation(m, (IMP)hook_dev_supported);
    }
}
