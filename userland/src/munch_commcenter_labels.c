/*
 * Dual SIM: a stable label identity per slot in the stock 20F66 CommCenter, and the label records themselves,
 * linked into libhakios.munch-commcenter.dylib.
 * SPDX-License-Identifier: MIT
 * Based on xiongnemo/hakios-alioth f3e0454 (b6db60f, ddc1234: devices/redmi-k40/overlays/userland/src/inject_commcenter.c,
 * itself from edi194's 469e659 / 3b2f496), MIT.
 * munch: on with munch_dsds=1 (the personality shim's switch, munch_commcenter_dsds.c); munch_dsds=2 adds the
 * method-list probes. Nothing here runs with one SIM.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

__attribute__((visibility("hidden"))) void munch_commcenter_console(const char *message);
__attribute__((visibility("hidden"))) int munch_dsds_level(void);

static void
say_raw(const char *msg)
{
	munch_commcenter_console(msg);
}

/* --- a stable, predictable label identity per slot ------------------------------------------
 *
 * iOS keys a message's line by the subscription's labelID (IMChat.lastAddressedSIMID holds it),
 * and draws the SIM badge from the label that labelID resolves to. A RAM boot has no data
 * partition, so anything remembered across boots is gone anyway; what CommCenter hands out must
 * therefore be predictable from the slot alone. Slot one always gets ...0001, slot two ...0002,
 * and the same value goes into the ivar the XPC encoding reads, not just into the getter.
 *
 * (2026-12-10, issue #6) edi194's 469e659, adapted to this tree: the ids and the label names are constant CFStrings
 * (469e659 kept stringWithUTF8String:'s autoreleased answer in a static without a retain -- freed when its pool
 * drains; the 36-character id is no tagged pointer); every hook refuses a slot that is already filled (as
 * libhakios.prefs' pm_hook: hooked twice, the slot would hold our own function -- a call loop); and nothing scans the
 * class list unless munch_dsds=2 asks for the probes (see the label record below).
 */
static const char *const cc_label_ids[3] = {
	NULL,
	"A1F00000-0000-4000-8000-000000000001",
	"A1F00000-0000-4000-8000-000000000002",
};

static id (*cc_orig_labelid)(id, SEL);
static void (*cc_orig_setlabelid)(id, SEL, id);
static void (*cc_orig_getsimlabel)(id, SEL, id, void (^)(id, id));
static Ivar cc_labelid_ivar;
static int cc_label_logged[3];

static BOOL
cc_responds(id object, const char *name)
{
	return object != nil && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(object,
	    sel_registerName("respondsToSelector:"), sel_registerName(name));
}

static unsigned
cc_slot_of(id context)
{
	unsigned slot = 0;

	if (cc_responds(context, "slotID")) {
		slot = (unsigned)((unsigned long (*)(id, SEL))objc_msgSend)(context, sel_registerName("slotID"));
	}
	if (slot == 1 || slot == 2) {
		return slot;
	}
	if (cc_responds(context, "uuid")) {
		id uuid = ((id (*)(id, SEL))objc_msgSend)(context, sel_registerName("uuid"));
		if (cc_responds(uuid, "UUIDString")) {
			id text = ((id (*)(id, SEL))objc_msgSend)(uuid, sel_registerName("UUIDString"));
			const char *utf8 = cc_responds(text, "UTF8String") ?
			    ((const char *(*)(id, SEL))objc_msgSend)(text, sel_registerName("UTF8String")) : NULL;
			size_t length = utf8 != NULL ? strlen(utf8) : 0;

			if (length >= 4) {
				if (strcmp(utf8 + length - 4, "0001") == 0) {
					return 1;
				}
				if (strcmp(utf8 + length - 4, "0002") == 0) {
					return 2;
				}
			}
		}
	}
	return 0;
}

/* the slot's label id and label name: constant CFStrings (toll-free NSStrings, never freed) */
static id
cc_label_id(unsigned slot)
{
	switch (slot) {
	case 1:
		return (id)CFSTR("A1F00000-0000-4000-8000-000000000001");
	case 2:
		return (id)CFSTR("A1F00000-0000-4000-8000-000000000002");
	default:
		return nil;
	}
}

static id
cc_label_name(unsigned slot)
{
	return slot == 1 ? (id)CFSTR("Primary") : (slot == 2 ? (id)CFSTR("Secondary") : nil);
}

static id
cc_labelid_get(id self, SEL _cmd)
{
	id value = cc_orig_labelid != NULL ? cc_orig_labelid(self, _cmd) : nil;
	unsigned slot = cc_slot_of(self);
	id fixed = cc_label_id(slot);

	if (fixed == nil) {
		return value;
	}
	if (cc_labelid_ivar != NULL) {
		id current = object_getIvar(self, cc_labelid_ivar);
		if (current != fixed) {
			object_setIvar(self, cc_labelid_ivar, fixed);
		}
	}
	if (slot <= 2 && cc_label_logged[slot]++ < 3) {
		char line[220];
		const char *was = "(nil)";

		if (value != nil && cc_responds(value, "UTF8String")) {
			was = ((const char *(*)(id, SEL))objc_msgSend)(value, sel_registerName("UTF8String"));
		}
		snprintf(line, sizeof line, "hakios.commcenter: slot %u labelID %s -> %s\n",
		    slot, was != NULL ? was : "(nil)", cc_label_ids[slot]);
		say_raw(line);
	}
	return fixed;
}

static void
cc_labelid_set(id self, SEL _cmd, id value)
{
	unsigned slot = cc_slot_of(self);
	id fixed = cc_label_id(slot);

	if (cc_orig_setlabelid != NULL) {
		cc_orig_setlabelid(self, _cmd, fixed != nil ? fixed : value);
	}
	if (fixed != nil && slot <= 2 && cc_label_logged[slot] < 6) {
		char line[220];
		const char *was = "(nil)";

		cc_label_logged[slot]++;
		if (value != nil && cc_responds(value, "UTF8String")) {
			was = ((const char *(*)(id, SEL))objc_msgSend)(value, sel_registerName("UTF8String"));
		}
		snprintf(line, sizeof line, "hakios.commcenter: setLabelID slot %u %s -> %s\n",
		    slot, was != NULL ? was : "(nil)", cc_label_ids[slot]);
		say_raw(line);
	}
}

/* (issue #6) one hook per slot, as libhakios.prefs' pm_hook: a slot hooked twice would save our own function as
 * the "original" (a call loop) */
static void
cc_hook(Class cls, const char *name, IMP replacement, IMP *original)
{
	Method method;
	char line[200];

	if (cls == Nil || name == NULL) {
		return;
	}
	method = class_getInstanceMethod(cls, sel_registerName(name));
	if (method == NULL) {
		snprintf(line, sizeof line, "hakios.commcenter: no -%s on %s\n", name, class_getName(cls));
		say_raw(line);
		return;
	}
	if (method_getImplementation(method) == replacement || (original != NULL && *original != NULL)) {
		snprintf(line, sizeof line, "hakios.commcenter: %s-%s already hooked: left alone\n", class_getName(cls), name);
		say_raw(line);
		return;
	}
	if (original != NULL) {
		*original = method_getImplementation(method);
	}
	method_setImplementation(method, replacement);
}

static void
cc_log_methods(Class cls, const char *filter)
{
	unsigned int count = 0, i;
	Method *list = class_copyMethodList(cls, &count);
	char buffer[600];
	size_t used = 0;

	buffer[0] = 0;
	for (i = 0; list != NULL && i < count; i++) {
		const char *name = sel_getName(method_getName(list[i]));
		size_t length;

		if (filter != NULL && strstr(name, filter) == NULL) {
			continue;
		}
		length = strlen(name);
		if (used + length + 2 >= sizeof buffer) {
			break;
		}
		memcpy(buffer + used, name, length);
		used += length;
		buffer[used++] = ' ';
		buffer[used] = 0;
	}
	free(list);
	if (buffer[0] != 0) {
		char line[760];
		snprintf(line, sizeof line, "hakios.commcenter: %s %s: %s\n", class_getName(cls),
		    filter != NULL ? filter : "(all)", buffer);
		say_raw(line);
	}
}

/* --- the subscription's label record ---------------------------------------------------------
 *
 * A subscription here is only half real: the contexts and the slot ids come from the modem, the
 * label name comes with them, but the label *record* the XPC label API reads is the piece iOS
 * normally keeps in its SIM label store -- and a RAM boot has no store. Answer for our two ids
 * instead, in CommCenter, so every client gets a CTSimLabel over XPC and nothing has to be patched
 * in the apps.
 *
 * (2026-12-10, issue #6) In iOS 16.5 (20F66) the record is answered by CommCenter's own XPC handler,
 * -[CTXPCClientHandler getSimLabel:completion:] (in the CommCenter binary; the block is
 * void (^)(CTSimLabel *, NSError *)): that one method is hooked, by name. 469e659 hooked whatever class the class
 * list gave first for class_getInstanceMethod -- in CommCenter that may as well be CoreTelephonyClient, the client
 * side, whose answer never leaves the process -- and asking class_getInstanceMethod of every class sends
 * +resolveInstanceMethod: (with +initialize) to each one that lacks the selector. labelNameForLabelID: is in 20F66
 * only on Mail's MFLocalActionPersistence_iOS (Message.framework): not hooked. CTSimLabel's only initializer in 20F66
 * is -initWithId:andText:andDidSetup: (unique_id, text, didSetup; CommCenter's own); the one 469e659 sent,
 * -initWithPhoneNumber:simLabel:uuid:isVoicePreferred:, does not exist there (an exception inside CommCenter). The
 * completion is called as a block (469e659 called the block literal's address as a function). didSetup is YES: a
 * label that exists. The class-list scan stays as a probe (munch_dsds=2): from the method lists only, and it hooks
 * nothing.
 */
static void
cc_getsimlabel_fn(id self, SEL _cmd, id context, void (^done)(id, id))
{
	unsigned slot = context != nil ? cc_slot_of(context) : 0;
	Class cls = objc_getClass("CTSimLabel");
	SEL init = sel_registerName("initWithId:andText:andDidSetup:");

	if (slot != 0 && done != NULL && cls != Nil && class_getInstanceMethod(cls, init) != NULL) {
		id made = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc"));

		made = ((id (*)(id, SEL, id, id, BOOL))objc_msgSend)(made, init, cc_label_id(slot), cc_label_name(slot), YES);
		if (cc_label_logged[slot] < 9) {
			char line[200];
			cc_label_logged[slot]++;
			snprintf(line, sizeof line, "hakios.commcenter: getSimLabel slot %u -> %s (%s)\n",
			    slot, cc_label_ids[slot], made != nil ? "CTSimLabel" : "nil");
			say_raw(line);
		}
		done(made, nil);
		if (made != nil) {
			((void (*)(id, SEL))objc_msgSend)(made, sel_registerName("release"));
		}
		return;
	}
	if (cc_orig_getsimlabel != NULL) {
		cc_orig_getsimlabel(self, _cmd, context, done);
	}
}

static const char *cc_label_spi[] = {
	"getSimLabel:completion:",
	"labelNameForLabelID:",
	"remapSimLabel:to:",
	"resolveSimLabel:",
	"phoneSubscriptionWithLabelID:",
};

/* probe (munch_dsds=2): who implements the label SPI in CommCenter -- logged from the method lists (no resolver, no
 * +initialize), nothing hooked */
static void
cc_scan_labels(void)
{
	int total = objc_getClassList(NULL, 0), i, found[8] = { 0 };
	Class *classes;

	if (total <= 0) {
		return;
	}
	classes = calloc((size_t)total, sizeof(Class));
	if (classes == NULL) {
		return;
	}
	total = objc_getClassList(classes, total);
	for (i = 0; i < total; i++) {
		unsigned int count = 0, j;
		Method *methods = class_copyMethodList(classes[i], &count);

		for (j = 0; methods != NULL && j < count; j++) {
			const char *sel = sel_getName(method_getName(methods[j]));
			int w;

			for (w = 0; w < (int)(sizeof cc_label_spi / sizeof cc_label_spi[0]); w++) {
				if (strcmp(sel, cc_label_spi[w]) == 0 && found[w]++ < 4) {
					char line[220];
					snprintf(line, sizeof line, "hakios.commcenter: %s on %s\n", cc_label_spi[w],
					    class_getName(classes[i]));
					say_raw(line);
				}
			}
		}
		free(methods);
	}
	free(classes);
}

__attribute__((constructor)) static void
stable_label_id(void)
{
	Class ctx, handler;
	unsigned int count = 0, i;
	Ivar *ivars;

	if (munch_dsds_level() < 1) {
		return;         /* (the personality shim has said "single SIM" already) */
	}
	ctx = objc_getClass("CTXPCServiceSubscriptionContext");
	if (ctx == Nil) {
		say_raw("hakios.commcenter: no CTXPCServiceSubscriptionContext\n");
		return;
	}
	ivars = class_copyIvarList(ctx, &count);
	for (i = 0; ivars != NULL && i < count; i++) {
		const char *name = ivar_getName(ivars[i]);

		if (name != NULL && strstr(name, "labelID") != NULL && cc_labelid_ivar == NULL) {
			cc_labelid_ivar = ivars[i];
			{
				char line[160];
				snprintf(line, sizeof line, "hakios.commcenter: labelID ivar is %s\n", name);
				say_raw(line);
			}
		}
	}
	free(ivars);
	if (cc_labelid_ivar == NULL) {
		say_raw("hakios.commcenter: no labelID ivar; the getter is the only way in\n");
	}
	if (munch_dsds_level() >= 2) {
		cc_log_methods(ctx, "abel");
		cc_log_methods(ctx, "init");
	}
	cc_hook(ctx, "labelID", (IMP)cc_labelid_get, (IMP *)&cc_orig_labelid);
	cc_hook(ctx, "setLabelID:", (IMP)cc_labelid_set, (IMP *)&cc_orig_setlabelid);
	handler = objc_getClass("CTXPCClientHandler");
	if (handler == Nil) {
		say_raw("hakios.commcenter: no CTXPCClientHandler: the label record is left to CommCenter\n");
	} else {
		cc_hook(handler, "getSimLabel:completion:", (IMP)cc_getsimlabel_fn, (IMP *)&cc_orig_getsimlabel);
		if (cc_orig_getsimlabel != NULL) {
			say_raw("hakios.commcenter: CTXPCClientHandler -getSimLabel:completion: answers slot 1/2's labels\n");
		}
	}
	if (munch_dsds_level() >= 2) {
		/* the probe 10 s later, off CommCenter's start */
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(10 * NSEC_PER_SEC)),
		    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ cc_scan_labels(); });
	}
	say_raw("hakios.commcenter: label identity is per slot (A1F00000-...-0001/0002)\n");
}
