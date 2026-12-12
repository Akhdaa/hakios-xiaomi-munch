/* munch: from buhuo666/xiaomi-pad5-nabu-ipad-os userland/common-mainline/nabu_compat16.m (MIT, (c) 2026 buhuo666 and project contributors; see src/appleid/LICENSE.nabu). */
/* SPDX-License-Identifier: MIT
 * Nabu 20F66 Common Mainline App Store / installd high-tier capability compat.
 *  - Scoped strictly to AppStore, appstored, installd, amsaccountsd.
 *  - Toggleable via /private/var/nabu_auth/store_compat.txt ("0" = native passthrough).
 *  - Never alters device identity, UDID, ProductType, or serial numbers.
 */
#import <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "nabu_common_auth_policy.h"

extern CFTypeRef MGCopyAnswer(CFStringRef key, CFDictionaryRef options);
extern CFTypeRef MGCopyAnswerWithError(CFStringRef key, CFDictionaryRef options, int *outError);
extern Boolean MGGetBoolAnswer(CFStringRef key);

static bool g_store_compat_proc = false;

static bool storeCompatEnabled(void) {
    if (!g_store_compat_proc) return false;
    int fd = open("/private/var/nabu_auth/store_compat.txt", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return true;
    char buf[32];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return true;
    buf[n] = '\0';
    return nabu_parse_toggle_flag(buf, (size_t)n);
}

static bool cfKeyToCstr(CFStringRef key, char *buf, size_t cap) {
    if (!key || CFGetTypeID(key) != CFStringGetTypeID()) return false;
    return CFStringGetCString(key, buf, (CFIndex)cap, kCFStringEncodingUTF8);
}

static CFTypeRef nabu_MGCopyAnswer(CFStringRef key, CFDictionaryRef options) {
    if (storeCompatEnabled()) {
        char kbuf[128];
        bool bval = false;
        if (cfKeyToCstr(key, kbuf, sizeof(kbuf)) && nabu_store_compat_bool_override(kbuf, &bval)) {
            CFBooleanRef ref = bval ? kCFBooleanTrue : kCFBooleanFalse;
            CFRetain(ref);
            return ref;
        }
    }
    return MGCopyAnswer(key, options);
}

static CFTypeRef nabu_MGCopyAnswerWithError(CFStringRef key, CFDictionaryRef options, int *outError) {
    if (storeCompatEnabled()) {
        char kbuf[128];
        bool bval = false;
        if (cfKeyToCstr(key, kbuf, sizeof(kbuf)) && nabu_store_compat_bool_override(kbuf, &bval)) {
            if (outError) *outError = 0;
            CFBooleanRef ref = bval ? kCFBooleanTrue : kCFBooleanFalse;
            CFRetain(ref);
            return ref;
        }
    }
    return MGCopyAnswerWithError(key, options, outError);
}

static Boolean nabu_MGGetBoolAnswer(CFStringRef key) {
    if (storeCompatEnabled()) {
        char kbuf[128];
        bool bval = false;
        if (cfKeyToCstr(key, kbuf, sizeof(kbuf)) && nabu_store_compat_bool_override(kbuf, &bval)) {
            return bval ? true : false;
        }
    }
    return MGGetBoolAnswer(key);
}

struct dyld_interpose_entry {
    const void *replacement;
    const void *replacee;
};

__attribute__((used, section("__DATA,__interpose")))
static const struct dyld_interpose_entry g_mg_interposes[] = {
    { (const void *)nabu_MGCopyAnswer, (const void *)MGCopyAnswer },
    { (const void *)nabu_MGCopyAnswerWithError, (const void *)MGCopyAnswerWithError },
    { (const void *)nabu_MGGetBoolAnswer, (const void *)MGGetBoolAnswer },
};

__attribute__((constructor))
static void nabu_compat16_init(void) {
    const char *prog = getprogname();
    if (!prog) return;
    g_store_compat_proc = (
        strcmp(prog, "AppStore") == 0 ||
        strcmp(prog, "appstored") == 0 ||
        strcmp(prog, "installd") == 0 ||
        strcmp(prog, "amsaccountsd") == 0
    );
}
