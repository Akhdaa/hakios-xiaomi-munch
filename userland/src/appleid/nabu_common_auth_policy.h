/* SPDX-License-Identifier: MIT
 * Pure-C, host-testable policy helpers for Nabu 20F66 Common Mainline
 * iCloud (Stage 1B/2), standalone APNs (Stage 3), and Store capability compat.
 */
#ifndef NABU_COMMON_AUTH_POLICY_H
#define NABU_COMMON_AUTH_POLICY_H

#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

/* Parse a toggle flag file ("0"/"false"/"off"/"no" -> false; otherwise true). */
static inline bool nabu_parse_toggle_flag(const char *buf, size_t len) {
    if (!buf || len == 0) return true;
    size_t i = 0;
    while (i < len && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r' || buf[i] == '\n')) ++i;
    if (i >= len) return true;
    if (buf[i] == '0') return false;
    if (len - i >= 5 && strncasecmp(buf + i, "false", 5) == 0) return false;
    if (len - i >= 3 && strncasecmp(buf + i, "off", 3) == 0) return false;
    if (len - i >= 2 && strncasecmp(buf + i, "no", 2) == 0) return false;
    return true;
}

/* Match host against icloud-content.com (exact or subdomain suffix). */
static inline bool nabu_host_is_icloud_content(const char *host) {
    if (!host || !host[0]) return false;
    static const char kSuffix[] = "icloud-content.com";
    const size_t hlen = strlen(host);
    const size_t slen = sizeof(kSuffix) - 1;
    if (hlen < slen) return false;
    if (strncasecmp(host + (hlen - slen), kSuffix, slen) != 0) return false;
    return hlen == slen || host[hlen - slen - 1] == '.';
}

/* Validate strict 0600 (no group/other bits) regular file for P12 / pass files. */
static inline bool nabu_apns_validate_secret_stat(uint32_t st_mode, int64_t st_size, int64_t max_bytes) {
    if (!S_ISREG(st_mode)) return false;
    if ((st_mode & 0077u) != 0u) return false;
    if (st_size <= 0 || st_size > max_bytes) return false;
    return true;
}

/* High-tier capability keys for App Store / installd compatibility (never overrides identity/UDID/serial). */
static inline bool nabu_store_compat_bool_override(const char *key, bool *out_val) {
    static const char *const kTrueCaps[] = {
        "iphone-ipad-minimum-performance-a12",
        "iphone-performance-gaming-tier",
        "DeviceSupportsHDR",
        "DeviceSupports10BitHDR",
        "DeviceSupportsMetalFX",
        "arm64",
        "64-bit-arm",
        "metal",
        "opengles-1",
        "opengles-2",
        "opengles-3",
        "arkit",
        "gamekit",
        "gyroscope",
        "accelerometer",
        "magnetometer",
        "front-facing-camera",
        "rear-facing-camera",
        "still-camera",
        "auto-focus-camera",
        "video-camera",
        "wifi",
        "bluetooth",
        "bluetooth-le",
        "location-services",
        "microphone",
        "speaker",
        "peer-peer",
    };
    if (!key || !key[0]) return false;
    for (size_t i = 0; i < sizeof(kTrueCaps) / sizeof(kTrueCaps[0]); ++i) {
        if (strcmp(key, kTrueCaps[i]) == 0) {
            if (out_val) *out_val = true;
            return true;
        }
    }
    return false;
}

#endif
