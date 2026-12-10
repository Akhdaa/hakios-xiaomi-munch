// Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/userland/src/ipainstall.m), MIT.
// Read-only archive inspection from xiongnemo/hakios-alioth 86bbc2b, MIT.
// ipainstall: put an application on the phone the way the original release had its extra one (RedwoodTriangle.app,
// unsigned, in /Applications of its system image, which LaunchServices registers at every boot): unpack the IPA
// into a bundle directory of its own, make its data container, and register it with LaunchServices as a system
// application. installd is not asked: it refuses whatever Apple has not signed ("No code signature found",
// MICodeSigningVerifier), and the kernel runs such programs as they are (miniamfi: no signature policy).
// But an application's entitlements live in its signature, and an unsigned or decrypted IPA has none the kernel
// reads: so every Mach-O of the bundle is signed here, ad hoc (src/adhoc_sign.c) -- the application's and its
// extensions' executables with their own entitlements, or with what an app expects of its signature when they have
// none (its app group, keychain group, iCloud), everything else without (boot-arg ipa_sign=0: left as it comes).
//   ipainstall PATH.ipa        install (again: the old bundle goes, the data container stays)
//   ipainstall URL             the same with an IPA downloaded first (https://, or http:// from the computer)
//   ipainstall -r PATH.app     register an application directory where it is (read-only images: /redwood/apps)
//   ipainstall -a DIR          every DIR/*.ipa and DIR/*.app, as above
//   ipainstall -u BUNDLE-ID    uninstall
//   ipainstall -l              the applications that are not the image's own
//   ipainstall -d APPS SPOOL   the service (job com.hakios.apps, root): APPS as -a at boot; with boot-arg
//                              apps_token= the IPAs the computer pushes (start.ps1, the release's apps\ folder:
//                              listen_for_computer() below); and the requests the application IPA Installer
//                              (src/installer) leaves in SPOOL/queue, forever
//   ipainstall -s BUNDLE-ID STATE.zip   put an application's saved state back (below)
//   ipainstall -S BUNDLE-ID OUT.zip     save it
// On RAM boots with no data persistence, /private/var and its installed apps and data disappear at reboot.
// An application's STATE -- its data container and its app group containers, as a zip
// (data/..., group/<GROUP-ID>/...) -- can go to the computer (SAVE over the computer's connection, or -S) and come
// back with the IPA at the next boot (STATE, or -s): the computer keeps it (start.ps1's apps\state\BUNDLE-ID.zip).
#include <CommonCrypto/CommonDigest.h>
#include <limits.h>
#include <stdlib.h>
#import <Foundation/Foundation.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <zlib.h>
#include "adhoc_sign.h"
#include "ipa_inspect_boot.h"

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)registerApplicationDictionary:(NSDictionary *)dictionary;
- (BOOL)unregisterApplication:(NSURL *)url;
- (NSArray *)allInstalledApplications;
@end

@interface LSApplicationProxy : NSObject
+ (instancetype)applicationProxyForIdentifier:(NSString *)identifier;
@property (readonly) NSString *applicationIdentifier;
@property (readonly) NSString *applicationType;
@property (readonly) NSURL *bundleURL;
@property (readonly) NSString *localizedName;
@property (readonly) NSString *shortVersionString;
@end

@interface MCMContainer : NSObject
+ (instancetype)containerWithIdentifier:(NSString *)identifier createIfNecessary:(BOOL)create existed:(BOOL *)existed
    error:(NSError **)error;
@property (readonly) NSURL *url;
@end

// (libproc: not in this SDK's headers)
extern int proc_listallpids(void *buffer, int buffersize);
extern int proc_pidpath(int pid, void *buffer, uint32_t buffersize);

#define BUNDLES "/private/var/containers/Bundle/Application"
#define DATA "/private/var/mobile/Containers/Data/Application"
#define GROUPS "/private/var/mobile/Containers/Shared/AppGroup"
#define CONTAINER_META ".com.apple.mobile_container_manager.metadata.plist"
#define MOBILE 501

// what is said goes to standard output, and into the log of the request being served, if any
static NSMutableString *request_log;
static void (^request_progress)(void);

static void say(const char *fmt, ...) __printflike(1, 2);

static void
say(const char *fmt, ...)
{
	va_list ap;
	char *line = NULL;

	va_start(ap, fmt);
	vasprintf(&line, fmt, ap);
	va_end(ap);
	if (line == NULL) {
		return;
	}
	fputs(line, stdout);
	fflush(stdout);
	if (request_log != nil) {
		NSString *text = @(line);

		[request_log appendString:[text hasPrefix:@"ipainstall: "] ? [text substringFromIndex:12] : text];
		if (request_progress != nil) {
			request_progress();
		}
	}
	free(line);
}

// ---------------------------------------------------------------- the IPA (a zip file)

static uint16_t
le16(const uint8_t *p)
{
	return p[0] | p[1] << 8;
}

static uint32_t
le32(const uint8_t *p)
{
	return le16(p) | (uint32_t)le16(p + 2) << 16;
}

static uint64_t
le64(const uint8_t *p)
{
	return le32(p) | (uint64_t)le32(p + 4) << 32;
}

// the directories above PATH, made as they are needed
static int
make_parents(const char *path, BOOL preview)
{
	char buf[PATH_MAX];

	if (strlcpy(buf, path, sizeof(buf)) >= sizeof(buf)) {
		errno = ENAMETOOLONG;
		return -1;
	}
	for (char *p = buf + 1; *p; p++) {
		if (*p == '/') {
			*p = 0;
			if (mkdir(buf, 0755) != 0) {
				struct stat entry;

				if (errno != EEXIST ||
				    (preview && (lstat(buf, &entry) != 0 || !S_ISDIR(entry.st_mode)))) {
					return -1;
				}
			}
			*p = '/';
		}
	}
	return 0;
}

static int
write_entry(const char *path, const uint8_t *data, uint64_t csize, uint64_t size, int method, mode_t mode, BOOL preview)
{
	if ((method != 0 && method != 8) || (method == 0 && csize != size) ||
	    (method == 8 && csize > UINT_MAX)) {
		errno = EINVAL;
		return -1;
	}
	if (S_ISLNK(mode)) {
		char target[PATH_MAX];

		if (method != 0 || size >= sizeof(target) ||
		    (preview && (size == 0 || data[0] == '/' || memchr(data, '\0', size) != NULL))) {
			return -1;
		}
		memcpy(target, data, size);
		target[size] = 0;
		unlink(path);
		return symlink(target, path);
	}
	/*
	 * Every file readable by the application, as installd leaves a bundle: the zip's mode says who could
	 * read a file on the computer that made it, and here a bundle belongs to root while the application runs as
	 * mobile. Flutter's engine ships its ICU data at 0600 (Flutter.framework/icudtl.dat) and stopped at launch for
	 * want of reading it (Flutter Check, 2026-11-10). Executable stays executable.
	 */
	mode_t perm = (mode & 0111) ? 0755 : 0644;
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | (preview ? O_NOFOLLOW : 0), perm);

	if (fd < 0) {
		return -1;
	}
	(void)fchmod(fd, perm);         /* (a file there before keeps its old mode through O_TRUNC) */
	int ret = 0;

	if (method == 0) {
		ret = write(fd, data, size) == (ssize_t)size ? 0 : -1;
	} else {
		static uint8_t out[1 << 20];
		z_stream z = { .next_in = (Bytef *)data, .avail_in = (uInt)csize };
		uint64_t total = 0;
		int zr = inflateInit2(&z, -MAX_WBITS);
		if (zr != Z_OK) {
			close(fd);
			errno = EINVAL;
			return -1;
		}
		while (zr == Z_OK) {
			z.next_out = out;
			z.avail_out = sizeof(out);
			zr = inflate(&z, Z_NO_FLUSH);
			if (zr != Z_OK && zr != Z_STREAM_END) {
				break;
			}
			size_t n = sizeof(out) - z.avail_out;

			if (n > size - total || write(fd, out, n) != (ssize_t)n) {
				zr = Z_ERRNO;
				break;
			}
			total += n;
		}
		inflateEnd(&z);
		if (zr != Z_STREAM_END || total != size) {
			if (!preview) {
				say("ipainstall: %s: inflate %d, %llu of %llu bytes\n", path, zr, total, size);
			}
			ret = -1;
		}
	}
	close(fd);
	return ret;
}

// Every entry of the zip file IPA (an IPA, or an application's state) that MAP gives a path for, written there (nil:
// left out; names with ".." never get there); NO when one could not be
static BOOL
unzip_each(NSString *ipa, NSString *(^map)(NSArray<NSString *> *parts), unsigned *files_out, uint64_t *bytes_out, BOOL preview)
{
	int fd = open(ipa.fileSystemRepresentation, O_RDONLY);
	struct stat st;

	if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 22 ||
	    (preview && (uint64_t)st.st_size > (UINT64_C(2) << 30))) {
		say("ipainstall: %s: %s\n", ipa.UTF8String, strerror(errno));
		if (fd >= 0) {
			close(fd);
		}
		return NO;
	}
	const uint8_t *zip = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	size_t len = st.st_size;

	close(fd);
	if (zip == MAP_FAILED) {
		return NO;
	}
	// the end of the central directory, and its 64-bit form when the counts do not fit
	const uint8_t *eocd = NULL;

	for (size_t i = len - 22; i + 65557 >= len && i > 0; i--) {
		if (le32(zip + i) == 0x06054b50) {
			eocd = zip + i;
			break;
		}
	}
	if (eocd == NULL) {
		say("ipainstall: %s: not a zip file\n", ipa.UTF8String);
		munmap((void *)zip, len);
		return NO;
	}
	uint64_t entries = le16(eocd + 10), cd = le32(eocd + 16);

	if ((entries == 0xffff || cd == 0xffffffff) && eocd - zip >= 20 && le32(eocd - 20) == 0x07064b50) {
		uint64_t at = le64(eocd - 20 + 8);

		if (len >= 56 && at <= len - 56 && le32(zip + at) == 0x06064b50) {
			entries = le64(zip + at + 32);
			cd = le64(zip + at + 48);
		}
	}
	if (cd > len) {
		munmap((void *)zip, len);
		return NO;
	}
	const uint8_t *p = zip + cd;
	unsigned files = 0;
	uint64_t bytes = 0;
	BOOL failed = NO;
	NSMutableSet<NSString *> *destinations = preview ? [NSMutableSet set] : nil;

	for (uint64_t i = 0; i < entries; i++) {
		if (zip + len - p < 46 || le32(p) != 0x02014b50) {
			say("ipainstall: %s: central directory entry %llu is damaged\n", ipa.UTF8String, i);
			failed = YES;
			break;
		}
		int made_by = le16(p + 4) >> 8, method = le16(p + 10);
		uint64_t csize = le32(p + 20), size = le32(p + 24), local = le32(p + 42);
		unsigned name_len = le16(p + 28), extra_len = le16(p + 30), comment_len = le16(p + 32);
		mode_t mode = made_by == 3 ? le32(p + 38) >> 16 : 0;
		size_t record = 46u + name_len + extra_len + comment_len;

		if (record > (size_t)(zip + len - p)) {
			failed = YES;
			break;
		}
		NSString *name = memchr(p + 46, 0, name_len) == NULL ?
		    [[NSString alloc] initWithBytes:p + 46 length:name_len encoding:NSUTF8StringEncoding] : nil;

		// ZIP64 stores the sizes and local header offset that did not fit, in that order.
		const uint8_t *extra_end = p + 46 + name_len + extra_len;

		for (const uint8_t *x = p + 46 + name_len; extra_end - x >= 4;) {
			size_t field_size = le16(x + 2);

			if (field_size > (size_t)(extra_end - x - 4)) {
				failed = YES;
				break;
			}
			if (le16(x) == 1) {
				const uint8_t *v = x + 4;
				size_t need = 8u * ((size == UINT32_MAX) + (csize == UINT32_MAX) + (local == UINT32_MAX));

				if (field_size < need) {
					failed = YES;
					break;
				}

				if (size == 0xffffffff) {
					size = le64(v), v += 8;
				}
				if (csize == 0xffffffff) {
					csize = le64(v), v += 8;
				}
				if (local == 0xffffffff) {
					local = le64(v);
				}
				break;
			}
			x += 4 + field_size;
		}
		if (failed) {
			break;
		}
		p += record;
		NSArray *parts = name.pathComponents;

		if (name == nil || [parts containsObject:@".."] ||
		    (preview && [parts containsObject:@"."])) {
			continue;
		}
		NSString *out = map(parts);

		if (out == nil) {
			continue;
		}
		if ([name hasSuffix:@"/"]) {
			if (make_parents([out stringByAppendingString:@"/"].fileSystemRepresentation, preview) != 0 && preview) {
				failed = YES;
				break;
			}
			continue;
		}
		if (preview) {
			if ([destinations containsObject:out]) {
				failed = YES;
				break;
			}
			[destinations addObject:out];
		}
		if (len < 30 || local > len - 30 || le32(zip + local) != 0x04034b50) {
			if (!preview) {
				say("ipainstall: %s: no local header\n", name.UTF8String);
			}
			failed = YES;
			break;
		}
		uint64_t offset = local + 30 + le16(zip + local + 26) + le16(zip + local + 28);

		if (offset > len || csize > len - offset || (preview && (files >= 100000 ||
		    size > (UINT64_C(2) << 30) - bytes)) || make_parents(out.fileSystemRepresentation, preview) != 0 ||
		    write_entry(out.fileSystemRepresentation, zip + offset, csize, size, method, mode, preview) != 0) {
			if (!preview) {
				say("ipainstall: %s: not written (%s)\n", out.UTF8String, strerror(errno));
			}
			failed = YES;
			break;
		}
		files++;
		bytes += size;
	}
	munmap((void *)zip, len);
	*files_out = files;
	*bytes_out = bytes;
	return !failed;
}

// Payload/NAME.app of the IPA into DEST/NAME.app; the application's directory, or nil
static NSString *
unpack_archive(NSString *ipa, NSString *dest, BOOL preview)
{
	__block NSString *app = nil;
	unsigned files = 0;
	uint64_t bytes = 0;
	BOOL ok = unzip_each(ipa, ^NSString *(NSArray<NSString *> *parts) {
		if (parts.count < 2 || ![parts[0] isEqualToString:@"Payload"] || ![parts[1] hasSuffix:@".app"]) {
			return nil;
		}
		if (app == nil) {
			app = [dest stringByAppendingPathComponent:parts[1]];
		}
		return [dest stringByAppendingPathComponent:
		    [NSString pathWithComponents:[parts subarrayWithRange:NSMakeRange(1, parts.count - 1)]]];
	}, &files, &bytes, preview);

	if (!ok) {
		return nil;
	}
	if (app == nil) {
		say("ipainstall: %s: no Payload/NAME.app in it\n", ipa.UTF8String);
		return nil;
	}
	say("ipainstall: unpacked %u files, %llu bytes\n", files, bytes);
	return app;
}

// ---------------------------------------------------------------- the data container

/* Based on xiongnemo/hakios-alioth bc2845d and a33a9e8 overlays/userland/src/ipainstall.m. */
static NSString *boot_arg(const char *name);
static NSMutableSet<NSString *> *fresh_push_data;
static BOOL observing_pushed_install;
static NSString *last_pushed_bundle;

static BOOL
dsu_keeps_apps(void)
{
	struct statfs fs;
	return [boot_arg("dsu_data") isEqualToString:@"1"] && statfs("/private/var", &fs) == 0 &&
	    strcmp(fs.f_fstypename, "hfs") == 0;
}

static NSString *
managed_bundle_home(NSString *bundle_id)
{
	if (!bundle_id.length || !dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager",
	    RTLD_NOW)) {
		return nil;
	}
	Class mcm = NSClassFromString(@"MCMAppContainer");
	MCMContainer *container = [mcm containerWithIdentifier:bundle_id createIfNecessary:YES existed:NULL error:NULL];
	NSString *path = container.url.path.stringByResolvingSymlinksInPath;
	NSString *parent = path.stringByDeletingLastPathComponent;

	return [parent isEqualToString:@BUNDLES] || [parent isEqualToString:@"/var/containers/Bundle/Application"] ?
	    path : nil;
}

// The application's home: containermanagerd's own when it makes one, else a directory laid out as it would
static NSString *
data_container(NSString *bundle_id)
{
	Class mcm = nil;

	if (dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW)) {
		mcm = NSClassFromString(@"MCMAppDataContainer");
	}
	if (mcm != nil) {
		NSError *error = nil;
		BOOL existed = NO;
		MCMContainer *c = [mcm containerWithIdentifier:bundle_id createIfNecessary:YES existed:&existed error:&error];

		if (c.url != nil) {
			if (!existed && observing_pushed_install) {
				[fresh_push_data addObject:bundle_id];
			}
			say("ipainstall: data container %s (containermanagerd, %s)\n", c.url.path.UTF8String,
			    existed ? "kept" : "new");
			return c.url.path;
		}
		say("ipainstall: containermanagerd made no container: %s\n", error.description.UTF8String);
	}
	NSFileManager *fm = NSFileManager.defaultManager;

	// (one made before for this application: its metadata names it)
	for (NSString *uuid in [fm contentsOfDirectoryAtPath:@DATA error:NULL]) {
		NSString *dir = [@DATA stringByAppendingPathComponent:uuid];
		NSDictionary *meta = [NSDictionary dictionaryWithContentsOfFile:
		    [dir stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"]];

		if ([meta[@"MCMMetadataIdentifier"] isEqualToString:bundle_id]) {
			say("ipainstall: data container %s (kept)\n", dir.UTF8String);
			return dir;
		}
	}
	NSString *uuid = NSUUID.UUID.UUIDString;
	NSString *dir = [@DATA stringByAppendingPathComponent:uuid];

	for (NSString *sub in @[ @"", @"Documents", @"Library", @"Library/Caches", @"Library/Preferences", @"tmp" ]) {
		NSString *d = [dir stringByAppendingPathComponent:sub];

		[fm createDirectoryAtPath:d withIntermediateDirectories:YES attributes:nil error:NULL];
		chown(d.fileSystemRepresentation, MOBILE, MOBILE);
	}
	[@{ @"MCMMetadataIdentifier": bundle_id, @"MCMMetadataContentClass": @2, @"MCMMetadataUUID": uuid }
	    writeToFile:[dir stringByAppendingPathComponent:@".com.apple.mobile_container_manager.metadata.plist"]
	     atomically:YES];
	say("ipainstall: data container %s (new)\n", dir.UTF8String);
	return dir;
}

// ---------------------------------------------------------------- LaunchServices

static BOOL
register_app(NSString *app)
{
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:@"Info.plist"]];
	NSString *bundle_id = info[@"CFBundleIdentifier"], *exe = info[@"CFBundleExecutable"];

	if (bundle_id == nil || exe == nil) {
		say("ipainstall: %s: no Info.plist with CFBundleIdentifier and CFBundleExecutable\n", app.UTF8String);
		return NO;
	}
	// (a zip made without Unix modes leaves the program not executable)
	chmod([app stringByAppendingPathComponent:exe].fileSystemRepresentation, 0755);

	NSString *home = data_container(bundle_id);
	NSDictionary *app_dict = @{
		@"ApplicationType": @"System",
		@"CFBundleIdentifier": bundle_id,
		@"CodeInfoIdentifier": bundle_id,
		@"CompatibilityState": @0,
		@"Path": app,
		@"Container": home,
		@"IsContainerized": @YES,
		@"EnvironmentVariables": @{
			@"CFFIXED_USER_HOME": home,
			@"HOME": home,
			@"TMPDIR": [home stringByAppendingPathComponent:@"tmp"],
		},
		@"IsDeletable": @NO,
		@"LSInstallType": @1,
	};
	BOOL ok = [[LSApplicationWorkspace defaultWorkspace] registerApplicationDictionary:app_dict];
	LSApplicationProxy *proxy = [LSApplicationProxy applicationProxyForIdentifier:bundle_id];

	say("ipainstall: %s %s (\"%s\"): %s\n", bundle_id.UTF8String,
	    [info[@"CFBundleShortVersionString"] ?: @"?" UTF8String],
	    [info[@"CFBundleDisplayName"] ?: info[@"CFBundleName"] ?: @"?" UTF8String],
	    ok && proxy.bundleURL != nil ? "INSTALLED" : "NOT REGISTERED");
	return ok && proxy.bundleURL != nil;
}

// PATH with every symlink resolved, as the kernel has it (realpath keeps /private: NSString's
// stringByResolvingSymlinksInPath drops it -- one directory, two strings), or PATH if it is not there
static NSString *
real_path(NSString *path)
{
	char buf[PATH_MAX];

	return path != nil && realpath(path.fileSystemRepresentation, buf) != NULL ? @(buf) : path;
}

// the bundle directory of ours that BUNDLE-ID was installed into, if any
static NSString *
our_bundle_dir(NSString *bundle_id)
{
	NSString *path = [LSApplicationProxy applicationProxyForIdentifier:bundle_id].bundleURL.path;

	path = path.stringByResolvingSymlinksInPath;
	if ([path hasPrefix:@BUNDLES "/"] || [path hasPrefix:@"/var/containers/Bundle/Application/"]) {
		return path.stringByDeletingLastPathComponent;
	}
	return nil;
}

// an IPA from the network (https://, or http:// from the computer: this program's Info.plist lets it) into
// /private/var/tmp, its path or nil
static NSString *
download_to(NSString *url_string, NSString *path, BOOL preview)
{
	NSURL *url = [NSURL URLWithString:url_string];
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	__block NSError *failure = nil;
	__block long status = 0;
	NSDate *start = NSDate.date;

	if (url == nil) {
		say("ipainstall: invalid IPA URL\n");
		return nil;
	}
	if (preview) {
		say("ipainstall: downloading IPA for inspection\n");
	} else {
		say("ipainstall: downloading %s\n", url_string.UTF8String);
	}
	NSURLSession *session = preview ? [NSURLSession sessionWithConfiguration:
	    NSURLSessionConfiguration.ephemeralSessionConfiguration] : NSURLSession.sharedSession;
	[[session downloadTaskWithURL:url
	    completionHandler:^(NSURL *location, NSURLResponse *response, NSError *error) {
		status = [response isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse *)response).statusCode : 0;
		failure = error;
		if (location != nil && status == 200) {
			NSDictionary *meta = [NSFileManager.defaultManager attributesOfItemAtPath:location.path error:&failure];

			if (!preview || (meta != nil && meta.fileSize <= (UINT64_C(2) << 30))) {
				[NSFileManager.defaultManager moveItemAtPath:location.path toPath:path error:&failure];
			} else {
				status = 0;
			}
		} else if (failure == nil && status == 200) {
			status = 0;
		}
		dispatch_semaphore_signal(done);
	}] resume];
	dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
	if (preview) {
		[session finishTasksAndInvalidate];
	}
	if (failure != nil || status != 200) {
		say("ipainstall: download failed: HTTP %ld %s\n", status, preview ? "" : (failure.localizedDescription.UTF8String ?: ""));
		return nil;
	}
	unsigned long long size = [NSFileManager.defaultManager attributesOfItemAtPath:path error:NULL].fileSize;

	say("ipainstall: %.1f MB in %.1f s\n", size / 1e6, -start.timeIntervalSinceNow);
	return path;
}

static NSString *
download(NSString *url_string, BOOL preview)
{
	NSString *path = [@"/private/var/tmp" stringByAppendingPathComponent:
	    [NSString stringWithFormat:@"ipainstall-%@.ipa", NSUUID.UUID.UUIDString]];

	return download_to(url_string, path, preview);
}

// ---------------------------------------------------------------- signing (src/adhoc_sign.c)

static NSDictionary *inspect_app(NSString *app);

/*
 * What an application expects to find in its signature when it brings no entitlements of its own (an unsigned
 * build): its identifier, its app group group.<main bundle id> (Telegram clients keep everything there and show a
 * white window without it), a keychain group, iCloud's (CloudKit traps -- brk #1 -- in an app that makes a
 * CKContainer without them) and push's. The team is made up; nothing checks it here. (work/wsl/resign-ipa.sh made
 * the same set by hand, 2026-11-15.)
 */
static NSData *
made_entitlements(NSString *bundle_id, NSString *main_id)
{
	NSString *team = @"HAKIOSSIDE";
	NSDictionary *ents = @{
		@"application-identifier": [NSString stringWithFormat:@"%@.%@", team, bundle_id],
		@"com.apple.developer.team-identifier": team,
		@"com.apple.security.application-groups": @[ [@"group." stringByAppendingString:main_id] ],
		@"keychain-access-groups": @[ [NSString stringWithFormat:@"%@.%@", team, main_id] ],
		@"com.apple.developer.icloud-container-identifiers": @[ [@"iCloud." stringByAppendingString:main_id] ],
		@"com.apple.developer.icloud-services": @[ @"CloudKit", @"CloudDocuments" ],
		@"com.apple.developer.icloud-container-environment": @"Production",
		@"com.apple.developer.ubiquity-kvstore-identifier": [NSString stringWithFormat:@"%@.%@", team, main_id],
		@"aps-environment": @"production",
	};

	return [NSPropertyListSerialization dataWithPropertyList:ents format:NSPropertyListXMLFormat_v1_0 options:0
	    error:NULL];
}

/*
 * Every Mach-O of the bundle APP signed ad hoc: first the executables of the application and of its PlugIns/NAME.appex
 * with entitlements (their own signature's when they have one, else made_entitlements()), then every other Mach-O
 * file (frameworks, dylibs, helpers) without. A file that cannot be signed (still encrypted, not arm64) is said and
 * left as it is: the install goes on.
 */
static void
sign_bundle(NSString *app, BOOL inspected)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	NSString *sign = boot_arg("ipa_sign");

	if ([sign isEqualToString:@"0"]) {
		say("ipainstall: not signed (ipa_sign=0)\n");
		return;
	}
	/*
	 * ipa_sign=keep: a bundle signed on the computer already -- by this same signer, the same walk (work's
	 * wsl/presign-ipa.py, which mkrelease runs on the release's apps\) and marked .hakios-adhoc -- is left as it is:
	 * ~4 s of hashing in the boot's busiest minute (5 IPAs, 11-21). Without the boot-arg it is signed again here, as
	 * before (with the same entitlements: they are its own then).
	 */
	if (!inspected && [sign isEqualToString:@"keep"] &&
	    [fm fileExistsAtPath:[app stringByAppendingPathComponent:@".hakios-adhoc"]]) {
		say("ipainstall: signed on the computer already (.hakios-adhoc; ipa_sign=keep)\n");
		return;
	}
	NSString *main_id = [NSDictionary dictionaryWithContentsOfFile:
	    [app stringByAppendingPathComponent:@"Info.plist"]][@"CFBundleIdentifier"];
	NSMutableArray<NSString *> *bundles = [NSMutableArray arrayWithObject:app];
	NSMutableSet<NSString *> *done = [NSMutableSet set];
	unsigned signed_files = 0, failed = 0;
	const char *how = "none";
	char why[256];
	NSDate *start = NSDate.date;

	if (main_id == nil) {
		return;
	}
	for (NSString *name in [fm contentsOfDirectoryAtPath:[app stringByAppendingPathComponent:@"PlugIns"] error:NULL]) {
		if ([name.pathExtension isEqualToString:@"appex"]) {
			[bundles addObject:[[app stringByAppendingPathComponent:@"PlugIns"] stringByAppendingPathComponent:name]];
		}
	}
	for (NSString *bundle in bundles) {
		NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:
		    [bundle stringByAppendingPathComponent:@"Info.plist"]];
		NSString *bid = info[@"CFBundleIdentifier"], *exe = info[@"CFBundleExecutable"];
		NSString *path = exe ? [bundle stringByAppendingPathComponent:exe] : nil;
		size_t len = 0;
		char *own;
		NSData *ents;

		if (bid == nil || path == nil || !adhoc_is_macho(path.fileSystemRepresentation)) {
			continue;
		}
		own = adhoc_entitlements(path.fileSystemRepresentation, &len);
		ents = own ? [NSData dataWithBytesNoCopy:own length:len freeWhenDone:YES] : made_entitlements(bid, main_id);
		if (bundle == app) {
			how = own ? "its own" : "made";
		}
		if (adhoc_sign(path.fileSystemRepresentation, bid.UTF8String, ents.bytes, ents.length, why, sizeof(why)) == 0) {
			signed_files++;
		} else if (failed++ < 5) {
			say("ipainstall: %s not signed: %s\n", path.lastPathComponent.UTF8String, why);
		}
		[done addObject:path];
	}
	NSDirectoryEnumerator *e = [fm enumeratorAtPath:app];

	for (NSString *rel in e) {
		NSString *path = [app stringByAppendingPathComponent:rel];

		if ([done containsObject:path] || ![e.fileAttributes[NSFileType] isEqualToString:NSFileTypeRegular] ||
		    [e.fileAttributes[NSFileSize] unsignedLongLongValue] < 4096 || !adhoc_is_macho(path.fileSystemRepresentation)) {
			continue;
		}
		@autoreleasepool {
			NSString *ident = rel.lastPathComponent.stringByDeletingPathExtension;

			if (adhoc_sign(path.fileSystemRepresentation, ident.UTF8String, NULL, 0, why, sizeof(why)) == 0) {
				signed_files++;
			} else if (failed++ < 5) {
				say("ipainstall: %s not signed: %s\n", rel.UTF8String, why);
			}
		}
	}
	say("ipainstall: signed %u files in %.1f s (the application's entitlements: %s)%s\n", signed_files,
	    -start.timeIntervalSinceNow, how, failed ? [NSString stringWithFormat:@", %u not", failed].UTF8String : "");
}

/* Validate the exact extracted bundle used for inspection and for a confirmed install. */
static BOOL
preview_bundle_confined(NSString *app)
{
	char root[PATH_MAX], target[PATH_MAX];
	struct stat meta;

	if (lstat(app.fileSystemRepresentation, &meta) != 0 || !S_ISDIR(meta.st_mode) ||
	    realpath(app.fileSystemRepresentation, root) == NULL) {
		return NO;
	}
	size_t root_length = strlen(root);
	NSFileManager *fm = NSFileManager.defaultManager;

	for (NSString *rel in [fm enumeratorAtPath:app]) {
		NSString *path = [app stringByAppendingPathComponent:rel];

		if (lstat(path.fileSystemRepresentation, &meta) != 0) {
			return NO;
		}
		if (S_ISLNK(meta.st_mode) && (realpath(path.fileSystemRepresentation, target) == NULL ||
		    strncmp(root, target, root_length) != 0 || (target[root_length] != '/' && target[root_length] != '\0'))) {
			return NO;
		}
		NSString *extension = rel.stringByDeletingLastPathComponent.pathExtension;

		if ([rel isEqualToString:@"Info.plist"] || ([rel.lastPathComponent isEqualToString:@"Info.plist"] &&
		    ([extension isEqualToString:@"app"] || [extension isEqualToString:@"appex"]))) {
			NSDictionary *plist = [NSDictionary dictionaryWithContentsOfFile:path];
			id executable = plist[@"CFBundleExecutable"];

			if (executable != nil && (![executable isKindOfClass:NSString.class] || [executable length] == 0 ||
			    [executable rangeOfString:@"/"].location != NSNotFound || [executable isEqualToString:@"."] ||
			    [executable isEqualToString:@".."])) {
				return NO;
			}
			for (NSString *key in @[ @"CFBundleIdentifier", @"CFBundleShortVersionString",
			    @"CFBundleDisplayName", @"CFBundleName" ]) {
				if (plist[key] != nil && ![plist[key] isKindOfClass:NSString.class]) {
					return NO;
				}
			}
		}
	}
	return YES;
}

static BOOL
ram_install_directory(NSString *path)
{
	struct statfs fs;
	const char *name = path.fileSystemRepresentation;

	if (statfs(name, &fs) == 0) {
		return strcmp(fs.f_fstypename, "ramfs") == 0;
	}
	return errno == ENOENT && [path hasPrefix:@"/private/var/"] &&
	    ram_install_directory(path.stringByDeletingLastPathComponent);
}

/* Keep the former app until LaunchServices has accepted the replacement. */
static BOOL
install_managed_app(NSString *app, NSString *bundle_id, NSString *scratch)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	NSString *home = managed_bundle_home(bundle_id);
	if (home == nil) {
		say("ipainstall: containermanagerd did not provide a bundle container\n");
		return NO;
	}
	NSString *destination = [home stringByAppendingPathComponent:app.lastPathComponent];
	NSString *backup = [scratch stringByAppendingPathComponent:@"previous.app"];
	BOOL hadDestination = [fm fileExistsAtPath:destination];

	if (hadDestination && ![fm moveItemAtPath:destination toPath:backup error:NULL]) {
		return NO;
	}
	BOOL placed = [fm moveItemAtPath:app toPath:destination error:NULL];
	if (!placed || !register_app(destination)) {
		if (placed) {
			[fm removeItemAtPath:destination error:NULL];
		}
		if (hadDestination) {
			if ([fm moveItemAtPath:backup toPath:destination error:NULL]) {
				register_app(destination);
			} else {
				say("ipainstall: previous app bundle remains in the temporary staging directory\n");
			}
		}
		return NO;
	}
	for (NSString *name in [fm contentsOfDirectoryAtPath:home error:NULL]) {
		if ([name.pathExtension isEqualToString:@"app"] && ![name isEqualToString:app.lastPathComponent]) {
			[fm removeItemAtPath:[home stringByAppendingPathComponent:name] error:NULL];
		}
	}
	last_pushed_bundle = bundle_id;
	return YES;
}

static BOOL
install_ipa_once(NSString *ipa, NSDictionary *reviewed)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	BOOL inspect = reviewed != nil || ipa_inspect_enabled();
	BOOL keep = dsu_keeps_apps();

	if (inspect && (!ram_install_directory(@BUNDLES) || !ram_install_directory(@DATA))) {
		return NO;
	}

	if ([ipa hasPrefix:@"https://"] || [ipa hasPrefix:@"http://"]) {
		if (reviewed != nil || (inspect && !ipa_ram_path("/private/var/tmp"))) {
			return NO;
		}
		NSString *file = download(ipa, inspect);
		BOOL ok = file != nil && install_ipa_once(file, nil);

		if (file != nil) {
			[fm removeItemAtPath:file error:NULL];
		}
		return ok;
	}
	NSString *dir = [(keep ? @"/private/var/tmp/hakios-unpack" : @BUNDLES)
	    stringByAppendingPathComponent:NSUUID.UUID.UUIDString];

	[fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:NULL];
	NSString *app = unpack_archive(ipa, dir, inspect);

	if (app == nil || (inspect && !preview_bundle_confined(app))) {
		[fm removeItemAtPath:dir error:NULL];
		return NO;
	}
	NSDictionary *report = reviewed ?: (inspect ? inspect_app(app) : nil);

	if (inspect && (report == nil || (reviewed == nil && [report[@"Refuse"] count] != 0))) {
		say("ipainstall: archive rejected by compatibility inspection\n");
		[fm removeItemAtPath:dir error:NULL];
		return NO;
	}
	NSString *bundle_id = [NSDictionary dictionaryWithContentsOfFile:
	    [app stringByAppendingPathComponent:@"Info.plist"]][@"CFBundleIdentifier"];
	NSString *old = bundle_id ? our_bundle_dir(bundle_id) : nil;

	if (report == nil || [report[@"NeedsSigning"] boolValue] || [boot_arg("ipa_sign") isEqualToString:@"all"]) {
		sign_bundle(app, inspect);
	} else {
		say("ipainstall: bundle signature page hashes match; signatures kept\n");
	}
	if (keep) {
		BOOL ok = install_managed_app(app, bundle_id, dir);
		if (ok || ![fm fileExistsAtPath:[dir stringByAppendingPathComponent:@"previous.app"]]) {
			[fm removeItemAtPath:dir error:NULL];
		}
		return ok;
	}
	if (!register_app(app)) {
		[fm removeItemAtPath:dir error:NULL];
		return NO;
	}
	if (old != nil && [fm fileExistsAtPath:old] && ![real_path(old) isEqualToString:real_path(dir)] &&
	    (!inspect || ipa_ram_path(old.fileSystemRepresentation))) {
		[fm removeItemAtPath:old error:NULL];
		say("ipainstall: the earlier copy removed (%s)\n", old.UTF8String);
	}
	return YES;
}

/*
 * An install that fails is tried once more, 5 s later (a download with it): The Sims failed twice at boot on a short
 * write ("inflate -1", 2026-11-01 20:29 and 20:39 -- the data volume briefly out of pages while everything else
 * started), then installed at the next three boots. A file that is not an IPA at all fails twice, said twice.
 */
static BOOL
install_ipa_checked(NSString *ipa, NSDictionary *reviewed)
{
	if (install_ipa_once(ipa, reviewed)) {
		return YES;
	}
	say("ipainstall: %s did not install: once more in 5 s\n", ipa.lastPathComponent.UTF8String);
	sleep(5);
	if (install_ipa_once(ipa, reviewed)) {
		say("ipainstall: %s installed at the second try\n", ipa.lastPathComponent.UTF8String);
		return YES;
	}
	return NO;
}

static BOOL
install_ipa(NSString *ipa)
{
	return install_ipa_checked(ipa, nil);
}

static BOOL
uninstall(NSString *bundle_id)
{
	LSApplicationProxy *proxy = [LSApplicationProxy applicationProxyForIdentifier:bundle_id];
	NSString *dir = our_bundle_dir(bundle_id);
	BOOL ok = proxy.bundleURL != nil && ![proxy.bundleURL.path hasPrefix:@"/Applications/"] &&
	    [[LSApplicationWorkspace defaultWorkspace] unregisterApplication:proxy.bundleURL];

	if (ok && dir != nil) {
		[NSFileManager.defaultManager removeItemAtPath:dir error:NULL];
	}
	say("ipainstall: uninstall %s: %s\n", bundle_id.UTF8String, ok ? "done" : "FAILED");
	return ok;
}

// the applications that are not the image's own: {BundleID, Name, Version, Path}
static NSArray *
installed(void)
{
	NSMutableArray *list = [NSMutableArray array];

	for (LSApplicationProxy *app in [[LSApplicationWorkspace defaultWorkspace] allInstalledApplications]) {
		NSString *path = app.bundleURL.path;

		if (path != nil && ![path hasPrefix:@"/Applications/"] && ![path hasPrefix:@"/System/"]) {
			[list addObject:@{
				@"BundleID": app.applicationIdentifier ?: @"",
				@"Name": app.localizedName ?: app.applicationIdentifier ?: @"",
				@"Version": app.shortVersionString ?: @"",
				@"Path": path,
			}];
		}
	}
	[list sortUsingDescriptors:@[ [NSSortDescriptor sortDescriptorWithKey:@"Name" ascending:YES] ]];
	return list;
}

static int
install_dir(NSString *dir)
{
	int failed = 0, done = 0;

	for (NSString *name in [[NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:NULL]
	    sortedArrayUsingSelector:@selector(compare:)]) {
		NSString *path = [dir stringByAppendingPathComponent:name];

		if ([name.pathExtension isEqualToString:@"ipa"]) {
			install_ipa(path) ? done++ : failed++;
		} else if ([name.pathExtension isEqualToString:@"app"]) {
			register_app(path) ? done++ : failed++;
		}
	}
	say("ipainstall: %s: %d installed, %d failed\n", dir.UTF8String, done, failed);
	return failed;
}

// ---------------------------------------------------------------- an application's state

// the application's processes (its extensions too: everything run from its bundle) stopped; how many
static int
kill_app(NSString *bundle_id)
{
	NSString *bundle = [LSApplicationProxy applicationProxyForIdentifier:bundle_id].bundleURL.path;
	int n = proc_listallpids(NULL, 0), killed = 0;

	if (bundle == nil || n <= 0) {
		return 0;
	}
	bundle = [bundle.stringByResolvingSymlinksInPath stringByAppendingString:@"/"];
	pid_t *pids = calloc((size_t)n + 64, sizeof(pid_t));

	n = proc_listallpids(pids, (int)(((size_t)n + 64) * sizeof(pid_t)));
	for (int i = 0; i < n; i++) {
		char path[4 * PATH_MAX];

		if (pids[i] > 0 && proc_pidpath(pids[i], path, sizeof(path)) > 0 &&
		    [@(path).stringByResolvingSymlinksInPath hasPrefix:bundle] && kill(pids[i], SIGKILL) == 0) {
			killed++;
		}
	}
	free(pids);
	if (killed > 0) {
		usleep(500 * 1000);     /* (gone, its files closed) */
		say("ipainstall: %s: %d process%s stopped\n", bundle_id.UTF8String, killed, killed == 1 ? "" : "es");
	}
	return killed;
}

// containermanagerd's app group container GROUP-ID (made if need be: the application gets this one when it asks)
static NSString *
group_container(NSString *group_id)
{
	Class mcm = nil;

	if (dlopen("/System/Library/PrivateFrameworks/MobileContainerManager.framework/MobileContainerManager", RTLD_NOW)) {
		mcm = NSClassFromString(@"MCMSharedDataContainer");
	}
	if (mcm != nil) {
		NSError *error = nil;
		BOOL existed = NO;
		MCMContainer *c = [mcm containerWithIdentifier:group_id createIfNecessary:YES existed:&existed error:&error];

		if (c.url != nil) {
			return c.url.path;
		}
		say("ipainstall: containermanagerd made no container %s: %s\n", group_id.UTF8String,
		    error.description.UTF8String);
	}
	for (NSString *uuid in [NSFileManager.defaultManager contentsOfDirectoryAtPath:@GROUPS error:NULL]) {
		NSString *dir = [@GROUPS stringByAppendingPathComponent:uuid];
		NSDictionary *meta = [NSDictionary dictionaryWithContentsOfFile:
		    [dir stringByAppendingPathComponent:@CONTAINER_META]];

		if ([meta[@"MCMMetadataIdentifier"] isEqualToString:group_id]) {
			return dir;
		}
	}
	return nil;
}

// The application's app groups: its signature's entitlements (com.apple.security.application-groups, the plist in
// the executable's code signature), else every group container named after it
static NSArray<NSString *> *
app_groups(NSString *bundle_id)
{
	NSString *bundle = [LSApplicationProxy applicationProxyForIdentifier:bundle_id].bundleURL.path;
	NSString *exe = [NSDictionary dictionaryWithContentsOfFile:
	    [bundle stringByAppendingPathComponent:@"Info.plist"]][@"CFBundleExecutable"];
	NSData *bin = exe ? [NSData dataWithContentsOfFile:[bundle stringByAppendingPathComponent:exe]
	    options:NSDataReadingMappedIfSafe error:NULL] : nil;
	NSData *key = [@"<key>com.apple.security.application-groups</key>" dataUsingEncoding:NSUTF8StringEncoding];
	NSRange at = bin ? [bin rangeOfData:key options:0 range:NSMakeRange(0, bin.length)] : NSMakeRange(NSNotFound, 0);

	if (at.location != NSNotFound) {
		NSData *open = [@"<?xml" dataUsingEncoding:NSUTF8StringEncoding];
		NSData *close = [@"</plist>" dataUsingEncoding:NSUTF8StringEncoding];
		NSRange start = [bin rangeOfData:open options:NSDataSearchBackwards range:NSMakeRange(0, at.location)];
		NSRange end = [bin rangeOfData:close options:0 range:NSMakeRange(at.location, bin.length - at.location)];

		if (start.location != NSNotFound && end.location != NSNotFound) {
			NSData *xml = [bin subdataWithRange:NSMakeRange(start.location, NSMaxRange(end) - start.location)];
			NSDictionary *ents = [NSPropertyListSerialization propertyListWithData:xml options:0 format:NULL error:NULL];
			NSArray *groups = [ents isKindOfClass:NSDictionary.class] ? ents[@"com.apple.security.application-groups"] : nil;

			if ([groups isKindOfClass:NSArray.class]) {
				return groups;
			}
		}
	}
	NSMutableArray *groups = [NSMutableArray array];

	for (NSString *uuid in [NSFileManager.defaultManager contentsOfDirectoryAtPath:@GROUPS error:NULL]) {
		NSString *gid = [NSDictionary dictionaryWithContentsOfFile:[[@GROUPS stringByAppendingPathComponent:uuid]
		    stringByAppendingPathComponent:@CONTAINER_META]][@"MCMMetadataIdentifier"];

		if ([gid hasPrefix:@"group."] && [gid containsString:bundle_id]) {
			[groups addObject:gid];
		}
	}
	return groups;
}

// everything in a container but containermanagerd's metadata file, removed
static void
empty_container(NSString *dir)
{
	NSFileManager *fm = NSFileManager.defaultManager;

	for (NSString *name in [fm contentsOfDirectoryAtPath:dir error:NULL]) {
		if (![name isEqualToString:@CONTAINER_META]) {
			[fm removeItemAtPath:[dir stringByAppendingPathComponent:name] error:NULL];
		}
	}
}

// a container's files the application's own again (unpacked by root)
static void
give_to_mobile(NSString *dir)
{
	lchown(dir.fileSystemRepresentation, MOBILE, MOBILE);
	for (NSString *rel in [NSFileManager.defaultManager enumeratorAtPath:dir]) {
		lchown([dir stringByAppendingPathComponent:rel].fileSystemRepresentation, MOBILE, MOBILE);
	}
}

// The state saved before (ipainstall -S, SAVE) back in place of what the application has: its data container's
// files, and those of each app group container in the zip. The application is stopped first.
static BOOL
restore_state(NSString *bundle_id, NSString *zip)
{
	if ([LSApplicationProxy applicationProxyForIdentifier:bundle_id].bundleURL == nil) {
		say("ipainstall: %s is not installed: its state stays where it is\n", bundle_id.UTF8String);
		return NO;
	}
	kill_app(bundle_id);
	NSMutableDictionary<NSString *, NSString *> *roots = [NSMutableDictionary dictionary];
	unsigned files = 0;
	uint64_t bytes = 0;
	BOOL ok = unzip_each(zip, ^NSString *(NSArray<NSString *> *parts) {
		NSString *key = nil;
		NSUInteger skip = 0;

		if (parts.count >= 2 && [parts[0] isEqualToString:@"data"]) {
			key = @"data", skip = 1;
		} else if (parts.count >= 3 && [parts[0] isEqualToString:@"group"] && [parts[1] hasPrefix:@"group."]) {
			key = parts[1], skip = 2;
		} else {
			return nil;
		}
		NSString *root = roots[key];

		if (root == nil) {          /* (the first of its files: the container, emptied) */
			root = ([key isEqualToString:@"data"] ? data_container(bundle_id) : group_container(key)) ?: @"";
			if (root.length > 0) {
				empty_container(root);
			}
			roots[key] = root;
		}
		if (root.length == 0 || [parts.lastObject isEqualToString:@CONTAINER_META]) {
			return nil;
		}
		return [root stringByAppendingPathComponent:
		    [NSString pathWithComponents:[parts subarrayWithRange:NSMakeRange(skip, parts.count - skip)]]];
	}, &files, &bytes, NO);

	// (what a data container always has, the saved state or not: tmp/ is the application's TMPDIR)
	for (NSString *sub in @[ @"Documents", @"Library", @"Library/Caches", @"Library/Preferences", @"tmp" ]) {
		if (roots[@"data"].length > 0) {
			[NSFileManager.defaultManager createDirectoryAtPath:[roots[@"data"] stringByAppendingPathComponent:sub]
			    withIntermediateDirectories:YES attributes:nil error:NULL];
		}
	}
	for (NSString *key in roots) {
		if (roots[key].length > 0) {
			give_to_mobile(roots[key]);
		}
	}
	say("ipainstall: %s: state put back (%s): %u files, %.1f MB -- %s\n", bundle_id.UTF8String,
	    [[roots.allKeys sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@", "].UTF8String,
	    files, bytes / 1e6, ok ? "done" : "FAILED");
	return ok;
}

// ---- a zip file, written as it goes (each file deflated when that makes it smaller -- a messenger's database to a
// quarter, owner 11-15: "之后也压缩吧" -- else stored; sizes and offsets below 4 GB)

static void
put16(NSMutableData *d, uint16_t v)
{
	uint8_t b[2] = { v & 0xff, v >> 8 };

	[d appendBytes:b length:2];
}

static void
put32(NSMutableData *d, uint32_t v)
{
	put16(d, v & 0xffff);
	put16(d, v >> 16);
}

static BOOL
zip_add(int fd, uint64_t *at, NSMutableData *cd, unsigned *count, NSString *name, NSData *data)
{
	NSData *n = [name dataUsingEncoding:NSUTF8StringEncoding];
	uint32_t crc = (uint32_t)crc32(0, data.bytes, (uInt)data.length);
	NSMutableData *h = [NSMutableData data];
	NSData *body = data;
	uint16_t method = 0;

	if (data.length > 64 && data.length < 0xffffffffULL) {
		z_stream z = { 0 };

		if (deflateInit2(&z, 6, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK) {
			NSMutableData *packed = [NSMutableData dataWithLength:deflateBound(&z, (uLong)data.length)];

			z.next_in = (Bytef *)data.bytes, z.avail_in = (uInt)data.length;
			z.next_out = packed.mutableBytes, z.avail_out = (uInt)packed.length;
			if (deflate(&z, Z_FINISH) == Z_STREAM_END && z.total_out < data.length) {
				packed.length = z.total_out;
				body = packed, method = 8;
			}
			deflateEnd(&z);
		}
	}
	if (*at + 30 + n.length + body.length >= 0xffffffffULL) {
		say("ipainstall: the state is 4 GB or more: not saved\n");
		return NO;
	}
	put32(h, 0x04034b50), put16(h, 20), put16(h, 0x0800), put16(h, method), put16(h, 0), put16(h, 0x21);
	put32(h, crc), put32(h, (uint32_t)body.length), put32(h, (uint32_t)data.length);
	put16(h, (uint16_t)n.length), put16(h, 0);
	[h appendData:n];
	if (write(fd, h.bytes, h.length) != (ssize_t)h.length ||
	    (body.length > 0 && write(fd, body.bytes, body.length) != (ssize_t)body.length)) {
		say("ipainstall: writing the state: %s\n", strerror(errno));
		return NO;
	}
	put32(cd, 0x02014b50), put16(cd, 3 << 8 | 20), put16(cd, 20), put16(cd, 0x0800), put16(cd, method);
	put16(cd, 0), put16(cd, 0x21), put32(cd, crc), put32(cd, (uint32_t)body.length);
	put32(cd, (uint32_t)data.length), put16(cd, (uint16_t)n.length), put16(cd, 0), put16(cd, 0), put16(cd, 0);
	put16(cd, 0), put32(cd, (uint32_t)(S_IFREG | 0644) << 16), put32(cd, (uint32_t)*at);
	[cd appendData:n];
	*at += h.length + body.length;
	(*count)++;
	return YES;
}

static NSString *boot_arg(const char *name);

/*
 * The newest BOOTS boots' console logs, as logsave keeps them -- /private/var/log/hakios/console-YYYYMMDD-HHMMSS.log,
 * its segments (-pNNN) and their .gz -- into the zip file OUT: the whole console, kernel and programs. On munch logsave
 * writes them on every boot unless logsave=0 (on the RAM data volume unless the data is kept), so a running RAM boot
 * has this boot's. A .part (a .gz being made) is left out; the live file is read as it stands.
 * From xiongnemo/hakios-alioth 6753306 (MIT).
 */
static BOOL
save_logs(NSString *out, unsigned boots)
{
	NSString *dir = @"/private/var/log/hakios";
	NSArray<NSString *> *names = [[NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:NULL]
	    sortedArrayUsingSelector:@selector(compare:)];
	NSMutableOrderedSet<NSString *> *stamps = [NSMutableOrderedSet orderedSet];
	NSMutableArray<NSString *> *files = [NSMutableArray array];

	for (NSString *n in names) {
		if ([n hasPrefix:@"console-"] && n.length >= 8 + 15 && ![n hasSuffix:@".part"]) {
			[stamps addObject:[n substringWithRange:NSMakeRange(8, 15)]];       /* YYYYMMDD-HHMMSS: one boot */
		}
	}
	if (stamps.count == 0) {
		say("ipainstall: no console logs in %s (logsave=0?)\n", dir.UTF8String);
		return NO;
	}
	NSArray<NSString *> *want = stamps.array;
	if (boots > 0 && want.count > boots) {
		want = [want subarrayWithRange:NSMakeRange(want.count - boots, boots)];
	}
	for (NSString *n in names) {
		for (NSString *s in want) {
			if ([n hasPrefix:[@"console-" stringByAppendingString:s]] && ![n hasSuffix:@".part"]) {
				[files addObject:n];
			}
		}
	}
	int fd = open(out.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	NSMutableData *cd = [NSMutableData data];
	uint64_t at = 0, bytes = 0;
	unsigned count = 0;
	BOOL ok = fd >= 0;

	for (NSString *n in files) {
		if (!ok) {
			break;
		}
		@autoreleasepool {
			NSData *data = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:n]
			    options:NSDataReadingMappedIfSafe error:NULL];

			ok = data != nil && zip_add(fd, &at, cd, &count, n, data);
			bytes += data.length;
		}
	}
	if (ok) {
		NSMutableData *end = [NSMutableData data];

		put32(end, 0x06054b50), put16(end, 0), put16(end, 0), put16(end, (uint16_t)MIN(count, 0xffffu));
		put16(end, (uint16_t)MIN(count, 0xffffu)), put32(end, (uint32_t)cd.length), put32(end, (uint32_t)at);
		put16(end, 0);
		ok = count < 0xffff && write(fd, cd.bytes, cd.length) == (ssize_t)cd.length &&
		    write(fd, end.bytes, end.length) == (ssize_t)end.length;
	}
	if (fd >= 0) {
		close(fd);
	}
	say("ipainstall: console logs of %lu boot(s): %u files, %.1f MB -- %s\n", (unsigned long)want.count, count,
	    bytes / 1e6, ok ? "done" : "FAILED");
	if (!ok) {
		unlink(out.fileSystemRepresentation);
	}
	return ok;
}

/*
 * The application's state into the zip file OUT: data/... (its data container) and group/<GROUP-ID>/... (each of its
 * app group containers), regular files only, none whose name in the zip has one of SKIP in it (caches: they come
 * back by themselves) -- and never data/Library/Caches/, data/Library/SplashBoard/ (the screenshots of its last
 * screen), data/tmp/. The application is stopped first: a database copied while it is written is torn.
 *
 * (11-22, WEEK-1121 E5) Boot-arg state_shaders=1: data/Library/Caches/hakios-mesa/ goes into the zip after all -- the
 * GPU's compiled shaders and Metal translations when a build stores them there,
 * which the RAM-booted data volume loses at every boot: Flutter's first launch made its pipelines in 150 ms against
 * 47-55 warm, first draws up to 42 ms. Put back with the rest of the state, they are found at the next launch; a new
 * build of the driver keys them differently (and the translations' directory carries the library's time), so stale
 * ones are only unused. Without it, the old way.
 */
static BOOL
save_state(NSString *bundle_id, NSString *out, NSArray<NSString *> *skip)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	BOOL shaders = [boot_arg("state_shaders") isEqualToString:@"1"];

	if ([LSApplicationProxy applicationProxyForIdentifier:bundle_id].bundleURL == nil) {
		say("ipainstall: %s is not installed\n", bundle_id.UTF8String);
		return NO;
	}
	kill_app(bundle_id);
	NSMutableArray *never = [@[ @"data/Library/Caches/", @"data/Library/SplashBoard/", @"data/tmp/" ] mutableCopy];

	[never addObjectsFromArray:skip ?: @[]];
	NSMutableArray *roots = [NSMutableArray arrayWithObject:@[ @"data", data_container(bundle_id) ]];

	for (NSString *gid in app_groups(bundle_id)) {
		NSString *dir = group_container(gid);

		if (dir != nil) {
			[roots addObject:@[ [@"group/" stringByAppendingString:gid], dir ]];
		}
	}
	int fd = open(out.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	NSMutableData *cd = [NSMutableData data];
	uint64_t at = 0, bytes = 0;
	unsigned count = 0, left_out = 0;
	BOOL ok = fd >= 0;

	for (NSArray *r in roots) {
		NSString *label = r[0], *dir = r[1];
		NSDirectoryEnumerator *e = [fm enumeratorAtPath:dir];

		for (NSString *rel in e) {
			NSString *name = [NSString stringWithFormat:@"%@/%@", label, rel];
			BOOL skipped = [rel isEqualToString:@CONTAINER_META];

			if (!ok) {
				break;
			}
			if (![e.fileAttributes[NSFileType] isEqualToString:NSFileTypeRegular]) {
				continue;
			}
			for (NSString *s in never) {
				skipped = skipped || ([name containsString:s] &&
				    !(shaders && [name hasPrefix:@"data/Library/Caches/hakios-mesa/"]));
			}
			if (skipped) {
				left_out++;
				continue;
			}
			@autoreleasepool {
				NSData *data = [NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:rel]
				    options:NSDataReadingMappedIfSafe error:NULL];

				ok = data != nil && zip_add(fd, &at, cd, &count, name, data);
				bytes += data.length;
			}
		}
	}
	if (ok) {
		NSMutableData *end = [NSMutableData data];

		put32(end, 0x06054b50), put16(end, 0), put16(end, 0), put16(end, (uint16_t)MIN(count, 0xffffu));
		put16(end, (uint16_t)MIN(count, 0xffffu)), put32(end, (uint32_t)cd.length), put32(end, (uint32_t)at);
		put16(end, 0);
		ok = count < 0xffff && write(fd, cd.bytes, cd.length) == (ssize_t)cd.length &&
		    write(fd, end.bytes, end.length) == (ssize_t)end.length;
	}
	if (fd >= 0) {
		close(fd);
	}
	NSMutableArray *labels = [NSMutableArray array];

	for (NSArray *r in roots) {
		[labels addObject:r[0]];
	}
	say("ipainstall: %s: state saved (%s): %u files, %.1f MB, %u left out -- %s\n", bundle_id.UTF8String,
	    [labels componentsJoinedByString:@", "].UTF8String, count, bytes / 1e6, left_out, ok ? "done" : "FAILED");
	if (!ok) {
		unlink(out.fileSystemRepresentation);
	}
	return ok;
}

// ---------------------------------------------------------------- the service

static void
wait_for_launchservices(void)
{
	int waited = 0;

	// (at boot: not before LaunchServices has the image's own applications, its first scan of /Applications,
	// which would otherwise come after us)
	while ([LSApplicationProxy applicationProxyForIdentifier:@"com.apple.Preferences"].bundleURL == nil &&
	    waited < 300) {
		sleep(1);
		waited++;
	}
	say("ipainstall: LaunchServices ready after %d s\n", waited);
}

// the value of NAME= among the kernel's boot arguments
static NSString *
boot_arg(const char *name)
{
	char args[2048] = "";
	size_t len = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		return nil;
	}
	for (NSString *arg in [@(args) componentsSeparatedByString:@" "]) {
		NSString *prefix = [NSString stringWithFormat:@"%s=", name];

		if ([arg hasPrefix:prefix]) {
			return [arg substringFromIndex:prefix.length];
		}
	}
	return nil;
}

static void
write_plist(id object, NSString *path)
{
	NSData *data = [NSPropertyListSerialization dataWithPropertyList:object format:NSPropertyListXMLFormat_v1_0
	    options:0 error:NULL];

	[data writeToFile:path atomically:YES];
	chmod(path.fileSystemRepresentation, 0644);
}

// one installation at a time, whoever asks (the application's spool, the computer); and where the list goes
static pthread_mutex_t work_lock = PTHREAD_MUTEX_INITIALIZER;
static NSString *installed_list;

// ---------------------------------------------------------------- IPAs from the computer
//
// boot-arg apps_token=HEX (start.ps1 makes one for every boot and puts it on the kernel's command line): the
// release's apps\ folder, pushed by the computer, which finds the phone on its network by this port. The
// computer only connects out, so its firewall has nothing to let in (serving the folder from the computer
// instead waited on a Windows Firewall question nobody was there to answer). One connection at a time:
//   phone: "hakios-apps 1"
//   computer: "TOKEN HEX"                       phone: "OK", or "NO" and it closes
//   computer: "FILE SIZE NAME", SIZE bytes      phone: what ipainstall says, a line "| ..." each, then "DONE 1|0"
//   computer: "STATE SIZE BUNDLE-ID", SIZE bytes (a zip: data/..., group/<GROUP-ID>/...)    phone: the same -- the
//             application's saved state put back (after its FILE: the application is there already)
//   computer: "SAVE BUNDLE-ID [SKIP ...]"       phone: "| ..." lines, then "ZIP SIZE" and SIZE bytes, or "DONE 0"
//             (SKIP: pieces of names in the zip to leave out -- a messenger's media cache, say: /postbox/media/)
//   computer: "LOGS [N]"                        phone: "| ..." lines, then "ZIP SIZE" and SIZE bytes (the newest N
//             boots' console logs logsave kept, default 2; fetch-phone-log.ps1), or "DONE 0" (none here)
//   computer: "END"
#define APPS_PORT 48620
static NSString *apps_token;

static BOOL
read_line(int fd, char *buf, size_t max)
{
	size_t n = 0;

	while (n + 1 < max) {
		char c;

		if (read(fd, &c, 1) != 1) {
			return NO;
		}
		if (c == '\n') {
			break;
		}
		buf[n++] = c;
	}
	buf[n] = 0;
	if (n > 0 && buf[n - 1] == '\r') {
		buf[n - 1] = 0;
	}
	return YES;
}

static void
send_text(int fd, const char *text)
{
	size_t len = strlen(text);

	while (len > 0) {
		ssize_t w = write(fd, text, len);

		if (w <= 0) {
			return;
		}
		text += w;
		len -= (size_t)w;
	}
}

// SIZE bytes of the connection into PATH; NO when it ended first
static BOOL
receive_file(int fd, unsigned long long size, NSString *path)
{
	static char buf[1 << 16];
	unsigned long long got = 0;
	int out = open(path.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);

	while (out >= 0 && got < size) {
		ssize_t r = read(fd, buf, (size_t)MIN((unsigned long long)sizeof(buf), size - got));

		if (r <= 0 || write(out, buf, (size_t)r) != r) {
			break;
		}
		got += (unsigned long long)r;
	}
	if (out >= 0) {
		close(out);
	}
	if (got != size) {
		unlink(path.fileSystemRepresentation);
		printf("ipainstall: from the computer: %llu of %llu bytes, the connection ended\n", got, size);
		return NO;
	}
	return YES;
}

static BOOL
send_file(int fd, NSString *path)
{
	static char buf[1 << 16];
	int in = open(path.fileSystemRepresentation, O_RDONLY);
	ssize_t r = -1;
	BOOL ok = in >= 0;

	while (ok && (r = read(in, buf, sizeof(buf))) > 0) {
		for (ssize_t done = 0; ok && done < r;) {
			ssize_t w = write(fd, buf + done, (size_t)(r - done));

			ok = w > 0;
			done += w;
		}
	}
	if (in >= 0) {
		close(in);
	}
	return ok && r == 0;
}

// WORK done (one piece of work at a time, whoever asks) with what ipainstall says to the computer, a "| ..." line each
static BOOL
said_to(int fd, BOOL (^work)(void))
{
	pthread_mutex_lock(&work_lock);
	request_log = [NSMutableString string];
	__block NSUInteger sent = 0;
	request_progress = ^{
		NSString *more = [request_log substringFromIndex:sent];

		sent = request_log.length;
		for (NSString *l in [more componentsSeparatedByString:@"\n"]) {
			if (l.length > 0) {
				send_text(fd, [NSString stringWithFormat:@"| %@\n", l].UTF8String);
			}
		}
	};
	BOOL ok = work();

	request_progress = nil;
	request_log = nil;
	if (installed_list != nil) {
		write_plist(installed(), installed_list);
	}
	pthread_mutex_unlock(&work_lock);
	return ok;
}

#define KEPT_IPAS "/private/var/db/hakios-pushed.plist"

static NSString *
ipa_file_digest(NSString *file)
{
	unsigned char bytes[65536], digest[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256_CTX hash;
	ssize_t n;
	int fd = open(file.fileSystemRepresentation, O_RDONLY);

	if (fd < 0) {
		return nil;
	}
	CC_SHA256_Init(&hash);
	while ((n = read(fd, bytes, sizeof(bytes))) > 0) {
		CC_SHA256_Update(&hash, bytes, (CC_LONG)n);
	}
	close(fd);
	if (n < 0) {
		return nil;
	}
	CC_SHA256_Final(digest, &hash);
	NSMutableString *hex = [NSMutableString string];
	for (size_t i = 0; i < sizeof(digest); i++) {
		[hex appendFormat:@"%02x", digest[i]];
	}
	return hex;
}

static BOOL
install_pushed_ipa(NSString *name, NSString *file)
{
	if (!dsu_keeps_apps()) {
		return install_ipa(file);
	}
	NSString *sha = ipa_file_digest(file);
	NSMutableDictionary *record = [NSMutableDictionary dictionaryWithContentsOfFile:@KEPT_IPAS] ?:
	    [NSMutableDictionary dictionary];
	NSDictionary *old = record[name];
	NSString *bundleID = old[@"id"];
	NSString *at = bundleID ? [LSApplicationProxy applicationProxyForIdentifier:bundleID].bundleURL.path : nil;

	if (sha != nil && [old[@"sha256"] isEqualToString:sha] && at != nil &&
	    [NSFileManager.defaultManager fileExistsAtPath:[at stringByAppendingPathComponent:@"Info.plist"]]) {
		say("ipainstall: %s already installed from the same IPA\n", name.UTF8String);
		return YES;
	}
	last_pushed_bundle = nil;
	observing_pushed_install = YES;
	BOOL installed = install_ipa(file);
	observing_pushed_install = NO;
	if (!installed) {
		return NO;
	}
	if (sha != nil && last_pushed_bundle != nil) {
		record[name] = @{ @"id": last_pushed_bundle, @"sha256": sha };
		[record writeToFile:@KEPT_IPAS atomically:YES];
	}
	return YES;
}

static void
push_session(int fd)
{
	char line[1024];

	send_text(fd, "hakios-apps 1\n");
	if (!read_line(fd, line, sizeof(line)) || strncmp(line, "TOKEN ", 6) != 0 || apps_token == nil ||
	    ![@(line + 6) isEqualToString:apps_token]) {
		send_text(fd, "NO\n");
		printf("ipainstall: a connection on port %d without the token: refused\n", APPS_PORT);
		return;
	}
	send_text(fd, "OK\n");
	fresh_push_data = dsu_keeps_apps() ? [NSMutableSet set] : nil;
	while (read_line(fd, line, sizeof(line))) {
		NSString *tmp = [@"/private/var/tmp" stringByAppendingPathComponent:
		    [NSString stringWithFormat:@"push-%@.zip", NSUUID.UUID.UUIDString]];

		if (strncmp(line, "FILE ", 5) == 0 || strncmp(line, "STATE ", 6) == 0) {
			BOOL state = line[0] == 'S';
			char *end = NULL;
			unsigned long long size = strtoull(line + (state ? 6 : 5), &end, 10);
			NSString *name = end != NULL && *end == ' ' ? @(end + 1) : @"?";

			if (!receive_file(fd, size, tmp)) {
				return;
			}
			BOOL ok = said_to(fd, ^BOOL {
				if (state) {
					if (dsu_keeps_apps() && ![fresh_push_data containsObject:name]) {
						say("ipainstall: %s's existing data kept\n", name.UTF8String);
						return YES;
					}
					say("ipainstall: %s's state from the computer, %.1f MB\n", name.UTF8String, size / 1e6);
					BOOL restored = restore_state(name, tmp);
					if (restored) {
						[fresh_push_data removeObject:name];
					}
					return restored;
				}
				say("ipainstall: %s from the computer, %.1f MB\n", name.UTF8String, size / 1e6);
				return install_pushed_ipa(name, tmp);
			});

			unlink(tmp.fileSystemRepresentation);
			send_text(fd, ok ? "DONE 1\n" : "DONE 0\n");
		} else if (strncmp(line, "SAVE ", 5) == 0) {
			NSArray<NSString *> *words = [[@(line + 5) componentsSeparatedByString:@" "]
			    filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"length > 0"]];
			NSString *bundle_id = words.firstObject ?: @"";
			NSArray *skip = words.count > 1 ? [words subarrayWithRange:NSMakeRange(1, words.count - 1)] : @[];
			BOOL ok = said_to(fd, ^BOOL {
				return save_state(bundle_id, tmp, skip);
			});

			if (ok) {
				unsigned long long size = [NSFileManager.defaultManager attributesOfItemAtPath:tmp error:NULL].fileSize;

				send_text(fd, [NSString stringWithFormat:@"ZIP %llu\n", size].UTF8String);
				ok = send_file(fd, tmp);
				unlink(tmp.fileSystemRepresentation);
				if (!ok) {
					return;
				}
			} else {
				send_text(fd, "DONE 0\n");
			}
		} else if (strncmp(line, "LOGS", 4) == 0 && (line[4] == 0 || line[4] == ' ')) {
			/* "LOGS [N]": the newest N boots' console logs (default 2), as SAVE sends a state (alioth 6753306) */
			unsigned boots = line[4] == ' ' ? (unsigned)strtoul(line + 5, NULL, 10) : 2;
			BOOL ok = said_to(fd, ^BOOL {
				return save_logs(tmp, boots);
			});

			if (ok) {
				unsigned long long size = [NSFileManager.defaultManager attributesOfItemAtPath:tmp error:NULL].fileSize;

				send_text(fd, [NSString stringWithFormat:@"ZIP %llu\n", size].UTF8String);
				ok = send_file(fd, tmp);
				unlink(tmp.fileSystemRepresentation);
				if (!ok) {
					return;
				}
			} else {
				send_text(fd, "DONE 0\n");
			}
		} else {
			break;      /* (END) */
		}
	}
}

static void *
listen_for_computer(__unused void *arg)
{
	int s = socket(AF_INET, SOCK_STREAM, 0), on = 1;
	struct sockaddr_in a = {
		.sin_len = sizeof(a), .sin_family = AF_INET, .sin_port = htons(APPS_PORT), .sin_addr.s_addr = htonl(INADDR_ANY),
	};

	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s, 4) != 0) {
		printf("ipainstall: port %d: %s\n", APPS_PORT, strerror(errno));
		return NULL;
	}
	printf("ipainstall: waiting for the computer on port %d\n", APPS_PORT);
	fflush(stdout);
	for (;;) {
		int c = accept(s, NULL, NULL);
		struct timeval patience = { .tv_sec = 60 };

		if (c < 0) {
			continue;
		}
		setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
		setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
		@autoreleasepool {
			push_session(c);
		}
		close(c);
	}
	return NULL;
}

// Read-only metadata for the preview. Page hashes establish file integrity only.
extern bool _dyld_shared_cache_contains_path(const char *path) __attribute__((weak_import));

static NSString *
text_value(id value)
{
	return [value isKindOfClass:NSString.class] ? value : nil;
}

static BOOL
library_here(NSString *library, NSSet<NSString *> *bundle_paths)
{
	for (NSString *prefix in @[ @"@rpath/", @"@executable_path/", @"@loader_path/" ]) {
		if (![library hasPrefix:prefix]) {
			continue;
		}
		NSString *tail = [library substringFromIndex:prefix.length];
		NSString *suffix = [@"/" stringByAppendingString:tail];

		for (NSString *path in bundle_paths) {
			if ([path isEqualToString:tail] || [path hasSuffix:suffix]) {
				return YES;
			}
		}
		return NO;
	}
	if (![library hasPrefix:@"/"]) {
		return NO;
	}
	if (_dyld_shared_cache_contains_path != NULL && _dyld_shared_cache_contains_path(library.fileSystemRepresentation)) {
		return YES;
	}
	return access(library.fileSystemRepresentation, F_OK) == 0;
}

static NSDictionary *
inspect_app(NSString *app)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:@"Info.plist"]];
	NSString *exe = text_value(info[@"CFBundleExecutable"]);
	NSString *identifier = text_value(info[@"CFBundleIdentifier"]);

	if (exe.length == 0 || identifier.length == 0 || ![exe isEqualToString:exe.lastPathComponent] ||
	    [exe isEqualToString:@"."] || [exe isEqualToString:@".."]) {
		return nil;
	}
	NSArray<NSString *> *files = [[fm enumeratorAtPath:app] allObjects];
	NSSet *bundle_paths = [NSSet setWithArray:files];
	NSMutableArray *warnings = [NSMutableArray array], *incompatible = [NSMutableArray array];
	NSMutableArray *dependencies = [NSMutableArray array], *missing = [NSMutableArray array];
	NSMutableSet *libraries_seen = [NSMutableSet set];
	struct adhoc_report *r = malloc(sizeof(*r));
	unsigned binaries = 0, unsigned_n = 0, mismatched = 0, unchecked = 0, matched = 0, encrypted = 0;
	NSString *archs = @"", *minos = @"";
	int runs = 0;
	char *xml = NULL;
	size_t xml_len = 0;

	if (r == NULL) {
		return nil;
	}
	for (NSString *rel in files) {
		NSString *path = [app stringByAppendingPathComponent:rel];
		NSDictionary *attrs = [fm attributesOfItemAtPath:path error:NULL];
		BOOL is_main = [rel isEqualToString:exe];

		if (![attrs[NSFileType] isEqualToString:NSFileTypeRegular] || !adhoc_is_macho(path.fileSystemRepresentation)) {
			continue;
		}
		binaries++;
		if (adhoc_inspect(path.fileSystemRepresentation, r, is_main ? &xml : NULL, is_main ? &xml_len : NULL) != 0) {
			if (!is_main) {
				[warnings addObject:[NSString stringWithFormat:@"%@ has unreadable Mach-O metadata.", rel]];
			}
			unchecked++;
			continue;
		}
		if (is_main) {
			archs = @(r->archs);
			minos = @(r->minos);
			runs = r->runs;
		}
		if (r->runs == 0) {
			unchecked++;
			if (!is_main) {
				[warnings addObject:[NSString stringWithFormat:@"%@ has no arm64 code (%s).", rel, r->archs]];
			}
			continue;
		}
		encrypted += r->encrypted != 0;
		switch (r->signature) {
		case 0: unsigned_n++; break;
		case 1: matched++; break;
		case 2: mismatched++; break;
		default: unchecked++; break;
		}
		for (int i = 0; i < r->nlibs; i++) {
			NSString *lib = [NSString stringWithUTF8String:r->libs[i]];
			NSString *entry = lib != nil ? [NSString stringWithFormat:@"%@ (%s%@)", lib, r->libs_version[i],
			    r->libs_weak[i] ? @", weak" : @""] : nil;

			if (entry == nil || [libraries_seen containsObject:entry]) {
				continue;
			}
			[libraries_seen addObject:entry];
			[dependencies addObject:entry];
			if (!library_here(lib, bundle_paths)) {
				[missing addObject:entry];
				if (!r->libs_weak[i]) {
					[warnings addObject:[NSString stringWithFormat:@"Library unavailable or unresolved: %@", lib]];
				}
			}
		}
	}
	free(r);
	if (runs == 0) {
		[incompatible addObject:archs.length ? [NSString stringWithFormat:@"The main executable has no arm64 code (%@).", archs]
		    : @"The main executable is missing or unreadable."];
	} else if (runs == 2) {
		[warnings addObject:@"The main executable is arm64e only and may require pointer authentication."];
	}
	if (encrypted != 0) {
		[incompatible addObject:[NSString stringWithFormat:@"%u binaries contain encrypted code.", encrypted]];
	}
	NSString *minimum = text_value(info[@"MinimumOSVersion"]) ?: @"";
	if ([minos compare:minimum options:NSNumericSearch] == NSOrderedDescending) {
		minimum = minos;
	}
	NSOperatingSystemVersion version = NSProcessInfo.processInfo.operatingSystemVersion;
	NSString *system = [NSString stringWithFormat:@"%ld.%ld.%ld", (long)version.majorVersion,
	    (long)version.minorVersion, (long)version.patchVersion];

	if (minimum.length && [minimum compare:system options:NSNumericSearch] == NSOrderedDescending) {
		[warnings addObject:[NSString stringWithFormat:@"Requires iOS %@. This device runs %@.", minimum, system]];
	}
	NSArray *entitlements = @[];

	if (xml != NULL) {
		id plist = [NSPropertyListSerialization propertyListWithData:[NSData dataWithBytesNoCopy:xml length:xml_len
		    freeWhenDone:YES] options:0 format:NULL error:NULL];

		if ([plist isKindOfClass:NSDictionary.class]) {
			entitlements = [[plist allKeys] sortedArrayUsingSelector:@selector(compare:)];
		}
	}
	LSApplicationProxy *current = [LSApplicationProxy applicationProxyForIdentifier:identifier];
	BOOL needs_signing = matched == 0 || matched != binaries;
	NSString *sign = boot_arg("ipa_sign");
	NSString *signing_action = [sign isEqualToString:@"0"] ? @"Signing disabled" :
	    (needs_signing || [sign isEqualToString:@"all"] ? @"Sign the bundle ad hoc" : @"Keep existing signatures");

	return @{
		@"Name": text_value(info[@"CFBundleDisplayName"]) ?: text_value(info[@"CFBundleName"]) ?: exe,
		@"BundleID": identifier,
		@"Version": text_value(info[@"CFBundleShortVersionString"]) ?: text_value(info[@"CFBundleVersion"]) ?: @"?",
		@"MinimumOS": minimum.length ? minimum : @"?",
		@"Archs": archs.length ? archs : @"?",
		@"Binaries": @(binaries),
		@"Signing": [NSString stringWithFormat:@"%u matching, %u changed, %u unsigned, %u unverified",
		    matched, mismatched, unsigned_n, unchecked],
		@"SigningAction": signing_action,
		@"NeedsSigning": @(needs_signing),
		@"Entitlements": entitlements,
		@"Libraries": [dependencies sortedArrayUsingSelector:@selector(compare:)],
		@"MissingLibraries": [missing sortedArrayUsingSelector:@selector(compare:)],
		@"Refuse": incompatible,
		@"Warnings": warnings,
		@"Installed": current.shortVersionString ?: @"",
	};
}

// A preview owns one private RAM directory, even when the archive came from a URL.
static NSMutableDictionary<NSString *, NSDictionary *> *previews;

static BOOL
snapshot_ipa(NSString *source, NSString *archive)
{
	struct stat meta;
	struct statfs fs;
	const char *path = source.fileSystemRepresentation;
	char resolved[PATH_MAX];
	static const char mobile_home[] = "/private/var/mobile/";

	if (path == NULL || realpath(path, resolved) == NULL ||
	    strncmp(resolved, mobile_home, sizeof(mobile_home) - 1) != 0 ||
	    lstat(resolved, &meta) != 0 || !S_ISREG(meta.st_mode) || meta.st_uid != MOBILE) {
		return NO;
	}
	int in = open(resolved, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);

	if (in < 0) {
		return NO;
	}
	if (fstat(in, &meta) != 0 || !S_ISREG(meta.st_mode) || meta.st_uid != MOBILE ||
	    meta.st_size <= 0 || (uint64_t)meta.st_size > (UINT64_C(2) << 30) ||
	    fstatfs(in, &fs) != 0 || strcmp(fs.f_fstypename, "ramfs") != 0) {
		close(in);
		return NO;
	}
	int out = open(archive.fileSystemRepresentation, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	BOOL ok = out >= 0;
	unsigned char buffer[65536];
	off_t left = meta.st_size;

	while (ok && left > 0) {
		size_t count = left < (off_t)sizeof(buffer) ? (size_t)left : sizeof(buffer);
		ssize_t got = read(in, buffer, count);

		if (got <= 0) {
			ok = NO;
			break;
		}
		for (ssize_t at = 0; at < got;) {
			ssize_t wrote = write(out, buffer + at, (size_t)(got - at));

			if (wrote <= 0) {
				ok = NO;
				break;
			}
			at += wrote;
		}
		left -= got;
	}
	if (out >= 0) {
		ok = close(out) == 0 && ok;
	}
	close(in);
	return ok;
}

static void
expire_previews(void)
{
	for (NSString *token in previews.allKeys) {
		NSDictionary *entry = previews[token];

		if (-[entry[@"Created"] timeIntervalSinceNow] > 900.0) {
			[NSFileManager.defaultManager removeItemAtPath:entry[@"Directory"] error:NULL];
			[previews removeObjectForKey:token];
		}
	}
}

static NSDictionary *
inspect_ipa(NSString *source)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	char dirname[] = "/private/var/tmp/hakios-inspect.XXXXXX";

	if (!ipa_inspect_enabled() || previews.count >= 4 || !ipa_ram_path("/private/var/tmp") ||
	    mkdtemp(dirname) == NULL) {
		return nil;
	}
	NSString *dir = @(dirname);
	NSString *archive = [dir stringByAppendingPathComponent:@"archive.ipa"];
	NSString *extracted = [dir stringByAppendingPathComponent:@"preview"];
	BOOL url = [source hasPrefix:@"https://"] || [source hasPrefix:@"http://"];
	BOOL copied = url ? download_to(source, archive, YES) != nil : snapshot_ipa(source, archive);
	NSMutableDictionary *report = nil;

	if (copied) {
		NSString *app = unpack_archive(archive, extracted, YES);

		report = app != nil && preview_bundle_confined(app) ? [inspect_app(app) mutableCopy] : nil;
		[fm removeItemAtPath:extracted error:NULL];
	}
	if (report == nil) {
		[fm removeItemAtPath:dir error:NULL];
		return nil;
	}
	NSString *token = NSUUID.UUID.UUIDString;

	previews[token] = @{ @"Directory": dir, @"Archive": archive, @"Created": NSDate.date, @"Report": [report copy] };
	report[@"Preview"] = token;
	return report;
}

static BOOL
finish_preview(NSString *token, BOOL install, BOOL force)
{
	NSDictionary *entry = token != nil ? previews[token] : nil;
	BOOL ok = NO;

	if (entry == nil) {
		return NO;
	}
	[previews removeObjectForKey:token];
	@try {
		NSDictionary *report = entry[@"Report"];

		if (!install) {
			ok = YES;
		} else if (ipa_inspect_enabled() && (force || [report[@"Refuse"] count] == 0)) {
			ok = install_ipa_checked(entry[@"Archive"], report);
		}
	} @finally {
		[NSFileManager.defaultManager removeItemAtPath:entry[@"Directory"] error:NULL];
	}
	return ok;
}

// The application posts one request at a time. Inspection adds Report to its result.
// Preview confirmations refer to a service-owned snapshot. An acknowledgement removes the consumed result.
static void
serve(NSString *spool)
{
	NSFileManager *fm = NSFileManager.defaultManager;
	BOOL inspect = ipa_inspect_enabled();

	if (inspect) {
		spool = @IPA_INSPECTION_SPOOL;
	}
	NSString *queue = [spool stringByAppendingPathComponent:@"queue"];
	NSString *results = [spool stringByAppendingPathComponent:@"results"];
	NSString *list = [spool stringByAppendingPathComponent:@"installed.plist"];

	[fm createDirectoryAtPath:queue withIntermediateDirectories:YES attributes:nil error:NULL];
	[fm createDirectoryAtPath:results withIntermediateDirectories:YES attributes:nil error:NULL];
	if (!inspect) {
		chown(spool.fileSystemRepresentation, MOBILE, MOBILE);
	}
	chown(queue.fileSystemRepresentation, MOBILE, MOBILE);
	chmod(spool.fileSystemRepresentation, 0755);
	chmod(queue.fileSystemRepresentation, 0755);
	chmod(results.fileSystemRepresentation, 0755);
	installed_list = list;
	previews = [NSMutableDictionary dictionary];
	write_plist(installed(), list);

	int kq = kqueue(), fd = open(queue.fileSystemRepresentation, O_EVTONLY);
	struct kevent change;

	EV_SET(&change, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE, 0, NULL);
	kevent(kq, &change, 1, NULL, 0, NULL);
	say("ipainstall: serving %s (uid %d)\n", queue.UTF8String, getuid());
	for (;;) {
		@autoreleasepool {
			expire_previews();
			NSArray *names = [[fm contentsOfDirectoryAtPath:queue error:NULL]
			    sortedArrayUsingSelector:@selector(compare:)];

			for (NSString *name in names) {
				if (![name.pathExtension isEqualToString:@"plist"] || [name hasPrefix:@"."]) {
					continue;
				}
				NSString *path = [queue stringByAppendingPathComponent:name];
				NSDictionary *req = [NSDictionary dictionaryWithContentsOfFile:path];
				NSString *result = [results stringByAppendingPathComponent:name];
				NSString *action = text_value(req[@"Action"]);
				NSString *source = text_value(req[@"Source"]);
				NSString *token = text_value(req[@"Preview"]);
				BOOL ok = NO;

				[fm removeItemAtPath:path error:NULL];
				if (inspect && [action isEqualToString:@"ack"]) {
					NSString *id_string = text_value(req[@"Result"]);
					NSUUID *identifier = id_string != nil ? [[NSUUID alloc] initWithUUIDString:id_string] : nil;

					if (identifier != nil) {
						[fm removeItemAtPath:[results stringByAppendingPathComponent:
						    [identifier.UUIDString stringByAppendingPathExtension:@"plist"]] error:NULL];
					}
					continue;
				}
				pthread_mutex_lock(&work_lock);
				if (inspect && [action isEqualToString:@"discard"]) {
					finish_preview(token, NO, NO);
					pthread_mutex_unlock(&work_lock);
					continue;
				}
				request_log = [NSMutableString string];
				__block NSDate *last = NSDate.distantPast;
				request_progress = ^{
					if (-last.timeIntervalSinceNow > 0.3) {
						write_plist(@{ @"Done": @NO, @"Log": request_log }, result);
						last = NSDate.date;
					}
				};
				NSDictionary *report = nil;

				if (inspect && [action isEqualToString:@"inspect"] && source.length > 0) {
					report = inspect_ipa(source);
					ok = report != nil;
					say("ipainstall: %s\n", ok ? "inspection report ready" : "could not inspect archive");
				} else if (token != nil && [action isEqualToString:@"install"]) {
					id force = req[@"Force"];

					ok = finish_preview(token, YES, [force isKindOfClass:NSNumber.class] && [force boolValue]);
					if (!ok) {
						say("ipainstall: preview could not be installed\n");
					}
				} else if ([action isEqualToString:@"install"] && source.length > 0) {
					if (inspect) {
						say("ipainstall: inspect the archive before confirming installation\n");
					} else {
						ok = install_ipa(source);
					}
				} else if ([action isEqualToString:@"uninstall"] && [req[@"BundleID"] length] > 0) {
					ok = uninstall(req[@"BundleID"]);
				} else if (![action isEqualToString:@"list"]) {
					say("ipainstall: %s: not a request\n", name.UTF8String);
				} else {
					ok = YES;
				}
				request_progress = nil;
				if (![action isEqualToString:@"inspect"]) {
					write_plist(installed(), list);
				}
				NSMutableDictionary *answer = [@{ @"Done": @YES, @"OK": @(ok), @"Log": request_log } mutableCopy];

				if (report != nil) {
					answer[@"Report"] = report;
				}
				write_plist(answer, result);
				request_log = nil;
				pthread_mutex_unlock(&work_lock);
			}
		}
		struct kevent event;

		struct timespec timeout = { .tv_sec = 60 };

		kevent(kq, NULL, 0, &event, 1, previews.count != 0 ? &timeout : NULL);
	}
}

int
main(int argc, char *argv[])
{
	@autoreleasepool {
		if ([NSClassFromString(@"LSApplicationWorkspace") defaultWorkspace] == nil) {
			say("ipainstall: no LSApplicationWorkspace\n");
			return 1;
		}
		if (argc >= 2 && strcmp(argv[1], "-l") == 0) {
			for (NSDictionary *app in installed()) {
				say("%s  %s  %s  %s\n", [app[@"BundleID"] UTF8String], [app[@"Version"] UTF8String],
				    [app[@"Name"] UTF8String], [app[@"Path"] UTF8String]);
			}
			return 0;
		}
		if (argc >= 3 && strcmp(argv[1], "-u") == 0) {
			return uninstall(@(argv[2])) ? 0 : 1;
		}
		if (argc >= 3 && strcmp(argv[1], "-r") == 0) {
			return register_app(@(argv[2])) ? 0 : 1;
		}
		if (argc == 4 && strcmp(argv[1], "-s") == 0) {
			return restore_state(@(argv[2]), @(argv[3])) ? 0 : 1;
		}
		if (argc >= 4 && strcmp(argv[1], "-S") == 0) {
			NSMutableArray *skip = [NSMutableArray array];

			for (int i = 4; i < argc; i++) {
				[skip addObject:@(argv[i])];
			}
			return save_state(@(argv[2]), @(argv[3]), skip) ? 0 : 1;
		}
		if (argc >= 3 && strcmp(argv[1], "-a") == 0) {
			wait_for_launchservices();
			return install_dir(@(argv[2])) ? 1 : 0;
		}
		if (argc >= 4 && strcmp(argv[1], "-d") == 0) {
			pthread_t listener;

			signal(SIGPIPE, SIG_IGN);
			wait_for_launchservices();
			install_dir(@(argv[2]));
			apps_token = boot_arg("apps_token");
			if (apps_token.length >= 16) {
				pthread_create(&listener, NULL, listen_for_computer, NULL);
			}
			serve(@(argv[3]));
			return 0;
		}
		if (argc != 2 || argv[1][0] == '-') {
			say("usage: ipainstall PATH.ipa | URL | -r PATH.app | -a DIR | -u BUNDLE-ID | -l | -d APPS SPOOL |\n"
			    "       -s BUNDLE-ID STATE.zip | -S BUNDLE-ID OUT.zip [SKIP ...]\n");
			return 2;
		}
		return install_ipa(@(argv[1])) ? 0 : 1;
	}
}
