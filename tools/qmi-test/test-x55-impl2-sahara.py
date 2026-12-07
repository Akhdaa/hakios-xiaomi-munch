#!/usr/bin/env python3
"""Exercise the impl=2 Sahara dialogue over synthetic MHI transfers."""

import os
from pathlib import Path
import subprocess
import tempfile

from x55_pcie_pm_fixture import check_rc2_pm


def section(code, start, end):
    return code[code.index(start):code.index(end, code.index(start))]


def main():
    modem = Path(__file__).resolve().parents[2] / "devices/munch/drivers/modem"
    impl2 = (modem / "hakios.munch_pcie2.c").read_text()
    check_rc2_pm(impl2, 2)
    impl1 = (modem / "hakios.munch_x55.c").read_text()
    source = HARNESS + section(impl1, "enum { SAHARA_HELLO", "#define X55_BHI_MAX")
    source += section(impl1, "#define SAHARA_DUMP_ENTRIES", "static void\nsahara_packet(")
    source += section(impl2, "#define MHI_READY_MASK", "static uint32_t\nmhi_u32(")
    source += section(impl2, "static uint32_t\nmhi_u32(", "/*\n * A doorbell register")
    source += section(impl2, "static int\nmhi_enable_hw_events(", "/*\n * A channel is opened")
    source += section(impl2, "#define MHI_SAHARA_DUMP_US", "static bool\nmhi_amss_ready(")
    source += section(impl2, "static bool\nmhi_amss_ready(", "/*\n * One QMI request")
    source += section(impl2, "static int\nmhi_amss_resume(", "/* The QMI host sequence")
    source += section(impl2, "static bool\nmhi_link_up(", "static int\nmhi_relink(")
    source += section(impl2, "static int\nmhi_amss_doorbells(", "static int\nmhi_amss_start(")
    source += section(impl2, "static int\nmhi_done_cycle(", "static bool\nmhi_sbl_ready(")
    source += section(impl2, "static bool\nmhi_sbl_ready(", "/*\n * The PBL's boot interface")
    source += TESTS
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "sahara.c"
        executable = path.with_suffix("")
        path.write_text(source)
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-Wno-unused-function", "-Wno-unused-parameter", str(path), "-o",
                        str(executable)], check=True)
        subprocess.run([str(executable)], check=True)


HARNESS = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>

#define BIT(n) (1u << (n))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define NSEC_PER_MSEC 1000000ull
#define NSEC_PER_SEC 1000000000ull
#define MHI_PACKET 32768u
#define MHI_IMAGE_LIMIT (256u << 20)
#define CONF 0x1000u
#define DBI 0x2000u
#define MHI_BAR 0x3000u
#define PARF 0x4000u
#define BHI 0x3100u

static const char *mhi_stage;
static uint32_t mhi_bhi = BHI, mhi_bar_size = 0x1000;
static unsigned mhi_round, mhi_sahara_images;
static uint64_t mhi_sahara_bytes;
static bool pcie2_stopping, mhi_sahara_dump_active;
static unsigned mhi_sahara_dump_count;
static uint32_t munch_modem_impl2_dump = 1;
static uint32_t pcie2_done_cycle_on, pcie2_mission_cycle_on, pcie2_sahara_echo_mode;
static bool mhi_amss_event, mhi_mission_wake_held;
static bool auto_mission, event_on_amss, expect_mission_sfr;
static bool await_m3_wake_drop;
static uint64_t mhi_done_at;
static unsigned done_cycles, mission_cycles, m3_requests, polls, sfr_commands, wait_logs;
static bool link_down, fail_warm, fail_cold, fail_bhi_once, drop_after_done, syserr_after_done;
static unsigned warm_failures;
static uint8_t mhi_sahara_stream[MHI_PACKET], mhi_sahara_packet[256], mhi_chunk[MHI_PACKET];
static size_t mhi_sahara_pos, mhi_sahara_size;
static uint64_t clock_us, drop_at_us, amss_at_us;
static uint32_t execenv, warm_ee, warm_status, mhi_status;
static unsigned reloads, missions, relinks, cold_relinks, opened;
static unsigned mhi_handoff_recoveries;
static struct { const char *failure; bool done; } sahara;
#define MHI_CHANNELS 2
#define MHI_NER 6
static struct mhi_channel {
    bool tx_pending, rx_posted, rx_ready, db_mode;
    volatile uint32_t *ring;
} mhi_channels[MHI_CHANNELS];
static struct mhi_event_ring {
    const uint32_t *words;
    unsigned consumer, count, wp;
    uint64_t base;
} mhi_events[MHI_NER];
static uint32_t mhi_chdb = 0x300, mhi_erdb = 0x700;
static uint32_t mhi_erctx[MHI_NER * 11], mhi_cmdctx[11];
static uint64_t mhi_chctx_iova = 0x20100000, mhi_erctx_iova = 0x20101000;
static uint64_t mhi_cmdctx_iova = 0x20102000;
static uint32_t mhi_win_base = 0x20000000, mhi_win_stop = 0x23ffffff;
static uint32_t mmio[0xa8 / 4], mhi_ctrl;
static bool mhi_hw_events_ready, expect_ready_path, m0_requested, wake_asserted;
static unsigned event_rings, cmd_rings, channel_rings;

struct transfer {
    const void *data;
    size_t size;
    bool sends;
};

static struct transfer script[640];
static size_t step_count, step;
static char log_text[65536];
static size_t log_size;

static void hakios_tl(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int length = vsnprintf(log_text + log_size, sizeof(log_text) - log_size, format, args);
    va_end(args);
    assert(length >= 0 && (size_t)length < sizeof(log_text) - log_size);
    log_size += (size_t)length;
    if (strncmp(format, "pcie2: mission wait +", sizeof("pcie2: mission wait +") - 1) == 0) {
        wait_logs++;
    }
}

#define x55_say hakios_tl

static void delay(unsigned us)
{
    clock_us += us;
    if (drop_at_us && clock_us >= drop_at_us) {
        drop_at_us = 0;
        link_down = true;
    }
    if (amss_at_us && clock_us >= amss_at_us) {
        amss_at_us = 0;
        execenv = 2;
    }
}
static unsigned pcie2_pin_in(unsigned pin) { return pin == 3 && (execenv == 2 || clock_us < 100000); }
static uint64_t mhi_now_us(void) { return clock_us; }
static bool pcie2_host_clocked(void) { return true; }
static void mhi_done_trace(const char *step, uint32_t value)
{
    hakios_tl("handoff +%llu ms: %s %#x\n", (unsigned long long)((clock_us - mhi_done_at) / 1000), step, value);
}
static uint64_t x55_op_nanoseconds(void *ctx) { return clock_us * 1000; }
static void sahara_word_packet(uint32_t cmd, const uint32_t *words, uint32_t count)
{
    assert(!"impl=2 used the impl=1 Sahara channel");
}

static int mhi_fault(void) { return link_down || (mhi_status & 4) ? EIO : 0; }
static int mhi_poll(void)
{
    assert(wake_asserted);
    polls++;
    if (event_on_amss && execenv == 2) {
        mhi_amss_event = true;
    }
    mhi_channels[1].rx_ready = !drop_at_us && step < step_count && !script[step].sends;
    return mhi_fault();
}

static uint32_t rd(uint32_t reg)
{
    switch (reg) {
    case CONF: return link_down ? UINT32_MAX : 0x030617cb;
    case DBI + 0x80: return link_down ? 0 : 0x20000000u;
    case PARF + 0x1b0: return link_down ? 5 : 0x11;
    case MHI_BAR + 0x28: return BHI - MHI_BAR;
    case MHI_BAR + 0x38: return mhi_ctrl;
    case MHI_BAR + 0x48: return link_down ? UINT32_MAX : mhi_status;
    case BHI + 0x28: return link_down ? UINT32_MAX : execenv;
    case BHI + 0x2c: return 0;
    default:
        assert(reg >= MHI_BAR && reg < MHI_BAR + sizeof(mmio));
        return mmio[(reg - MHI_BAR) / 4];
    }
}

static void wr(uint32_t reg, uint32_t value)
{
    assert(reg >= MHI_BAR && reg < MHI_BAR + sizeof(mmio));
    mmio[(reg - MHI_BAR) / 4] = value;
}

static int update(uint32_t reg, uint32_t clear, uint32_t value)
{
    assert(reg == MHI_BAR + 0x38 && clear == 0xff00);
    if (value == 0x500) {
        assert(polls > 0 && execenv == 2 && wake_asserted && !sfr_commands && !mission_cycles);
        m3_requests++;
        await_m3_wake_drop = true;
        return 0;
    }
    assert(value == 0x200);
    assert(expect_ready_path ? event_rings == 4 && !wake_asserted : wake_asserted);
    m0_requested = true;
    mhi_status = 0x200;
    return 0;
}

static void mhi_publish(void) {}

static void mhi_doorbell(uint32_t offset, uint64_t value)
{
    if (offset == mhi_chdb + 127 * 8) {
        assert(value <= 1 && wake_asserted != (value == 1));
        assert(m0_requested || !expect_ready_path);
        wake_asserted = value == 1;
        if (!wake_asserted && await_m3_wake_drop) {
            assert(m3_requests == 1 && mission_cycles == 0);
            mhi_status = 0x500;
            await_m3_wake_drop = false;
        }
    } else if (offset == 0x70) {
        assert(wake_asserted && mhi_status == 0x200 && value == 0x20104010);
        cmd_rings++;
    } else {
        unsigned ring = (offset - mhi_erdb) / 8;
        assert(offset >= mhi_erdb && ring < MHI_NER);
        assert(!m0_requested || (wake_asserted && mhi_status == 0x200));
        assert(value == mhi_events[ring].base + mhi_events[ring].wp * 16);
        event_rings++;
    }
}

static void mhi_channel_doorbell(struct mhi_channel *channel)
{
    assert(wake_asserted && mhi_status == 0x200 && channel->db_mode);
    channel_rings++;
}

static int mhi_start_channel(unsigned slot, unsigned channel, unsigned ring)
{
    assert(slot < 2 && channel == 2 + slot && ring == 1);
    opened++;
    return 0;
}

static int mhi_send_timeout(struct mhi_channel *channel, const void *data, size_t size,
    unsigned timeout_ms)
{
    assert(channel == &mhi_channels[0] && timeout_ms <= 5000 && timeout_ms > 0);
    assert(step < step_count && script[step].sends && script[step].size == size);
    assert(memcmp(data, script[step].data, size) == 0);
    step++;
    return 0;
}

static int mhi_send(struct mhi_channel *channel, const void *data, size_t size)
{
    return mhi_send_timeout(channel, data, size, 5000);
}

static int mhi_receive(struct mhi_channel *channel, void *data, size_t *size, unsigned timeout_ms)
{
    assert(channel == &mhi_channels[1] && timeout_ms <= 200 && timeout_ms > 0);
    if (step == step_count || script[step].sends) {
        clock_us += (uint64_t)timeout_ms * 1000;
        return ETIMEDOUT;
    }
    struct transfer packet = script[step++];
    channel->rx_ready = false;
    if (packet.data == NULL) {
        link_down = true;
        return EIO;
    }
    assert(*size >= packet.size);
    *size = packet.size;
    memcpy(data, packet.data, packet.size);
    if (packet.size == 12 && ((const uint8_t *)packet.data)[0] == 6 &&
        ((const uint8_t *)packet.data)[8] == 1) {
        if (drop_after_done) {
            drop_after_done = false;
            link_down = true;
        }
        if (syserr_after_done) {
            syserr_after_done = false;
            mhi_status |= 4;
        }
        if (auto_mission && !amss_at_us && !drop_at_us && !mhi_fault()) {
            amss_at_us = clock_us + 3000;
        }
    }
    return 0;
}

static int mhi_sahara_read(uint64_t id, uint64_t offset, uint64_t length)
{
    assert((id == 40 || id == 6) && offset == 0 && length == 1);
    static uint8_t image = 0x5a;
    return mhi_send(&mhi_channels[0], &image, sizeof(image));
}

static int mhi_pool_setup(void)
{
    mhi_sahara_pos = mhi_sahara_size = 0;
    return 0;
}
static int mhi_contexts(void) { mhi_status = 0x200; wake_asserted = false; return 0; }
static struct { uint64_t iova; } mhi_pool = {0x20000000};
static uint64_t mhi_alloc(size_t length, size_t align)
{
    assert(length == 0x2000 && align == 4096);
    return 0x3000;
}
static uint32_t *mhi_words(uint64_t offset)
{
    static uint32_t buffer[0x2000 / sizeof(uint32_t)];

    assert(offset == 0x3000);
    return buffer;
}
static int mhi_command(uint64_t address, uint32_t size, uint32_t type, unsigned timeout)
{
    assert(address == mhi_pool.iova + 0x3000 && size == 0x1fff && type == (73u << 16) && timeout == 3000);
    assert(wake_asserted && mhi_status == 0x200);
    sfr_commands++;
    return 0;
}
static int pcie2_pm_cycle(bool mission)
{
    if (mission) {
        assert(!wake_asserted && !await_m3_wake_drop && mhi_status == 0x500 && m3_requests == 1 && !sfr_commands);
        mission_cycles++;
        delay(32000);
        return 0;
    }
    assert(clock_us == mhi_done_at && execenv == 1 && !link_down);
    done_cycles++;
    delay(32000);
    execenv = 2;
    return 0;
}
static bool PE_parse_boot_argn(const char *name, void *value, size_t size)
{
    (void)name; (void)value; (void)size;
    return false;
}
static int mhi_amss_start(bool resumed)
{
    if (resumed) {
        assert(mhi_status == 0x200 && wake_asserted && sfr_commands != 0);
    } else {
        assert(!expect_mission_sfr);
    }
    missions++;
    return drop_at_us ? EIO : 0;
}
static void modem_context_fsr(bool clear) {}
static int mhi_relink(bool cold)
{
    relinks++;
    cold_relinks += cold;
    if ((cold && fail_cold) || (!cold && (fail_warm || relinks <= warm_failures))) {
        return EIO;
    }
    link_down = false;
    execenv = cold ? 0 : warm_ee;
    mhi_status = cold ? 0x101 : warm_status;
    return 0;
}
static bool pcie2_bhi_try(void);
static void pcie2_mhi_sahara(uint32_t bhi);
"""

TESTS = r"""
static const uint32_t hello0[] = {1, 48, 2, 1, 256, 0, 0, 0, 0, 0, 0, 0};
static const uint32_t hello1[] = {1, 48, 2, 1, 256, 1, 0, 0, 0, 0, 0, 0};
static const uint32_t hello2[] = {1, 48, 2, 1, 256, 2, 0, 0, 0, 0, 0, 0};
static const uint32_t hello3[] = {1, 48, 2, 1, 256, 3, 0, 0, 0, 0, 0, 0};
static const uint32_t reply0[] = {2, 48, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0};
static const uint32_t reply1[] = {2, 48, 2, 1, 0, 1, 0, 0, 0, 0, 0, 0};
static const uint32_t reply2[] = {2, 48, 2, 1, 0, 2, 0, 0, 0, 0, 0, 0};
static const uint32_t reply3[] = {2, 48, 2, 1, 0, 3, 0, 0, 0, 0, 0, 0};
static const uint32_t ready[] = {11, 8}, switch_mode[] = {12, 12, 0};
static const uint32_t read40[] = {3, 20, 40, 0, 1}, end40[] = {4, 16, 40, 0};
static const uint32_t read6[] = {3, 20, 6, 0, 1}, end6[] = {4, 16, 6, 0};
static const uint8_t image[] = {0x5a};
static const uint32_t done[] = {5, 8}, more[] = {6, 12, 0}, complete[] = {6, 12, 1};
static const uint32_t reset[] = {7, 8}, reset_resp[] = {8, 8};

#define TX(packet) (script[step_count++] = (struct transfer){packet, sizeof(packet), true})
#define RX(packet) (script[step_count++] = (struct transfer){packet, sizeof(packet), false})

static bool pcie2_bhi_try(void)
{
    assert(execenv == 0);
    reloads++;
    if (fail_bhi_once) {
        fail_bhi_once = false;
        return false;
    }
    execenv = 1;
    warm_ee = 0;
    mhi_status = warm_status = 0x101;
    pcie2_mhi_sahara(BHI);
    return true;
}

static void fixture(void)
{
    step = step_count = log_size = 0;
    clock_us = 1;
    log_text[0] = '\0';
    mhi_sahara_dump_count = mhi_round = mhi_sahara_images = mhi_sahara_bytes = 0;
    reloads = missions = relinks = cold_relinks = opened = 0;
    drop_at_us = amss_at_us = 0;
    execenv = 1;
    link_down = fail_warm = fail_cold = drop_after_done = false;
    fail_bhi_once = syserr_after_done = false;
    warm_failures = 0;
    warm_ee = warm_status = mhi_status = mhi_ctrl = 0;
    memset(mhi_channels, 0, sizeof(mhi_channels));
    mhi_handoff_recoveries = 0;
    munch_modem_impl2_dump = 1;
    pcie2_done_cycle_on = pcie2_mission_cycle_on = pcie2_sahara_echo_mode = 0;
    done_cycles = mission_cycles = m3_requests = polls = sfr_commands = wait_logs = 0;
    auto_mission = true;
    event_on_amss = expect_mission_sfr = expect_ready_path = m0_requested = wake_asserted = false;
    mhi_mission_wake_held = mhi_hw_events_ready = false;
    await_m3_wake_drop = false;
    event_rings = cmd_rings = channel_rings = 0;
    memset(mmio, 0, sizeof(mmio));
    memset(mhi_cmdctx, 0, sizeof(mhi_cmdctx));
    wr(MHI_BAR + 0x18, mhi_chdb);
    wr(MHI_BAR + 0x20, mhi_erdb);
    for (unsigned e = 0; e < MHI_NER; e++) {
        mhi_events[e] = (struct mhi_event_ring) {
            .words = mhi_erctx, .base = 0x20110000 + e * 0x1000,
            .count = 32, .consumer = 3, .wp = 2,
        };
    }
}

static void image_list(const uint32_t *done_response)
{
    RX(hello0); TX(reply0);
    RX(read40); TX(image);
    RX(end40); TX(done);
    script[step_count++] = (struct transfer){done_response, sizeof(complete), false};
}

struct region32 { uint32_t pref, base, size; char desc[20], name[20]; };
struct region64 { uint64_t pref, base, size; char desc[20], name[20]; };

static void dump32(void)
{
    static const struct region32 table[] = {
        {0, 0x3000, 4, "", "RST_STAT.BIN"},
        {0, 0x4000, 8, "", "PMIC_PON.BIN"},
        {0, 0x10000000, 0x10000000, "", "DDRCS0.BIN"},
    };
    static const uint32_t announce[] = {9, 16, 0x2000, sizeof(table)};
    static const uint32_t read_table[] = {10, 16, 0x2000, sizeof(table)};
    static const uint32_t read_rst[] = {10, 16, 0x3000, 4};
    static const uint32_t read_pon[] = {10, 16, 0x4000, 8};
    static const uint32_t rst[] = {4};
    static const uint8_t pon[] = {0, 0, 0, 0, 0, 4, 0, 0x80};

    RX(hello2); TX(reply2);
    RX(announce); TX(read_table); RX(table);
    TX(read_rst); RX(rst);
    TX(read_pon); RX(pon);
    TX(reset);
}

static void dump64(void)
{
    static const struct region64 table[] = {
        {0, 0x100030000ull, 0x10000000, "", "DDRCS0.BIN"},
        {0, 0x100032000ull, 0x10000, "", "SMEM.BIN"},
    };
    static const uint32_t announce[] = {0x10, 24, 0x2000, 1, sizeof(table), 0};
    static const uint32_t read_table[] = {0x11, 24, 0x2000, 1, sizeof(table), 0};
    static const uint32_t read_header[] = {0x11, 24, 0x32000, 1, 208, 0};
    static const uint32_t read_toc[] = {0x11, 24, 0x33b20, 1, 16, 0};
    static const uint32_t read_reason[] = {0x11, 24, 0x34800, 1, 32, 0};
    static const uint32_t header[52] = {[23] = 11u << 16, [48] = 1, [49] = 0x3000, [50] = 0x1000};
    static const uint32_t toc[] = {1, 0x2800, 32, 0};
    static const char reason[32] = "modem watchdog privateword";

    RX(hello2); TX(reply2);
    RX(announce); TX(read_table);
    script[step_count++] = (struct transfer){table, 23, false};
    script[step_count++] = (struct transfer){(const uint8_t *)table + 23, sizeof(table) - 23, false};
    TX(read_header); RX(header);
    TX(read_toc); RX(toc);
    TX(read_reason); RX(reason);
    TX(reset);
}

static void dump_sdx55_smem(void)
{
    static const struct region32 table[] = {
        {0, 0x80000000, 0x10000000, "", "DDRCS0.BIN"},
    };
    static const uint32_t announce[] = {9, 16, 0x2000, sizeof(table)};
    static const uint32_t read_table[] = {10, 16, 0x2000, sizeof(table)};
    static const uint32_t read_header[] = {10, 16, 0x8fe40000, 208};
    static const uint32_t read_directory[] = {10, 16, 0x8feff000, 4096};
    static const uint32_t read_partition[] = {10, 16, 0x8fe41000, 32};
    static const uint32_t read_allocation[] = {10, 16, 0x8fe41020, 16};
    static const uint32_t read_reason[] = {10, 16, 0x8fe41030, 48};
    static const uint32_t header[52] = {[23] = 12u << 16, [48] = 1};
    static const uint32_t directory[1024] = {
        [0] = 0x434f5424, [1] = 1, [2] = 1, [8] = 0x1000, [9] = 0x2000, [11] = 0xfffefffe,
    };
    static const uint32_t partition[] = {0x54525024, 0xfffefffe, 0x2000, 0x60, 0x2000, 0, 0, 0};
    static const uint32_t allocation[] = {421u << 16 | 0xa5a5, 48, 0, 0};
    static const char reason[48] = "modem watchdog privateword 1234";

    RX(hello2); TX(reply2);
    RX(announce); TX(read_table); RX(table);
    TX(read_header); RX(header);
    TX(read_directory); RX(directory);
    TX(read_partition); RX(partition);
    TX(read_allocation); RX(allocation);
    TX(read_reason); RX(reason);
    TX(reset);
}

static void malformed_table(void)
{
    static const uint32_t announce[] = {9, 16, 0xfffffff0, 52};

    RX(hello2); TX(reply2);
    RX(announce);
    TX(reset);
}

static void dump_budget(void)
{
    static struct region32 table[17];
    static uint32_t reads[256][4];
    static const uint32_t announce[] = {9, 16, 0x2000, sizeof(table)};
    static const uint32_t read_table[] = {10, 16, 0x2000, sizeof(table)};
    static const uint8_t zero[4096];

    RX(hello2); TX(reply2);
    RX(announce); TX(read_table); RX(table);
    for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        table[i].base = 0x100000 + (i << 16);
        table[i].size = 1u << 16;
        strcpy(table[i].name, "SFR");
    }
    unsigned count = ((1u << 20) - sizeof(table)) / sizeof(zero);
    for (unsigned i = 0; i < count; i++) {
        reads[i][0] = 10;
        reads[i][1] = 16;
        reads[i][2] = 0x100000 + i * sizeof(zero);
        reads[i][3] = sizeof(zero);
        TX(reads[i]); RX(zero);
    }
    TX(reset);
}

static void assert_finished(unsigned dumps)
{
    assert(step == step_count && mhi_sahara_dump_count == dumps);
    if (mhi_sahara_images != 1 || mhi_sahara_bytes != 1 || mhi_round != 1) {
        fprintf(stderr, "%sround=%u images=%u bytes=%llu\n", log_text, mhi_round,
                mhi_sahara_images, (unsigned long long)mhi_sahara_bytes);
    }
    assert(mhi_sahara_images == 1 && mhi_sahara_bytes == 1 && mhi_round == 1);
    assert(!mhi_sahara_dump_active && !sahara.done && sahara_dump.phase == DUMP_IDLE);
    assert(strstr(log_text, "handoff +0 ms") && missions == 1);
}

static void amss_m0(bool ready)
{
    fixture();
    expect_ready_path = ready;
    mhi_status = ready ? 0x101 : 0x200;
    m0_requested = wake_asserted = mhi_hw_events_ready = false;
    event_rings = cmd_rings = channel_rings = 0;
    for (unsigned e = 0; e < MHI_NER; e++) {
        mhi_events[e] = (struct mhi_event_ring) {
            .words = mhi_erctx, .base = 0x20110000 + e * 0x1000,
            .count = 32, .consumer = e < 4 ? 3 : 0, .wp = e < 4 ? 2 : 0,
        };
    }
    memset(mmio, 0, sizeof(mmio));
    if (!ready) {
        wr(MHI_BAR + 0x58, (uint32_t)mhi_chctx_iova);
        wr(MHI_BAR + 0x60, (uint32_t)mhi_erctx_iova);
        wr(MHI_BAR + 0x68, (uint32_t)mhi_cmdctx_iova);
        wr(MHI_BAR + 0x80, mhi_win_base);
        wr(MHI_BAR + 0x88, mhi_win_stop);
        wr(MHI_BAR + 0x98, mhi_win_base);
        wr(MHI_BAR + 0xa0, mhi_win_stop);
        wr(MHI_BAR + 0x10, MHI_NER << 16);
    }
    mhi_set64(mhi_cmdctx, 7, 0x20104000);
    mhi_set64(mhi_cmdctx, 9, 0x20104010);
    mhi_channels[0].ring = mhi_cmdctx;
    mhi_channels[0].tx_pending = true;

    if (ready) {
        mhi_ctrl = 2;
        assert(mhi_amss_resume(true) == EIO && !m0_requested && !event_rings && !wake_asserted);
        mhi_ctrl = 0;
    }
    assert(mhi_amss_resume(true) == 0 && !wake_asserted && mhi_hw_events_ready);
    assert(m0_requested == ready && event_rings == (ready ? 10 : 6));
    assert(cmd_rings == 1 && channel_rings == 1);
    assert(rd(MHI_BAR + 0x58) == mhi_chctx_iova && rd(MHI_BAR + 0xa0) == mhi_win_stop);
    for (unsigned e = 0; e < 4; e++) {
        assert(mhi_events[e].consumer == 3 && mhi_events[e].wp == 2);
    }
}

static void continuation_hello_modes(bool echo)
{
    fixture();
    pcie2_sahara_echo_mode = echo;
    image_list(more);
    RX(hello3);
    if (echo) {
        TX(reply3); RX(ready); TX(switch_mode); RX(hello0);
    }
    TX(reply0);
    RX(read40); TX(image); RX(end40); TX(done); RX(more);
    RX(hello1);
    if (echo) {
        TX(reply1);
    } else {
        TX(reply0);
    }
    RX(read6); TX(image); RX(end6); TX(done); RX(complete);
    pcie2_mhi_sahara(BHI);
    assert(step == step_count && mhi_sahara_images == 3 && missions == 1);
}

static void mission_sequence(const uint32_t *response, bool cycle, bool by_event, bool ready)
{
    fixture();
    auto_mission = false;
    pcie2_mission_cycle_on = cycle;
    event_on_amss = by_event;
    expect_mission_sfr = ready;
    if (ready) {
        amss_at_us = 42001;
    } else {
        fail_warm = fail_cold = true;
    }
    RX(hello0); TX(reply0); RX(read6); TX(image); RX(end6); TX(done);
    script[step_count++] = (struct transfer){response, sizeof(complete), false};
    pcie2_mhi_sahara(BHI);
    assert(step == step_count && !wake_asserted);
    if (ready) {
        assert(polls == 43 && missions == 1 && sfr_commands == 1 && !relinks && !reloads && !done_cycles);
        assert(mission_cycles == (unsigned)cycle && m3_requests == (unsigned)cycle);
        assert(strstr(log_text, by_event ? "mission AMSS event" : "mission AMSS register confirmed"));
    } else {
        assert(polls == 10001 && wait_logs == 101 && !missions && !sfr_commands && !mission_cycles && !m3_requests);
        assert(relinks == 4 && cold_relinks == 1 && mhi_handoff_recoveries == 1);
        assert(strstr(log_text, "mission wait timed out after 10000 ms"));
    }
}

int main(void)
{
    fixture();
    dump64();
    RX(reset_resp);
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert_finished(1);
    assert(opened == 2 && relinks == 0 && reloads == 0);
    assert(strstr(log_text, "crash reason: modem watchdog"));
    assert(!strstr(log_text, "privateword"));

    fixture();
    image_list(more);
    dump32();
    RX(reset_resp);
    script[step_count++] = (struct transfer){NULL, 0, false};
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert_finished(1);
    assert(opened == 4 && relinks == 2 && cold_relinks == 1 && reloads == 1);
    assert(strstr(log_text, "PMIC_WD") && strstr(log_text, "RST_STAT matches"));
    assert(!strstr(log_text, "00 00 00") && !strstr(log_text, "DDRCS0.BIN"));

    fixture();
    fail_warm = true;
    dump32();
    script[step_count++] = (struct transfer){NULL, 0, false};
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert_finished(1);
    assert(relinks == 4 && cold_relinks == 1 && reloads == 1);

    fixture();
    warm_ee = 1;
    warm_status = 0x201;
    dump32();
    script[step_count++] = (struct transfer){NULL, 0, false};
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert_finished(1);
    assert(relinks == 4 && cold_relinks == 1 && reloads == 1);

    fixture();
    warm_ee = 1;
    warm_status = 0x101;
    dump32();
    script[step_count++] = (struct transfer){NULL, 0, false};
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert_finished(1);
    assert(relinks == 1 && cold_relinks == 0 && reloads == 0 && opened == 4);

    fixture();
    dump32();
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert_finished(1);
    assert(opened == 2);

    fixture();
    dump32();
    RX(reset_resp);
    image_list(more);
    dump64();
    RX(reset_resp);
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert_finished(2);

    fixture();
    dump32(); RX(reset_resp);
    dump32(); RX(reset_resp);
    RX(hello2);
    pcie2_mhi_sahara(BHI);
    assert(step == step_count && mhi_sahara_dump_count == 2);
    assert(reloads == 0 && !strstr(log_text, "handoff +0 ms") && strstr(log_text, "reset limit reached"));

    fixture();
    malformed_table();
    RX(reset_resp);
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert_finished(1);
    assert(strstr(log_text, "memory debug ended"));

    fixture();
    RX(hello2); TX(reply2);
    TX(reset); RX(reset_resp);
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert_finished(1);
    assert(clock_us == MHI_SAHARA_DUMP_US + 3001);

    fixture();
    dump_budget();
    RX(reset_resp);
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert_finished(1);
    assert(strstr(log_text, "read budget reached"));

    fixture();
    RX(hello3); TX(reply3); RX(ready); TX(switch_mode);
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert_finished(0);

    fixture();
    munch_modem_impl2_dump = 0;
    RX(hello2); TX(reply0);
    RX(read40); TX(image);
    RX(end40); TX(done); RX(complete);
    pcie2_mhi_sahara(BHI);
    assert_finished(0);

    fixture();
    warm_ee = 2;
    warm_status = 0x200;
    warm_failures = 1;
    image_list(more);
    script[step_count++] = (struct transfer){NULL, 0, false};
    pcie2_mhi_sahara(BHI);
    assert(step == step_count && missions == 1 && relinks == 2 && cold_relinks == 0);
    assert(strstr(log_text, "after the relink (BHI_EXECENV 2)"));

    fixture();
    amss_at_us = 30000;
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert(step == step_count && missions == 1 && relinks == 0 && clock_us == 30001);
    assert(strstr(log_text, "mission AMSS register confirmed"));
    assert(done_cycles == 0);

    fixture();
    pcie2_done_cycle_on = 1;
    dump32(); RX(reset_resp);
    image_list(more);
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert(step == step_count && done_cycles == 1 && missions == 1);
    assert(relinks == 0 && reloads == 0 && clock_us == mhi_done_at + 32000);
    assert(mhi_sahara_dump_count == 1 && strstr(log_text, "AMSS ready for mission channels"));

    fixture();
    amss_at_us = 30000;
    drop_at_us = 2600000;
    image_list(complete);
    dump32(); RX(reset_resp);
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert(step == step_count && missions == 2 && relinks == 1 && reloads == 1);
    assert(mhi_sahara_dump_count == 1);

    fixture();
    drop_at_us = 40000;
    warm_ee = 0;
    image_list(complete);
    dump_sdx55_smem(); RX(reset_resp);
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert_finished(1);
    assert(relinks == 1 && cold_relinks == 0 && reloads == 1);
    assert(strstr(log_text, "SMEM MSS0 reason read"));
    assert(strstr(log_text, "crash reason: modem watchdog"));
    assert(!strstr(log_text, "privateword") && !strstr(log_text, "1234"));

    fixture();
    syserr_after_done = fail_bhi_once = true;
    image_list(complete);
    dump32(); RX(reset_resp);
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert_finished(1);
    assert(relinks == 2 && cold_relinks == 1 && reloads == 2);
    assert(strstr(log_text, "warm PBL did not start SBL"));

    fixture();
    drop_after_done = fail_warm = fail_cold = true;
    image_list(complete);
    pcie2_mhi_sahara(BHI);
    assert(step == step_count && missions == 0 && reloads == 0);
    assert(relinks == 4 && cold_relinks == 1 && clock_us == 400001);

    continuation_hello_modes(false);
    continuation_hello_modes(true);
    mission_sequence(more, true, true, true);
    mission_sequence(complete, true, false, true);
    mission_sequence(complete, false, true, true);
    mission_sequence(more, true, false, false);
    amss_m0(false);
    amss_m0(true);

    puts("impl=2 Sahara: handoff, relink, M0, dump masking and limits, command mode, and opt-out passed");
    return 0;
}
"""

if __name__ == "__main__":
    main()
