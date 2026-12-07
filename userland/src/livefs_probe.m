/* Ported from xiongnemo/hakios-alioth 48bca5e overlays/userland/src/livefs_probe.m. */
/*
 * livefs_probe (2026-12-04): does iOS's own LiveFS server take this port's USB disk? The stock userfsd -- with its
 * user-space file system plugins (UserFS.framework/PlugIns: msdos, exfat, ntfs, hfs, apfs), which read a disk's raw
 * device themselves and need no lifs.kext -- is what serves a USB disk's metadata to the Files app's external-drive
 * extension on an iPhone. There diskarbitrationd hands it the disk, found as an IOMedia; this port's USB disk is only
 * /dev/usbdisk0sN (bsd/dev/hakios.usbmsc.c), no IOMedia. This asks userfsd directly, as diskarbitrationd would
 * (UserFS.framework's LiveFSUSBLocalStorageClient, the entitlement com.apple.private.LiveFS.connection), and says
 * what it answers. Read only: loading a volume reads the disk.
 *
 * Every call to userfsd gets TIMEOUT seconds on a thread of its own: run [masked]'s synchronous loadVolumes never
 * answered, and the probe held the phone's command channel (usbsh) until the run ended. On a timeout this says so and
 * ends.
 *
 * usage: livefs_probe [--mount] [DISK TYPE]...     e.g. livefs_probe usbdisk0s2 msdos usbdisk0s3 ntfs
 *
 * (12-04) --mount: then each volume userfsd has is mounted as diskarbitrationd does it on an iPhone -- LiveFS.framework's
 * LiveFSMountClient mountVolume:displayName:provider:domainError:on:how: to com.apple.filesystems.livefileproviderd
 * (our stand-in, src/livefs_mounter.m: the Files domain + the data link), provider the Files app's external-drive
 * extension, at LiveFiles/com.apple.filesystems.userfsd/<name>. For when diskarbitrationd does not do it itself.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TIMEOUT 20

static const char *
str(id o)
{
	return o == nil ? "(nil)" : [[o description] UTF8String];
}

/* the block on a thread of its own, TIMEOUT seconds for it; true if it came back */
static bool
within(const char *what, void (^work)(void))
{
	dispatch_semaphore_t done = dispatch_semaphore_create(0);

	dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
		work();
		dispatch_semaphore_signal(done);
	});
	if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, TIMEOUT * NSEC_PER_SEC)) != 0) {
		printf("%s: no answer from userfsd in %d s\n", what, TIMEOUT);
		fflush(stdout);
		return false;
	}
	return true;
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		setvbuf(stdout, NULL, _IOLBF, 0);
		if (dlopen("/System/Library/PrivateFrameworks/UserFS.framework/UserFS", RTLD_NOW) == NULL) {
			printf("livefs_probe: no UserFS.framework: %s\n", dlerror());
			return 1;
		}
		Class client_class = NSClassFromString(@"LiveFSUSBLocalStorageClient");

		if (client_class == Nil) {
			printf("livefs_probe: no LiveFSUSBLocalStorageClient\n");
			return 1;
		}
		__block id client = nil;

		if (!within("newManager", ^{ client = ((id (*)(id, SEL))objc_msgSend)(client_class, @selector(newManager)); })) {
			exit(2);
		}
		printf("client: %s\n", str(client));
		bool mount = argc > 1 && strcmp(argv[1], "--mount") == 0;

		if (mount) {
			argv++, argc--;
		}
		NSMutableArray<NSString *> *names = [NSMutableArray array], *loaded = [NSMutableArray array];
		NSMutableArray<NSString *> *unmount = [NSMutableArray array];
		void (^list)(const char *) = ^(const char *when) {
			__block NSArray *volumes = nil;
			__block id answer = nil;

			if (!within("volumes:", ^{ answer = ((id (*)(id, SEL, id *))objc_msgSend)(client, @selector(volumes:), &volumes); })) {
				exit(2);
			}
			printf("volumes %s: %s (answer %s)\n", when, str(volumes), str(answer));
			for (id v in volumes) {
				__block id name = nil, conn = nil;
				__block NSError *e1 = nil, *e2 = nil;

				(void)within("getVolumeName:", ^{
					name = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(client, @selector(getVolumeName:withError:), v, &e1);
					conn = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(client, @selector(getConnectionForVolume:withError:),
					    v, &e2);
				});
				printf("  volume %s: name %s (error %s), connection %s (error %s)\n", str(v), str(name), str(e1), str(conn),
				    str(e2));
				id n = [name isKindOfClass:[NSString class]] ? name : [v isKindOfClass:[NSString class]] ? v : nil;

				if (n != nil && ![names containsObject:n]) {
					[names addObject:n];
				}
			}
		};
		list("before");
		for (int i = 1; i + 1 < argc; i += 2) {
			NSString *disk = @(argv[i]), *type = @(argv[i + 1]);
			__block id result = nil;
			__block NSError *e = nil;

			/*
			 * "--name VOLUME[=DISPLAY]": a volume userfsd has already (a second loadVolumes answers nothing) to mount too;
			 * "--unmount VOLUME": unmounted (our stand-in removes its Files domain). userfsd knows a volume by its UUID
			 * (`volumes:` answers UUID -> disk), the extension asks for its domain's identifier (run [masked]: a domain
			 * named by the volume NAME -> "our domain no longer has a volume!")
			 */
			if (strcmp(argv[i], "--name") == 0) {
				[loaded addObject:type];
				continue;
			}
			if (strcmp(argv[i], "--unmount") == 0) {
				[unmount addObject:type];
				continue;
			}

			/*
			 * The synchronous form: it makes the reply block userfsd's protocol wants. (An asynchronous call with a
			 * block of our own types was refused by userfsd's NSXPC, run [masked]: "incompatible reply block signature
			 * for addDisk:fileSystemType:reply:".)
			 */
			if (!within("loadVolumes:", ^{
				result = ((id (*)(id, SEL, id, id, NSError **))objc_msgSend)(client, @selector(loadVolumes:ofType:withError:),
				    disk, type, &e);
			})) {
				continue;
			}
			printf("loadVolumes:%s ofType:%s -> %s (error %s)\n", argv[i], argv[i + 1], str(result), str(e));
			/* (run [masked]: the volumes come back here, each {UUID, how, name}; `volumes:` answers a UUID -> disk map) */
			if ([result isKindOfClass:[NSArray class]]) {
				for (id v in (NSArray *)result) {
					id n = [v isKindOfClass:[NSDictionary class]] ? ((NSDictionary *)v)[@"name"] : nil;

					if ([n isKindOfClass:[NSString class]] && ![loaded containsObject:n]) {
						[loaded addObject:n];
					}
				}
			}
		}
		[names removeAllObjects];
		list("after");
		for (NSString *n in loaded) {
			if (![names containsObject:n]) {
				[names addObject:n];
			}
		}
		if (!mount) {
			return 0;
		}
		if (dlopen("/System/Library/PrivateFrameworks/LiveFS.framework/LiveFS", RTLD_NOW) == NULL) {
			printf("livefs_probe: no LiveFS.framework: %s\n", dlerror());
			return 1;
		}
		Class mount_class = NSClassFromString(@"LiveFSMountClient");
		NSString *provider = @"com.apple.filesystems.UserFS.FileProvider";
		__block id mounter = nil;

		if (mount_class == Nil ||
		    !within("LiveFSMountClient newClientForProvider:", ^{
			mounter = ((id (*)(id, SEL, id))objc_msgSend)(mount_class, @selector(newClientForProvider:), provider);
		})) {
			printf("livefs_probe: no LiveFSMountClient\n");
			return 1;
		}
		for (NSString *n in unmount) {
			__block id result = nil;

			(void)within("unmountVolume:", ^{
				result = ((id (*)(id, SEL, id, int))objc_msgSend)(mounter, @selector(unmountVolume:how:), n, 0);
			});
			printf("unmountVolume:%s -> %s\n", n.UTF8String, str(result));
		}
		for (NSString *spec in names) {
			NSArray<NSString *> *parts = [spec componentsSeparatedByString:@"="];
			NSString *n = parts[0], *display = parts.count > 1 ? parts[1] : parts[0];
			NSString *on = [@"/private/var/mobile/Library/LiveFiles/com.apple.filesystems.userfsd" stringByAppendingPathComponent:n];
			__block id result = nil;

			(void)within("mountVolume:", ^{
				result = ((id (*)(id, SEL, id, id, id, id, id, int))objc_msgSend)(mounter,
				    @selector(mountVolume:displayName:provider:domainError:on:how:), n, display, provider, nil, on, 0);
			});
			printf("mountVolume:%s displayName:%s on:%s -> %s\n", n.UTF8String, display.UTF8String, on.UTF8String,
			    str(result));
		}
	}
	return 0;
}
