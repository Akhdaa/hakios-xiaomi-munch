/*
 * SPDX-License-Identifier: MIT
 *
 * munch_cc_trace=1 (off): which CommCenter XPC requests each client sends, and what kind of answer it gets.
 *
 * Settings > Cellular shows its rows from CommCenter's answers. On munch (modem implementation 1) CommCenter has no
 * baseband, so most of those answers come back empty and the rows stay hidden. This trace names the requests and
 * the answer's shape (class or nil, NSError code), never the answer itself: no identities, numbers or names leave
 * CommCenter. Each selector is logged for its first few calls and answers only.
 *
 * Every method of CTXPCClientHandler that takes a block is routed through forwardInvocation: (the method keeps
 * its type encoding; its body moves to an alias selector), so one handler serves every signature.
 */
#import <Foundation/Foundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <string.h>
#include <sys/sysctl.h>

__attribute__((visibility("hidden"))) void munch_commcenter_console(const char *message);
extern int proc_name(int pid, void *buffer, uint32_t size);

#define TRACE_PREFIX "munchtrace_"
#define TRACE_CALLS 3
#define TRACE_ANSWERS 3

#define trace_log(...) do { char trace_line_[220]; snprintf(trace_line_, sizeof(trace_line_), __VA_ARGS__); \
    munch_commcenter_console(trace_line_); } while (0)

static NSMutableDictionary<NSString *, NSNumber *> *trace_calls, *trace_answers;
static NSSet<NSString *> *trace_selectors;
static void (*original_forward)(id, SEL, NSInvocation *);

static int trace_enabled(void)
{
    char args[1024] = "";
    size_t len = sizeof(args) - 1;
    int on = 0;
    if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0) {
        args[len < sizeof(args) ? len : sizeof(args) - 1] = 0;
        for (char *p = strstr(args, "munch_cc_trace="); p; p = strstr(p + 1, "munch_cc_trace="))
            if (p == args || p[-1] == ' ') on = p[15] == '1';
    }
    return on;
}

/* Count one event for a selector; true while it is still within its log budget. */
static BOOL trace_budget(NSMutableDictionary<NSString *, NSNumber *> *table, NSString *name, unsigned limit)
{
    @synchronized (table) {
        unsigned seen = table[name].unsignedIntValue;
        table[name] = @(seen + 1);
        return seen < limit;
    }
}

/* The answer's shape only: a class name, nil, or an error's domain code. Never a value's contents. */
static void trace_shape(id value, char *out, size_t size)
{
    if (!value) {
        strlcpy(out, "nil", size);
    } else if ([value isKindOfClass:NSError.class]) {
        snprintf(out, size, "NSError %ld", (long)[(NSError *)value code]);
    } else if ([value isKindOfClass:NSArray.class]) {
        snprintf(out, size, "%s[%lu]", object_getClassName(value), (unsigned long)[(NSArray *)value count]);
    } else if ([value isKindOfClass:NSDictionary.class]) {
        snprintf(out, size, "%s{%lu}", object_getClassName(value), (unsigned long)[(NSDictionary *)value count]);
    } else if ([value isKindOfClass:NSString.class]) {
        snprintf(out, size, "%s len %lu", object_getClassName(value), (unsigned long)[(NSString *)value length]);
    } else {
        strlcpy(out, object_getClassName(value), size);
    }
}

struct trace_block_descriptor {
    unsigned long reserved, size;
    void *rest[];
};

struct trace_block {
    void *isa;
    int flags, reserved;
    void (*invoke)(void);
    struct trace_block_descriptor *descriptor;
};

/* A block's type encoding, from its descriptor (BLOCK_HAS_SIGNATURE), or NULL. */
static const char *trace_block_signature(id block)
{
    struct trace_block *b = (__bridge struct trace_block *)block;
    if (!b || !(b->flags & (1 << 30))) return NULL;
    void **rest = b->descriptor->rest;
    if (b->flags & (1 << 25)) rest += 2; /* copy and dispose helpers */
    return (const char *)rest[0];
}

static const char *trace_peer(char name[64])
{
    NSXPCConnection *peer = [NSXPCConnection currentConnection];
    int pid = peer ? [peer processIdentifier] : 0;
    name[0] = 0;
    if (pid <= 0 || proc_name(pid, name, 64) <= 0) strlcpy(name, "?", 64);
    return name;
}

/* A completion of a known shape, wrapped to log its answer's shape before passing it on; others unchanged. */
/* "v24@?0@\"NSError\"8" -> "v@?@": offsets and class names dropped. */
static void trace_normalize(const char *in, char *out, size_t size)
{
    size_t n = 0;
    for (; *in && n + 1 < size; in++) {
        if (*in == '"') {
            while (in[1] && in[1] != '"') in++;
            if (in[1]) in++;
            continue;
        }
        if (*in >= '0' && *in <= '9') continue;
        out[n++] = *in;
    }
    out[n] = 0;
}

static id trace_wrap(NSString *name, id block)
{
    const char *full = trace_block_signature(block);
    if (!full) return block;
    char signature[64];
    trace_normalize(full, signature, sizeof(signature));
    if (!strcmp(signature, "v@?@@")) {
        void (^original)(id, id) = block;
        return ^(id value, id error) {
            if (trace_budget(trace_answers, name, TRACE_ANSWERS)) {
                char a[80], b[80];
                trace_shape(value, a, sizeof(a));
                trace_shape(error, b, sizeof(b));
                trace_log("Munch CC trace: %.90s -> %s, %s\n", name.UTF8String, a, b);
            }
            original(value, error);
        };
    }
    if (!strcmp(signature, "v@?@")) {
        void (^original)(id) = block;
        return ^(id value) {
            if (trace_budget(trace_answers, name, TRACE_ANSWERS)) {
                char a[80];
                trace_shape(value, a, sizeof(a));
                trace_log("Munch CC trace: %.90s -> %s\n", name.UTF8String, a);
            }
            original(value);
        };
    }
    if (!strcmp(signature, "v@?B@")) {
        void (^original)(BOOL, id) = block;
        return ^(BOOL flag, id error) {
            if (trace_budget(trace_answers, name, TRACE_ANSWERS)) {
                char b[80];
                trace_shape(error, b, sizeof(b));
                trace_log("Munch CC trace: %.90s -> BOOL %d, %s\n", name.UTF8String, flag, b);
            }
            original(flag, error);
        };
    }
    if (trace_budget(trace_answers, name, 1))
        trace_log("Munch CC trace: %.90s answers through %.60s (not traced)\n", name.UTF8String, full);
    return block;
}

static void trace_forward(id self, SEL selector, NSInvocation *invocation)
{
    NSString *name = NSStringFromSelector(invocation.selector);
    if (![trace_selectors containsObject:name]) {
        if (original_forward) original_forward(self, selector, invocation);
        else [self doesNotRecognizeSelector:invocation.selector];
        return;
    }
    if (trace_budget(trace_calls, name, TRACE_CALLS)) {
        char who[64];
        trace_log("Munch CC trace: %.120s from %s\n", name.UTF8String, trace_peer(who));
    }
    NSMethodSignature *signature = invocation.methodSignature;
    for (NSUInteger i = signature.numberOfArguments; i-- > 2;) {
        if (strcmp([signature getArgumentTypeAtIndex:i], "@?")) continue;
        __unsafe_unretained id block = nil;
        [invocation getArgument:&block atIndex:i];
        if (!block) break;
        id wrapped = trace_wrap(name, block);
        if (wrapped != block) {
            [invocation retainArguments];
            [invocation setArgument:&wrapped atIndex:i];
        }
        break; /* the last block is the completion */
    }
    invocation.selector = NSSelectorFromString([@TRACE_PREFIX stringByAppendingString:name]);
    [invocation invoke];
}

/* Called from the CommCenter shim once its own hooks are in, so they are traced too. */
__attribute__((visibility("hidden"))) void munch_commcenter_install_trace(void)
{
    if (!trace_enabled()) return;
    Class handler = NSClassFromString(@"CTXPCClientHandler");
    if (!handler) {
        trace_log("Munch CC trace: CTXPCClientHandler unavailable\n");
        return;
    }
    trace_calls = [NSMutableDictionary dictionary];
    trace_answers = [NSMutableDictionary dictionary];
    NSMutableSet<NSString *> *names = [NSMutableSet set];
    unsigned count = 0;
    Method *methods = class_copyMethodList(handler, &count);
    for (unsigned i = 0; i < count; i++) {
        SEL selector = method_getName(methods[i]);
        const char *name = sel_getName(selector), *types = method_getTypeEncoding(methods[i]);
        if (!types || !strstr(types, "@?") || !strchr(name, ':') || !strncmp(name, TRACE_PREFIX, strlen(TRACE_PREFIX)))
            continue;
        if (types[0] != 'v') continue; /* requests answer through their block; leave any that return a value */
        char alias[256];
        snprintf(alias, sizeof(alias), TRACE_PREFIX "%s", name);
        if (!class_addMethod(handler, sel_registerName(alias), method_getImplementation(methods[i]), types)) continue;
        [names addObject:@(name)];
    }
    trace_selectors = [names copy];
    for (unsigned i = 0; i < count; i++) {
        if ([trace_selectors containsObject:@(sel_getName(method_getName(methods[i])))])
            method_setImplementation(methods[i], (IMP)_objc_msgForward);
    }
    free(methods);
    SEL forward = @selector(forwardInvocation:);
    Method existing = class_getInstanceMethod(handler, forward);
    if (!class_addMethod(handler, forward, (IMP)trace_forward, "v24@0:8@16"))
        original_forward = (void (*)(id, SEL, NSInvocation *))method_setImplementation(existing, (IMP)trace_forward);
    else if (existing)
        original_forward = (void (*)(id, SEL, NSInvocation *))method_getImplementation(existing);
    trace_log("Munch CC trace: %lu CTXPCClientHandler requests traced\n", (unsigned long)trace_selectors.count);
}
