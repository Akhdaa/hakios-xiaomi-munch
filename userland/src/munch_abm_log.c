/*
 * SPDX-License-Identifier: MIT
 * Based on xiongnemo/hakios-alioth 39af317 (ABM console diagnostics).
 *
 * Preserve launchd's PID for Mach check-in. A separate process drains the
 * daemon's diagnostic stream, emits fixed boot milestones, and forwards each
 * line to the console with identifiers masked: every run of 6 or more digits
 * (spaces, dashes, dots and a leading + between digits count as part of the
 * run, so phone numbers are caught), every MAC-like xx:xx:xx:xx:xx:xx, and
 * every run of 12 or more hex digits. Lines are cut at 400 bytes and each
 * label forwards at most 6000 lines.
 */
#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern char **environ;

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

static bool valid_label(const char *label)
{
    static const char *const labels[] = {
        "com.apple.CommCenter", "com.apple.CommCenterRootHelper",
        "com.apple.CommCenterMobileHelper", "com.apple.abm-helper",
        "com.apple.WirelessRadioManager",
    };
    for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); i++) {
        if (strcmp(label, labels[i]) == 0) return true;
    }
    return false;
}

static void report(const char *label, const char *message)
{
    dprintf(STDOUT_FILENO, "Munch ABM os_log [%s]: %s\n", label, message);
}

enum { LINE_MAX_OUT = 400, LINES_MAX = 6000 };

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
    if (*lines >= LINES_MAX) return;
    if (++*lines == LINES_MAX) {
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

static int relay(const char *label)
{
    char line[8192];
    char buffer[1024];
    size_t length = 0;
    bool seen[sizeof(events) / sizeof(events[0])] = {false};
    bool received = false;
    unsigned lines = 0;

    report(label, "console relay attached");
    for (;;) {
        ssize_t count = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        if (!received) {
            received = true;
            report(label, "first diagnostic bytes received");
        }

        for (ssize_t i = 0; i < count; i++) {
            if (buffer[i] != '\n') {
                if (length < sizeof(line)) line[length++] = buffer[i];
                continue;
            }
            if (length < sizeof(line)) {
                line[length] = '\0';
                report_event(label, line, seen);
            }
            forward(label, line, length, &lines);
            length = 0;
        }
    }
    if (length > 0 && length < sizeof(line)) {
        line[length] = '\0';
        report_event(label, line, seen);
        forward(label, line, length, &lines);
    }
    report(label, "diagnostic stream closed");
    return 0;
}

static int relay_pipe(const char *path, char *label)
{
    int channel[2];
    if (pipe(channel) != 0) return -1;

    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error == 0) {
        error = posix_spawn_file_actions_adddup2(&actions, channel[0], STDIN_FILENO);
        if (error == 0) error = posix_spawn_file_actions_addclose(&actions, channel[0]);
        if (error == 0) error = posix_spawn_file_actions_addclose(&actions, channel[1]);
        if (error == 0) {
            char *args[] = { (char *)path, "--relay", label, NULL };
            pid_t pid;
            error = posix_spawn(&pid, path, &actions, NULL, args, environ);
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    close(channel[0]);
    if (error != 0) {
        close(channel[1]);
        return -1;
    }
    return channel[1];
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--relay") == 0 && valid_label(argv[2]))
        return relay(argv[2]);
    if (argc < 4 || !valid_label(argv[1]) || argv[2][0] != '/') return 64;

    int fd = relay_pipe(argv[0], argv[1]);
    if (fd < 0) {
        report(argv[1], "console relay unavailable");
        if (dup2(STDERR_FILENO, STDOUT_FILENO) < 0) return 74;
    } else {
        if (dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0) return 74;
        close(fd);
    }
    execv(argv[2], &argv[3]);
    return 71;
}
