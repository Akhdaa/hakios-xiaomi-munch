/*
 * Ported from xiongnemo/hakios-alioth 89ed784 (devices/redmi-k40/overlays/userland/src/inject_ui.c), MIT.
 * Copyright (c) 2025-2026 the HakiOS authors
 *
 * appgl=0        Disable the app OpenGL ES backend.
 * appgl_lazy=1   Load on the first EAGLContext in apps without a direct OpenGLES dependency.
 * appgl_media=1  Check Core Image's EAGL dispatch and supply missing Core Video EAGL contexts.
 * appci=0        Keep the app backend out of Core Image.
 *
 * Installed apps only, plus System Check (see eligible_path()).
 */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#ifdef APPGL_CORE_VIDEO
#include <CoreVideo/CVReturn.h>
#endif

#define APP_GL "/redwood/lib/libhakios.appgl.dylib"
#define CACHE_BASE 0x180000000UL
#define CI_CONTEXT_WITH_EAGL 0x1949bd640UL /* iOS 16.5 (20F66) */
#define EAGL_API_GLES2 2

extern const void *_dyld_get_shared_cache_range(size_t *length);

static os_unfair_lock load_lock = OS_UNFAIR_LOCK_INIT;
static os_unfair_lock hooks_lock = OS_UNFAIR_LOCK_INIT;
static IMP original_api, original_share, original_properties;
static id (*orig_context_with_eagl)(id, SEL, id, id);
static atomic_bool app_gl;
static bool app_ci_off, app_media, gl_lazy_wanted;

static char arguments[1024];

static const char *
boot_arg(const char *name)
{
	const char *value = NULL;
	size_t length = strlen(name);

	for (const char *p = arguments; *(p += strspn(p, " \t")) != '\0';) {
		size_t word = strcspn(p, " \t");

		if (word > length && p[length] == '=' && strncmp(p, name, length) == 0) {
			value = p + length + 1;
		}
		p += word;
	}
	return value;
}

static bool
arg_is(const char *value, char digit)
{
	return value != NULL && value[0] == digit && (value[1] == '\0' || value[1] == ' ' || value[1] == '\t');
}

static void
report(const char *message)
{
	int console = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);

	dprintf(console >= 0 ? console : STDERR_FILENO, "hakios-appgl: %s: %s\n", getprogname(), message);
	if (console >= 0) {
		close(console);
	}
}

/* Core Image calls through this table when it uses EAGL. */
static bool
has_table(id context)
{
	SEL selector = sel_registerName("getMacroContextPrivate");

	return context != nil && class_respondsToSelector(object_getClass(context), selector) &&
	    ((void *(*)(id, SEL))objc_msgSend)(context, selector) != NULL;
}

/* Core Image creates a default GLES2 context when its caller supplies none. */
static bool
gl_works(void)
{
	static dispatch_once_t once;
	static bool works;
	static __thread bool probing;
	Class eagl = objc_getClass("EAGLContext");

	if (eagl == Nil || probing) {
		return false;
	}
	probing = true;
	dispatch_once(&once, ^{
		id context = ((id (*)(Class, SEL))objc_msgSend)(eagl, sel_registerName("alloc"));

		if (context != nil) {
			context = ((id (*)(id, SEL, unsigned long))objc_msgSend)(context, sel_registerName("initWithAPI:"),
			    EAGL_API_GLES2);
		}
		works = has_table(context);
		if (context != nil) {
			((void (*)(id, SEL))objc_msgSend)(context, sel_registerName("release"));
		}
		if (!works) {
			report("Core Image: default EAGL context has no dispatch table");
		}
	});
	probing = false;
	return works;
}

static id
context_with_eagl(id self, SEL selector, id eagl, id options)
{
	if (app_ci_off && atomic_load_explicit(&app_gl, memory_order_acquire)) {
		return nil;
	}
	if (eagl != nil) {
		if (app_media && !has_table(eagl)) {
			return nil;
		}
	} else if (app_media || (app_ci_off && gl_lazy_wanted)) {
		bool works = gl_works();

		/* Probing a default context can install the app backend through the lazy hook. */
		if ((app_media && !works) || (app_ci_off && atomic_load_explicit(&app_gl, memory_order_acquire))) {
			return nil;
		}
	}
	return orig_context_with_eagl(self, selector, eagl, options);
}

static void
ci_hooks(void)
{
	static bool checked;
	Class cls = objc_getClass("CIContext");
	Method method = cls ? class_getClassMethod(cls, sel_registerName("internalContextWithEAGLContext:options:")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;
	size_t length = 0;
	const void *cache;

	if (checked || original == NULL) {
		return;
	}
	checked = true;
	cache = _dyld_get_shared_cache_range(&length);
	if (cache == NULL || (uintptr_t)original != (uintptr_t)cache + (CI_CONTEXT_WITH_EAGL - CACHE_BASE)) {
		report("Core Image: unexpected EAGL initializer for iOS 16.5");
		return;
	}
	orig_context_with_eagl = (id (*)(id, SEL, id, id))original;
	method_setImplementation(method, (IMP)context_with_eagl);
}

#ifdef APPGL_CORE_VIDEO
extern CVReturn CVOpenGLESTextureCacheCreate(const void *allocator, const void *cache_attributes, void *context,
    const void *texture_attributes, void **cache) __attribute__((weak_import));
static id (*last_app_context)(void);

/* Core Video accepts a missing context here only if the app backend can supply one. */
static CVReturn
cv_cache_create(const void *allocator, const void *cache_attributes, void *context, const void *texture_attributes,
    void **cache)
{
	static atomic_uint told;
	bool use_app_gl = app_media && atomic_load_explicit(&app_gl, memory_order_acquire);
	bool supplied = false;
	CVReturn result;

	if (use_app_gl && context == NULL) {
		Class cls = objc_getClass("EAGLContext");

		context = cls ? ((id (*)(Class, SEL))objc_msgSend)(cls, sel_registerName("currentContext")) : nil;
		if (context == NULL && last_app_context != NULL) {
			context = last_app_context();
		}
		supplied = context != NULL;
	}
	if (CVOpenGLESTextureCacheCreate == NULL) {
		return kCVReturnInvalidArgument;
	}
	result = CVOpenGLESTextureCacheCreate(allocator, cache_attributes, context, texture_attributes, cache);
	if (use_app_gl && atomic_fetch_add_explicit(&told, 1, memory_order_relaxed) < 6) {
		char message[112];

		snprintf(message, sizeof(message), "CVOpenGLESTextureCacheCreate%s returned %d",
		    supplied ? " with an app context" : "", result);
		report(message);
	}
	return result;
}

/* This library is inserted through DYLD_INSERT_LIBRARIES. */
__attribute__((used, section("__DATA,__interpose"))) static const struct {
	const void *replacement, *original;
} interposed[] = {
	{ (const void *)cv_cache_create, (const void *)CVOpenGLESTextureCacheCreate },
};
#endif

static void
app_gl_load(const char *reason)
{
	static void *library;

	os_unfair_lock_lock(&load_lock);
	if (library == NULL) {
		library = dlopen(APP_GL, RTLD_NOW | RTLD_LOCAL);
		if (library == NULL) {
			report(dlerror());
		} else {
			bool (*install)(void) = dlsym(library, "hakios_appgl_install");

			if (install != NULL && install()) {
#ifdef APPGL_CORE_VIDEO
				last_app_context = dlsym(library, "hakios_gl_app_context");
#endif
				atomic_store_explicit(&app_gl, true, memory_order_release);
				report(reason);
			} else {
				report("EAGL setup failed");
				dlclose(library);
				library = NULL;
			}
		}
	}
	os_unfair_lock_unlock(&load_lock);
}

static IMP
lazy_target(id self, SEL selector, IMP hook, IMP *original)
{
	app_gl_load("first EAGLContext");
	IMP current = class_getMethodImplementation(object_getClass(self), selector);

	os_unfair_lock_lock(&hooks_lock);
	IMP result = current != NULL && current != hook ? current : *original;
	os_unfair_lock_unlock(&hooks_lock);
	return result;
}

static id
lazy_api(id self, SEL selector, unsigned long api)
{
	IMP target = lazy_target(self, selector, (IMP)lazy_api, &original_api);

	return ((id (*)(id, SEL, unsigned long))target)(self, selector, api);
}

static id
lazy_share(id self, SEL selector, unsigned long api, id group)
{
	IMP target = lazy_target(self, selector, (IMP)lazy_share, &original_share);

	return ((id (*)(id, SEL, unsigned long, id))target)(self, selector, api, group);
}

static id
lazy_properties(id self, SEL selector, unsigned long api, id properties)
{
	IMP target = lazy_target(self, selector, (IMP)lazy_properties, &original_properties);

	return ((id (*)(id, SEL, unsigned long, id))target)(self, selector, api, properties);
}

static void
hook_initializer(Class context, const char *name, IMP hook, IMP *original)
{
	SEL selector = sel_registerName(name);
	Method method = class_getInstanceMethod(context, selector);

	if (method != NULL) {
		*original = method_getImplementation(method);
		class_replaceMethod(context, selector, hook, method_getTypeEncoding(method));
	}
}

static void
gl_lazy_hooks(void)
{
	static bool installed;
	Class context = objc_getClass("EAGLContext");

	if (!gl_lazy_wanted || context == Nil || atomic_load_explicit(&app_gl, memory_order_acquire)) {
		return;
	}
	if (!installed) {
		hook_initializer(context, "initWithAPI:", (IMP)lazy_api, &original_api);
		hook_initializer(context, "initWithAPI:sharegroup:", (IMP)lazy_share, &original_share);
		hook_initializer(context, "initWithAPI:properties:", (IMP)lazy_properties, &original_properties);
		installed = true;
		report(original_api != NULL && original_share != NULL ?
		    "OpenGL ES will load on the first EAGLContext" : "OpenGL ES lazy hook is missing an initializer");
	}
}

static void
image_added(const struct mach_header *header, intptr_t slide)
{
	(void)header;
	(void)slide;
	os_unfair_lock_lock(&hooks_lock);
	gl_lazy_hooks();
	if (app_media || app_ci_off) {
		ci_hooks();
	}
	os_unfair_lock_unlock(&hooks_lock);
}

/*
 * The system's own applications (/Applications, /System) keep Apple's EAGL, as in alioth: CoreImage and the like there
 * would start drawing with ours. System Check is the exception: it is the port's own test application (apps/SystemCheck),
 * installed under /Applications by the image, and its OpenGL ES tab only means something with the backend apps get.
 */
#define SYSTEM_CHECK "/Applications/SystemCheck.app/"

static bool
eligible_path(const char *path)
{
	if (path != NULL && strncmp(path, SYSTEM_CHECK, sizeof(SYSTEM_CHECK) - 1) == 0) {
		return true;
	}
	if (path == NULL || strncmp(path, "/Applications/", sizeof("/Applications/") - 1) == 0 ||
	    strncmp(path, "/System/", sizeof("/System/") - 1) == 0 ||
	    strncmp(path, "/private/var/staged_system_apps/", sizeof("/private/var/staged_system_apps/") - 1) == 0) {
		return false;
	}
	const char *leaf = strrchr(path, '/');

	return leaf != NULL && ((leaf - path >= 4 && memcmp(leaf - 4, ".app", 4) == 0) ||
	    (leaf - path >= 6 && memcmp(leaf - 6, ".appex", 6) == 0));
}

static bool
links_opengles(const struct mach_header_64 *header)
{
	const struct load_command *command = (const struct load_command *)(header + 1);

	for (uint32_t i = 0; i < header->ncmds; i++) {
		if (command->cmd == LC_LOAD_DYLIB || command->cmd == LC_LOAD_WEAK_DYLIB ||
		    command->cmd == LC_REEXPORT_DYLIB || command->cmd == LC_LOAD_UPWARD_DYLIB) {
			const struct dylib_command *dylib = (const struct dylib_command *)command;
			const char *name = (const char *)dylib + dylib->dylib.name.offset;

			if (strstr(name, "/OpenGLES.framework/OpenGLES") != NULL) {
				return true;
			}
		}
		command = (const struct load_command *)((const char *)command + command->cmdsize);
	}
	return false;
}

static void
app_opengl_es(void)
{
	const struct mach_header *main = NULL;
	const char *path = NULL;
	size_t length = sizeof(arguments) - 1;

	for (uint32_t i = 0, count = _dyld_image_count(); i < count; i++) {
		const struct mach_header *header = _dyld_get_image_header(i);

		if (header != NULL && header->filetype == MH_EXECUTE && header->magic == MH_MAGIC_64) {
			main = header;
			path = _dyld_get_image_name(i);
			break;
		}
	}
	if (!eligible_path(path) || sysctlbyname("kern.bootargs", arguments, &length, NULL, 0) != 0) {
		return;
	}
	app_ci_off = arg_is(boot_arg("appci"), '0');
#ifdef APPGL_CORE_VIDEO
	/* Init selects this injector only when appgl_media=1. */
	app_media = true;
#endif
	bool direct = links_opengles((const struct mach_header_64 *)main);

	if (arg_is(boot_arg("appgl"), '0')) {
		if (direct) {
			report("app OpenGL ES disabled by appgl=0");
		}
	} else if (access(APP_GL, R_OK) == 0) {
		if (direct && objc_getClass("EAGLContext") != Nil) {
			app_gl_load("main executable links OpenGLES");
		} else {
			gl_lazy_wanted = arg_is(boot_arg("appgl_lazy"), '1');
		}
	}
	if (gl_lazy_wanted || app_media || app_ci_off) {
		/* dyld calls this for images already loaded and again as frameworks arrive. */
		_dyld_register_func_for_add_image(image_added);
	}
}

__attribute__((constructor))
static void
appgl_init(void)
{
	app_opengl_es();
}
