#!/usr/bin/env python3
"""Exercise Munch's Sahara dispatcher with synthetic MHI command frames."""

# Covers the SDX55 protocol used by dekefake/hackios-op8pro and
# JopangJovan/hackios-xnu-kernel-umi, with Munch's strict manifest profile.
# printlndarling/hakios-thyme is credited for Munch's mission-side dual SIM.
import os
from pathlib import Path
import subprocess
import tempfile

from x55_pcie_pm_fixture import check_rc2_pm


def main():
    root = Path(__file__).resolve().parents[2]
    code = (root / "devices/munch/drivers/modem/hakios.munch_x55.c").read_text()
    commands = code[code.index("enum { SAHARA_HELLO"):code.index("#define SAHARA_MAP_MAX")]
    queue = code[code.index("#define SAHARA_QUEUE"):code.index("static void\nx55_op_receive(")]
    shared = code[code.index("static struct {\n\tuint32_t served_images;"):
                  code.index("static int\nsahara_send")]
    boot = code[code.index("#define SAHARA_DUMP_ENTRIES"):
                code.index("/*\n * The X55, in its boot ROM")]
    boot = boot.replace('__asm__ volatile ("dmb ish" ::: "memory");', "(void)0;")
    begin, end = boot.index("static void\nx55_done_m3("), boot.index("static bool\nx55_done_handoff(")
    boot = boot[:begin] + boot[end:]
    boot += code[code.index("static bool\nx55_mission_m0("):
                 code.index("\nconst char *\nhakios_munch_x55_sahara(")]
    boot += code[code.index("static uint8_t *sfr;"):
                 code.index("static void\nx55_sfr_say(")]
    modem = (root / "devices/munch/drivers/modem/hakios.munch_modem.c").read_text()
    check_rc2_pm(modem, 1)
    retry = modem[modem.index("#define X55_RESTART_SETTLE_MS"):
                  modem.index("static void\nmodem_thread(")]
    includes = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdarg.h>
typedef uintptr_t vm_offset_t;
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define NSEC_PER_MSEC 1000000ull
#define NSEC_PER_SEC 1000000000ull
"""
    harness = r"""
static bool manifest_enabled = true;
static bool sahara_dump_enabled;
static bool x55_mission_wait_enabled;
static bool x55_done_cycle_enabled;
static bool m3_wake_held, m3_timeout;
static bool x55_mission_cycle_enabled, x55_mission_l0, x55_sim_profile;
bool hakios_munch_modem_mission_l0(void) { assert(0); return false; }
static uint32_t x55_sahara_echo_mode;
static unsigned wake_votes, wake_drops, mission_reports, mission_steps;
static uint32_t sent_cmd, sent_mode, read_id, sent_words[4], sent_count;
static char reason_log[256];
static char dump_log[32768];
static size_t dump_log_length;
#define bzero(p, n) memset(p, 0, n)
static void x55_say(const char *format, ...)
{
    const char *prefix = "munch-x55: sahara: crash reason:";
    va_list args;

    va_start(args, format);
    int size = vsnprintf(dump_log + dump_log_length, sizeof(dump_log) - dump_log_length, format, args);
    va_end(args);
    assert(size >= 0 && (size_t)size < sizeof(dump_log) - dump_log_length);
    dump_log_length += (size_t)size;
    if (strncmp(format, prefix, strlen(prefix)) == 0) {
        va_start(args, format);
        vsnprintf(reason_log, sizeof(reason_log), format, args);
        va_end(args);
    }
}
static void hakios_munch_modem_progress(const char *format, ...);
static void sahara_word_packet(uint32_t cmd, const uint32_t *words, uint32_t count)
{
    sent_cmd = cmd;
    if (cmd == SAHARA_HELLO_RESP) {
        assert(count == 10 && words[2] == 0);
        sent_mode = words[3];
    } else if (cmd == SAHARA_CMD_SWITCH_MODE) {
        assert(count == 1);
        sent_mode = words[0];
    } else if (cmd == SAHARA_MEM_READ || cmd == SAHARA_64BIT_MEM_READ) {
        assert(count <= 4);
        sent_count = count;
        memcpy(sent_words, words, count * sizeof(*words));
    }
}
static void sahara_read_data(uint32_t id, uint64_t offset, uint64_t size)
{
    assert(offset == 0 && size > 0);
    read_id = id;
    sahara.active_name = "image";
    sahara.active_id = id;
}

enum { MHI_REG_BHIOFF = 0x28, MHI_REG_MHISTATUS = 0x48, MHI_STATUS_SYSERR = 4, HK_MHI_STATE_SYS_ERR = 0xff,
       HK_MHI_STATE_M0 = 2, HK_MHI_STATE_M3 = 5,
       MHI_REG_CCABAP = 0x58, MHI_REG_ECABAP = 0x60, MHI_REG_CRCBAP = 0x68,
       HK_MHI_EE_PBL = 0, HK_MHI_EE_SBL = 1, HK_MHI_EE_AMSS = 2, HK_MHI_EE_RDDM = 3 };
static void mhi_lock(void *unused) { (void)unused; }
static const struct mock_mhi_ops { void (*lock)(void *), (*unlock)(void *); } mock_ops = {mhi_lock, mhi_lock};
static struct hk_mhi {
    uint32_t ee, bhi, state;
    uint64_t serviced, channel_contexts_address, event_contexts_address, command_context_address;
    bool failed, powered, amss_event;
    const struct mock_mhi_ops *ops;
    void *context;
    struct { unsigned timeout_ms; } config;
} x55_mhi;
static bool mhi_wake_vote(struct hk_mhi *h) { assert(h->powered); wake_votes++; return true; }
static void hk_mhi_wake_put(struct hk_mhi *h) { assert(h->powered); wake_drops++; }
static uint32_t device_state(struct hk_mhi *h) { return h->state; }
static uint32_t rd(struct hk_mhi *h, unsigned reg) { (void)h; (void)reg; return 0; }
static void publish_mhi_contexts(struct hk_mhi *h) { (void)h; assert(0); }
static bool PE_parse_boot_argn(const char *name, void *value, size_t size)
{
    if (m3_wake_held && strcmp(name, "munch_modem_m3_nowake") == 0) {
        assert(size == sizeof(uint32_t));
        *(uint32_t *)value = 0;
        return true;
    }
    return false;
}
static int wait_for(struct hk_mhi *h, bool (*condition)(struct hk_mhi *), unsigned ms)
{
    (void)ms;
    return condition(h) ? 0 : ETIMEDOUT;
}
static int hk_mhi_suspend(struct hk_mhi *h)
{
    assert(mission_steps++ == 0 && h->amss_event && wake_votes == 1 && h->serviced != 0);
    if (m3_timeout) {
        return ETIMEDOUT;
    }
    h->state = HK_MHI_STATE_M3;
    return 0;
}
static int hk_mhi_suspend_nowake(struct hk_mhi *h)
{
    assert(mission_steps++ == 0 && h->amss_event && wake_drops == 1 && h->serviced != 0);
    if (m3_timeout) {
        return ETIMEDOUT;
    }
    h->state = HK_MHI_STATE_M3;
    return 0;
}
static int hk_mhi_resume(struct hk_mhi *h)
{
    assert(mission_steps++ == 2 && wake_votes == 2 && wake_drops == 1);
    h->state = HK_MHI_STATE_M0;
    return 0;
}
static uint8_t *x55_op_alloc(void *context, size_t size, size_t align, uint64_t *iova)
{
    static uint8_t buffer[0x2000];
    (void)context;
    assert(size == sizeof(buffer) && align == 4096);
    *iova = 0x2000;
    return buffer;
}
static int hk_mhi_sfr_config(struct hk_mhi *h, uint64_t iova, uint32_t length)
{
    assert(mission_steps++ == (x55_mission_cycle_enabled ? 3u : 0u));
    assert(h->state == HK_MHI_STATE_M0 && h->powered && iova == 0x2000 && length == 0x2000);
    return 0;
}
static int hk_mhi_start_mission(struct hk_mhi *h)
{
    assert(mission_steps++ == (x55_mission_cycle_enabled ? 4u : 1u));
    assert(h->state == HK_MHI_STATE_M0);
    return 0;
}

static uint64_t clock_ms, fault_ms, amss_at, amss_event_at;
static uint32_t bar_status, ee, fault_bar, fault_status, fault_ee;
static vm_offset_t x55_bar;
static bool x55_up;
static uint64_t gpio_at;
static int new_pins;
static void hakios_munch_modem_watch_stage(const char *stage);
static int hk_mhi_power_up(struct hk_mhi *mhi, bool mission_only);
static int hk_mhi_after_done(struct hk_mhi *mhi);
static void x55_done_m3(void);
struct frame { uint64_t ms; uint32_t words[12]; };
static const struct frame *frames;
static size_t frame_count, frame_index;

static uint32_t x55_op_read(void *context, unsigned offset)
{
    (void)context;
    if (offset == 0) {
        return clock_ms >= fault_ms ? fault_bar : 0;
    }
    if (offset == MHI_REG_BHIOFF) {
        return 1;
    }
    assert(offset == MHI_REG_MHISTATUS);
    return clock_ms >= fault_ms ? fault_status : bar_status;
}
static uint32_t device_ee(struct hk_mhi *mhi)
{
    (void)mhi;
    if (clock_ms >= amss_at && clock_ms < fault_ms) {
        return HK_MHI_EE_AMSS;
    }
    return clock_ms >= fault_ms ? fault_ee : ee;
}
static void hk_mhi_interrupt(struct hk_mhi *mhi, int vector)
{
    assert(vector == -1);
    mhi->ee = device_ee(mhi);
    mhi->serviced++;
    if (clock_ms >= amss_event_at) {
        mhi->amss_event = true;
    }
    while (frame_index < frame_count && frames[frame_index].ms <= clock_ms) {
        const uint32_t *words = frames[frame_index++].words;
        unsigned slot = sahara_in.head++ % SAHARA_QUEUE;

        assert(words[1] <= sizeof(sahara_in.data[slot]));
        memcpy(sahara_in.data[slot], words, words[1]);
        sahara_in.length[slot] = words[1];
        sahara_in.channel[slot] = 3;
    }
}
static uint64_t x55_op_nanoseconds(void *context)
{
    (void)context;
    return clock_ms * NSEC_PER_MSEC;
}
static void x55_poll_pause(unsigned ms)
{
    clock_ms += ms;
}
static int hakios_munch_modem_sample_inputs(void)
{
    return clock_ms >= gpio_at ? new_pins : 0;
}
static void hk_mhi_power_down(struct hk_mhi *mhi)
{
    assert(!x55_up);
    mhi->powered = mhi->failed = false;
}
static void reset_boot(void)
{
    memset(&sahara, 0, sizeof(sahara));
    memset(&sahara_in, 0, sizeof(sahara_in));
    dump_log_length = 0;
    dump_log[0] = reason_log[0] = '\0';
    x55_mhi = (struct hk_mhi){.ee = HK_MHI_EE_SBL, .bhi = 1, .state = HK_MHI_STATE_M0, .powered = true, .ops = &mock_ops};
    x55_up = true;
    x55_done_cycle_enabled = false;
    m3_wake_held = m3_timeout = false;
    x55_sahara_echo_mode = 1;
    wake_votes = wake_drops = mission_reports = mission_steps = 0;
    ee = fault_ee = HK_MHI_EE_SBL;
    bar_status = fault_bar = fault_status = 0;
    frames = NULL;
    clock_ms = frame_count = frame_index = 0;
    fault_ms = amss_at = amss_event_at = UINT64_MAX;
    gpio_at = UINT64_MAX;
}
"""
    retry_harness = r"""
#define X55_PCIE_BOOT_ATTEMPTS 3
static unsigned starts, power_ons, stops, releases, settles, attempt_log, success_at;
static bool run94_attempt2, run96_attempts;
static const char *const reasons[] = {
    "PCIe link lost (BAR reads all ones)", "MHI SYS_ERROR", "Sahara ended without mission"
};
static void hakios_munch_modem_progress(const char *format, ...)
{
    unsigned attempt, limit;
    char message[160], expected[160];
    va_list args;

    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    if (strncmp(message, "mission wait +", sizeof("mission wait +") - 1) == 0) {
        mission_reports++;
    }
    if (sscanf(message, "X55 power-up attempt %u/%u, previous:", &attempt, &limit) != 2 ||
        strstr(message, ", previous: ") == NULL) {
        return;
    }
    assert(attempt == ++attempt_log && limit == X55_PCIE_BOOT_ATTEMPTS);
    snprintf(expected, sizeof(expected), ", previous: %s", attempt == 1 ? "initial boot" :
        run96_attempts ? "Sahara boot memory debug" : reasons[attempt - 2]);
    assert(strstr(message, expected) != NULL);
}
static void hakios_munch_modem_watch_stage(const char *stage) { (void)stage; }
static bool modem_prepare_online(void) { return true; }
static bool power_on(void) { power_ons++; return true; }
static bool pcie2_up(bool keep_perst, bool resume, bool android_pm)
{
    assert(!keep_perst && !resume && !android_pm);
    assert(starts == stops && stops == releases && releases == settles);
    starts++;
    return true;
}
static bool x55_registers(void) { return true; }
static const char *run94_boot(unsigned window, uint64_t fault_at, uint32_t bar, uint32_t status,
    bool done_response);
static const char *run96_boot(bool *boot_complete);
static const char *sbl_load(const uint8_t *sbl, uint64_t size, bool manifest, bool *boot_complete)
{
    assert(sbl && size && manifest);
    if (run96_attempts) {
        return run96_boot(boot_complete);
    }
    if (run94_attempt2 && starts == 2) {
        assert(run94_boot(10, 10763, UINT32_MAX, 0, true) == NULL);
        assert(sahara.restart);
        *boot_complete = sahara.images_complete;
        return "PCIe relink did not return EE AMSS";
    }
    return starts == success_at ? NULL : reasons[starts - 1];
}
static bool modem_down(bool leaving, bool retry)
{
    assert(!leaving && starts == ++stops);
    assert(retry == (starts < X55_PCIE_BOOT_ATTEMPTS));
    return true;
}
static void hakios_munch_x55_boot_dma_release(void) { assert(stops == ++releases); }
static void delay_for_interval(unsigned ms, uint64_t unit)
{
    assert(ms == 500 && unit == NSEC_PER_MSEC && releases == ++settles);
}
"""
    tests = r"""
static void feed(const uint32_t *words, size_t size)
{
    sent_cmd = read_id = 0;
    sahara_packet((const uint8_t *)words, (uint32_t)size);
}

static void hello_answer(uint32_t mode, uint32_t answer)
{
    const uint32_t packet[] = {SAHARA_HELLO, 48, 2, 1, 1024, mode, 0, 0, 0, 0, 0, 0};

    feed(packet, sizeof(packet));
    assert(sent_cmd == SAHARA_HELLO_RESP && sent_mode == answer && !sahara.done);
}

static void hello(uint32_t mode)
{
    hello_answer(mode, mode);
}

static void memory_debug(bool wide)
{
    const uint32_t announce32[] = {SAHARA_MEM_DEBUG, 16, 0x1000, 4 * 52};
    const uint32_t announce64[] = {SAHARA_64BIT_MEM_DEBUG, 24, 0x1000, 1, 4 * 64, 0};
    const uint32_t ack[] = {SAHARA_RESET_RESP, 8};
    const char payload[] = "fatal APN password=secret\n"
        "ssr:AP:remotefs_sahara.c:1234567 watchdog 1.2.3.4 2001:db8::5 unlabeled-private-text";
    uint8_t table[4 * 64] = {0};
    uint32_t stride = wide ? 64 : 52;
    uint32_t word = wide ? 8 : 4;
    const char *names[] = {"err_log", "DDR", "SFR", "big_err"};
    const uint32_t sizes[] = {10, 4096, 4097, 65537};
    uint32_t read = wide ? SAHARA_64BIT_MEM_READ : SAHARA_MEM_READ;

    reset_boot();
    sahara_dump_enabled = true;
    reason_log[0] = 0;
    hello(2);
    feed(wide ? announce64 : announce32, wide ? sizeof(announce64) : sizeof(announce32));
    assert(sent_cmd == read && !sahara.done);
    assert(sent_count == (wide ? 4u : 2u) && sent_words[0] == 0x1000);
    assert(wide ? sent_words[1] == 1 && sent_words[2] == 4 * stride : sent_words[1] == 4 * stride);
    for (unsigned i = 0; i < 4; i++) {
        uint32_t address = 0x2000 + i * 0x10000;
        uint32_t high = 2;
        uint8_t *entry = table + i * stride;

        memcpy(entry + word, &address, 4);
        if (wide) {
            memcpy(entry + word + 4, &high, 4);
        }
        memcpy(entry + 2 * word, &sizes[i], 4);
        memcpy(entry + 3 * word + 20, names[i], strlen(names[i]));
    }
    sahara_packet(table, 7);
    sahara_packet(table + 7, 4 * stride - 7);
    assert(sent_cmd == read && sent_words[0] == 0x22000);
    assert(wide ? sent_words[1] == 2 && sent_words[2] == 4096 : sent_words[1] == 4096);
    uint8_t data[4096] = {0};
    sahara_packet(data, 0);
    assert(sent_cmd == read && !sahara.done);
    memcpy(data + sizeof(data) - sizeof(payload) + 1, payload, sizeof(payload) - 1);
    sahara_packet(data, sizeof(data));
    assert(sent_cmd == read && sent_words[0] == 0x23000);
    const uint8_t terminator = 0;
    sahara_packet(&terminator, sizeof(terminator));
    assert(sent_cmd == read && sent_words[0] == 0x2000);
    sahara_packet(data, 10);
    assert(sent_cmd == SAHARA_RESET && !sahara.done);
    assert(strstr(reason_log, "remotefs_sahara.c:******* watchdog") && !strstr(reason_log, "secret"));
    assert(!strstr(reason_log, "1.2.3.4") && !strstr(reason_log, "2001:db8::5"));
    assert(!strstr(reason_log, "unlabeled-private-text"));
    feed(ack, sizeof(ack));
    assert(sahara.done && strcmp(sahara.failure, "Sahara boot memory debug") == 0);
    assert(strcmp(sahara_boot_packets(60, 10, false), "Sahara boot memory debug") == 0);
    assert(sahara_dump.phase == DUMP_IDLE && sahara_dump.reason[0] == 0);
    sahara_dump_enabled = false;
}

enum dump_fixture {
    SMEM_VALID, SMEM_NO_HINT, SMEM_CONFLICT, SMEM_BAD_ITEM, SMEM_NO_EXTENT, SMEM_PRIVATE,
    SMEM_PARTITION, SMEM_PARTITION_CACHED, SMEM_BAD_PARTITION
};

static void memory_debug_reset_cause(enum dump_fixture fixture)
{
    enum { DDR_BASE = 0x80000000u, DDR_SIZE = 0x10000000, SMEM = 0x89ab0000u,
           SMEM_TOC = 208 + 421 * 16, SMEM_ITEM = 0x2200, SCRIPT_SIZE = 0x898,
           SMEM_EXTENT = 0x8000, PART = 0x1000, PART_SIZE = 0x5000 };
    const bool partition = fixture >= SMEM_PARTITION;
    const bool cached = fixture == SMEM_PARTITION_CACHED;
    const unsigned entries = fixture == SMEM_VALID || cached ? 11 : 10;
    const uint32_t announce[] = {SAHARA_MEM_DEBUG, 16, 0x1000, entries * 52};
    const uint32_t ack[] = {SAHARA_RESET_RESP, 8};
    const uint32_t header[52] = {[23] = (fixture == SMEM_NO_EXTENT || partition ? 12u : 11u) << 16,
                                 [48] = 1, [49] = 0x2300, [50] = 0x1000};
    const uint32_t toc[] = {1, fixture == SMEM_BAD_ITEM ? DDR_SIZE - 8 : SMEM_ITEM, 128, 0};
    const uint32_t directory[1024] = {0x434f5424, 1, 1, [8] = PART,
                                     fixture == SMEM_BAD_PARTITION ? SMEM_EXTENT : PART_SIZE,
                                     0, 0xfffefffe, 32};
    const uint32_t part[] = {0x54525024, 0xfffefffe, PART_SIZE, cached ? 32 : 208,
                             cached ? PART_SIZE - 160 : PART_SIZE, 0, 0, 0};
    const uint32_t alloc1[] = {(19u << 16) | 0xa5a5, 16, 0, 0};
    const uint32_t alloc2[] = {(421u << 16) | 0xa5a5, 128, 0, 0};
    const char reason[128] = "SSR: modem_main.c:1234567 watchdog bite after start unlabeled-private-tail";
    const char private_reason[128] = "SSR: SMS payload short-private-message";
    const uint8_t rst[] = {0x06, 0, 0, 0};
    const uint8_t pon[] = {0x80, 0, 1, 0, 0, 0x06, 0, 0x80};
    const uint8_t history[0xcc] = {0x12, 0x34};
    const uint8_t fsm[] = {0x9a, 0xbc, 0xde, 0xf0};
    const char pbus[0x400] = "\001PBUS watchdog bark 12345678 unlabeled-private-tail 02:12:23:34:45:56\n"
        "SMS short-private-message\n";
    char script[SCRIPT_SIZE] = "Data.LOAD.Binary DDRCS0.BIN A:0x80000000 /NoClear\r\n; 0x012abcde\n";
    const char *hint = "&SMEM_BASE=A:0x89ab0000\n";
    const char *names[] = {"OCIMEM.BIN", "PMIC_PON.BIN", "PMON_HIS.BIN", "PBUS_LOG.BIN",
        "RST_STAT.BIN", "FSM_STS.BIN", "FSM_CTRL.BIN", "DDRCS0.BIN", "load.cmm", "reason-in-ddr",
        cached ? "SMEM.BIN" : "err_log"};
    const uint32_t addrs[] = {0x14800000, 0x8fdbb008, 0x8fdbb010, 0x8fdbb0e0, 0x8fdbb000,
        0x14857d48, 0x14857d4c, DDR_BASE, 0x8fd05c78, DDR_BASE + 0x1000, cached ? SMEM : 0x20000000};
    const uint32_t sizes[] = {65536, sizeof(pon), sizeof(history), sizeof(pbus), sizeof(rst),
        sizeof(fsm), sizeof(fsm), DDR_SIZE, sizeof(script), 32, cached ? SMEM_EXTENT : 65536};
    const void *payloads[] = {NULL, pon, history, pbus, rst, fsm, fsm, NULL, script, NULL};
    uint8_t table[11][52] = {{0}};
    unsigned regions = 0, smem_reads = 0, ddr_bytes = 0;

    if (fixture != SMEM_NO_HINT && !cached) {
        strcat(script, partition ? "D.LOAD.Binary \"SMEM.BIN\" A:0x89ab0000 /NoClear\n" : hint);
    }
    if (fixture == SMEM_CONFLICT) {
        strcat(script, "&SMEM_BASE=0x89ac0000\n");
    }
    if (partition && !cached) {
        strcat(script, "&SMEM_SIZE=0x8000\n");
    }
    for (unsigned i = 0; i < 80; i++) {
        strcat(script, "; dump map\n");
    }
    strcat(script, "; enddo\n");
    for (unsigned i = 0; i < entries; i++) {
        memcpy(table[i] + 4, &addrs[i], 4);
        memcpy(table[i] + 8, &sizes[i], 4);
        memcpy(table[i] + 32, names[i], strlen(names[i]));
    }

    reset_boot();
    sahara_dump_enabled = true;
    hello(2);
    feed(announce, sizeof(announce));
    assert(sent_cmd == SAHARA_MEM_READ && sent_words[1] == entries * sizeof(table[0]));
    sahara_packet((const uint8_t *)table, entries * sizeof(table[0]));
    while (sent_cmd != SAHARA_RESET) {
        uint32_t address = sent_words[0], size = sent_words[1];
        const void *data = NULL;

        assert(sent_cmd == SAHARA_MEM_READ && size > 0 && size <= 4096);
        if (address >= DDR_BASE && address - DDR_BASE < DDR_SIZE) {
            ddr_bytes += size;
            assert(ddr_bytes <= 1024 * 1024);
        }
        for (unsigned i = 0; i < 10; i++) {
            if (address == addrs[i] && payloads[i] != NULL) {
                assert(!(regions & (1u << i)) && size == sizes[i]);
                regions |= 1u << i;
                data = payloads[i];
            }
        }
        if (address == SMEM && size == sizeof(header)) {
            smem_reads++;
            data = header;
        } else if (address == SMEM + SMEM_TOC && size == sizeof(toc)) {
            smem_reads++;
            data = toc;
        } else if (address == SMEM + SMEM_ITEM && size == sizeof(reason)) {
            smem_reads++;
            data = fixture == SMEM_PRIVATE ? private_reason : reason;
        } else if (partition && data == NULL) {
            smem_reads++;
            if (address == SMEM + SMEM_EXTENT - 4096 && size == sizeof(directory)) {
                data = directory;
            } else if (address == SMEM + PART && size == sizeof(part)) {
                data = part;
            } else if (!cached && address == SMEM + PART + 32 && size == sizeof(alloc1)) {
                data = alloc1;
            } else if (address == SMEM + PART + (cached ? PART_SIZE - 32 : 64) && size == sizeof(alloc2)) {
                data = alloc2;
            } else if (address == SMEM + PART + (cached ? PART_SIZE - 160 : 80) && size == sizeof(reason)) {
                data = reason;
            }
        }
        assert(data != NULL);
        sahara_packet(data, size / 2);
        sahara_packet((const uint8_t *)data + size / 2, size - size / 2);
    }
    assert(regions == 0x17e);
    assert(strstr(dump_log, "RST_STAT: 06 00 00 00"));
    assert(strstr(dump_log, "PMIC_PON: 80 00 01 00 00 06 00 80"));
    assert(strstr(dump_log, "PMON_HIS: 12 34") && strstr(dump_log, "FSM_STS: 9a bc de f0"));
    assert(strstr(dump_log, "FSM_CTRL: 9a bc de f0"));
    assert(strstr(dump_log, "KPDPWR") && strstr(dump_log, "warm reset"));
    assert(strstr(dump_log, "PS_HOLD") && strstr(dump_log, "PMIC_WD"));
    assert(strstr(dump_log, "RST_STAT matches candidate PMIC_PON POFF"));
    assert(strstr(dump_log, "PBUS_LOG: PBUS watchdog bark ********"));
    assert(strstr(dump_log, "load.cmm: Data.LOAD.Binary DDRCS0.BIN A:0x******** /NoClear"));
    assert(!strstr(dump_log, "short-private-message") && !strstr(dump_log, "unlabeled-private-tail"));
    assert(!strstr(dump_log, "02:12:23:34:45:56") && !strstr(dump_log, "0x012abcde"));
    unsigned script_lines = 0;
    for (const char *p = dump_log; (p = strstr(p, "load.cmm: ")) != NULL; p++) {
        script_lines++;
    }
    assert(script_lines == 80 && !strstr(dump_log, "load.cmm: ; enddo"));
    if (fixture == SMEM_VALID || fixture == SMEM_PARTITION || fixture == SMEM_PARTITION_CACHED) {
        assert(smem_reads == (fixture == SMEM_VALID ? 3u : cached ? 5u : 6u));
        assert(strstr(reason_log, "modem_main.c:******* watchdog"));
        assert(!strstr(reason_log, "bite after start"));
    } else {
        assert(smem_reads == (fixture == SMEM_PRIVATE ? 3u : fixture == SMEM_BAD_ITEM ? 2u :
                              fixture == SMEM_BAD_PARTITION ? 2u : fixture == SMEM_NO_EXTENT ? 1u : 0u));
        assert(strstr(dump_log, "crash reason unavailable"));
    }
    feed(ack, sizeof(ack));
    assert(sahara.done && !sahara_dump.pending);
    assert(strcmp(sahara_boot_packets(60, 10, false), "Sahara boot memory debug") == 0);
    assert(sahara_dump.phase == DUMP_IDLE);
    sahara_dump_enabled = false;
}

static void memory_debug_read_budget(void)
{
    enum { ENTRIES = 20, STRIDE = 52, LIMIT = 1024 * 1024 };
    const uint32_t announce[] = {SAHARA_MEM_DEBUG, 16, 0x1000, ENTRIES * STRIDE};
    const uint32_t ack[] = {SAHARA_RESET_RESP, 8};
    const uint32_t region_size = 65536;
    uint8_t table[ENTRIES][STRIDE] = {{0}}, data[4096] = {0};
    unsigned requested = sizeof(table);

    for (unsigned i = 0; i < ENTRIES; i++) {
        uint32_t address = 0x100000 + i * region_size;
        memcpy(table[i] + 4, &address, 4);
        memcpy(table[i] + 8, &region_size, 4);
        memcpy(table[i] + 32, "err_log", sizeof("err_log"));
    }
    reset_boot();
    sahara_dump_enabled = true;
    hello(2);
    feed(announce, sizeof(announce));
    assert(sent_cmd == SAHARA_MEM_READ && sent_words[1] == sizeof(table));
    sahara_packet((const uint8_t *)table, sizeof(table));
    while (sent_cmd != SAHARA_RESET) {
        assert(sent_cmd == SAHARA_MEM_READ && sent_words[1] == sizeof(data));
        requested += sent_words[1];
        assert(requested <= LIMIT);
        sahara_packet(data, sizeof(data));
    }
    assert(requested > LIMIT - sizeof(data) && strstr(dump_log, "memory debug read budget reached"));
    feed(ack, sizeof(ack));
    assert(sahara.done && strcmp(sahara_boot_packets(60, 10, false), "Sahara boot memory debug") == 0);
    sahara_dump_enabled = false;
}

static void memory_debug_after_done(void)
{
    static const struct frame dump[] = {
        {0, {SAHARA_HELLO, 48, 2, 1, 1024, 1}},
        {1, {SAHARA_READ_DATA, 20, 6, 0, 512}},
        {2, {SAHARA_END_IMAGE_TX, 16, 6, 0}},
        {3, {SAHARA_DONE_RESP, 12, 1}},
        {4, {SAHARA_HELLO, 48, 2, 1, 1024, 2}},
        {5, {SAHARA_MEM_DEBUG, 16, 0x1000, 52}},
        {6, {SAHARA_RESET_RESP, 8}},
    };
    struct frame malformed[sizeof(dump) / sizeof(dump[0])];

    sahara_dump_enabled = true;
    reset_boot();
    memcpy(malformed, dump, sizeof(dump));
    malformed[5].words[2] = UINT32_MAX - 50;
    frames = malformed;
    frame_count = sizeof(malformed) / sizeof(malformed[0]);
    const char *error = sahara_boot_packets(60, 10, false);

    assert(error && strcmp(error, "Sahara boot memory debug") == 0);
    assert(sahara.images_complete && !sahara.restart && clock_ms == 6);
    assert(sent_cmd == SAHARA_RESET && sahara_dump.phase == DUMP_IDLE);
    for (size_t i = 0; i < sizeof(sahara_in.data); i++) {
        assert(((const uint8_t *)sahara_in.data)[i] == 0);
    }

    reset_boot();
    frames = dump;
    frame_count = sizeof(dump) / sizeof(dump[0]) - 1;
    error = sahara_boot_packets(60, 10, true);
    assert(error && strcmp(error, "Sahara boot memory debug") == 0);
    assert(clock_ms == 12504 && sent_cmd == SAHARA_RESET && sahara_dump.pending == 0);
    sahara_dump_enabled = false;
}

static void read_image(uint32_t id, uint32_t bytes)
{
    const uint32_t packet[] = {SAHARA_READ_DATA, 20, id, 0, bytes};

    feed(packet, sizeof(packet));
    assert(read_id == id && !sahara.done);
}

static void end_image(uint32_t id)
{
    const uint32_t packet[] = {SAHARA_END_IMAGE_TX, 16, id, 0};

    feed(packet, sizeof(packet));
    assert(sent_cmd == SAHARA_DONE && !sahara.done);
}

static void done_response(uint32_t status)
{
    const uint32_t packet[] = {SAHARA_DONE_RESP, 12, status};

    feed(packet, sizeof(packet));
    assert(!sahara.done);
}

static void run91_images(void)
{
    const uint32_t ids[] = {40, 41, 25, 33, 23, 16, 17, 20, 29, 8};
    const uint32_t command_ready[] = {SAHARA_CMD_READY, 8};

    reset_boot();
    x55_sahara_echo_mode = 0;
    hello(0);
    read_image(34, 40);
    end_image(34);
    done_response(0);
    assert(!sahara.finished);

    hello_answer(3, 0);
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        hello(0);
        read_image(ids[i], ids[i] == 8 ? 80347260 : 512);
        end_image(ids[i]);
        done_response(0);
    }
    hello_answer(1, 0);
    read_image(6, 512);
    end_image(6);
    done_response(0);
    assert(!sahara.finished && sahara.served_images == 12);

    x55_sahara_echo_mode = 1;
    hello(3);
    feed(command_ready, sizeof(command_ready));
    assert(sent_cmd == SAHARA_CMD_SWITCH_MODE && sent_mode == 0);
    hello(1);
}

static void run92_images(void)
{
    const uint32_t read[] = {SAHARA_READ_DATA, 20, 41, 0, 512};

    hello(0);
    read_image(40, 512);
    end_image(40);
    done_response(0);
    hello(2);

    /* Run92 issued this read after the old host requested mode 0. A read
       following an accepted mode 2 on the new host cannot submit image data. */
    feed(read, sizeof(read));
    assert(!read_id && sahara.done && !sahara.finished);
}

static void run92_link_loss(void)
{
    /* Recorded control sequence with synthetic image reads. The link drops
       6 ms after the first devcfg read in the old negotiation. Simulate the
       lost link while the corrected negotiation is waiting for MEM_DEBUG. */
    static const struct frame run92[] = {
        {0, {SAHARA_HELLO, 48, 2, 1, 1024, 0}},
        {1, {SAHARA_READ_DATA, 20, 40, 0, 512}},
        {2, {SAHARA_END_IMAGE_TX, 16, 40, 0}},
        {3, {SAHARA_DONE_RESP, 12, 0}},
        {4, {SAHARA_HELLO, 48, 2, 1, 1024, 2}},
    };

    reset_boot();
    frames = run92;
    frame_count = sizeof(run92) / sizeof(run92[0]);
    fault_ms = 12;
    fault_bar = UINT32_MAX;
    assert(strcmp(sahara_boot_packets(60, 10, false), reasons[0]) == 0);
    assert(sahara.served_images == 1 && !sahara.finished && clock_ms == 12);

    reset_boot();
    fault_ms = 1;
    fault_status = MHI_STATUS_SYSERR;
    assert(strcmp(sahara_boot_packets(60, 10, false), reasons[1]) == 0);
    reset_boot();
    fault_ms = 1;
    fault_ee = HK_MHI_EE_RDDM;
    assert(strcmp(sahara_boot_packets(60, 10, false), "MHI RDDM") == 0);
}

static void run91_pauses(void)
{
    static const struct frame run91[] = {
        {0, {SAHARA_HELLO, 48, 2, 1, 1024, 0}},
        {1, {SAHARA_READ_DATA, 20, 34, 0, 40}},
        {1000, {SAHARA_END_IMAGE_TX, 16, 34, 0}},
        {1001, {SAHARA_DONE_RESP, 12, 0}},
        {4138, {SAHARA_HELLO, 48, 2, 1, 1024, 3}},
        {4141, {SAHARA_READ_DATA, 20, 8, 0, 80347260}},
        {8241, {SAHARA_END_IMAGE_TX, 16, 8, 0}},
        {8242, {SAHARA_DONE_RESP, 12, 0}},
        {8243, {SAHARA_HELLO, 48, 2, 1, 1024, 1}},
        {8244, {SAHARA_READ_DATA, 20, 6, 0, 512}},
        {8245, {SAHARA_END_IMAGE_TX, 16, 6, 0}},
        {8246, {SAHARA_DONE_RESP, 12, 0}},
    };

    reset_boot();
    x55_sahara_echo_mode = 0;
    frames = run91;
    frame_count = sizeof(run91) / sizeof(run91[0]);
    fault_ms = 8247;
    fault_ee = HK_MHI_EE_AMSS;
    /* The 4 s overall deadline would expire inside DDR training. */
    assert(sahara_boot_packets(4, 10, false) == NULL);
    assert(sahara.finished && !sahara.restart && sahara.served_images == 3 && clock_ms == 8247);

    reset_boot();
    assert(strcmp(sahara_boot_packets(60, 10, false), "Sahara quiet timeout") == 0);
    assert(clock_ms == 10000);
}

static void wait_for_mission_after_done(void)
{
    static const struct frame complete[] = {
        {0, {SAHARA_HELLO, 48, 2, 1, 1024, 0}},
        {1, {SAHARA_READ_DATA, 20, 6, 0, 512}},
        {2, {SAHARA_END_IMAGE_TX, 16, 6, 0}},
        {3, {SAHARA_DONE_RESP, 12, 1}},
    };

    reset_boot();
    frames = complete;
    frame_count = sizeof(complete) / sizeof(complete[0]);
    fault_ms = 15;
    fault_ee = HK_MHI_EE_AMSS;
    assert(sahara_boot_packets(60, 10, false) == NULL);
    assert(sahara.finished && !sahara.restart && clock_ms == 15);

    reset_boot();
    frames = complete;
    frame_count = sizeof(complete) / sizeof(complete[0]);
    fault_ms = 15;
    fault_ee = HK_MHI_EE_RDDM;
    assert(strcmp(sahara_boot_packets(60, 10, false), "MHI RDDM") == 0 && !sahara.finished && !sahara.restart);

    reset_boot();
    frames = complete;
    frame_count = sizeof(complete) / sizeof(complete[0]);
    assert(strcmp(sahara_boot_packets(60, 10, false), "Sahara DONE complete without mission") == 0);
    assert(!sahara.finished && clock_ms == 10003);
}

static void power_up_retries(void)
{
    uint8_t stub = 0;

    success_at = 2;
    assert(!modem_boot_sahara(&stub, 1, true, true));
    assert(starts == 2 && power_ons == 2 && stops == 1 && releases == 1 && settles == 1 && attempt_log == 2);
    starts = power_ons = stops = releases = settles = attempt_log = success_at = 0;
    assert(!modem_boot_sahara(&stub, 1, true, true));
    assert(starts == 3 && power_ons == 3 && stops == 3 && releases == 3 && settles == 2 && attempt_log == 3);
    starts = power_ons = stops = releases = settles = attempt_log = 0;
    run94_attempt2 = true;
    assert(modem_boot_sahara(&stub, 1, true, true));
    assert(starts == 2 && power_ons == 2 && stops == 1 && releases == 1 && settles == 1 && attempt_log == 2);
}

/* Run94 attempt 2, relative to the first HELLO. Image payloads are synthetic. */
#define IMAGE(t, id, size, status) \
    {t, {SAHARA_READ_DATA, 20, id, 0, size}}, \
    {t + 1, {SAHARA_END_IMAGE_TX, 16, id, 0}}, \
    {t + 2, {SAHARA_DONE_RESP, 12, status}}
#define NEXT_IMAGE(t, id, size) \
    {t - 1, {SAHARA_HELLO, 48, 2, 1, 1024, 0}}, \
    IMAGE(t, id, size, 0)
static const struct frame run94[] = {
    {0, {SAHARA_HELLO, 48, 2, 1, 1024, 0}},
    IMAGE(3, 34, 40, 0),
    {3142, {SAHARA_HELLO, 48, 2, 1, 1024, 3}},
    {3143, {SAHARA_CMD_READY, 8}},
    {3144, {SAHARA_HELLO, 48, 2, 1, 1024, 0}},
    IMAGE(3146, 40, 512, 0),
    NEXT_IMAGE(3158, 41, 512),
    NEXT_IMAGE(3170, 25, 512),
    NEXT_IMAGE(3180, 33, 512),
    NEXT_IMAGE(3258, 23, 512),
    NEXT_IMAGE(3610, 16, 40),
    NEXT_IMAGE(3633, 17, 40),
    NEXT_IMAGE(3668, 20, 40),
    NEXT_IMAGE(3708, 29, 512),
    {3751, {SAHARA_HELLO, 48, 2, 1, 1024, 0}},
    {3752, {SAHARA_READ_DATA, 20, 8, 0, 80347260}},
    {7974, {SAHARA_END_IMAGE_TX, 16, 8, 0}},
    {7975, {SAHARA_DONE_RESP, 12, 0}},
    {7975, {SAHARA_HELLO, 48, 2, 1, 1024, 1}},
    {7976, {SAHARA_READ_DATA, 20, 6, 0, 2632704}},
    {8130, {SAHARA_END_IMAGE_TX, 16, 6, 0}},
    {8132, {SAHARA_DONE_RESP, 12, 1}},
};
#undef NEXT_IMAGE
#undef IMAGE

static const char *run94_boot(unsigned window, uint64_t fault_at, uint32_t bar, uint32_t status,
    bool done_response)
{
    reset_boot();
    frames = run94;
    frame_count = sizeof(run94) / sizeof(run94[0]) - !done_response;
    fault_ms = fault_at;
    fault_bar = bar;
    fault_status = status;
    return sahara_boot_packets(60, window, false);
}

static void run94_restart(void)
{
    assert(run94_boot(10, 10763, UINT32_MAX, 0, true) == NULL);
    assert(sahara.images_complete && sahara.restart && !sahara.finished);
    assert(sahara.served_images == 12 && clock_ms == fault_ms);
    assert(run94_boot(10, 10763, 0, MHI_STATUS_SYSERR, true) == NULL);
    assert(sahara.images_complete && sahara.restart);
    assert(run94_boot(10, 10763, 0, UINT32_MAX, true) == NULL);
    assert(sahara.images_complete && sahara.restart);
    assert(run94_boot(10, 10763, UINT32_MAX, 0, false) == NULL);
    assert(!sahara.images_complete && sahara.restart);
    assert(run94_boot(12, 19132, UINT32_MAX, 0, true) == NULL);
    assert(sahara.images_complete && sahara.restart && clock_ms == fault_ms);
    assert(strcmp(run94_boot(2, 10763, UINT32_MAX, 0, true), reasons[0]) == 0);
    assert(sahara.images_complete && !sahara.restart);
    assert(strcmp(run94_boot(0, 10763, UINT32_MAX, 0, true), reasons[0]) == 0);
    assert(sahara.images_complete && !sahara.restart);
    assert(strcmp(run94_boot(10, 7977, UINT32_MAX, 0, true), reasons[0]) == 0);
    assert(!sahara.images_complete && !sahara.restart);
}

static void live_amss_after_done(void)
{
    x55_mission_wait_enabled = true;
    reset_boot();
    frames = run94;
    frame_count = sizeof(run94) / sizeof(run94[0]);
    amss_at = 8200;
    amss_event_at = 8220;
    gpio_at = 9000;
    new_pins = 2;
    assert(sahara_boot_packets(60, 10, false) == NULL);
    assert(sahara.images_complete && sahara.finished && !sahara.restart && clock_ms == amss_event_at);

    reset_boot();
    frames = run94;
    frame_count = sizeof(run94) / sizeof(run94[0]);
    amss_at = 8200;
    gpio_at = 8240;
    new_pins = 2;
    assert(sahara_boot_packets(60, 10, false) == NULL);
    assert(sahara.finished && !x55_mhi.amss_event && clock_ms == gpio_at);

    reset_boot();
    frames = run94;
    frame_count = sizeof(run94) / sizeof(run94[0]) - 1;
    amss_at = amss_event_at = 8190;
    assert(sahara_boot_packets(60, 10, false) == NULL);
    assert(!sahara.images_complete && sahara.finished && clock_ms == 8190);

    reset_boot();
    frames = run94;
    frame_count = sizeof(run94) / sizeof(run94[0]);
    amss_at = 8200;
    amss_event_at = 8220;
    gpio_at = 8210;
    new_pins = 1;
    const char *error = sahara_boot_packets(60, 10, false);

    assert(error == NULL && sahara.mission_wait_failed && sahara.restart && !sahara.finished);
    assert(clock_ms == 8132 + 10000 && mission_reports == 101 && wake_drops == 1);
    reset_boot();
    sahara_dump_enabled = true;
    frames = run94;
    frame_count = sizeof(run94) / sizeof(run94[0]);
    gpio_at = 8200;
    new_pins = 1;
    fault_ms = 8132 + 2625;
    fault_bar = UINT32_MAX;
    assert(sahara_boot_packets(60, 10, false) == NULL);
    assert(sahara.restart && clock_ms == fault_ms);
    sahara_dump_enabled = false;
    x55_mission_wait_enabled = false;
}

static unsigned relinks, bhi_passes, mission_ups;
static unsigned early_cycles, m3_requests, early_m0;
static uint32_t return_ee, next_ee;
static bool second_link_loss, amss_before_loss;
static uint64_t gpio_delay;

static void x55_done_m3(void)
{
    assert(x55_up && x55_mhi.powered && device_ee(&x55_mhi) == HK_MHI_EE_SBL);
    m3_requests++;
}

static vm_offset_t immediate_cycle(void)
{
    assert(!x55_up && x55_mhi.powered && m3_requests == early_cycles + 1);
    assert(clock_ms == sahara.complete_at / NSEC_PER_MSEC);
    early_cycles++;
    clock_ms += 32;
    ee = HK_MHI_EE_AMSS;
    return 1;
}

static int hk_mhi_after_done(struct hk_mhi *mhi)
{
    assert(x55_up && mhi->powered && device_ee(mhi) == HK_MHI_EE_AMSS);
    assert(hakios_munch_modem_sample_inputs() == 0);
    early_m0++;
    return 0;
}

static vm_offset_t run96_relink(bool post_sahara)
{
    assert(post_sahara && !x55_up && !x55_mhi.powered);
    clock_ms += 400;
    ee = ++relinks == 1 ? return_ee : next_ee;
    bar_status = fault_bar = fault_status = 0;
    fault_ms = amss_at = UINT64_MAX;
    return 1;
}

static int hk_mhi_power_up(struct hk_mhi *mhi, bool mission_only)
{
    static const struct frame second[] = {
        {0, {SAHARA_HELLO, 48, 2, 1, 1024, 1}},
        {1, {SAHARA_READ_DATA, 20, 6, 0, 512}},
        {2, {SAHARA_END_IMAGE_TX, 16, 6, 0}},
        {3, {SAHARA_DONE_RESP, 12, 1}},
    };
    static struct frame replay[sizeof(second) / sizeof(second[0])];

    assert(x55_up && x55_bar != 0);
    mhi->powered = true;
    if (mission_only) {
        assert(device_ee(mhi) == HK_MHI_EE_AMSS);
        assert(hakios_munch_modem_sample_inputs() == 2);
        mission_ups++;
        return 0;
    }
    assert(ee == HK_MHI_EE_PBL && bar_status == 0);
    assert(sahara.served_images == 0 && sahara_in.head == sahara_in.tail);
    bhi_passes++;
    ee = HK_MHI_EE_SBL;
    for (size_t i = 0; i < sizeof(second) / sizeof(second[0]); i++) {
        replay[i] = second[i];
        replay[i].ms += clock_ms;
    }
    frames = replay;
    frame_count = sizeof(replay) / sizeof(replay[0]);
    frame_index = 0;
    fault_ms = clock_ms + (second_link_loss ? 2628 : 4004);
    amss_at = amss_before_loss ? clock_ms + 2000 : UINT64_MAX;
    amss_event_at = x55_mission_wait_enabled ? amss_at : UINT64_MAX;
    fault_bar = second_link_loss ? UINT32_MAX : 0;
    fault_ee = HK_MHI_EE_AMSS;
    gpio_at = clock_ms + gpio_delay;
    return 0;
}

static const char *run96_boot(bool *boot_complete)
{
    static const struct frame mem_debug[] = {
        {0, {SAHARA_HELLO, 48, 2, 1, 1024, 2}},
        {1, {SAHARA_MEM_DEBUG, 16, 0x1000, 52}},
    };

    if (starts == 1) {
        reset_boot();
        frames = mem_debug;
        frame_count = sizeof(mem_debug) / sizeof(mem_debug[0]);
        const char *error = sahara_boot_packets(60, 10, false);

        assert(error && strcmp(error, "Sahara boot memory debug") == 0);
        assert(sent_cmd == SAHARA_RESET && !sahara.images_complete && !sahara.restart);
        return error;
    }
    /* Run96 used the same 12-image order as run94, then lost the link
       2625 ms after DONE. With no injected failure, the relink exposes
       PBL/RESET and second-pass firmware behavior is simulated. */
    assert(run94_boot(10, 8132 + 2625, UINT32_MAX, UINT32_MAX, true) == NULL);
    assert(sahara.images_complete && sahara.served_images == 12 && sahara.restart);
    *boot_complete = true;
    return x55_post_sahara(run96_relink, NULL, 60, 10);
}

static void run96_after_done(void)
{
    static const struct {
        uint32_t first_ee, after_restart_ee;
        bool second_loss, early_amss;
        uint64_t status_delay;
        int pins;
        const char *failure;
    } cases[] = {
        {HK_MHI_EE_PBL,  HK_MHI_EE_PBL,  false, false, 6000, 2, NULL},
        {HK_MHI_EE_AMSS, HK_MHI_EE_PBL,  false, false, 5500, 2, NULL},
        {HK_MHI_EE_PBL,  HK_MHI_EE_PBL,  true,  false, 6000, 2, "PBL"},
        {HK_MHI_EE_PBL,  HK_MHI_EE_AMSS, true,  false, 6000, 2, NULL},
        {HK_MHI_EE_PBL,  HK_MHI_EE_PBL,  false, false, 6000, 1, "ERRFATAL"},
        {HK_MHI_EE_PBL,  HK_MHI_EE_PBL,  false, false, UINT64_MAX / 2, 2, "timeout"},
        {HK_MHI_EE_PBL,  HK_MHI_EE_AMSS, true,  true,  6000, 2, NULL},
        {HK_MHI_EE_PBL,  HK_MHI_EE_PBL,  false, false, 100,  2, NULL},
    };
    uint8_t stub = 0;

    starts = power_ons = stops = releases = settles = attempt_log = 0;
    run96_attempts = true;
    return_ee = HK_MHI_EE_PBL;
    gpio_delay = 6000;
    new_pins = 2;
    assert(!modem_boot_sahara(&stub, 1, true, true));
    assert(starts == 2 && power_ons == 2 && stops == 1 && releases == 1 && settles == 1 && attempt_log == 2);
    assert(relinks == 1 && bhi_passes == 1 && mission_ups == 1);

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        relinks = bhi_passes = mission_ups = 0;
        return_ee = cases[i].first_ee;
        next_ee = cases[i].after_restart_ee;
        second_link_loss = cases[i].second_loss;
        amss_before_loss = cases[i].early_amss;
        gpio_delay = cases[i].status_delay;
        new_pins = cases[i].pins;
        assert(run94_boot(10, 8132 + 2625, UINT32_MAX, UINT32_MAX, true) == NULL);
        assert(sahara.images_complete && sahara.served_images == 12 && sahara.restart);
        if (return_ee == HK_MHI_EE_AMSS) {
            gpio_at = clock_ms + gpio_delay;
        }
        const char *error = x55_post_sahara(run96_relink, NULL, 60, 10);

        assert(relinks == (second_link_loss ? 2u : 1u));
        assert(bhi_passes == (return_ee == HK_MHI_EE_AMSS ? 0u : 1u));
        if (cases[i].failure) {
            assert(error && strstr(error, cases[i].failure) && mission_ups == 0);
            if (!strcmp(cases[i].failure, "timeout")) {
                assert(clock_ms - sahara.complete_at >= 120000);
            }
        } else {
            uint64_t ready_at = gpio_at;

            if (bhi_passes && !second_link_loss) {
                ready_at = MAX(ready_at, fault_ms);
            }
            assert(error == NULL && clock_ms - ready_at < 10 && mission_ups == 1);
        }
    }

    /* When the second BHI preserves a working link into AMSS, keep its
       live contexts and let the caller start mission before STATUS rises. */
    x55_mission_wait_enabled = true;
    relinks = bhi_passes = mission_ups = 0;
    return_ee = HK_MHI_EE_PBL;
    second_link_loss = false;
    amss_before_loss = true;
    gpio_delay = 6000;
    new_pins = 2;
    assert(run94_boot(10, 8132 + 2625, UINT32_MAX, UINT32_MAX, true) == NULL);
    assert(x55_post_sahara(run96_relink, NULL, 60, 10) == NULL);
    assert(relinks == 1 && bhi_passes == 1 && mission_ups == 0);
    assert(x55_mhi.amss_event && x55_mhi.powered && clock_ms < gpio_at);
    x55_mission_wait_enabled = false;
}

static vm_offset_t mission_cycle(bool post_sahara)
{
    unsigned expected = m3_wake_held ? HK_MHI_STATE_M0 : HK_MHI_STATE_M3;

    assert(!post_sahara && !x55_up && x55_mhi.state == expected);
    assert(mission_steps++ == 1 && wake_drops == 1);
    return 1;
}

static void mission_m3_timeout(bool wake_held)
{
    reset_boot();
    x55_mission_cycle_enabled = true;
    ee = HK_MHI_EE_AMSS;
    x55_mhi.amss_event = true;
    x55_mhi.serviced = 1;
    x55_mission_vote();
    m3_timeout = true;
    m3_wake_held = wake_held;

    assert(x55_mission_handoff(mission_cycle) == (wake_held ? 0 : ETIMEDOUT));
    assert(mission_steps == (wake_held ? 3u : 1u) && x55_up);
    x55_mission_unvote();
    assert(wake_votes == wake_drops);
}

static void mission_sequence(uint32_t status, bool cycle, bool ready)
{
    const struct frame boot[] = {
        {0, {SAHARA_HELLO, 48, 2, 1, 1024, 1}},
        {1, {SAHARA_READ_DATA, 20, 6, 0, 512}},
        {2, {SAHARA_END_IMAGE_TX, 16, 6, 0}},
        {3, {SAHARA_DONE_RESP, 12, status}},
    };

    reset_boot();
    x55_mission_wait_enabled = true;
    x55_mission_cycle_enabled = cycle;
    frames = boot;
    frame_count = sizeof(boot) / sizeof(boot[0]);
    if (ready) {
        amss_at = amss_event_at = 42;
        assert(sahara_boot_packets(60, 10, false) == NULL);
        assert(sahara.mission_ready && sahara.wake_held && clock_ms == 42 && x55_mhi.serviced == 43);
        assert(x55_mission_handoff(mission_cycle) == 0);
        assert(sahara.wake_held == !cycle && wake_drops == (cycle ? 2u : 0u));
        assert(x55_mission_channels() && mission_steps == (cycle ? 5u : 2u));
        x55_mission_unvote();
        assert(wake_votes == wake_drops);
    } else {
        assert(sahara_boot_packets(60, 10, false) == NULL);
        assert(clock_ms == 10003 && mission_reports == 101 && x55_mhi.serviced == 10004);
        assert(sahara.restart && sahara.mission_wait_failed && !sahara.wake_held && mission_steps == 0);
        relinks = 0;
        return_ee = HK_MHI_EE_SBL;
        assert(strstr(x55_post_sahara(run96_relink, NULL, 60, 10), "without AMSS or PBL"));
        assert(relinks == 1 && wake_votes == wake_drops);
    }
    x55_mission_wait_enabled = false;
}

static void done_to_immediate_cycle(void)
{
    reset_boot();
    x55_done_cycle_enabled = true;
    relinks = bhi_passes = mission_ups = 0;
    frames = run94;
    frame_count = sizeof(run94) / sizeof(run94[0]);
    assert(sahara_boot_packets(60, 10, false) == NULL);
    assert(sahara.images_complete && sahara.cycle_pending && !sahara.finished && !sahara.restart);
    assert(clock_ms == 8132 && device_ee(&x55_mhi) == HK_MHI_EE_SBL);
    assert(x55_post_sahara(run96_relink, immediate_cycle, 60, 10) == NULL);
    assert(!sahara.cycle_pending && early_cycles == 1 && early_m0 == 1);
    assert(relinks == 0 && bhi_passes == 0 && mission_ups == 0 && clock_ms == 8164);
    x55_done_cycle_enabled = false;
}

int main(void)
{
    const uint32_t mem_debug[] = {SAHARA_MEM_DEBUG, 16, 0x1000, 52};
    const uint32_t mem_debug64[] = {SAHARA_64BIT_MEM_DEBUG, 24, 0x1000, 1, 64, 0};
    const uint32_t short_hello[] = {SAHARA_HELLO, 48, 2, 1, 1024, 0};
    const uint32_t unknown_mode[] = {SAHARA_HELLO, 48, 2, 1, 1024, 4, 0, 0, 0, 0, 0, 0};

    run91_images();
    memset(&sahara, 0, sizeof(sahara));
    run92_images();
    run92_link_loss();
    run91_pauses();
    wait_for_mission_after_done();
    power_up_retries();
    run94_restart();
    live_amss_after_done();
    run96_after_done();
    done_to_immediate_cycle();
    mission_sequence(0, true, true);
    mission_sequence(1, true, true);
    mission_sequence(0, false, true);
    mission_sequence(1, true, false);
    mission_m3_timeout(false);
    mission_m3_timeout(true);
    memory_debug(false);
    memory_debug(true);
    for (int fixture = SMEM_VALID; fixture <= SMEM_BAD_PARTITION; fixture++) {
        memory_debug_reset_cause(fixture);
    }
    memory_debug_read_budget();
    memory_debug_after_done();

    memset(&sahara, 0, sizeof(sahara));
    hello(2);
    feed(mem_debug, sizeof(mem_debug));
    assert(sent_cmd == SAHARA_RESET && sahara.done);
    memset(&sahara, 0, sizeof(sahara));
    hello(2);
    feed(mem_debug64, sizeof(mem_debug64));
    assert(sent_cmd == SAHARA_RESET && sahara.done);

    /* A pending DONE can also be followed directly by another image read. */
    memset(&sahara, 0, sizeof(sahara));
    hello(0);
    read_image(16, 512);
    end_image(16);
    done_response(0);
    read_image(17, 512);
    end_image(17);
    done_response(1);
    assert(sahara.images_complete && !sahara.finished);

    memset(&sahara, 0, sizeof(sahara));
    hello(0);
    read_image(40, 512);
    end_image(40);
    done_response(0);
    feed(short_hello, sizeof(short_hello));
    assert(sent_cmd == SAHARA_RESET && sahara.done);

    memset(&sahara, 0, sizeof(sahara));
    feed(unknown_mode, sizeof(unknown_mode));
    assert(sent_cmd == SAHARA_RESET && sahara.done);
    return 0;
}
"""
    with tempfile.TemporaryDirectory() as work:
        source = Path(work) / "sahara.c"
        program = Path(work) / "sahara"
        source.write_text(includes + commands + queue + shared + harness + boot +
                          retry_harness + retry + tests)
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall",
                        "-Wextra", "-Werror", str(source), "-o", str(program)], check=True)
        subprocess.run([str(program)], check=True)
    print("X55 Sahara packet tests passed")


if __name__ == "__main__":
    main()
