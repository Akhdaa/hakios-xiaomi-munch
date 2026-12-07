/*
 * Ported from xiongnemo/hakios-alioth 62a484f, MIT.
 * libhakios.np.dylib: inside SpringBoard (etc/inject.conf); boot-arg np_probe=1, off by default: nothing happens without it.
 *
 * (2026-12-01) The lock screen's Now Playing platter is drawn as an empty blurred panel on this port -- no title, no
 * artwork, no buttons -- for Safari's and Amperfy's playback alike (run 114714), while Control Center's media module draws
 * them. The platter is CoverSheet's CSAdjunctItemView (its PLPlatterView is the panel that is drawn); its content is
 * CSMediaControlsViewController -> MediaControls' MRUCoverSheetViewController -> MRUNowPlayingViewController, styled by
 * the cover sheet's visual styling providers (vibrancy). This says what that content is when it should be on screen:
 * the view controllers seen laying out, then the layer tree under each one's view -- each layer's view class, frame,
 * opacity, hidden, compositing filter, filters, mask and contents (a label's text only by its length) -- 15 s after the
 * first one is seen, then every 30 s, 4 times. Lines go to the console and to /var/tmp/libhakios.np.txt on volatile boots.
 */
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <mach-o/dyld.h>

#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "ram_log.h"

#define NP_FIRST_S      15
#define NP_EVERY_S      30
#define NP_DUMPS        4
#define NP_LINES        320             /* per view controller and dump */
#define NP_DEPTH        24

static NSHashTable *np_seen;            /* the view controllers seen laying out (weak) */
static unsigned np_dumps;
static bool np_timer_started, save_enabled;

static void
say(const char *format, ...)
{
	static int console = -1;
	char line[600];
	int k = snprintf(line, sizeof(line), "hakios: %s[%d]: ", getprogname(), getpid());
	va_list arguments;

	va_start(arguments, format);
	int size = vsnprintf(line + k, sizeof(line) - (size_t)k, format, arguments);

	va_end(arguments);
	if (size < 0) {
		return;
	}
	k += size;
	if (k > (int)sizeof(line) - 2) {
		k = (int)sizeof(line) - 2;
		line[k++] = '\n';
	}
	if (console < 0) {
		console = open("/dev/console", O_WRONLY);
	}
	(void)write(console >= 0 ? console : 2, line, (size_t)k);
	ram_log("libhakios.np.txt", line, (size_t)k, save_enabled);
}

static const char *
boot_arg(const char *name)
{
	static char args[4096];
	const char *value = NULL;
	size_t n = sizeof(args) - 1, length = strlen(name);

	if (sysctlbyname("kern.bootargs", args, &n, NULL, 0) != 0) {
		return NULL;
	}
	for (const char *p = args; *(p += strspn(p, " \t")) != '\0';) {
		size_t word = strcspn(p, " \t");

		if (word > length && p[length] == '=' && strncmp(p, name, length) == 0) {
			value = p + length + 1;
		}
		p += word;
	}
	return value;
}

/* Filter class for diagnostics. */
static const char *
filter_name(id filter)
{
	if (filter == nil) {
		return "-";
	}
	return object_getClassName(filter);
}

static NSString *
filters_of(NSArray *filters)
{
	if (filters.count == 0) {
		return @"-";
	}
	NSMutableArray *names = [NSMutableArray array];

	for (id f in filters) {
		[names addObject:[NSString stringWithUTF8String:filter_name(f)]];
	}
	return [names componentsJoinedByString:@","];
}

static NSString *
contents_of(CALayer *layer)
{
	id contents = layer.contents;

	if (contents == nil) {
		return @"nil";
	}
	CFTypeID type = CFGetTypeID((__bridge CFTypeRef)contents);

	if (type == CGImageGetTypeID()) {
		CGImageRef image = (__bridge CGImageRef)contents;

		return [NSString stringWithFormat:@"CGImage %zux%zu", CGImageGetWidth(image), CGImageGetHeight(image)];
	}
	return [NSString stringWithUTF8String:object_getClassName(contents)];
}

/* what a view adds: a label's text by its length and its colour's alpha, an image view's image size */
static NSString *
view_extra(UIView *view)
{
	if ([view isKindOfClass:[UILabel class]]) {
		UILabel *label = (UILabel *)view;
		CGFloat alpha = label.textColor != nil ? CGColorGetAlpha(label.textColor.CGColor) : -1;

		return [NSString stringWithFormat:@" text=%lu chars, colour alpha %.2f", (unsigned long)label.text.length, alpha];
	}
	if ([view isKindOfClass:[UIImageView class]]) {
		UIImage *image = ((UIImageView *)view).image;

		return image == nil ? @" image=nil" : [NSString stringWithFormat:@" image=%.0fx%.0f", image.size.width,
		    image.size.height];
	}
	return @"";
}

static void
dump_layer(CALayer *layer, unsigned depth, unsigned *lines)
{
	if (layer == nil || *lines >= NP_LINES) {
		return;
	}
	(*lines)++;
	id delegate = layer.delegate;
	UIView *view = [delegate isKindOfClass:[UIView class]] ? (UIView *)delegate : nil;
	CGRect frame = layer.frame;
	NSString *what = view != nil ? [NSString stringWithFormat:@"%s%s%@", object_getClassName(view),
	    view.hidden ? " HIDDEN" : "", view_extra(view)] : [NSString stringWithFormat:@"(%s)", object_getClassName(layer)];

	say("np: %*s%s frame %.1f,%.1f %.1fx%.1f opacity %.2f%s cf %s filters %s%s contents %s sub %lu\n",
	    (int)(depth * 2), "", what.UTF8String, frame.origin.x, frame.origin.y, frame.size.width, frame.size.height,
	    layer.opacity, layer.hidden ? " LAYER-HIDDEN" : "", filter_name(layer.compositingFilter),
	    filters_of(layer.filters).UTF8String, layer.mask != nil ? " MASK" : "", contents_of(layer).UTF8String,
	    (unsigned long)layer.sublayers.count);
	if (depth >= NP_DEPTH) {
		return;
	}
	for (CALayer *sub in layer.sublayers) {
		dump_layer(sub, depth + 1, lines);
	}
}

static void
dump_controller(UIViewController *vc)
{
	NSMutableArray *parents = [NSMutableArray array], *supers = [NSMutableArray array];

	for (UIViewController *p = vc.parentViewController; p != nil && parents.count < 8; p = p.parentViewController) {
		[parents addObject:[NSString stringWithUTF8String:object_getClassName(p)]];
	}
	if (!vc.isViewLoaded) {
		say("np: %s %p: view not loaded; parents %s\n", object_getClassName(vc), (__bridge void *)vc,
		    [parents componentsJoinedByString:@" < "].UTF8String);
		return;
	}
	UIView *view = vc.view;

	for (UIView *s = view.superview; s != nil && supers.count < 10; s = s.superview) {
		[supers addObject:[NSString stringWithUTF8String:object_getClassName(s)]];
	}
	UIWindow *window = view.window;

	say("np: %s %p: parents %s; superviews %s; window %s%s level %.0f alpha %.2f\n", object_getClassName(vc),
	    (__bridge void *)vc, [parents componentsJoinedByString:@" < "].UTF8String,
	    [supers componentsJoinedByString:@" < "].UTF8String, window != nil ? object_getClassName(window) : "NONE",
	    window.hidden ? " HIDDEN" : "", (double)window.windowLevel, window.alpha);
	unsigned lines = 0;

	dump_layer(view.layer, 0, &lines);
	if (lines >= NP_LINES) {
		say("np: (%u lines: the rest left out)\n", NP_LINES);
	}
}

static void
dump_all(void)
{
	np_dumps++;
	say("np: dump %u of %u: %lu view controllers seen\n", np_dumps, NP_DUMPS, (unsigned long)np_seen.count);
	for (UIViewController *vc in np_seen.allObjects) {
		/* the cover sheet's own content is in CSMediaControlsViewController's tree: said once, there; a Now Playing
		 * controller elsewhere (Control Center's) on its own */
		bool inside = [vc isKindOfClass:objc_getClass("MRUCoverSheetViewController")];

		for (UIViewController *p = vc.parentViewController; p != nil && !inside; p = p.parentViewController) {
			inside = [p isKindOfClass:objc_getClass("MRUCoverSheetViewController")] ||
			    [p isKindOfClass:objc_getClass("CSMediaControlsViewController")];
		}
		if (inside) {
			say("np: %s %p: inside the cover sheet's tree (said there)\n", object_getClassName(vc), (__bridge void *)vc);
			continue;
		}
		dump_controller(vc);
	}
	if (np_dumps < NP_DUMPS) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)NP_EVERY_S * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			dump_all();
		});
	}
}

static void
seen(UIViewController *vc)
{
	if ([np_seen containsObject:vc]) {
		return;
	}
	[np_seen addObject:vc];
	say("np: %s %p lays out (%lu seen)\n", object_getClassName(vc), (__bridge void *)vc, (unsigned long)np_seen.count);
	if (!np_timer_started) {
		np_timer_started = true;
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)NP_FIRST_S * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			dump_all();
		});
	}
}

/* one replacement per class: each calls its own original (the inherited one when the class had none of its own) */
static void (*orig_cs_will_layout)(id, SEL);
static void (*orig_cover_did_layout)(id, SEL);
static void (*orig_np_did_layout)(id, SEL);

static void
cs_will_layout(id self, SEL _cmd)
{
	orig_cs_will_layout(self, _cmd);
	seen(self);
}

static void
cover_did_layout(id self, SEL _cmd)
{
	orig_cover_did_layout(self, _cmd);
	seen(self);
}

static void
np_did_layout(id self, SEL _cmd)
{
	orig_np_did_layout(self, _cmd);
	seen(self);
}

/* the class's own method replaced, or one added to the class (never its superclass's: that is every view controller's) */
static bool
hook(const char *class_name, SEL selector, IMP mine, void (**original)(id, SEL))
{
	Class cls = objc_getClass(class_name);
	Method m = cls != Nil ? class_getInstanceMethod(cls, selector) : NULL;

	if (m == NULL) {
		return false;
	}
	IMP inherited = method_getImplementation(m);

	if (class_addMethod(cls, selector, mine, method_getTypeEncoding(m))) {
		*original = (void (*)(id, SEL))inherited;
	} else {
		*original = (void (*)(id, SEL))method_setImplementation(m, mine);
	}
	return true;
}

static bool
install(void)
{
	static bool cs, cover, np;

	if (!cs) {
		cs = hook("CSMediaControlsViewController", @selector(viewWillLayoutSubviews), (IMP)cs_will_layout,
		    &orig_cs_will_layout);
	}
	if (!cover) {
		cover = hook("MRUCoverSheetViewController", @selector(viewDidLayoutSubviews), (IMP)cover_did_layout,
		    &orig_cover_did_layout);
	}
	if (!np) {
		np = hook("MRUNowPlayingViewController", @selector(viewDidLayoutSubviews), (IMP)np_did_layout,
		    &orig_np_did_layout);
	}
	return cs && cover && np;
}

static void
image_added(const struct mach_header *mh, intptr_t slide)
{
	static bool said;

	(void)mh;
	(void)slide;
	if (install() && !said) {
		said = true;
		say("np_probe=1: CSMediaControlsViewController, MRUCoverSheetViewController and MRUNowPlayingViewController "
		    "watched\n");
	}
}

__attribute__((constructor))
static void
np_init(void)
{
	const char *probe = boot_arg("np_probe");

	if (getprogname() == NULL || strcmp(getprogname(), "SpringBoard") != 0 ||
	    probe == NULL || probe[0] != '1' || strcspn(probe, " \t") != 1) {
		return;
	}
	const char *save = boot_arg("var_store");

	save_enabled = save != NULL && (save[0] != '0' || strcspn(save, " \t") != 1);
	np_seen = [NSHashTable weakObjectsHashTable];
	say("np_probe=1: loaded; the Now Playing platter's view controllers are dumped once seen\n");
	/* (called at once for every image already there, then for each one loaded later) */
	_dyld_register_func_for_add_image(image_added);
}
