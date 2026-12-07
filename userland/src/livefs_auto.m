/* Ported from xiongnemo/hakios-alioth 1f11ae3 overlays/userland/src/livefs_auto.m. */
/*
 * livefs_auto (2026-12-04): a USB disk's partition in and out of the Files app as a Location of its own, by iOS's
 * own LiveFS chain -- what diskarbitrationd does on an iPhone when an IOMedia comes and goes. Run by usbmount
 * (src/usbmount.c) at each attach and detach with boot-arg usb_live=1; LIVEFS=1 test images.
 *
 *   livefs_auto attach DISK TYPE    e.g. attach disk9s2 msdos
 *     userfsd loads the partition with its user-space file system (UserFS.framework's LiveFSUSBLocalStorageClient
 *     loadVolumes:ofType:withError:; UVFSService with libhakios.uvfs.dylib), then each volume it made is mounted as
 *     diskarbitrationd would: LiveFS.framework's LiveFSMountClient mountVolume:displayName:provider:domainError:on:
 *     how: to our stand-in livefileproviderd (src/livefs_mounter.m), which adds the Files domain and links the data.
 *     The volume is named by its UUID -- the key userfsd knows it by, and the one the Files extension looks its
 *     domain's volume up with (run [masked]: a domain named by the volume's name had "no volume") -- shown by its name.
 *   livefs_auto detach DISK
 *     each volume userfsd has for DISK (`volumes:` maps UUID -> disk): unmounted (the stand-in removes the domain and
 *     the link), forgotten (LiveFSClient forgetVolume:withFlags:), then the disk's UVFSService ended
 *     (terminateDevice:) -- a disk that dropped off USB left its volume registered and the next load failed
 *     ("userfsd:registration:failed", run [masked]).
 *
 * Every call to userfsd or the stand-in gets TIMEOUT seconds on a thread of its own (a call that never answers must
 * not hold usbmount). Exit status 0 if everything asked for was done.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TIMEOUT         20
#define PROVIDER        @"com.apple.filesystems.UserFS.FileProvider"
#define LIVEFILES       @"/private/var/mobile/Library/LiveFiles/com.apple.filesystems.userfsd"

static const char *
str(id o)
{
	return o == nil ? "(nil)" : [[o description] UTF8String];
}

static bool
within(const char *what, void (^work)(void))
{
	dispatch_semaphore_t done = dispatch_semaphore_create(0);

	dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
		work();
		dispatch_semaphore_signal(done);
	});
	if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, TIMEOUT * NSEC_PER_SEC)) != 0) {
		printf("livefs_auto: %s: no answer in %d s\n", what, TIMEOUT);
		return false;
	}
	return true;
}

static id
storage_client(void)
{
	__block id client = nil;

	if (dlopen("/System/Library/PrivateFrameworks/UserFS.framework/UserFS", RTLD_NOW) == NULL) {
		printf("livefs_auto: no UserFS.framework: %s\n", dlerror());
		return nil;
	}
	Class c = NSClassFromString(@"LiveFSUSBLocalStorageClient");

	if (c == Nil || !within("newManager", ^{ client = ((id (*)(id, SEL))objc_msgSend)(c, @selector(newManager)); })) {
		return nil;
	}
	return client;
}

static id
mount_client(void)
{
	__block id mounter = nil;

	if (dlopen("/System/Library/PrivateFrameworks/LiveFS.framework/LiveFS", RTLD_NOW) == NULL) {
		printf("livefs_auto: no LiveFS.framework: %s\n", dlerror());
		return nil;
	}
	Class c = NSClassFromString(@"LiveFSMountClient");

	if (c == Nil || !within("newClientForProvider:", ^{
		mounter = ((id (*)(id, SEL, id))objc_msgSend)(c, @selector(newClientForProvider:), PROVIDER);
	})) {
		return nil;
	}
	return mounter;
}

/* UUID -> disk, as userfsd has them now */
static NSDictionary *
volumes_by_uuid(id client)
{
	__block NSArray *list = nil;
	__block id answer = nil;

	if (!within("volumes:", ^{ answer = ((id (*)(id, SEL, id *))objc_msgSend)(client, @selector(volumes:), &list); })) {
		return nil;
	}
	return [answer isKindOfClass:[NSDictionary class]] ? answer : nil;
}

static int
attach(NSString *disk, NSString *type)
{
	id client = storage_client(), mounter;
	__block id result = nil;
	__block NSError *error = nil;
	int failed = 0;

	if (client == nil) {
		return 1;
	}
	if (!within("loadVolumes:ofType:", ^{
		result = ((id (*)(id, SEL, id, id, NSError **))objc_msgSend)(client, @selector(loadVolumes:ofType:withError:), disk,
		    type, &error);
	})) {
		return 1;
	}
	printf("livefs_auto: %s (%s): userfsd loaded %s%s%s\n", disk.UTF8String, type.UTF8String, str(result),
	    error ? ", error " : "", error ? str(error) : "");
	if (![result isKindOfClass:[NSArray class]] || [(NSArray *)result count] == 0) {
		return error != nil;
	}
	if ((mounter = mount_client()) == nil) {
		return 1;
	}
	for (id v in (NSArray *)result) {
		NSString *uuid = [v isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)v)[@"UUID"] : nil;
		NSString *name = [v isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)v)[@"name"] : nil;
		__block id mounted = nil;

		if (![uuid isKindOfClass:[NSString class]]) {
			printf("livefs_auto: a volume without a UUID: %s\n", str(v));
			failed = 1;
			continue;
		}
		if (![name isKindOfClass:[NSString class]] || name.length == 0) {
			name = disk;
		}
		NSString *on = [LIVEFILES stringByAppendingPathComponent:uuid];

		if (!within("mountVolume:", ^{
			mounted = ((id (*)(id, SEL, id, id, id, id, id, int))objc_msgSend)(mounter,
			    @selector(mountVolume:displayName:provider:domainError:on:how:), uuid, name, PROVIDER, nil, on, 0);
		})) {
			failed = 1;
			continue;
		}
		printf("livefs_auto: %s \"%s\" (%s): a Location in Files%s%s\n", disk.UTF8String, name.UTF8String, uuid.UTF8String,
		    mounted ? ": error " : "", mounted ? str(mounted) : "");
		failed |= mounted != nil;
	}
	return failed;
}

static int
detach(NSString *disk)
{
	id client = storage_client(), mounter = mount_client();
	NSDictionary *volumes;
	int failed = 0;

	if (client == nil) {
		return 1;
	}
	volumes = volumes_by_uuid(client);
	for (NSString *uuid in volumes) {
		if (![volumes[uuid] isEqual:disk]) {
			continue;
		}
		__block id gone = nil, forgotten = nil;

		if (mounter != nil) {
			(void)within("unmountVolume:", ^{
				gone = ((id (*)(id, SEL, id, int))objc_msgSend)(mounter, @selector(unmountVolume:how:), uuid, 0);
			});
		}
		(void)within("forgetVolume:", ^{
			forgotten = ((id (*)(id, SEL, id, unsigned))objc_msgSend)(client, @selector(forgetVolume:withFlags:), uuid, 0u);
		});
		printf("livefs_auto: %s: volume %s out of Files (%s), forgotten by userfsd (%s)\n", disk.UTF8String, uuid.UTF8String,
		    gone ? str(gone) : "OK", forgotten ? str(forgotten) : "OK");
		failed |= forgotten != nil;
	}
	__block id ended = nil;

	if (!within("terminateDevice:", ^{
		ended = ((id (*)(id, SEL, id))objc_msgSend)(client, @selector(terminateDevice:), disk);
	})) {
		return 1;
	}
	printf("livefs_auto: %s: its UVFSService ended (%s)\n", disk.UTF8String, ended ? str(ended) : "OK");
	return failed;
}

/*
 * (2026-12-05) livefs_auto reconcile: every Files domain of the external-drive provider removed. A disk's Location
 * outlived its disk (Files > Browse showed OPENCORE with no disk in): fileproviderd keeps the domains on the kept data
 * volume, and a domain of an earlier boot cannot be valid -- userfsd registers volumes anew at every boot. usbmount runs
 * this at its start, before any attach. FileProvider's own calls (as the stand-in livefileproviderd uses them), signed
 * with that daemon's identity; fileproviderd may still be starting: three tries of 20 s.
 */
#define USERFS_PROVIDER @"com.apple.filesystems.UserFS.FileProvider"

static int
reconcile(void)
{
	Class manager;
	__block NSArray *domains = nil;
	__block NSError *error = nil;
	int failed = 0;

	dlopen("/System/Library/Frameworks/FileProvider.framework/FileProvider", RTLD_NOW);
	manager = NSClassFromString(@"NSFileProviderManager");
	if (manager == Nil) {
		printf("reconcile: no FileProvider classes\n");
		return 1;
	}
	for (int attempt = 1; attempt <= 3 && domains == nil; attempt++) {
		dispatch_semaphore_t done = dispatch_semaphore_create(0);

		((void (*)(id, SEL, id, id))objc_msgSend)(manager,
		    NSSelectorFromString(@"getDomainsForProviderIdentifier:completionHandler:"), USERFS_PROVIDER,
		    ^(NSArray *list, NSError *e) {
			domains = list;
			error = e;
			dispatch_semaphore_signal(done);
		});
		if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20 * (int64_t)NSEC_PER_SEC)) != 0) {
			printf("reconcile: try %d: no answer from FileProvider in 20 s\n", attempt);
		} else if (domains == nil) {
			printf("reconcile: try %d: %s\n", attempt, error.description.UTF8String);
			sleep(5);
		}
	}
	if (domains == nil) {
		return 1;
	}
	printf("reconcile: %lu domain(s) of %s\n", (unsigned long)domains.count, USERFS_PROVIDER.UTF8String);
	for (id d in domains) {
		dispatch_semaphore_t done = dispatch_semaphore_create(0);
		__block NSError *e2 = nil;
		NSString *ident = [d respondsToSelector:@selector(identifier)] ? [d performSelector:@selector(identifier)] : @"?";
		NSString *shown = [d respondsToSelector:@selector(displayName)] ? [d performSelector:@selector(displayName)] : @"?";

		((void (*)(id, SEL, id, id, id))objc_msgSend)(manager,
		    NSSelectorFromString(@"removeDomain:forProviderIdentifier:completionHandler:"), d, USERFS_PROVIDER,
		    ^(NSError *e) {
			e2 = e;
			dispatch_semaphore_signal(done);
		});
		if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20 * (int64_t)NSEC_PER_SEC)) != 0) {
			printf("reconcile: domain %s (\"%s\"): no answer in 20 s\n", ident.UTF8String, shown.UTF8String);
			failed++;
		} else {
			printf("reconcile: domain %s (\"%s\"): %s\n", ident.UTF8String, shown.UTF8String,
			    e2 != nil ? e2.description.UTF8String : "removed (its disk is not here: an earlier boot's)");
			failed += e2 != nil;
		}
	}
	return failed != 0;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		setvbuf(stdout, NULL, _IOLBF, 0);
		if (argc == 4 && strcmp(argv[1], "attach") == 0) {
			return attach(@(argv[2]), @(argv[3]));
		}
		if (argc == 3 && strcmp(argv[1], "detach") == 0) {
			return detach(@(argv[2]));
		}
		if (argc == 2 && strcmp(argv[1], "reconcile") == 0) {
			return reconcile();
		}
		fprintf(stderr, "usage: livefs_auto attach DISK TYPE | detach DISK | reconcile\n");
		return 2;
	}
}
