/*
 * SPDX-License-Identifier: MIT
 * Adapted from JopangJovan/hackios-xnu-kernel-umi, umi_cell_settings.m.
 *
 * Copyright (c) 2025-2026 the HakiOS authors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <unistd.h>
#include "gnss_bootargs.h"
#include "munch_cell_state.h"
#include "../../xnu/files/bsd/sys/hakios.munch_commcenter.h"

static bool data_profile;

static void diagnostic(const char *message)
{
    int fd = open("/dev/console", O_WRONLY);
    if (fd < 0) return;
    (void)write(fd, message, strlen(message));
    close(fd);
}

static NSUncaughtExceptionHandler *previous_exception_handler;

static const char *
about_exception_reason(const char *reason)
{
    /* An exception reason can contain the objects involved. Emit only fixed diagnostic text. */
    if (!reason) return "missing";
    if (strstr(reason, "beyond bounds for empty array")) return "index beyond bounds for empty array";
    if (strstr(reason, "beyond bounds") || strstr(reason, "out of bounds")) return "index outside collection bounds";
    if (strstr(reason, "attempt to insert nil object")) return "attempt to insert nil object";
    if (strstr(reason, "attempt to insert nil key")) return "attempt to insert nil key";
    if (strstr(reason, "unrecognized selector")) return "unrecognized selector";
    return "withheld";
}

static void
about_uncaught_exception(NSException *exception)
{
    NSString *name = exception.name;
    const char *exception_name = "withheld";
    if ([name isEqualToString:NSRangeException]) exception_name = "NSRangeException";
    else if ([name isEqualToString:NSInvalidArgumentException]) exception_name = "NSInvalidArgumentException";
    else if ([name isEqualToString:NSInternalInconsistencyException]) exception_name = "NSInternalInconsistencyException";
    else if ([name isEqualToString:NSGenericException]) exception_name = "NSGenericException";

    int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
    int output = fd >= 0 ? fd : STDERR_FILENO;
    dprintf(output, "Munch About: Preferences exception %s, reason %s\n",
        exception_name, about_exception_reason(exception.reason.UTF8String));
    for (NSNumber *address in exception.callStackReturnAddresses) {
        Dl_info info;
        uintptr_t pc = (uintptr_t)address.unsignedLongLongValue;
        if (!dladdr((const void *)pc, &info) || !info.dli_fname) continue;
        const char *image = strrchr(info.dli_fname, '/');
        image = image ? image + 1 : info.dli_fname;
        if (strcmp(image, "GeneralSettingsUI") && strcmp(image, "SettingsCellularUI") &&
            strcmp(image, "SettingsCellular") && strcmp(image, "PreferencesUI") &&
            strcmp(image, "CoreTelephony")) continue;
        dprintf(output, "Munch About: %s + 0x%lx\n", image, (unsigned long)(pc - (uintptr_t)info.dli_fbase));
        break;
    }
    if (fd >= 0) close(fd);
    if (previous_exception_handler) previous_exception_handler(exception);
}

static NSString *
equipment_description(__unused id object, __unused SEL selector)
{
    return @"<CoreTelephony equipment information>";
}

static void install_about_privacy(bool native)
{
    if (!native) {
        previous_exception_handler = NSGetUncaughtExceptionHandler();
        NSSetUncaughtExceptionHandler(about_uncaught_exception);
        diagnostic("Munch About: Preferences exception handler installed\n");
    }

    /* SettingsCellularUI logs the equipment list with %@, which normally expands its identities. */
    (void)dlopen("/System/Library/Frameworks/CoreTelephony.framework/CoreTelephony", RTLD_LAZY | RTLD_LOCAL);
    const char *equipment_classes[] = {"CTMobileEquipmentInfoList", "CTMobileEquipmentInfo"};
    SEL descriptions[] = {@selector(description), @selector(debugDescription)};
    for (size_t i = 0; i < sizeof(equipment_classes) / sizeof(equipment_classes[0]); i++) {
        Class cls = objc_getClass(equipment_classes[i]);
        for (size_t j = 0; j < sizeof(descriptions) / sizeof(descriptions[0]); j++) {
            Method method = class_getInstanceMethod(cls, descriptions[j]);
            if (method) class_replaceMethod(cls, descriptions[j], (IMP)equipment_description, method_getTypeEncoding(method));
        }
    }
}

static NSString *data_state(int state)
{
    switch (state) {
    case MUNCH_DATA_OFF: return @"Off";
    case MUNCH_DATA_WAITING: return @"Waiting for service";
    case MUNCH_DATA_STARTING: return @"Connecting";
    case MUNCH_DATA_ON: return @"Connected";
    case MUNCH_DATA_STOPPING: return @"Disconnecting";
    default: return @"Unavailable";
    }
}

@interface MunchCellularPage : UITableViewController
@end

@implementation MunchCellularPage {
    NSTimer *_refreshTimer;
    UISwitch *_dataSwitch;
    NSArray<UITableViewCell *> *_rows;
}

- (void)viewDidLoad
{
    [super viewDidLoad];
    self.title = @"Cellular";
    _dataSwitch = [[UISwitch alloc] init];
    [_dataSwitch addTarget:self action:@selector(dataChanged:) forControlEvents:UIControlEventValueChanged];
    NSArray<NSString *> *labels = @[@"Cellular Data", @"Data Connection", @"Carrier", @"Signal"];
    NSMutableArray *rows = [NSMutableArray arrayWithCapacity:labels.count];
    for (NSString *label in labels) {
        UITableViewCell *cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:nil];
        cell.textLabel.text = label;
        cell.selectionStyle = UITableViewCellSelectionStyleNone;
        [rows addObject:cell];
    }
    _rows = rows;
    _rows[0].accessoryView = _dataSwitch;
    [self refreshRadio];
}

- (void)viewDidAppear:(BOOL)animated
{
    [super viewDidAppear:animated];
    diagnostic("Munch Cellular Settings: opened X55 page\n");
    [self refreshRadio];
    __weak MunchCellularPage *weak = self;
    _refreshTimer = [NSTimer scheduledTimerWithTimeInterval:2 repeats:YES block:^(NSTimer *timer) {
        MunchCellularPage *page = weak;
        if (page) [page refreshRadio];
        else [timer invalidate];
    }];
}

- (void)viewDidDisappear:(BOOL)animated
{
    [_refreshTimer invalidate];
    _refreshTimer = nil;
    [super viewDidDisappear:animated];
}

- (void)refreshRadio
{
    struct munch_cell_state state = munch_cell_read(data_profile);
    const struct x55_sim_line *line = munch_sim_selected(&state.sim);

    _dataSwitch.enabled = state.data_state != MUNCH_DATA_UNAVAILABLE;
    [_dataSwitch setOn:state.data_requested animated:NO];
    _rows[1].detailTextLabel.text = data_state(state.data_state);
    _rows[2].detailTextLabel.text = line && line->operator_name[0] ?
        [NSString stringWithUTF8String:line->operator_name] : @"—";
    const struct x55_sim_signal *signal = !line ? NULL : line->radio == 8 ? &line->lte :
        line->radio == 12 ? &line->nr : NULL;
    _rows[3].detailTextLabel.text = signal && (signal->valid & X55_SIM_RSRP) ?
        [NSString stringWithFormat:@"%u bars", line->bars] : @"—";
    for (UITableViewCell *cell in _rows) [cell setNeedsLayout];
}

- (void)dataChanged:(UISwitch *)sender
{
    int value = sender.on;
    int result = sysctlbyname(MUNCH_DATA_REQUEST, NULL, NULL, &value, sizeof(value));
    int error = result ? errno : 0;
    char message[100];
    snprintf(message, sizeof(message), "Munch Cellular Settings: switch=%d errno=%d\n", value, error);
    diagnostic(message);
    [self refreshRadio];
    if (error) {
        UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Cellular Data"
            message:@"The modem could not change the data setting."
            preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
        [self presentViewController:alert animated:YES completion:nil];
    }
}

- (NSInteger)numberOfSectionsInTableView:(__unused UITableView *)table { return 2; }
- (NSInteger)tableView:(__unused UITableView *)table numberOfRowsInSection:(NSInteger)section
{
    return section == 0 ? 2 : _rows.count - 2;
}
- (UITableViewCell *)tableView:(__unused UITableView *)table cellForRowAtIndexPath:(NSIndexPath *)indexPath
{
    return _rows[2 * indexPath.section + indexPath.row];
}
@end

static void (*original_select)(UIViewController *, SEL, UITableView *, NSIndexPath *);

static void select_settings_row(UIViewController *controller, SEL cmd, UITableView *table, NSIndexPath *path)
{
    UITableViewCell *cell = [table cellForRowAtIndexPath:path];
    NSString *name = cell.textLabel.text ?: cell.accessibilityLabel;
    if (controller.navigationController && ([name isEqualToString:@"Cellular"] ||
        [name isEqualToString:@"Mobile Data"] || [name isEqualToString:@"Mobile Service"])) {
        [table deselectRowAtIndexPath:path animated:YES];
        [controller.navigationController pushViewController:[[MunchCellularPage alloc] initWithStyle:UITableViewStyleInsetGrouped]
            animated:YES];
        return;
    }
    original_select(controller, cmd, table, path);
}

@interface UIViewController (MunchCellControlCenter)
- (void)setEnabled:(BOOL)enabled;
- (void)setInoperative:(BOOL)inoperative;
- (void)setSubtitle:(NSString *)subtitle;
- (BOOL)_isCellularDataRestricted;
@end

static void (*cc_appear)(UIViewController *, SEL, BOOL);
static void (*cc_disappear)(UIViewController *, SEL, BOOL);
static char cc_timer;

static NSString *control_subtitle(const struct munch_cell_state *state)
{
    if (state->data_state != MUNCH_DATA_UNAVAILABLE) return data_state(state->data_state);
    if (!state->sim.active) return @"Unavailable";
    if (!state->radio_up) return @"Radio Off";

    const struct x55_sim_line *line = munch_sim_selected(&state->sim);
    if (line) {
        if (line->operator_name[0]) {
            NSString *name = [NSString stringWithUTF8String:line->operator_name];
            if (name) return name;
        }
        return line->radio == 12 ? @"5G" : line->radio == 8 ? @"LTE" : @"Registered";
    }
    bool locked = false;
    for (unsigned slot = 1; slot <= X55_SIM_LINES; slot++) {
        enum x55_sim_card card = state->sim.card[slot - 1];
        line = munch_sim_line_for_slot(&state->sim, slot);
        if (card == X55_SIM_READY && (!line || line->registration == UINT8_MAX || line->registration == 2)) {
            return @"Searching";
        }
        locked |= card == X55_SIM_PIN || card == X55_SIM_PUK;
    }
    if (locked) return @"SIM Locked";
    if (state->sim.card[0] == X55_SIM_ABSENT && state->sim.card[1] == X55_SIM_ABSENT) return @"No SIM";
    return @"No Service";
}

static void update_control(UIViewController *controller, __unused SEL cmd)
{
    struct munch_cell_state state = munch_cell_read(data_profile);
    BOOL airplane = state.airplane;
    [controller setInoperative:airplane || state.data_state == MUNCH_DATA_UNAVAILABLE ||
        [controller _isCellularDataRestricted]];
    [controller setEnabled:!airplane && state.data_requested];
    [controller setSubtitle:airplane ? @"Airplane Mode" : control_subtitle(&state)];
}

static void tap_control(UIViewController *controller, __unused SEL cmd, __unused id sender)
{
    if (!data_profile || munch_airplane_mode() || [controller _isCellularDataRestricted] ||
        munch_cell_read_int(MUNCH_DATA_STATUS) == MUNCH_DATA_UNAVAILABLE) return;
    int value = munch_cell_read_int(MUNCH_DATA_REQUEST) == 0;
    int result = sysctlbyname(MUNCH_DATA_REQUEST, NULL, NULL, &value, sizeof(value));
    int error = result ? errno : 0;
    char message[100];
    snprintf(message, sizeof(message), "Munch Cellular Control Center: switch=%d errno=%d\n", value, error);
    diagnostic(message);
    update_control(controller, NULL);
}

static void show_control(UIViewController *controller, SEL cmd, BOOL animated)
{
    cc_appear(controller, cmd, animated);
    update_control(controller, NULL);
    if (objc_getAssociatedObject(controller, &cc_timer)) return;
    __weak UIViewController *weak = controller;
    NSTimer *timer = [NSTimer scheduledTimerWithTimeInterval:2 repeats:YES block:^(NSTimer *tick) {
        UIViewController *visible = weak;
        if (visible) update_control(visible, NULL);
        else [tick invalidate];
    }];
    objc_setAssociatedObject(controller, &cc_timer, timer, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

static void hide_control(UIViewController *controller, SEL cmd, BOOL animated)
{
    [objc_getAssociatedObject(controller, &cc_timer) invalidate];
    objc_setAssociatedObject(controller, &cc_timer, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    cc_disappear(controller, cmd, animated);
}

static void install_control_center(void)
{
    if (!dlopen("/System/Library/ControlCenter/Bundles/ConnectivityModule.bundle/ConnectivityModule",
        RTLD_LAZY | RTLD_LOCAL)) return;
    Class cls = NSClassFromString(@"CCUIConnectivityCellularDataViewController");
    Method update = class_getInstanceMethod(cls, sel_registerName("_updateState"));
    Method tap = class_getInstanceMethod(cls, sel_registerName("buttonTapped:"));
    Method appear = class_getInstanceMethod(cls, @selector(viewWillAppear:));
    Method disappear = class_getInstanceMethod(cls, @selector(viewWillDisappear:));
    if (!update || !tap || !appear || !disappear ||
        !class_getInstanceMethod(cls, @selector(setInoperative:)) ||
        !class_getInstanceMethod(cls, @selector(_isCellularDataRestricted)) ||
        !class_getInstanceMethod(cls, @selector(setEnabled:)) ||
        !class_getInstanceMethod(cls, @selector(setSubtitle:))) return;
    cc_appear = (void *)method_getImplementation(appear);
    cc_disappear = (void *)method_getImplementation(disappear);
    class_replaceMethod(cls, method_getName(update), (IMP)update_control, method_getTypeEncoding(update));
    class_replaceMethod(cls, method_getName(tap), (IMP)tap_control, method_getTypeEncoding(tap));
    class_replaceMethod(cls, method_getName(appear), (IMP)show_control, method_getTypeEncoding(appear));
    class_replaceMethod(cls, method_getName(disappear), (IMP)hide_control, method_getTypeEncoding(disappear));
    diagnostic("Munch Cellular Control Center: installed X55 control\n");
}

__attribute__((constructor)) static void
start_cellular_controls(void)
{
    bool springboard = strcmp(getprogname(), "SpringBoard") == 0;
    char args[4096] = {0};
    size_t length = sizeof(args) - 1;

    if ((!springboard && strcmp(getprogname(), "Preferences") != 0) ||
        sysctlbyname("kern.bootargs", args, &length, NULL, 0) != 0 ||
        boot_arg_number(args, "munch_modem=") < 7 ||
        boot_arg_number(args, "munch_modem_sim=") != 1 || !gnss_ram_var(args)) {
        return;
    }
    bool native = munch_cell_read_int(MUNCH_COMMCENTER_ONLINE) == 1;
    if (!springboard) install_about_privacy(native);
    data_profile = boot_arg_number(args, "munch_modem_data=") == 1;
    /* The reference native profile keeps the SDX55 Settings and Control Center
     * actions. The stock CommCenter reads the resulting PDP state. */
    /* munch_cell_page=1  Use the X55 Cellular Data page (default with native CommCenter). */
    if (!springboard && (!data_profile || boot_arg_number_default(args, "munch_cell_page=", native) != 1)) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (springboard) {
            install_control_center();
            return;
        }
        Class root = NSClassFromString(@"PSUIPrefsListController");
        SEL select = @selector(tableView:didSelectRowAtIndexPath:);
        Method method = class_getInstanceMethod(root, select);
        if (!method || method_getNumberOfArguments(method) != 4) return;
        original_select = (void *)method_getImplementation(method);
        class_replaceMethod(root, select, (IMP)select_settings_row, method_getTypeEncoding(method));
        diagnostic("Munch Cellular Settings: installed X55 selection handler\n");
    });
}
