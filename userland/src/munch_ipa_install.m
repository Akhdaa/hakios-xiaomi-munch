#import <Foundation/Foundation.h>
#import <dlfcn.h>
#import <errno.h>
#import <stdlib.h>
#import <string.h>
#import <unistd.h>

@interface LSApplicationWorkspace : NSObject
+ (instancetype)defaultWorkspace;
- (BOOL)installApplication:(NSURL *)url withOptions:(NSDictionary *)options error:(NSError **)error;
@end

static NSError *InstallError(NSString *message)
{
    return [NSError errorWithDomain:@"com.hakios.ipa-installer" code:1
                           userInfo:@{NSLocalizedDescriptionKey: message}];
}

static BOOL MunchInstallIPA(NSURL *source, NSString *bundleID, NSString *stagingRoot, NSError **error)
{
    dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
    Class workspaceClass = NSClassFromString(@"LSApplicationWorkspace");
    LSApplicationWorkspace *workspace = [workspaceClass defaultWorkspace];
    if (![workspace respondsToSelector:@selector(installApplication:withOptions:error:)]) {
        if (error) *error = InstallError(@"LaunchServices installer unavailable.");
        return NO;
    }

    NSString *pattern = [stagingRoot stringByAppendingPathComponent:@"hakios-ipa.XXXXXX"];
    char *staging = strdup(pattern.fileSystemRepresentation);
    if (staging == NULL || mkdtemp(staging) == NULL) {
        int savedError = errno;
        free(staging);
        if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:savedError userInfo:nil];
        return NO;
    }
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *path = [files stringWithFileSystemRepresentation:staging length:strlen(staging)];
    free(staging);
    NSURL *directory = [NSURL fileURLWithPath:path isDirectory:YES];
    NSURL *copy = [directory URLByAppendingPathComponent:@"Install.ipa" isDirectory:NO];
    BOOL ok = NO;
    @try {
        if ([files copyItemAtURL:source toURL:copy error:error]) {
            NSDictionary *options = bundleID ? @{@"CFBundleIdentifier": bundleID} : @{};
            ok = [workspace installApplication:copy withOptions:options error:error];
            if (!ok && error && !*error) *error = InstallError(@"LaunchServices declined the installation.");
        }
    } @catch (NSException *exception) {
        if (error) *error = InstallError(exception.reason ?: @"Installation failed.");
    } @finally {
        [files removeItemAtURL:directory error:NULL];
    }
    return ok;
}

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        if (argc != 3) {
            fputs("Usage: munch_ipa_install FILE.ipa BUNDLE_ID\n", stderr);
            return 2;
        }
        NSString *path = [NSString stringWithUTF8String:argv[1]];
        NSString *identifier = [NSString stringWithUTF8String:argv[2]];
        if (path.length == 0 || identifier.length == 0) {
            fputs("IPA: invalid file path or bundle identifier\n", stderr);
            return 2;
        }
        NSError *error = nil;
        BOOL ok = MunchInstallIPA([NSURL fileURLWithPath:path], identifier, @"/private/var/tmp", &error);
        if (ok) {
            printf("IPA: installed %s\n", argv[2]);
        } else {
            NSLog(@"IPA: installation failed: %@", error);
        }
        return ok ? 0 : 1;
    }
}
