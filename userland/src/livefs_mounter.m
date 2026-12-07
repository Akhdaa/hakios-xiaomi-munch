/* Ported from xiongnemo/hakios-alioth 12f02b3 overlays/userland/src/livefs_mounter.m. */
/*
 * livefs_mounter (2026-12-04): a stand-in for iOS's livefileproviderd, for the Files app's external-drive Locations
 * (a USB disk as a Location of its own, as on an iPhone). Test images only (build.sh LIVEFS=1).
 *
 * Found in run [masked] with the debugger: the stock userfsd -- iOS's LiveFS server, which reads a USB disk with its
 * user-space file systems -- waits at its very start in -[LiveFSMountClient allMounts:], a synchronous NSXPC call to
 * com.apple.filesystems.livefileproviderd for the mounts there are. And the stock livefileproviderd exits(1) 30 ms
 * after every start: it needs the closed lifs.kext (AppleLIFSUserClient), which this kernel has not got. So userfsd
 * never served anybody.
 *
 * This answers the same Mach service with Apple's own protocol (LiveFSMounter, from LiveFS.framework, so the
 * interface is exactly theirs), every call alike for now: each reply block is called with "nothing" -- an empty
 * array or dictionary where the protocol's typed signature says NSArray/NSDictionary, nil for an NSError or any
 * other object, 0 for numbers. "No mounts, no error." Every call is logged (/private/var/tmp/hakios-livefs.log and
 * the console), to see what the clients ask.
 *
 * (12-04) mountVolume (diskarbitrationd's call once userfsd has a volume, as the stock flow goes; or a test client's):
 * as the stock daemon does, a Files domain for the volume -- NSFileProviderDomain identifier = the volume's name,
 * its display name, storage = the name, not hidden -- added for the provider asked (com.apple.filesystems.
 * UserFS.FileProvider, the Files app's external-drive extension). The stock daemon also mounts the volume with lifs at
 * the path it is given (`on`); without lifs, `on` becomes a symbolic link to our kernel's read-only mount of the same
 * partition, which usbmount makes under LiveFiles/hakios with usb_live=1 (found by its volume name). unmountVolume:
 * the domain removed, the link too. What the callers pass is logged, every argument.
 */
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

/* usbmount's mounts with usb_live=1 (src/usbmount.c): out of "On My iPhone", so FPFS never browses them */
#define STAGING "/private/var/mobile/Library/LiveFiles/hakios"

extern const char *_protocol_getMethodTypeEncoding(Protocol *, SEL, BOOL, BOOL);

/* (Foundation's own, used to call a block through an invocation: -invoke would send a message to the target) */
@interface NSInvocation (HKPrivate)
- (void)invokeUsingIMP:(IMP)imp;
@end

/* a block's layout: its invoke function, where the block itself is the first argument */
struct hk_block {
	void *isa;
	int flags, reserved;
	void (*invoke)(void *, ...);
};

static Protocol *mounter;

static void
say(const char *format, ...)
{
	char line[1024];
	int k = snprintf(line, sizeof(line), "hakios-livefs: ");
	va_list arguments;

	va_start(arguments, format);
	k += vsnprintf(line + k, sizeof(line) - (size_t)k, format, arguments);
	va_end(arguments);
	if (k > (int)sizeof(line) - 1) {
		k = (int)sizeof(line) - 1;
	}
	fputs(line, stderr);
	int f = open("/private/var/tmp/hakios-livefs.log", O_WRONLY | O_CREAT | O_APPEND, 0644);

	if (f >= 0) {
		(void)write(f, line, (size_t)k);
		close(f);
	}
}

/* the n-th argument's (0 = the block itself) type in an extended block type "v@?@\"NSArray\"@\"NSError\"": its class
 * name for an object, else its first character */
static NSArray<NSString *> *
block_arguments(const char *ext)
{
	NSMutableArray *out = [NSMutableArray array];
	const char *p = ext;

	/* the return type first: skipped */
	if (*p != 0) {
		p++;
	}
	while (*p != 0) {
		if (p[0] == '@' && p[1] == '?') {
			[out addObject:@"@?"];
			p += 2;
			if (*p == '<') {                 /* a block's own nested signature: skipped whole */
				int depth = 0;

				do {
					depth += *p == '<' ? 1 : *p == '>' ? -1 : 0;
					p++;
				} while (*p != 0 && depth > 0);
			}
		} else if (p[0] == '@' && p[1] == '"') {
			const char *e = strchr(p + 2, '"');

			if (e == NULL) {
				break;
			}
			[out addObject:[[NSString alloc] initWithBytes:p + 2 length:(NSUInteger)(e - p - 2) encoding:NSUTF8StringEncoding]];
			p = e + 1;
		} else {
			[out addObject:[NSString stringWithFormat:@"%c", *p]];
			p++;
		}
		while (*p >= '0' && *p <= '9') {
			p++;                             /* (offsets, if any) */
		}
	}
	return out;
}

/* the extended types of the block argument number `index` (from 2) of a protocol method: "v@?@\"NSArray\"..." */
static NSString *
block_type(const char *method_ext, NSUInteger index)
{
	const char *p = method_ext;
	NSUInteger arg = 0;

	/* return type, self, _cmd, then the arguments; a block is @?<...> */
	while (*p != 0) {
		const char *start = p;

		if (p[0] == '@' && p[1] == '?') {
			p += 2;
			if (*p == '<') {
				const char *inner = p + 1;
				int depth = 0;

				do {
					depth += *p == '<' ? 1 : *p == '>' ? -1 : 0;
					p++;
				} while (*p != 0 && depth > 0);
				if (arg == index + 1) {
					return [[NSString alloc] initWithBytes:inner length:(NSUInteger)(p - 1 - inner) encoding:NSUTF8StringEncoding];
				}
			}
		} else if (p[0] == '@' && p[1] == '"') {
			const char *e = strchr(p + 2, '"');

			p = e != NULL ? e + 1 : p + 1;
		} else {
			while (*p == 'r' || *p == 'n' || *p == 'N' || *p == 'o' || *p == 'O' || *p == 'R' || *p == 'V') {
				p++;                     /* (qualifiers) */
			}
			if (*p == '{' || *p == '(') {
				char open = *p, close = open == '{' ? '}' : ')';
				int depth = 0;

				do {
					depth += *p == open ? 1 : *p == close ? -1 : 0;
					p++;
				} while (*p != 0 && depth > 0);
			} else if (*p == '^') {
				p++;
				if (*p != 0) {
					p++;
				}
			} else if (*p != 0) {
				p++;
			}
		}
		(void)start;
		while (*p >= '0' && *p <= '9') {
			p++;
		}
		arg++;
	}
	return nil;
}

/* an argument as a path, if it is one (an NSString or a file URL) */
static NSString *
as_path(id value)
{
	if ([value isKindOfClass:[NSString class]]) {
		return value;
	}
	if ([value isKindOfClass:[NSURL class]] && [(NSURL *)value isFileURL]) {
		return [(NSURL *)value path];
	}
	return nil;
}

/* a mounted volume's name (getattrlist ATTR_VOL_NAME), or nil */
static NSString *
volume_name_at(const char *path)
{
	struct attrlist al;
	struct {
		uint32_t length;
		attrreference_t name;
		char bytes[512];
	} __attribute__((aligned(4), packed)) buf;

	memset(&al, 0, sizeof(al));
	al.bitmapcount = ATTR_BIT_MAP_COUNT;
	al.volattr = ATTR_VOL_INFO | ATTR_VOL_NAME;
	if (getattrlist(path, &al, &buf, sizeof(buf), 0) != 0) {
		return nil;
	}
	return [NSString stringWithUTF8String:(const char *)&buf.name + buf.name.attr_dataoffset];
}

/* usbmount's staging mount whose volume name is one of `names` (case alike), or nil; the candidates logged */
static NSString *
staging_mount_named(NSArray<NSString *> *names)
{
	struct statfs *m = NULL;
	int n = getmntinfo(&m, MNT_NOWAIT);

	for (int i = 0; i < n; i++) {
		if (strncmp(m[i].f_mntonname, STAGING "/", strlen(STAGING) + 1) != 0) {
			continue;
		}
		NSString *name = volume_name_at(m[i].f_mntonname);

		say("  staging mount %s (%s): volume name \"%s\"\n", m[i].f_mntonname, m[i].f_fstypename,
		    name != nil ? name.UTF8String : "?");
		for (NSString *want in names) {
			if (name != nil && [name caseInsensitiveCompare:want] == NSOrderedSame) {
				return [NSString stringWithUTF8String:m[i].f_mntonname];
			}
		}
	}
	return nil;
}

/* `on` (where the stock daemon mounts lifs) made a link to our kernel's mount of that volume */
static void
link_data(NSString *on, NSArray<NSString *> *names)
{
	struct stat st;

	if (on.length == 0) {
		return;
	}
	if (lstat(on.fileSystemRepresentation, &st) == 0 && !S_ISDIR(st.st_mode)) {
		say("  %s is there already (not a folder): left\n", on.UTF8String);
		return;
	}
	NSString *target = staging_mount_named(names);

	if (target == nil) {
		say("  no staging mount under " STAGING " named %s: %s left as it is\n", [names componentsJoinedByString:@" / "].UTF8String,
		    on.UTF8String);
		return;
	}
	/* (an empty folder there -- made by a caller -- is replaced; one with things in it is left) */
	if (lstat(on.fileSystemRepresentation, &st) == 0 && rmdir(on.fileSystemRepresentation) != 0) {
		say("  %s is a folder with things in it (%s): left\n", on.UTF8String, strerror(errno));
		return;
	}
	[[NSFileManager defaultManager] createDirectoryAtPath:[on stringByDeletingLastPathComponent] withIntermediateDirectories:YES
	    attributes:nil error:NULL];
	if (symlink(target.fileSystemRepresentation, on.fileSystemRepresentation) != 0) {
		say("  symlink %s -> %s: %s\n", on.UTF8String, target.UTF8String, strerror(errno));
	} else {
		say("  %s -> %s (our kernel's read-only mount)\n", on.UTF8String, target.UTF8String);
	}
}

static Class
fp_class(NSString *name)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		if (dlopen("/System/Library/Frameworks/FileProvider.framework/FileProvider", RTLD_NOW) == NULL) {
			say("no FileProvider.framework: %s\n", dlerror());
		}
	});
	return NSClassFromString(name);
}

/* a Files domain for the volume, as the stock daemon makes it (LivefsDomainManager: "Domain name %@ displayName %@
 * provider %@ isHidden %d"); `add` NO: removed. Waits up to 20 s for FileProvider's answer. */
static void
fp_domain(BOOL add, NSString *volume, NSString *display, NSString *provider)
{
	Class domain_class = fp_class(@"NSFileProviderDomain"), manager = fp_class(@"NSFileProviderManager");
	SEL hidden_init = NSSelectorFromString(@"initWithIdentifier:displayName:pathRelativeToDocumentStorage:hidden:");
	id d;

	if (domain_class == Nil || manager == Nil || volume.length == 0 || provider.length == 0) {
		say("  no domain %s: %s\n", add ? "added" : "removed", domain_class == Nil || manager == Nil ? "no FileProvider classes" :
		    "no volume or provider name");
		return;
	}
	if (display.length == 0) {
		display = volume;
	}
	if ([domain_class instancesRespondToSelector:hidden_init]) {
		d = ((id (*)(id, SEL, id, id, id, BOOL))objc_msgSend)([domain_class alloc], hidden_init, volume, display, volume, NO);
	} else {
		d = ((id (*)(id, SEL, id, id, id))objc_msgSend)([domain_class alloc],
		    NSSelectorFromString(@"initWithIdentifier:displayName:pathRelativeToDocumentStorage:"), volume, display, volume);
	}
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	__block NSError *error = nil;
	void (^handler)(NSError *) = ^(NSError *e) {
		error = e;
		dispatch_semaphore_signal(done);
	};

	if (add) {
		((void (*)(id, SEL, id, id, id))objc_msgSend)(manager,
		    NSSelectorFromString(@"addDomain:forProviderIdentifier:completionHandler:"), d, provider, handler);
	} else {
		((void (*)(id, SEL, id, id, id))objc_msgSend)(manager,
		    NSSelectorFromString(@"removeDomain:forProviderIdentifier:completionHandler:"), d, provider, handler);
	}
	if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 20 * (int64_t)NSEC_PER_SEC)) != 0) {
		say("  domain \"%s\" (%s) for %s: no answer from FileProvider in 20 s\n", volume.UTF8String, display.UTF8String,
		    provider.UTF8String);
		return;
	}
	say("  domain \"%s\" (\"%s\") for %s %s: %s\n", volume.UTF8String, display.UTF8String, provider.UTF8String,
	    add ? "added" : "removed", error != nil ? error.description.UTF8String : "OK");
}

/* the invocation's object argument number `index`, or nil (not an object) */
static id
object_argument(NSInvocation *invocation, NSUInteger index)
{
	__unsafe_unretained id value = nil;

	if (index >= invocation.methodSignature.numberOfArguments ||
	    [invocation.methodSignature getArgumentTypeAtIndex:index][0] != '@') {
		return nil;
	}
	[invocation getArgument:&value atIndex:(NSInteger)index];
	return value;
}

/* every argument logged: its class and value (blocks named only) */
static void
say_arguments(NSInvocation *invocation)
{
	NSMethodSignature *signature = invocation.methodSignature;

	for (NSUInteger i = 2; i < signature.numberOfArguments; i++) {
		const char *t = [signature getArgumentTypeAtIndex:i];

		if (strncmp(t, "@?", 2) == 0) {
			say("  arg %lu: a block\n", (unsigned long)i - 2);
		} else if (t[0] == '@') {
			id v = object_argument(invocation, i);

			say("  arg %lu: %s %s\n", (unsigned long)i - 2, v != nil ? object_getClassName(v) : "nil",
			    v != nil ? [[v description] substringToIndex:MIN((NSUInteger)300, [[v description] length])].UTF8String : "");
		} else {
			uint64_t raw = 0;

			[invocation getArgument:&raw atIndex:(NSInteger)i];
			say("  arg %lu: (%s) %llu / 0x%llx\n", (unsigned long)i - 2, t, (unsigned long long)raw, (unsigned long long)raw);
		}
	}
}

/* (12-04) what mountVolume / unmountVolume do before their reply (see the top) */
static void
act_on(NSInvocation *invocation)
{
	NSString *name = NSStringFromSelector(invocation.selector);

	if ([name hasPrefix:@"mountVolume:displayName:provider:domainError:on:"]) {
		/* volume, displayName, provider, domainError, on, how[, options], reply */
		NSString *volume = as_path(object_argument(invocation, 2));
		NSString *display = as_path(object_argument(invocation, 3));
		NSString *provider = as_path(object_argument(invocation, 4));
		NSString *on = as_path(object_argument(invocation, 6));
		NSMutableArray *names = [NSMutableArray array];

		if (display.length > 0) {
			[names addObject:display];
		}
		if (volume.length > 0) {
			[names addObject:volume];
		}
		link_data(on, names);
		fp_domain(YES, volume, display, provider);
	} else if ([name isEqualToString:@"unmountVolume:provider:how:domainError:reply:"]) {
		fp_domain(NO, as_path(object_argument(invocation, 2)), nil, as_path(object_argument(invocation, 3)));
	} else if ([name isEqualToString:@"unmountVolume:how:reply:"]) {
		fp_domain(NO, as_path(object_argument(invocation, 2)), nil, @"com.apple.filesystems.UserFS.FileProvider");
	}
}

@interface HKMounter : NSObject
@end

@implementation HKMounter

- (BOOL)conformsToProtocol:(Protocol *)protocol
{
	return protocol == mounter || [super conformsToProtocol:protocol];
}

- (BOOL)respondsToSelector:(SEL)selector
{
	return protocol_getMethodDescription(mounter, selector, YES, YES).name != NULL || [super respondsToSelector:selector];
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector
{
	struct objc_method_description d = protocol_getMethodDescription(mounter, selector, YES, YES);

	if (d.types != NULL) {
		return [NSMethodSignature signatureWithObjCTypes:d.types];
	}
	return [super methodSignatureForSelector:selector];
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
	SEL selector = invocation.selector;
	const char *ext = _protocol_getMethodTypeEncoding(mounter, selector, YES, YES);
	NSMethodSignature *signature = invocation.methodSignature;

	say("%s (%s)\n", sel_getName(selector), ext != NULL ? ext : "?");
	if (strcmp(sel_getName(selector), "listMounts:reply:") != 0) {
		say_arguments(invocation);
	}
	act_on(invocation);
	for (NSUInteger i = 2; i < signature.numberOfArguments; i++) {
		const char *t = [signature getArgumentTypeAtIndex:i];

		if (strncmp(t, "@?", 2) != 0) {
			continue;
		}
		__unsafe_unretained id block = nil;

		[invocation getArgument:&block atIndex:(NSInteger)i];
		if (block == nil) {
			continue;
		}
		NSString *btype = ext != NULL ? block_type(ext, i) : nil;
		NSArray<NSString *> *args = btype != nil ? block_arguments(btype.UTF8String) : nil;

		if (args == nil) {
			say("  %s: the reply block's types are not known: not answered\n", sel_getName(selector));
			continue;
		}
		/* the block's own signature without class names, for NSInvocation: "v@?@@..." */
		NSMutableString *plain = [NSMutableString stringWithString:@"v@?"];

		for (NSUInteger a = 1; a < args.count; a++) {
			[plain appendString:args[a].length > 1 && ![args[a] isEqualToString:@"@?"] ? @"@" : args[a]];
		}
		NSInvocation *reply = [NSInvocation invocationWithMethodSignature:[NSMethodSignature signatureWithObjCTypes:plain.UTF8String]];
		NSMutableString *said = [NSMutableString string];

		[reply retainArguments];
		reply.target = block;
		for (NSUInteger a = 1; a < args.count; a++) {
			NSString *kind = args[a];

			if (kind.length > 1 && ![kind isEqualToString:@"@?"]) {
				id value = nil;

				if ([kind hasPrefix:@"NSArray"] || [kind hasPrefix:@"NSMutableArray"]) {
					value = @[];
				} else if ([kind hasPrefix:@"NSDictionary"] || [kind hasPrefix:@"NSMutableDictionary"]) {
					value = @{};
				}
				[reply setArgument:&value atIndex:(NSInteger)a];
				[said appendFormat:@" %@=%@", kind, value == nil ? @"nil" : value];
			} else {
				uint64_t zero[4] = { 0 };

				[reply setArgument:zero atIndex:(NSInteger)a];
				[said appendFormat:@" %@=0", kind];
			}
		}
		say("  reply:%s\n", said.UTF8String);
		[reply invokeUsingIMP:(IMP)((__bridge struct hk_block *)block)->invoke];
	}
}

@end

@interface HKListenerDelegate : NSObject <NSXPCListenerDelegate>
@end

@implementation HKListenerDelegate

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection
{
	say("a client: pid %d\n", connection.processIdentifier);
	connection.exportedInterface = [NSXPCInterface interfaceWithProtocol:mounter];
	connection.exportedObject = [HKMounter new];
	[connection resume];
	return YES;
}

@end

int
main(void)
{
	@autoreleasepool {
		if (dlopen("/System/Library/PrivateFrameworks/LiveFS.framework/LiveFS", RTLD_NOW) == NULL) {
			say("no LiveFS.framework: %s\n", dlerror());
			return 1;
		}
		mounter = objc_getProtocol("LiveFSMounter");
		if (mounter == NULL) {
			say("no LiveFSMounter protocol in LiveFS.framework\n");
			return 1;
		}
		/* (the iOS SDK marks initWithMachServiceName: unavailable; it is there, and iOS's own daemons use it) */
		NSXPCListener *listener = ((id (*)(id, SEL, id))objc_msgSend)([NSXPCListener alloc],
		    NSSelectorFromString(@"initWithMachServiceName:"), @"com.apple.filesystems.livefileproviderd");
		HKListenerDelegate *delegate = [HKListenerDelegate new];

		listener.delegate = delegate;
		[listener resume];
		say("listening on com.apple.filesystems.livefileproviderd (LiveFSMounter: every call answered \"nothing\")\n");
		[[NSRunLoop currentRunLoop] run];
	}
	return 0;
}
