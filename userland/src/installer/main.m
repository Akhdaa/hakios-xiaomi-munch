// Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/userland/src/installer/main.m), MIT.
// Read-only archive inspection from xiongnemo/hakios-alioth 86bbc2b, MIT.
// IPA Installer: the phone's own way to put applications on it -- from a URL, from Files, or an IPA
// "opened in" it from Safari or Files. It runs as mobile and cannot write the bundle directories, so what it is
// asked it leaves as a request in the spool of the service com.hakios.apps (src/ipainstall.m -d, root), and shows
// that service's answer as it comes: SPOOL/queue/ID.plist in, SPOOL/results/ID.plist out, SPOOL/installed.plist
// the list. Built by build.sh into /Applications/IPAInstaller.app, which LaunchServices scans at boot.
// Its words are English here and in en.lproj, Chinese in zh-Hans.lproj (Localizable.strings, InfoPlist.strings).
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <limits.h>
#include <sys/stat.h>
#include "../ipa_inspect_boot.h"

#define SPOOL @"/private/var/mobile/Library/HakiosInstall"
#define L(text) NSLocalizedString(text, nil)

@interface InstallerController : UITableViewController <UIDocumentPickerDelegate>
@property (copy) NSArray<NSDictionary *> *apps;
@property (copy) NSString *status;
@property (copy) NSString *pending;            // the request being served
@property (copy) NSString *pending_file;       // a copy of ours to remove when it is done
@property (copy) NSString *pending_what;
@property (copy) NSString *pending_action;
@property (copy) NSString *spool;
@property (nonatomic) BOOL reviewing, inspect;
@property (strong) NSDate *pending_since;
@property (strong) NSTimer *timer;
- (void)installFile:(NSURL *)url;
@end

@implementation InstallerController

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = L(@"IPA Installer");
	self.inspect = ipa_inspect_enabled();
	self.spool = self.inspect ? @IPA_INSPECTION_SPOOL : SPOOL;
	self.status = L(@"Apps installed here disappear when the phone restarts if its data volume is in memory.");
	[self reloadApps];
	self.timer = [NSTimer scheduledTimerWithTimeInterval:0.5 target:self selector:@selector(poll) userInfo:nil
	    repeats:YES];
}

- (void)reloadApps
{
	NSArray *list = [NSArray arrayWithContentsOfFile:[self.spool stringByAppendingPathComponent:@"installed.plist"]];
	NSMutableArray *apps = [NSMutableArray array];

	for (NSDictionary *app in list) {
		if (![app[@"BundleID"] isEqualToString:NSBundle.mainBundle.bundleIdentifier]) {
			[apps addObject:app];
		}
	}
	self.apps = apps;
}

// ---------------------------------------------------------------- requests to the service

- (NSString *)post:(NSDictionary *)request
{
	NSString *rid = NSUUID.UUID.UUIDString;
	NSString *queue = [self.spool stringByAppendingPathComponent:@"queue"];
	NSString *tmp = [queue stringByAppendingPathComponent:[@"." stringByAppendingString:rid]];
	NSString *path = [queue stringByAppendingPathComponent:[rid stringByAppendingPathExtension:@"plist"]];

	// (written aside and renamed in, so the service never reads half of it)
	if (![request writeToFile:tmp atomically:NO] || rename(tmp.fileSystemRepresentation, path.fileSystemRepresentation) != 0) {
		int saved = errno;

		unlink(tmp.fileSystemRepresentation);
		errno = saved;
		return nil;
	}
	return rid;
}

- (BOOL)submit:(NSDictionary *)request what:(NSString *)what file:(NSString *)file
{
	if (self.pending != nil || self.reviewing) {
		[self tell:L(@"Please wait") message:@"A previous request is still open."];
		return NO;
	}
	NSString *rid = [self post:request];

	if (rid == nil) {
		[self tell:L(@"Installer service unavailable")
		    message:[NSString stringWithFormat:L(@"Cannot write %@ (%@)"), [self.spool stringByAppendingPathComponent:@"queue"],
		    @(strerror(errno))]];
		return NO;
	}
	self.pending = rid;
	self.pending_file = file;
	self.pending_what = what;
	self.pending_action = request[@"Action"];
	self.pending_since = NSDate.date;
	self.status = [NSString stringWithFormat:L(@"%@: waiting for the installer service…"), what];
	[self.tableView reloadData];
	return YES;
}

- (void)poll
{
	if (self.pending == nil) {
		return;
	}
	NSString *path = [[self.spool stringByAppendingPathComponent:@"results"]
	    stringByAppendingPathComponent:[self.pending stringByAppendingPathExtension:@"plist"]];
	NSDictionary *result = [NSDictionary dictionaryWithContentsOfFile:path];

	if (result == nil) {
		if (-self.pending_since.timeIntervalSinceNow > 15) {
			self.status = [NSString stringWithFormat:
			    L(@"%@: the installer service does not answer (it starts after boot; look again in a moment)"),
			    self.pending_what];
			[self.tableView reloadData];
		}
		return;
	}
	NSString *log = [result[@"Log"] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];

	self.status = [NSString stringWithFormat:L(@"%@:\n%@"), self.pending_what, log.length ? log : @"…"];
	if ([result[@"Done"] boolValue]) {
		if (self.presentedViewController != nil || self.view.window == nil) {
			return;
		}
		BOOL ok = [result[@"OK"] boolValue];
		NSString *file = self.pending_file, *what = self.pending_what;
		BOOL inspected = [self.pending_action isEqualToString:@"inspect"] && ok && result[@"Report"] != nil;

		if (self.inspect) {
			[self post:@{ @"Action": @"ack", @"Result": self.pending }];
		}
		self.pending = nil;
		self.pending_file = nil;
		self.pending_action = nil;
		if (file != nil) {
			[NSFileManager.defaultManager removeItemAtPath:file error:NULL];
		}
		if (inspected) {
			[self showReport:result[@"Report"] what:what];
		} else {
			[self reloadApps];
			[self tell:ok ? L(@"Done") : L(@"Failed") message:ok ? what : log];
		}
	}
	[self.tableView reloadData];
}

- (void)showReport:(NSDictionary *)report what:(NSString *)what
{
	NSArray *blockers = report[@"Refuse"], *warnings = report[@"Warnings"];
	NSMutableString *details = [NSMutableString stringWithFormat:
	    @"Version %@\n%@\nArchitecture: %@\nMinimum iOS: %@\n%@ binaries\nSignature page hashes: %@\n%@\n",
	    report[@"Version"], report[@"BundleID"], report[@"Archs"], report[@"MinimumOS"],
	    report[@"Binaries"], report[@"Signing"], report[@"SigningAction"]];
	NSString *installed = report[@"Installed"];
	NSString *token = report[@"Preview"];

	if (installed.length != 0) {
		[details appendFormat:@"\nInstalled version: %@\n", installed];
	}
	if (blockers.count != 0) {
		[details appendFormat:@"\nIncompatible\n%@\n", [blockers componentsJoinedByString:@"\n"]];
	}
	if (warnings.count != 0) {
		[details appendFormat:@"\nWarnings\n%@\n", [warnings componentsJoinedByString:@"\n"]];
	}
	[details appendString:@"\nDeclared permissions\n"];
	NSArray *entitlements = report[@"Entitlements"];

	if (entitlements.count == 0) {
		[details appendString:@"No XML entitlements found.\n"];
	}
	for (NSString *key in entitlements) {
		BOOL private = [key hasPrefix:@"com.apple.private."] || [key isEqualToString:@"platform-application"] ||
		    [key isEqualToString:@"task_for_pid-allow"] || [key isEqualToString:@"get-task-allow"];

		[details appendFormat:@"%@%@\n", private ? @"⚠︎ " : @"", key];
	}
	NSArray *libraries = report[@"Libraries"];

	if (libraries.count != 0) {
		[details appendFormat:@"\nLibraries (declared versions)\n%@\n", [libraries componentsJoinedByString:@"\n"]];
	}
	UIAlertController *alert = [UIAlertController alertControllerWithTitle:
	    [NSString stringWithFormat:@"Install “%@”?", report[@"Name"]] message:details preferredStyle:UIAlertControllerStyleAlert];

	self.reviewing = YES;
	self.status = [NSString stringWithFormat:@"%@: inspection complete", what];
	[alert addAction:[UIAlertAction actionWithTitle:L(@"Cancel") style:UIAlertActionStyleCancel
	    handler:^(UIAlertAction *action) {
		self.reviewing = NO;
		[self post:@{ @"Action": @"discard", @"Preview": token }];
		self.status = [NSString stringWithFormat:@"%@: cancelled", what];
		[self.tableView reloadData];
	}]];
	[alert addAction:[UIAlertAction actionWithTitle:blockers.count != 0 ? @"Install anyway" : L(@"Install")
	    style:blockers.count != 0 ? UIAlertActionStyleDestructive : UIAlertActionStyleDefault
	    handler:^(UIAlertAction *action) {
		self.reviewing = NO;
		if (![self submit:@{ @"Action": @"install", @"Preview": token, @"Force": @(blockers.count != 0) }
		    what:what file:nil]) {
			[self post:@{ @"Action": @"discard", @"Preview": token }];
		}
	}]];
	[self presentViewController:alert animated:YES completion:nil];
}

- (void)tell:(NSString *)title message:(NSString *)message
{
	UIAlertController *alert = [UIAlertController alertControllerWithTitle:title message:message
	    preferredStyle:UIAlertControllerStyleAlert];

	[alert addAction:[UIAlertAction actionWithTitle:L(@"OK") style:UIAlertActionStyleDefault handler:nil]];
	[self presentViewController:alert animated:YES completion:nil];
}

// ---------------------------------------------------------------- the three ways in

- (void)askForURL
{
	UIAlertController *alert = [UIAlertController alertControllerWithTitle:L(@"Install from URL")
	    message:L(@"Where to download the IPA from (https://…, or http://… on your computer)")
	    preferredStyle:UIAlertControllerStyleAlert];

	[alert addTextFieldWithConfigurationHandler:^(UITextField *field) {
		field.placeholder = @"https://example.com/app.ipa";
		field.keyboardType = UIKeyboardTypeURL;
		field.autocapitalizationType = UITextAutocapitalizationTypeNone;
		field.autocorrectionType = UITextAutocorrectionTypeNo;
		field.clearButtonMode = UITextFieldViewModeWhileEditing;
	}];
	[alert addAction:[UIAlertAction actionWithTitle:L(@"Cancel") style:UIAlertActionStyleCancel handler:nil]];
	[alert addAction:[UIAlertAction actionWithTitle:self.inspect ? @"Continue" : L(@"Install") style:UIAlertActionStyleDefault
	    handler:^(UIAlertAction *action) {
		NSString *url = [alert.textFields.firstObject.text
		    stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];

		if (![url hasPrefix:@"https://"] && ![url hasPrefix:@"http://"]) {
			[self tell:L(@"Not a URL") message:L(@"It has to start with https:// or http://.")];
			return;
		}
		[self submit:@{ @"Action": self.inspect ? @"inspect" : @"install", @"Source": url }
		    what:self.inspect ? @"IPA from URL" : url.lastPathComponent.stringByRemovingPercentEncoding file:nil];
	}]];
	[self presentViewController:alert animated:YES completion:nil];
}

- (void)pickFile
{
	UTType *ipa = [UTType typeWithIdentifier:@"com.apple.itunes.ipa"] ?: [UTType typeWithFilenameExtension:@"ipa"];
	NSMutableArray<UTType *> *types = [NSMutableArray arrayWithObject:ipa ?: UTTypeData];

	if (self.inspect) {
		UTType *tipa = [UTType typeWithIdentifier:@"com.opa334.trollstore.tipa"] ?:
		    [UTType typeWithFilenameExtension:@"tipa"];

		if (tipa != nil) {
			[types addObject:tipa];
		}
	}
	UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:types asCopy:YES];

	picker.delegate = self;
	[self presentViewController:picker animated:YES completion:nil];
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls
{
	if (urls.firstObject != nil) {
		[self installFile:urls.firstObject];
	}
}

// Only dispose of copies inside this application's Inbox or temporary directory.
static NSString *
owned_copy(NSString *path)
{
	char file[PATH_MAX], parent[PATH_MAX];
	struct stat meta;

	if (realpath(path.fileSystemRepresentation, file) == NULL || !ipa_ram_path(file) ||
	    lstat(file, &meta) != 0 || !S_ISREG(meta.st_mode) || meta.st_uid != geteuid()) {
		return nil;
	}
	for (NSString *directory in @[ [NSHomeDirectory() stringByAppendingPathComponent:@"Documents/Inbox"],
	    NSTemporaryDirectory() ]) {
		if (realpath(directory.fileSystemRepresentation, parent) != NULL) {
			size_t length = strlen(parent);

			if (strncmp(file, parent, length) == 0 && file[length] == '/') {
				return @(file);
			}
		}
	}
	return nil;
}

// A Files copy or a document opened in IPA Installer.
- (void)installFile:(NSURL *)url
{
	NSString *path = url.path;

	// (the service runs as root and reads it where it is; it must be a plain file that stays until it is done)
	if (url.isFileURL && path != nil) {
		if (self.inspect) {
			NSString *copy = owned_copy(path);

			if (![self submit:@{ @"Action": @"inspect", @"Source": path } what:@"IPA from Files" file:copy] &&
			    copy != nil) {
				[NSFileManager.defaultManager removeItemAtPath:copy error:NULL];
			}
		} else if ([path.pathExtension caseInsensitiveCompare:@"tipa"] != NSOrderedSame) {
			chmod(path.fileSystemRepresentation, 0644);
			[self submit:@{ @"Action": @"install", @"Source": path } what:path.lastPathComponent file:path];
		} else {
			[self tell:@"TIPA inspection is off" message:@"Open a .tipa after booting with ipa_inspect=1 on a RAM-only boot."];
		}
	}
}

- (void)uninstall:(NSDictionary *)app
{
	UIAlertController *alert = [UIAlertController
	    alertControllerWithTitle:[NSString stringWithFormat:L(@"Uninstall “%@”?"), app[@"Name"]]
	    message:L(@"Its data is deleted with it.") preferredStyle:UIAlertControllerStyleAlert];

	[alert addAction:[UIAlertAction actionWithTitle:L(@"Cancel") style:UIAlertActionStyleCancel handler:nil]];
	[alert addAction:[UIAlertAction actionWithTitle:L(@"Uninstall") style:UIAlertActionStyleDestructive
	    handler:^(UIAlertAction *action) {
		[self submit:@{ @"Action": @"uninstall", @"BundleID": app[@"BundleID"] }
		    what:[NSString stringWithFormat:L(@"Uninstall %@"), app[@"Name"]] file:nil];
	}]];
	[self presentViewController:alert animated:YES completion:nil];
}

// ---------------------------------------------------------------- the table: what to do, what is there, how it went

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView
{
	return 3;
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section
{
	return section == 0 ? 2 : section == 1 ? MAX(1, (NSInteger)self.apps.count) : 1;
}

- (NSString *)tableView:(UITableView *)tableView titleForHeaderInSection:(NSInteger)section
{
	if (section == 0) {
		return L(@"Install");
	}
	return section == 1 ? [NSString stringWithFormat:L(@"Installed (%lu)"), (unsigned long)self.apps.count] : L(@"Status");
}

- (NSString *)tableView:(UITableView *)tableView titleForFooterInSection:(NSInteger)section
{
	if (section == 0) {
		if (self.inspect) {
			return @"Open an .ipa or .tipa in Safari or Files and share it with IPA Installer to see its compatibility report.";
		}
		return L(@"You can also open an .ipa in Safari or Files, tap Share and choose IPA Installer. "
		    "No signature is needed; the IPA must not be encrypted.");
	}
	return section == 1 && self.apps.count ? L(@"Swipe left to uninstall.") : nil;
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath
{
	UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
	UIListContentConfiguration *content = cell.defaultContentConfiguration;

	if (indexPath.section == 0) {
		content.text = indexPath.row == 0 ? L(@"Install from URL…") : L(@"Choose an IPA in Files…");
		content.image = [UIImage systemImageNamed:indexPath.row == 0 ? @"link" : @"folder"];
		content.textProperties.color = self.view.tintColor;
	} else if (indexPath.section == 1) {
		if (self.apps.count == 0) {
			content.text = L(@"None yet");
			content.textProperties.color = UIColor.secondaryLabelColor;
		} else {
			NSDictionary *app = self.apps[indexPath.row];

			content.text = app[@"Name"];
			content.secondaryText = [NSString stringWithFormat:@"%@  %@", app[@"BundleID"], app[@"Version"]];
			content.image = [UIImage systemImageNamed:@"app"];
		}
		cell.selectionStyle = UITableViewCellSelectionStyleNone;
	} else {
		content.text = self.status;
		content.textProperties.numberOfLines = 0;
		content.textProperties.font = [UIFont monospacedSystemFontOfSize:12 weight:UIFontWeightRegular];
		cell.selectionStyle = UITableViewCellSelectionStyleNone;
	}
	cell.contentConfiguration = content;
	return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath
{
	[tableView deselectRowAtIndexPath:indexPath animated:YES];
	if (indexPath.section == 0) {
		indexPath.row == 0 ? [self askForURL] : [self pickFile];
	}
}

- (UISwipeActionsConfiguration *)tableView:(UITableView *)tableView
    trailingSwipeActionsConfigurationForRowAtIndexPath:(NSIndexPath *)indexPath
{
	if (indexPath.section != 1 || self.apps.count == 0) {
		return nil;
	}
	NSDictionary *app = self.apps[indexPath.row];
	UIContextualAction *remove = [UIContextualAction contextualActionWithStyle:UIContextualActionStyleDestructive
	    title:L(@"Uninstall") handler:^(UIContextualAction *action, UIView *view, void (^done)(BOOL)) {
		[self uninstall:app];
		done(YES);
	}];

	return [UISwipeActionsConfiguration configurationWithActions:@[ remove ]];
}

@end

@interface InstallerDelegate : UIResponder <UIApplicationDelegate>
@property (strong, nonatomic) UIWindow *window;
@property (strong) InstallerController *controller;
@end

@implementation InstallerDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options
{
	UINavigationController *navigation;

	self.controller = [[InstallerController alloc] initWithStyle:UITableViewStyleInsetGrouped];
	navigation = [[UINavigationController alloc] initWithRootViewController:self.controller];
	navigation.navigationBar.prefersLargeTitles = YES;
	self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
	self.window.rootViewController = navigation;
	[self.window makeKeyAndVisible];
	return YES;
}

// an IPA "opened in" this application from Safari or Files: a copy in Documents/Inbox
- (BOOL)application:(UIApplication *)application openURL:(NSURL *)url options:(NSDictionary *)options
{
	[self.controller installFile:url];
	return YES;
}

@end

int
main(int argc, char *argv[])
{
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass(InstallerDelegate.class));
	}
}
