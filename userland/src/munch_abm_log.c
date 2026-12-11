/*
 * SPDX-License-Identifier: MIT
 * Based on xiongnemo/hakios-alioth 39af317 (ABM console diagnostics).
 *
 * The baseband daemons keep their stock launchd jobs (program, PID, user);
 * only their stderr goes to a RAM file, /private/var/log/abm/<label>.log.
 * This job (munch_abm_log --follow DIR) tails those files, emits fixed boot
 * milestones, and forwards each line to the console with identifiers masked: every run of 6 or more digits
 * (spaces, dashes, dots and a leading + between digits count as part of the
 * run, so phone numbers are caught), every MAC-like xx:xx:xx:xx:xx:xx, and
 * every run of 12 or more hex digits. Lines are cut at 400 bytes, each
 * label forwards at most 6000 lines and at most 20 lines per 250 ms poll.
 * Every line is read for the milestones; with MUNCH_ABM_LOG_ALL unset only
 * lines that name the baseband path are forwarded (the console keeps only
 * its first 256 KB and last 1 MB, so the rest of a debug stream would push
 * the boot out of it).
 *
 * run146 wrapped each daemon in this program (exec in place, stderr piped,
 * os_log in debug mode); every boot then ended at launchd's start.
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const struct {
    const char *pattern;
    const char *message;
} events[] = {
    { "Miss images for bootupInternal", "BBUpdater: required boot images missing" },
    { "File not present: sbl1.mbn", "BBUpdater: sbl1.mbn missing" },
    { "kBBUReturnFirmwareDataError", "BBUpdater: firmware data error" },
    { "fPhases", "BBUpdater: fPhases assertion" },
    { "Failure to Push", "ABM: settings push failed" },
    { "settings push failed", "ABM: settings push failed" },
    { "Baseband Ready: False", "CommCenter: baseband ready = false" },
    { "Baseband Ready: True", "CommCenter: baseband ready = true" },
    { "Baseband is ready: False", "CommCenter: baseband ready = false" },
    { "Baseband is ready: false", "CommCenter: baseband ready = false" },
    { "Baseband is ready", "CommCenter: baseband ready" },
    { "Baseband booted in online mode", "CommCenter: baseband booted online" },
    { "Baseband booted in aiplane mode", "CommCenter: baseband booted in airplane mode" },
    { "Baseband is reset", "CommCenter: baseband reset" },
    { "baseband not online", "CommCenter: baseband offline" },
    { "baseband declared dead", "ABM: baseband declared dead" },
    { "Fetching baseband boot state failed", "CommCenter: boot state query failed" },
    { "Fetched baseband boot state", "CommCenter: boot state received" },
    { "Acquired baseband booted assertion", "ABM: booted assertion acquired" },
    { "Could not acquire baseband booted assertion", "ABM: booted assertion unavailable" },
    { "bootupInternal", "BBUpdater: boot phase entered" },
    { "BootModule", "ABM: boot module active" },
    { "BBUpdater", "BBUpdater: activity" },
    { "Not allowed to host ABM Helper server", "ABM helper: server start refused" },
    { "Hosting ABM Helper server", "ABM helper: hosting server" },
    { "Starting ABM Helper server", "ABM helper: starting server" },
    { "ABM Helper Exit", "ABM helper: exiting" },
};

static const char *const labels[] = {
    "com.apple.CommCenter", "com.apple.CommCenterRootHelper",
    "com.apple.CommCenterMobileHelper", "com.apple.abm-helper",
    "com.apple.WirelessRadioManager",
};
enum { LABELS = sizeof(labels) / sizeof(labels[0]) };

static const char *const interesting[] = {
    "[bb", "[abm", "[bsp", "[bbu", "[ari", "[qmi", "[tu", "[boot", "[boot.mod", "[rm", "[radio", "[pwr", "[power",
    "Baseband", "baseband", "BBU", "ABM", "Sahara", "Mav", "AppleBaseband", "QMI", "qmi",
    "not initialized", "correct state",
    "assert", "Assert", "error", "Error", "fail", "Fail", "timeout", "Timeout", "crash", "Crash",
};

static bool forward_all;

static bool wanted(const char *line)
{
    if (forward_all) return true;
    for (size_t i = 0; i < sizeof(interesting) / sizeof(interesting[0]); i++) {
        if (strstr(line, interesting[i]) != NULL) return true;
    }
    return false;
}

static void report(const char *label, const char *message)
{
    dprintf(STDOUT_FILENO, "Munch ABM os_log [%s]: %s\n", label, message);
}

enum { LINE_MAX_OUT = 400, LINES_MAX = 6000, LINES_PER_POLL = 20, POLL_US = 250000 };

static bool digit_sep(char c)
{
    return c == ' ' || c == '-' || c == '.' || c == '+' || c == '(' || c == ')';
}

/* Mask identifiers in place; returns the masked length. */
static size_t mask_line(char *s, size_t n)
{
    /* hex runs of 12+ (ICCID with F, IMEI/MEID in hex, keys) */
    for (size_t i = 0; i < n;) {
        size_t j = i;
        while (j < n && isxdigit((unsigned char)s[j])) j++;
        if (j - i >= 12) memset(s + i, '#', j - i);
        i = j > i ? j : i + 1;
    }
    /* MAC-like: two hex, then five of [:-] two hex */
    for (size_t i = 0; i + 17 <= n; i++) {
        bool mac = true;
        for (size_t k = 0; k < 17 && mac; k++) {
            mac = (k % 3 == 2) ? (s[i + k] == ':' || s[i + k] == '-') : isxdigit((unsigned char)s[i + k]) != 0;
        }
        if (mac) {
            for (size_t k = 0; k < 17; k++) if (k % 3 != 2) s[i + k] = '#';
        }
    }
    /* digit runs of 6+, separators between digits included */
    for (size_t i = 0; i < n;) {
        if (!isdigit((unsigned char)s[i]) && !(s[i] == '+' && i + 1 < n && isdigit((unsigned char)s[i + 1]))) {
            i++;
            continue;
        }
        size_t j = i, digits = 0, last = i;
        while (j < n) {
            if (isdigit((unsigned char)s[j])) {
                digits++;
                last = j;
                j++;
            } else if (digit_sep(s[j]) && j + 1 < n && (isdigit((unsigned char)s[j + 1]) || digit_sep(s[j + 1]))) {
                j++;
            } else {
                break;
            }
        }
        if (digits >= 6) {
            for (size_t k = i; k <= last; k++) if (isdigit((unsigned char)s[k])) s[k] = '#';
        }
        i = last + 1 > j ? last + 1 : j;
    }
    return n;
}

static void forward(const char *label, char *line, size_t length, unsigned *lines)
{
    const unsigned lines_max = forward_all ? 10u * LINES_MAX : LINES_MAX;
    if (*lines >= lines_max) return;
    if (++*lines == lines_max) {
        report(label, "line limit reached; further lines dropped");
        return;
    }
    if (length > LINE_MAX_OUT) length = LINE_MAX_OUT;
    for (size_t i = 0; i < length; i++) {
        if ((unsigned char)line[i] < 0x20 && line[i] != '\t') line[i] = ' ';
    }
    mask_line(line, length);
    dprintf(STDOUT_FILENO, "Munch ABM [%s] %.*s\n", label, (int)length, line);
}

static void report_event(const char *label, const char *line, bool *seen)
{
    for (size_t i = 0; i < sizeof(events) / sizeof(events[0]); i++) {
        if (strstr(line, events[i].pattern) == NULL) continue;
        if (!seen[i]) {
            seen[i] = true;
            report(label, events[i].message);
        }
        return;
    }
}

struct source {
    off_t offset;
    char line[8192];
    size_t length;
    bool seen[sizeof(events) / sizeof(events[0])];
    bool opened;
    unsigned lines;
    unsigned dropped;
};

static void take_line(const char *label, struct source *src, unsigned *budget)
{
    size_t length = src->length < sizeof(src->line) ? src->length : sizeof(src->line) - 1;

    src->line[length] = '\0';
    report_event(label, src->line, src->seen);
    if (wanted(src->line)) {
        if (*budget > 0) {
            (*budget)--;
            forward(label, src->line, length, &src->lines);
        } else {
            src->dropped++;
        }
    }
    src->length = 0;
}

/*
 * Each poll reads everything new (up to 1 MB) for the milestones, and forwards
 * at most LINES_PER_POLL of the wanted lines; the rest is counted.
 */
static void poll_source(const char *dir, const char *label, struct source *src)
{
    char path[PATH_MAX];
    char buffer[16384];
    unsigned budget = forward_all ? 20u * LINES_PER_POLL : LINES_PER_POLL;   /* every line: no rate limit to speak of */
    struct stat st;

    if (snprintf(path, sizeof(path), "%s/%s.log", dir, label) >= (int)sizeof(path)) return;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    if (!src->opened) {
        src->opened = true;
        report(label, "log file found");
    }
    if (fstat(fd, &st) == 0 && st.st_size < src->offset) {
        src->offset = 0;            /* the file was cut back: start again */
        src->length = 0;
    }
    for (int round = 0; round < 64; round++) {
        ssize_t count = pread(fd, buffer, sizeof(buffer), src->offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        src->offset += count;
        for (ssize_t i = 0; i < count; i++) {
            if (buffer[i] == '\n') {
                take_line(label, src, &budget);
            } else if (src->length < sizeof(src->line) - 1) {
                src->line[src->length++] = buffer[i];
            }
        }
    }
    close(fd);
    if (src->dropped >= 200 || (src->dropped > 0 && budget > 0)) {
        char note[96];
        snprintf(note, sizeof(note), "%u wanted lines not forwarded (rate limit)", src->dropped);
        report(label, note);
        src->dropped = 0;
    }
}

static __attribute__((noreturn)) void follow(const char *dir)
{
    static struct source sources[LABELS];

    dprintf(STDOUT_FILENO, "Munch ABM os_log: following %s\n", dir);
    for (;;) {
        for (size_t i = 0; i < LABELS; i++) poll_source(dir, labels[i], &sources[i]);
        usleep(POLL_US);
    }
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--follow") == 0 && argv[2][0] == '/') {
        const char *all = getenv("MUNCH_ABM_LOG_ALL");
        forward_all = all != NULL && strcmp(all, "1") == 0;
        follow(argv[2]);
    }
    return 64;
}
