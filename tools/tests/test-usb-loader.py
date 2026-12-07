#!/usr/bin/env python3
"""Replay the printlndarling/hakios-thyme 464ea40 USB handoff against Munch's loader."""

import os
from pathlib import Path
import subprocess
import tempfile


source = (Path(__file__).resolve().parents[2] / "xnuloader/loader.c").read_text()


def section(first, last):
    start = source.index(first)
    return source[start:source.index(last, start)]


policy = section("\tint usb_mode =", "\tif (battery_requested) {")
writers = section("\tif (lend_usb) {\n\t\tstatic const char handoff", "\t/* the root is the first RAM disk")
device_tree = section('\tif (lend_usb) {\n\t\tdt_prop_u32(&w, "hakios-usb-lent"', "\n\t}") + "\n\t}\n"
source_code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECKPOINT_SELFTEST 1
static const int platform_munch = 0, *PLAT = &platform_munch;
static int starts_with(const char *s, const char *prefix) { return strncmp(s, prefix, strlen(prefix)) == 0; }
static void print(const char *s) { (void)s; }
static void dt_prop_u32(bool *w, const char *key, uint32_t value)
{
    assert(strcmp(key, "hakios-usb-lent") == 0);
    *w = value == 1;
}

static int replay(const char *args, int rd_size, int checkpoint)
{
    struct { const char *cmdline; const void *filemap; } pi = { args, NULL };
    const char *kernel_prefix = "debug=0x8 cpus=1 ";
    char kernel_line[1023];
    struct { char commandLine[608]; } boot_args = { 0 }, *ba = &boot_args;
    uint32_t n = (uint32_t)strlen(kernel_prefix);
    uint32_t kernel_mpidr = 0;
    unsigned more_cores = 0, battery_requested = 0, torch_requested = 0, camera_requested = 0;
    unsigned baseband_requested = 0, gamut_p3 = 0, ufs_requested = 0, block_probe_requested = 0;
    unsigned block_write_requested = 0, hc_requested = 0;
    int own_slots = 0, back_requested = -1, screen_requested = -1, direct_requested = 0, two_slots = 0;
    bool w = false;
    strcpy(kernel_line, kernel_prefix);
''' + policy.replace("PLAT->core_shift", "0") + writers + r'''
    assert(n + strlen(args) + 1 < sizeof(boot_args.commandLine));
    strcpy(kernel_line + n, args);
    memcpy(ba->commandLine, kernel_line, strlen(kernel_line) + 1);
''' + device_tree + r'''
    assert((strstr(ba->commandLine, "usbfree=1 ") != NULL) == w);
    assert(w == (usb_mode >= 2 && checkpoint != CHECKPOINT_SELFTEST));
    (void)kernel_mpidr;
    return usb_mode + 1;
}

int main(void)
{
    assert(replay("usb=1", 0, 0) == 2);
    assert(replay("usb=2 rd=md0", 1, 0) == 3);
    assert(replay("usb=1\tusb_gadget=3", 1, 0) == 4);
    assert(replay("usb_gadget=3", 1, CHECKPOINT_SELFTEST) == 4);
    assert(replay("usb_gadget=3", 0, 0) == 0);
    assert(replay("usb_gadget=3 root_apfs=ufs_darwin", 1, 0) == 0);
    assert(replay("usb_gadget=3\tufs=2", 1, 0) == 0);
    assert(replay("usb_gadget=3\tufs_native=1", 1, 0) == 0);
    assert(replay("usb_gadget=30 usb=2", 1, 0) == 3);
    puts("USB loader RAM policy and controller handoff passed");
}
'''

with tempfile.TemporaryDirectory(prefix="munch-usb-loader-") as directory:
    fixture = Path(directory) / "test.c"
    binary = fixture.with_suffix("")
    fixture.write_text(source_code)
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Werror", str(fixture), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
