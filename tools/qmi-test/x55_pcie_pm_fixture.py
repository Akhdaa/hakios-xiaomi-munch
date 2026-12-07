"""Shared MMIO test for the production RC2 mission power-cycle functions."""

import os
import subprocess
import tempfile
from pathlib import Path


def check_rc2_pm(source, impl):
    def section(start, end):
        first = source.index(start)
        return source[first:source.index(end, first)]

    if impl == 1:
        code = section("static bool\npcie2_post_sahara_power_off(", "static bool\npcie2_post_sahara_down(")
        code += section("static bool\nx55_pci_power(", "static vm_offset_t\npcie2_done_cycle(")
    else:
        code = section("static bool\npcie2_endpoint_power(", "static int\nmhi_done_cycle(")
    with tempfile.TemporaryDirectory() as directory:
        test = Path(directory) / "rc2.c"
        binary = test.with_suffix("")
        test.write_text(HARNESS + code + CHECKS)
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-Wno-unused-function", "-Wno-unused-variable", f"-DIMPL={impl}", str(test), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef uintptr_t vm_offset_t;
#define BIT(n) (1u << (n))
#define GCC 0x10000u
#define PARF 0x2000u
#define PHY 0x4000u
#define DBI 0x6000u
#define CONF 0x8000u
#define MHI_BAR 0xa000u
#define CONF_COMMAND 4
#define CONF_BAR0 0x10
#define ELBI_SYS_CTRL 0xf24
#define PARF_PM_STTS 0x24
#define PARF_PHY_CTRL 0x40
#define PARF_SYS_CTRL 0
#define PHY_POWER_DOWN 0xa40
#define GCC_PCIE_2_GDSCR 0x6004
#define GCC_PCIE_2_CFG_AHB_CBCR 0x6024
#define GCC_VOTE_PCIE_2 0x52010
#define GCC_PCIE_2_VOTE_MASK 0xfc00
#define GCC_PCIE2_PHY_REFGEN 0x6f034
#define GCC_PCIE_MDM_CLKREF 0x8c00c
#define VOTE_PIPE BIT(15)
#define GDSC_POWER_ON BIT(31)
#define GDSC_COLLAPSE 1
#define CBCR_OFF BIT(31)
#define PIN_PERST 85
#define CFG_PULL_DOWN 1
#define CFG_MA(n) (n)
#define CFG_OUTPUT 0
#define BHI_EXECENV 0x28
#define MHI_STATUS 0x48

static const vm_offset_t gcc = GCC, parf = PARF, dbi = DBI, phy = PHY, conf = CONF, bar = MHI_BAR, bhi = MHI_BAR + 0x100;
static uint32_t regs[(GCC + 0x90000) / 4];
static uint64_t us, d3_at, pme_at, d0_at, pcie2_perst_release_us;
static unsigned pme_count, resets, training_attempts;
static bool l23_ready, fail_training, refuse_d3, trained, perst, timer_off, timer_on;
static bool root_restored, endpoint_restored, bar_restored, msi_restored;
static bool modem_msi = true, mdm_msi_ready, pcie2_phy_programmed = true;
static bool pcie2_link_ready, pcie2_stopping;
static struct { bool on; } modem_space = {true};

static bool hakios_munch_pcie2_android_pm(void) { return true; }
static bool PE_parse_boot_argn(const char *name, void *value, size_t size)
{
    (void)name; (void)value; (void)size;
    return false;
}
static uint64_t mhi_now_us(void) { return us; }
static void delay(unsigned delta) { us += delta; }
static void sleep_us(unsigned delta) { delay(delta); }
static bool pcie2_host_clocked(void) { return (regs[(GCC + GCC_PCIE_2_GDSCR) / 4] & GDSC_POWER_ON) != 0; }
static bool modem_link_live(void) { return pcie2_host_clocked() && trained; }
static bool mhi_link_up(void) { return modem_link_live(); }
static vm_offset_t pcie2_register(uint32_t addr) { return addr; }
static void hakios_munch_modem_progress(const char *msg, ...) { (void)msg; }
static void hakios_munch_modem_irq_stop(void) {}
static void mhi_done_trace(const char *msg, uint32_t v) { (void)msg; (void)v; }

static uint32_t rd(vm_offset_t addr)
{
    assert(addr / 4 < sizeof(regs) / sizeof(regs[0]));
    if (addr == PARF + PARF_PM_STTS && pme_count) {
        assert(us == pme_at || (us - pme_at) % 10000 == 0);
        return l23_ready && us - pme_at >= 18000 ? BIT(5) : 0;
    }
    return regs[addr / 4];
}

static void wr(vm_offset_t addr, uint32_t value)
{
    if (addr == DBI + ELBI_SYS_CTRL) {
        assert(trained && d3_at && us - d3_at == 10000 && timer_off);
        assert(++pme_count == 1 && value == BIT(4));
        pme_at = us;
    }
    if (addr == CONF + 0x44) {
        if (value & 3) {
            assert(timer_off && !pme_count && value == 0x103);
            assert((rd(CONF + 4) & BIT(2)) == 0 && (rd(DBI + 4) & BIT(2)));
            d3_at = us;
            if (refuse_d3) {
                value &= ~3u;
            }
        } else {
            assert(value == 0 && root_restored && trained && !endpoint_restored);
            d0_at = us;
        }
    }
    if (addr == GCC + GCC_PCIE_2_GDSCR && (value & 1)) {
        assert(perst && !(rd(GCC + GCC_PCIE_MDM_CLKREF) & 1) && !(rd(GCC + GCC_PCIE2_PHY_REFGEN) & 1));
        assert(rd(GCC + GCC_VOTE_PCIE_2) == (training_attempts ? 0u : VOTE_PIPE));
        value &= ~GDSC_POWER_ON;
    }
    if (addr == CONF + 4 && (value & BIT(2))) {
        assert(bar_restored && msi_restored);
    }
    regs[addr / 4] = value;
}

static void put(vm_offset_t base, uint32_t off, uint32_t value) { wr(base + off, value); }
static void put_mask(vm_offset_t base, uint32_t off, uint32_t clear, uint32_t set)
{
    wr(base + off, (rd(base + off) & ~clear) | set);
}
static int update(uint32_t addr, uint32_t clear, uint32_t set) { put_mask(addr, 0, clear, set); return 0; }
static int wait_bits(uint32_t addr, uint32_t mask, uint32_t value, unsigned tries)
{
    (void)tries;
    return (rd(addr) & mask) == value ? 0 : ETIMEDOUT;
}

static void pcie2_perst(unsigned high)
{
    assert(!high && pme_count == 1);
    if (!resets++) {
        assert(us - pme_at == (l23_ready ? 20000u : 100000u));
    }
    perst = true;
    trained = false;
}
static void pin_put(unsigned pin, uint32_t cfg, uint32_t value)
{
    assert(pin == PIN_PERST);
    (void)cfg;
    pcie2_perst(value);
}

static void hakios_munch_pcie2_l1ss_timer(vm_offset_t addr, bool on)
{
    assert(addr == PARF);
    if (on) {
        assert(msi_restored && (rd(CONF + 4) & BIT(2)));
        timer_on = true;
    } else {
        assert(!d3_at && (rd(CONF + 4) & BIT(2)));
        timer_off = true;
    }
}
static bool hakios_munch_pcie2_refgen(vm_offset_t addr, bool on)
{
    assert(addr == GCC && !on && !(rd(GCC + GCC_PCIE2_PHY_REFGEN) & 1));
    return true;
}
static bool hakios_munch_pcie2_vote(void)
{
    assert(!pcie2_host_clocked() && rd(GCC + GCC_VOTE_PCIE_2) == 0 && perst);
    return true;
}
static void hakios_munch_pcie2_link_config(vm_offset_t addr, uint32_t state[7], bool restore,
    uint32_t (*read_config)(vm_offset_t), void (*write_config)(vm_offset_t, uint32_t))
{
    assert(read_config == rd && write_config == wr);
    if (!restore) {
        assert(!d3_at && !(rd(CONF + 4) & BIT(2)));
        state[0] = addr;
    } else if (addr == DBI) {
        assert(state[0] == addr && trained && !d0_at);
        root_restored = true;
    } else {
        assert(state[0] == addr && root_restored && us - d0_at == 10000);
        endpoint_restored = true;
    }
}
#define pcie2_config_read rd
#define pcie2_config_write wr
static bool hakios_munch_pcie2_link_policy(uint32_t root[7], uint32_t endpoint[7])
{
    assert(root[0] == DBI && endpoint[0] == CONF && trained);
    return false;
}
static int clocks(bool android_pm)
{
    assert(android_pm && !pcie2_host_clocked() && perst && !rd(GCC + GCC_VOTE_PCIE_2));
    regs[(GCC + GCC_PCIE_2_GDSCR) / 4] = GDSC_POWER_ON;
    return 0;
}
static int link_train(unsigned timeout, bool resume, bool android_pm)
{
    assert(timeout == 100 && resume && android_pm && pcie2_host_clocked() && perst);
    training_attempts++;
    if (fail_training) {
        return ETIMEDOUT;
    }
    pcie2_perst_release_us = us;
    delay(16000);
    perst = false;
    trained = true;
    return 0;
}
static bool pcie2_up(bool keep_perst, bool resume, bool android_pm)
{
    assert(!keep_perst);
    if (clocks(android_pm) || link_train(100, resume, android_pm)) {
        return false;
    }
    return true;
}
static void iatu_config(unsigned region, unsigned type, uint32_t start, uint32_t end, uint32_t target)
{
    assert(!region && type == 4 && start == CONF && end == CONF + 0xfff && target == BIT(24) && trained);
}
static bool configure_bar(bool restore)
{
    assert(restore && endpoint_restored && rd(CONF + 0x10) == (MHI_BAR | 4));
    bar_restored = true;
    return true;
}
#define x55_configure_bar configure_bar
#define mhi_configure_bar configure_bar
static void modem_sid_setup(void) { assert(bar_restored); }
static bool msi_on(void) { assert(bar_restored); msi_restored = true; return true; }
static int pcie2_msi_enable(void) { return msi_on() ? 0 : EIO; }
"""


CHECKS = r"""
static void one_cycle(bool ready, bool d3_refused, bool train_fails)
{
    memset(regs, 0, sizeof(regs));
    l23_ready = ready;
    refuse_d3 = d3_refused;
    fail_training = train_fails;
    perst = timer_off = timer_on = root_restored = endpoint_restored = bar_restored = msi_restored = false;
    trained = true;
    us = 1;
    d3_at = pme_at = d0_at = 0;
    pme_count = resets = training_attempts = 0;
    regs[(CONF + 0x34) / 4] = 0x40;
    regs[(CONF + 0x40) / 4] = 1;
    regs[(CONF + 0x44) / 4] = 0x100;
    regs[(CONF + 4) / 4] = 6;
    regs[(DBI + 4) / 4] = 6;
    regs[(CONF + 0x10) / 4] = MHI_BAR | 4;
    regs[(GCC + GCC_PCIE_2_GDSCR) / 4] = GDSC_POWER_ON;
    regs[(GCC + GCC_VOTE_PCIE_2) / 4] = GCC_PCIE_2_VOTE_MASK;
    regs[(GCC + GCC_PCIE2_PHY_REFGEN) / 4] = 1;
    regs[(GCC + GCC_PCIE_MDM_CLKREF) / 4] = 1;
#if IMPL == 1
    assert(pcie2_pm_cycle(true) == (train_fails ? 0u : MHI_BAR));
#else
    assert(pcie2_pm_cycle(true) == (train_fails ? ETIMEDOUT : 0));
#endif
    assert(training_attempts == 1 && pme_count == 1);
    if (train_fails) {
        assert(perst && !pcie2_host_clocked() && !timer_on && !d0_at);
    } else {
        assert(timer_on && d0_at && trained && !perst);
    }
}

int main(void)
{
    one_cycle(true, false, false);
    one_cycle(false, false, false);
    one_cycle(false, true, false);
    one_cycle(false, false, true);
    return 0;
}
"""
