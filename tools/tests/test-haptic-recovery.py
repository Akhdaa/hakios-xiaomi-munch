#!/usr/bin/env python3
"""Check AW86927 recovery eligibility for xiongnemo/hakios-alioth fdca1b4."""

import os
from pathlib import Path
import subprocess
import tempfile


source = (Path(__file__).resolve().parents[2] / "drivers/haptic/hakios.haptic.c").read_text()


def section(first, last):
    start = source.index(first)
    return source[start:source.index(last, start)]


fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define AW_SYSST 0x01
#define AW_SYSINT 0x02
#define AW_PLAYCFG4 0x09
#define AW_GLBRD5 0x3f
#define SYSINT_FAULTS 0xe6
#define SYSINT_BOOST_SHORT 0x80

static bool broken, boost_short;
static const uint32_t haptic_recover = 1;
static uint8_t read_failure, state, latched = SYSINT_BOOST_SHORT;
static unsigned flag_reads, stop_writes;

static void say(const char *fmt, ...) { (void)fmt; }
static void wait_ms(unsigned ms) { assert(ms == 2); }
static void give_up(const char *why)
{
    assert(why != NULL);
    broken = true;
    boost_short = false;
}
static bool regs_read(uint8_t reg, uint8_t *value, unsigned count)
{
    assert(count == 1);
    if (reg == read_failure) {
        return false;
    }
    if (reg == AW_SYSINT) {
        flag_reads++;
        *value = latched;
    } else {
        assert(reg == AW_GLBRD5);
        *value = state;
    }
    return true;
}
static bool regs_write(uint8_t reg, const uint8_t *values, unsigned count)
{
    assert(reg == AW_PLAYCFG4 && *values == 2 && count == 1);
    stop_writes++;
    return true;
}
static void hakios_battery_now(int *mv, int *ma, int *c, int *action, int *soc)
{
    *mv = *ma = *c = *action = *soc = 0;
}
'''

functions = (
    section("static bool\nget(uint8_t", "/* One register written"),
    section("static bool\nhealthy(", "\n}\n") + "\n}\n",
    section("static uint32_t states_seen", "/*\n * Android's waveforms"),
    section("static bool\nstop_waveform(", "/* the chip's state"),
)

cases = r'''
int main(void)
{
    uint8_t status;

    read_failure = AW_GLBRD5;
    assert(!stop_waveform() && broken && !boost_short && flag_reads == 0);
    assert(!stop_waveform() && flag_reads == 0 && stop_writes == 1);

    broken = false;
    read_failure = AW_SYSST;
    assert(!get(AW_SYSST, &status) && broken && !boost_short);

    broken = false;
    read_failure = 0;
    state = 7;
    assert(!stop_waveform() && broken && boost_short && flag_reads == 1);

    broken = false;
    latched |= 0x20;
    assert(!stop_waveform() && broken && !boost_short && flag_reads == 2);

    broken = false;
    state = 0;
    assert(stop_waveform() && !broken && !boost_short && flag_reads == 2);
    puts("AW86927 stop, I2C error and boost-short recovery eligibility passed");
}
'''

with tempfile.TemporaryDirectory(prefix="munch-haptic-") as directory:
    test = Path(directory) / "test.c"
    binary = test.with_suffix("")
    test.write_text(fixture + "\n".join(functions) + cases)
    subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror", str(test), "-o", str(binary)],
                   check=True)
    subprocess.run([str(binary)], check=True)
