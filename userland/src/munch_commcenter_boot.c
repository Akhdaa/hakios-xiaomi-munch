/*
 * Native PCI transport from printlndarling/hakios-thyme f5561db8bb58df6254cf0570761bdfd64f24319e.
 * SPDX-License-Identifier: MIT
 * Adapted from JopangJovan/hackios-xnu-kernel-umi, umi_commcenter_boot.c.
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
/* Attach iOS 20F66 ABM to a modem already booted by the MUNCH SDX55 driver. */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <assert.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

void munch_commcenter_install_state_bridge(void);
void munch_commcenter_install_trace(void);

static io_service_t copy_sdx55_service(void)
{
    io_service_t service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("AppleBaseband"));
    if (!service) return MACH_PORT_NULL;
    CFTypeRef external = IORegistryEntryCreateCFProperty(service, CFSTR("MunchExternallyBooted"), NULL, 0);
    bool sdx55 = external == kCFBooleanTrue;
    if (external) CFRelease(external);
    if (sdx55) return service;
    IOObjectRelease(service);
    return MACH_PORT_NULL;
}

/* CommCenter's sandbox has no /dev/console: lines then go to the kernel log
 * through the AppleBaseband trace selector (0x484b, HakiOS only). */
static void kernel_trace(const char *message)
{
    static io_connect_t trace = MACH_PORT_NULL;
    static int unavailable;
    if (unavailable) return;
    if (trace == MACH_PORT_NULL) {
        io_service_t service = copy_sdx55_service();
        if (!service || IOServiceOpen(service, mach_task_self(), 0, &trace) != KERN_SUCCESS) {
            trace = MACH_PORT_NULL;
            unavailable = 1;
        }
        if (service) IOObjectRelease(service);
        if (unavailable) return;
    }
    char line[200];
    size_t n = strnlen(message, sizeof(line) - 1);
    memcpy(line, message, n);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) n--;
    line[n] = '\0';
    (void)IOConnectCallStructMethod(trace, 0x484b, line, n + 1, NULL, NULL);
}

__attribute__((visibility("hidden"))) void munch_commcenter_console(const char *message)
{
    int fd = open("/dev/console", O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        kernel_trace(message);
        return;
    }
    (void)write(fd, message, strlen(message));
    close(fd);
}

static bool sdx55_online(void)
{
    io_service_t service = copy_sdx55_service();
    if (!service) return false;
    io_connect_t connection = MACH_PORT_NULL;
    kern_return_t result = IOServiceOpen(service, mach_task_self(), 0, &connection);
    IOObjectRelease(service);
    if (result != KERN_SUCCESS) return false;

    uint64_t reset = 1;
    uint32_t count = 1;
    result = IOConnectCallScalarMethod(connection, 3, NULL, 0, &reset, &count);
    IOServiceClose(connection);
    return result == KERN_SUCCESS && count == 1 && reset == 0;
}

/* Both 20F66 methods return C++ bool and take a controller and a reference
 * to the error string. ABM's ordinary completion owns the boot state. */
static bool attach_running_modem(__unused void *controller, __unused void *error)
{
    bool ready = sdx55_online();
    munch_commcenter_console(ready ? "Munch ABM: SDX55 attachment ready\n" :
        "Munch ABM: SDX55 attachment unavailable\n");
    return ready;
}

static bool omit_pci_event_listener(void *abm)
{
    uint32_t *change_state = dlsym(abm, "_ZN10BootModule16changeState_syncENS_5StateE");
    /* 20F66 passes the return slot in x8 and already handles an empty
     * shared_ptr. With no Apple PCI control service, the factory crashes
     * in the destructor before it can return the empty result. */
    const unsigned create = 0x1dc / sizeof(uint32_t);
    if (!change_state || change_state[create - 2] != 0x910103e8 ||
        change_state[create] != 0x951c9097 || change_state[create + 1] != 0xa94427e8) {
        return false;
    }
    uint32_t *call = &change_state[create];
    vm_address_t page = (vm_address_t)call & ~(vm_page_size - 1);
    if (vm_protect(mach_task_self(), page, vm_page_size, false,
        VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
        return false;
    }
    *call = 0xa9007d1f; /* stp xzr, xzr, [x8]: no Apple PCI listener */
    sys_icache_invalidate(call, sizeof(*call));
    if (vm_protect(mach_task_self(), page, vm_page_size, false,
        VM_PROT_READ | VM_PROT_EXECUTE) != KERN_SUCCESS) {
        _exit(1);
    }
    return true;
}

/* CommCenter also aborts after the kernel stops tracing unknown selectors.
 * Keep only image-relative PCs and assertion metadata in the console. */
static void trace_abort(const char *kind, unsigned line)
{
    static unsigned reported;
    if (__atomic_exchange_n(&reported, 1, __ATOMIC_RELAXED)) return;
    char message[640];
    int used = snprintf(message, sizeof(message), "Munch ABM: %s line=%u", kind, line);
    void *frames[10];
    int count = backtrace(frames, sizeof(frames) / sizeof(frames[0]));
    for (int i = 1; i < count && used > 0 && (size_t)used < sizeof(message) - 2; i++) {
        Dl_info image;
        if (!dladdr(frames[i], &image) || !image.dli_fname || !image.dli_fbase) continue;
        const char *name = strrchr(image.dli_fname, '/');
        uint32_t offset = (uint32_t)((uintptr_t)frames[i] - (uintptr_t)image.dli_fbase);
        used += snprintf(message + used, sizeof(message) - used, " %.32s+%04x:%04x",
            name ? name + 1 : image.dli_fname, offset >> 16, offset & 0xffff);
    }
    size_t end = strnlen(message, sizeof(message) - 2);
    message[end++] = '\n';
    message[end] = '\0';
    munch_commcenter_console(message);
}

static __attribute__((noreturn)) void traced_assert(const char *function, const char *file,
    int line, const char *expression)
{
    trace_abort("assertion", line > 0 && line < 100000 ? (unsigned)line : 0);
    __assert_rtn(function, file, line, expression);
}

static __attribute__((noreturn)) void traced_abort(void)
{
    trace_abort("abort", 0);
    abort();
}

extern __attribute__((noreturn)) void abort_with_payload(uint32_t, uint64_t, void *, uint32_t, const char *, uint64_t);

static __attribute__((noreturn)) void traced_abort_with_payload(uint32_t ns, uint64_t code,
    void *payload, uint32_t size, const char *reason, uint64_t flags)
{
    trace_abort("abort with payload", 0);
    abort_with_payload(ns, code, payload, size, reason, flags);
}

__attribute__((used, section("__DATA,__interpose"))) static const struct {
    const void *replacement, *original;
} abort_interposes[] = {
    {traced_assert, __assert_rtn},
    {traced_abort, abort},
    {traced_abort_with_payload, abort_with_payload},
};

/* Launchd hides the Mach services until CommCenter checks in. */
static void wait_for_modem(bool native_pci)
{
    const uint64_t started = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    bool idle = false, reported_sysctl = false;

    for (;;) {
        int online = 0;
        size_t size = sizeof(online);
        int error = sysctlbyname("kern.hakios.munch_commcenter_online", &online, &size, NULL, 0);
        uint64_t elapsed_ms = (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - started) / 1000000u;

        if (error == 0 && size == sizeof(online) && online == 1 && (native_pci || sdx55_online())) {
            char line[96];
            snprintf(line, sizeof(line), "Munch ABM: modem and SDX55 service ready after %llu ms\n",
                (unsigned long long)elapsed_ms);
            munch_commcenter_console(line);
            return;
        }
        /* munch_commcenter=0: the kernel runs data and never sets munch_commcenter_online.
         * Let CommCenter start anyway, so its CoreTelephony services (the Cellular Data switch,
         * answered by munch_commcenter_state.m) are there; ABM is not attached below. */
        int owner = 0;
        size = sizeof(owner);
        if (native_pci && sysctlbyname("kern.hakios.munch_data_owner", &owner, &size, NULL, 0) == 0 &&
            size == sizeof(owner) && owner == 1) {
            char line[112];
            snprintf(line, sizeof(line), "Munch ABM: kernel owns cellular data, CommCenter starts after %llu ms\n",
                (unsigned long long)elapsed_ms);
            munch_commcenter_console(line);
            return;
        }
        if (error != 0 && !reported_sysctl) {
            reported_sysctl = true;
            munch_commcenter_console("Munch ABM: readiness sysctl unavailable, waiting\n");
        }
        if (elapsed_ms >= 240000 && !idle) {
            idle = true;
            munch_commcenter_console("Munch ABM: modem unavailable after 240 s, remaining idle\n");
        }
        if (idle) {
            sleep(2);
        } else {
            usleep(100000);
        }
    }
}

__attribute__((constructor)) static void attach_sdx55(void)
{
    int implementation = 1;
    size_t size = sizeof(implementation);
    bool native_pci = sysctlbyname("kern.hakios.munch_modem_impl", &implementation,
        &size, NULL, 0) == 0 && size == sizeof(implementation) && implementation == 2;
    wait_for_modem(native_pci);
    if (native_pci) return; /* Stock ABM owns PCI, QMUX and its subscription/PDP state. */

    /* AppleBasebandManager opens this implementation dynamically after main. */
    void *abm = dlopen("/usr/lib/libBasebandManager.dylib", RTLD_LOCAL | RTLD_LAZY);
    if (!abm) {
        munch_commcenter_console("Munch ABM: unable to load Apple boot module\n");
        return;
    }
    void **table = dlsym(abm, "_ZTV20BootControllerLegacy");
    void *prepare = dlsym(abm, "_ZN20BootControllerLegacy7prepareERNSt3__112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEE");
    void *boot = dlsym(abm, "_ZN20BootControllerLegacy9bootModemERNSt3__112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEE");
    /* Two header words precede the 20F66 vtable address point. BootModule
     * then invokes the methods at offsets 0x30 and 0x38. */
    enum { prepare_slot = 8, boot_slot = 9 };
    if (!table || !prepare || !boot || table[prepare_slot] != prepare || table[boot_slot] != boot) {
        munch_commcenter_console("Munch ABM: 20F66 boot controller did not match\n");
        dlclose(abm);
        return;
    }

    vm_address_t page = (vm_address_t)&table[prepare_slot] & ~(vm_page_size - 1);
    vm_address_t end = ((vm_address_t)&table[boot_slot + 1] + vm_page_size - 1) & ~(vm_page_size - 1);
    kern_return_t result = vm_protect(mach_task_self(), page, end - page, false,
        VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    if (result != KERN_SUCCESS) {
        munch_commcenter_console("Munch ABM: unable to copy boot controller table\n");
        dlclose(abm);
        return;
    }
    bool listener_compatible = omit_pci_event_listener(abm);
    if (listener_compatible) {
        table[prepare_slot] = attach_running_modem;
        table[boot_slot] = attach_running_modem;
    }
    result = vm_protect(mach_task_self(), page, end - page, false, VM_PROT_READ);
    if (result != KERN_SUCCESS) {
        munch_commcenter_console("Munch ABM: unable to restore boot controller table protection\n");
        _exit(1);
    }
    if (!listener_compatible) {
        munch_commcenter_console("Munch ABM: 20F66 PCI listener failure path unavailable\n");
        dlclose(abm);
        return;
    }
    /* Keep the patched image resident until AppleBasebandManager opens it. */
    munch_commcenter_install_state_bridge();
    munch_commcenter_install_trace();
    munch_commcenter_console("Munch ABM: selected existing-modem attach for SDX55\n");
}
