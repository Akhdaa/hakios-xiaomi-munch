/* munch: from buhuo666/xiaomi-pad5-nabu-ipad-os userland/common-mainline/nabu_anisetted_launch.m (MIT, (c) 2026 buhuo666 and project contributors; see src/appleid/LICENSE.nabu). */
/* SPDX-License-Identifier: MIT
 * Cross-device boot-time launcher for /redwood/sbin/nabu_anisetted.
 * Ensures /private/var/nabu_auth/adi/state.json exists and has device_id
 * aligned to the current device's AADeviceInfo.udid before exec'ing
 * nabu_anisetted. Never logs secrets (UDID, hashes, or tokens).
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static NSString *randomHex(size_t numBytes, BOOL upper) {
    uint8_t buf[64];
    if (numBytes > sizeof(buf)) numBytes = sizeof(buf);
    arc4random_buf(buf, numBytes);
    NSMutableString *out = [NSMutableString stringWithCapacity:numBytes * 2];
    const char *fmt = upper ? "%02X" : "%02x";
    for (size_t i = 0; i < numBytes; ++i) {
        [out appendFormat:@(fmt), buf[i]];
    }
    return out;
}

static void alignStateIfPossible(void) {
    @autoreleasepool {
        mkdir("/private/var/nabu_auth", 0700);
        mkdir("/private/var/nabu_auth/adi", 0700);

        dlopen("/System/Library/PrivateFrameworks/AppleAccount.framework/AppleAccount", RTLD_NOW | RTLD_LOCAL);
        Class devCls = objc_getClass("AADeviceInfo");
        if (!devCls) {
            fprintf(stderr, "[nabu_anisetted_launch] warn: AADeviceInfo unavailable, launching unchanged\n");
            return;
        }
        NSString *udid = ((id(*)(id, SEL))objc_msgSend)(devCls, sel_registerName("udid"));
        if (![udid isKindOfClass:NSString.class] || udid.length < 16) {
            fprintf(stderr, "[nabu_anisetted_launch] warn: udid unavailable, launching unchanged\n");
            return;
        }

        NSString *dir = @"/private/var/nabu_auth/adi";
        NSString *path = [dir stringByAppendingPathComponent:@"state.json"];
        NSData *raw = [NSData dataWithContentsOfFile:path];
        NSMutableDictionary *d = nil;
        BOOL created = NO;
        NSUInteger oldLen = 0;

        if (raw.length > 0) {
            id obj = [NSJSONSerialization JSONObjectWithData:raw options:NSJSONReadingMutableContainers error:nil];
            if ([obj isKindOfClass:NSMutableDictionary.class]) {
                d = (NSMutableDictionary *)obj;
                NSString *oldId = [d[@"device_id"] isKindOfClass:NSString.class] ? d[@"device_id"] : @"";
                oldLen = oldId.length;
                if ([oldId isEqualToString:udid]) {
                    fprintf(stderr, "[nabu_anisetted_launch] device_id already aligned (len=%lu)\n",
                            (unsigned long)udid.length);
                    return;
                }
            }
        }

        if (!d) {
            created = YES;
            d = [NSMutableDictionary dictionary];
            d[@"local_user_hash"] = randomHex(32, YES);
            d[@"store_guid"] = randomHex(6, YES);
            d[@"hw_hex"] = randomHex(20, NO);
            d[@"rinfo"] = @"50660608";
        }
        d[@"device_id"] = udid;

        NSData *encoded = [NSJSONSerialization dataWithJSONObject:d options:0 error:nil];
        if (!encoded.length) {
            fprintf(stderr, "[nabu_anisetted_launch] warn: json encode failed\n");
            return;
        }
        NSString *tmp = [path stringByAppendingString:@".tmp"];
        if (![encoded writeToFile:tmp atomically:NO]) {
            fprintf(stderr, "[nabu_anisetted_launch] warn: write tmp failed\n");
            return;
        }
        chmod(tmp.UTF8String, 0600);
        if (rename(tmp.UTF8String, path.UTF8String) != 0) {
            unlink(tmp.UTF8String);
            fprintf(stderr, "[nabu_anisetted_launch] warn: rename failed\n");
            return;
        }

        // Remove stale ADI/AMD profiles so nabu_anisetted re-provisions cleanly with the aligned device_id.
        unlink("/private/var/nabu_auth/adi/profile.bin");
        unlink("/private/var/nabu_auth/adi/store_profile.bin");
        fprintf(stderr, "[nabu_anisetted_launch] %s state.json (old_len=%lu new_len=%lu), cleared stale profiles\n",
                created ? "initialized" : "aligned",
                (unsigned long)oldLen, (unsigned long)udid.length);
    }
}

int main(int argc, char **argv) {
    (void)argc;
    alignStateIfPossible();
    fflush(stderr);
    char *const execArgv[] = { (char *)"/redwood/sbin/munch_anisetted", (char *)"--state-dir", (char *)"/private/var/nabu_auth/adi", NULL };
    execv(execArgv[0], execArgv);
    perror("[nabu_anisetted_launch] execv /redwood/sbin/nabu_anisetted failed");
    (void)argv;
    return 127;
}
