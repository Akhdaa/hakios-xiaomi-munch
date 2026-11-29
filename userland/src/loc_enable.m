/*
 * Turn on Location Services for the GNSS feed. RAM test images may also grant location to test apps
 * as LaunchServices reports them installed.
 * Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/userland/src/loc_enable.m), MIT.
 * Copyright (c) 2025-2026 the HakiOS authors.
 */
#import <CoreLocation/CoreLocation.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>

#include "gnss_bootargs.h"

@interface CLLocationManager (HKLocationEnable)
+ (void)setLocationServicesEnabled:(BOOL)enabled;
+ (void)setAuthorizationStatusByType:(int)status forBundleIdentifier:(NSString *)bundleIdentifier;
+ (int)authorizationStatusForBundleIdentifier:(NSString *)bundleIdentifier;
@end

@interface LSApplicationProxy : NSObject
+ (instancetype)applicationProxyForIdentifier:(NSString *)identifier;
@property (readonly) NSURL *bundleURL;
@property (readonly) NSString *bundleIdentifier;
@end

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (NSArray<LSApplicationProxy *> *)allApplications;
- (void)addObserver:(id)observer;
@end

@interface HKInstallWatch : NSObject
@end

@implementation HKInstallWatch

- (void)applicationsDidInstall:(NSArray *)applications
{
	(void)applications;
	CFRunLoopRef loop = CFRunLoopGetMain();
	CFRunLoopPerformBlock(loop, kCFRunLoopDefaultMode, ^{
		CFRunLoopStop(loop);
	});
	CFRunLoopWakeUp(loop);
}

- (void)applicationsDidUninstall:(NSArray *)applications
{
	[self applicationsDidInstall:applications];
}

@end

/* Match the source's 15-minute install window and location-while-in-use grant. */
static int
allow(NSMutableArray<NSString *> *ids)
{
	Class proxy = NSClassFromString(@"LSApplicationProxy");
	if (proxy == Nil) {
		return 1;
	}
	for (unsigned waited = 0; ids.count > 0 && waited < 15 * 60; waited += 3) {
		@autoreleasepool {
			for (NSString *bid in [ids copy]) {
				if ([(LSApplicationProxy *)[proxy applicationProxyForIdentifier:bid] bundleURL] == nil) {
					continue;
				}
				[CLLocationManager setAuthorizationStatusByType:kCLAuthorizationStatusAuthorizedWhenInUse
				    forBundleIdentifier:bid];
				usleep(300000);
				int status = [CLLocationManager respondsToSelector:@selector(authorizationStatusForBundleIdentifier:)] ?
				    [CLLocationManager authorizationStatusForBundleIdentifier:bid] : -1;

				printf("loc_enable: requested location while in use for a test app (status %d)\n", status);
				[ids removeObject:bid];
			}
		}
		if (ids.count > 0) {
			sleep(3);
		}
	}
	if (ids.count != 0) {
		printf("loc_enable: %lu test apps still missing after 15 min\n", (unsigned long)ids.count);
		return 3;
	}
	return 0;
}

/* All-app runs use install notifications and a periodic census for missed notifications. */
static int
allow_all(unsigned poll)
{
	Class cls = NSClassFromString(@"LSApplicationWorkspace");
	LSApplicationWorkspace *workspace = [cls defaultWorkspace];
	if (workspace == nil || ![workspace respondsToSelector:@selector(allApplications)]) {
		return 1;
	}
	NSMutableSet<NSString *> *done = [NSMutableSet set];
	__attribute__((objc_precise_lifetime)) HKInstallWatch *watch = [HKInstallWatch new];
	if ([workspace respondsToSelector:@selector(addObserver:)]) {
		[workspace addObserver:watch];
	}
	for (;;) {
		@autoreleasepool {
			NSArray<LSApplicationProxy *> *apps = [workspace allApplications];
			if (apps != nil) {
				NSMutableSet<NSString *> *present = [NSMutableSet set];
				unsigned added = 0;

				for (LSApplicationProxy *app in apps) {
					NSString *bid = app.bundleIdentifier;
					if (bid.length == 0) {
						continue;
					}
					[present addObject:bid];
					if (![done containsObject:bid]) {
						[CLLocationManager setAuthorizationStatusByType:kCLAuthorizationStatusAuthorizedAlways
						    forBundleIdentifier:bid];
						[done addObject:bid];
						added++;
					}
				}
				[done intersectSet:present];
				if (added > 0) {
					printf("loc_enable: requested always-on location for %u more apps\n", added);
				}
			}
		}
		if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, poll, false) == kCFRunLoopRunFinished) {
			sleep(poll);
		}
	}
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		char args[4096] = {0};
		size_t size = sizeof(args) - 1;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 ||
		    boot_arg_number(args, "munch_modem_loc=") == 0 || boot_arg_number(args, "munch_loc_enable=") == 0) {
			return 0;
		}
		if (!gnss_ram_var(args)) {
			puts("loc_enable: volatile Location Services data is unavailable");
			return 0;
		}
		/* munch_loc_test=1  Permits unattended location authorization on a RAM-only test image. */
		BOOL test = boot_arg_number(args, "munch_loc_test=") != 0;
		BOOL want = YES, all = NO;
		NSMutableArray<NSString *> *ids = [NSMutableArray array];

		if (argc > 1) {
			if (!test || (strcmp(argv[1], "1") != 0 && strcmp(argv[1], "0") != 0)) {
				return 64;
			}
			want = strcmp(argv[1], "1") == 0;
			all = argc == 3 && strcmp(argv[2], "--all") == 0;
			if (argc > 2 && !want) {
				return 64;
			}
			for (int i = 2; i < argc && !all; i++) {
				NSString *bid = [NSString stringWithUTF8String:argv[i]];
				if (bid.length == 0 || [bid hasPrefix:@"-"]) {
					return 64;
				}
				[ids addObject:bid];
			}
		}
		setvbuf(stdout, NULL, _IOLBF, 0);
		if (![CLLocationManager respondsToSelector:@selector(setLocationServicesEnabled:)]) {
			return 1;
		}
		for (unsigned i = 0; i < 20 && [CLLocationManager locationServicesEnabled] != want; i++) {
			[CLLocationManager setLocationServicesEnabled:want];
			usleep(250000);
		}
		if ([CLLocationManager locationServicesEnabled] != want) {
			return 2;
		}
		printf("loc_enable: Location Services %s\n", want ? "enabled" : "disabled");
		if (!all && ids.count == 0) {
			return 0;
		}
		if (![CLLocationManager respondsToSelector:@selector(setAuthorizationStatusByType:forBundleIdentifier:)]) {
			return 1;
		}
		dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_NOW);
		/* loc_poll=N  Sets the fallback app census interval for loc_enable --all. */
		unsigned poll = boot_arg_number(args, "loc_poll=");

		return all ? allow_all(poll ? poll : 10) : allow(ids);
	}
}
