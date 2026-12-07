/* Experimental software keybag envelope; NOT Apple's serialized keybag format.
 * Platform callbacks supply AES-256 ECB, HMAC-SHA256, and random bytes.
 * JopangJovan/hackios-xnu-kernel-umi 2efb96f
 * AES key wrap: RFC 3394. PBKDF2: RFC 8018. No hardware key binding.
 */
#ifndef HAKIOS_PASSCODE_CRYPTO_H
#define HAKIOS_PASSCODE_CRYPTO_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>

enum { AKS_BAG_SIZE = 136, AKS_BAG_MAC = 104, AKS_ROUNDS = 600000,
       AKS_MAX_SECRET = 128 };
static void aks_wipe(void *p, size_t n) {
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (n--) *v++ = 0;
}
static int aks_equal(const uint8_t *a, const uint8_t *b, size_t n) {
    volatile uint8_t d = 0;
    while (n--) d |= *a++ ^ *b++;
    return d == 0;
}
static void aks_put32(uint8_t *p, uint32_t v) {
    for (int i = 3; i >= 0; --i) { p[i] = (uint8_t)v; v >>= 8; }
}
static uint32_t aks_get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static void aks_xor_counter(uint8_t a[8], unsigned t) {
    for (int i = 7; i >= 0; --i) { a[i] ^= (uint8_t)t; t >>= 8; }
}
static int aks_wrap(const uint8_t kek[32], const uint8_t *in, size_t n, uint8_t *out) {
    uint8_t b[16] = {0};
    if (n < 16 || n > 64 || n % 8) return -1;
    memset(out, 0xa6, 8); memcpy(out + 8, in, n);
    for (unsigned j = 0; j < 6; ++j) {
        for (unsigned i = 1; i <= n / 8; ++i) {
            memcpy(b, out, 8); memcpy(b + 8, out + i * 8, 8);
            if (aks_aes(0, kek, b)) { aks_wipe(b, sizeof(b)); aks_wipe(out, n + 8); return -1; }
            memcpy(out, b, 8); aks_xor_counter(out, (unsigned)(n / 8) * j + i);
            memcpy(out + i * 8, b + 8, 8);
        }
    }
    aks_wipe(b, sizeof(b)); return 0;
}
static int aks_unwrap(const uint8_t kek[32], const uint8_t *in, size_t n, uint8_t *out) {
    uint8_t a[8], r[64], b[16], iv[8];
    if (n < 24 || n > 72 || n % 8) return -1;
    aks_wipe(out, n - 8);
    memcpy(a, in, 8); memcpy(r, in + 8, n - 8); memset(iv, 0xa6, 8);
    int rc = -1;
    for (int j = 5; j >= 0; --j) {
        for (unsigned i = (unsigned)(n / 8 - 1); i > 0; --i) {
            memcpy(b, a, 8); aks_xor_counter(b, (unsigned)(n / 8 - 1) * j + i);
            memcpy(b + 8, r + (i - 1) * 8, 8);
            if (aks_aes(1, kek, b)) goto done;
            memcpy(a, b, 8); memcpy(r + (i - 1) * 8, b + 8, 8);
        }
    }
    if (!aks_equal(a, iv, 8)) goto done;
    memcpy(out, r, n - 8); rc = 0;
done:
    aks_wipe(a, sizeof(a)); aks_wipe(b, sizeof(b)); aks_wipe(r, sizeof(r));
    return rc;
}
static int aks_derive(const uint8_t *pass, size_t len, const uint8_t salt[32],
                      uint32_t rounds, uint8_t out[64]) {
    uint8_t input[36], u[32], t[32], next[32];
    if (!len || len > AKS_MAX_SECRET || !rounds || rounds > AKS_ROUNDS) return -1;
    memcpy(input, salt, 32);
    for (unsigned block = 1; block <= 2; ++block) {
        aks_put32(input + 32, block);
        aks_hmac(pass, len, input, sizeof(input), u); memcpy(t, u, 32);
        for (uint32_t i = 1; i < rounds; ++i) {
            aks_hmac(pass, len, u, sizeof(u), next); memcpy(u, next, 32);
            for (unsigned k = 0; k < 32; ++k) t[k] ^= u[k];
        }
        memcpy(out + (block - 1) * 32, t, 32);
    }
    aks_wipe(input, sizeof(input)); aks_wipe(u, sizeof(u));
    aks_wipe(t, sizeof(t)); aks_wipe(next, sizeof(next)); return 0;
}
static int aks_bag_format(const uint8_t *bag, size_t len) {
    return len == AKS_BAG_SIZE && !memcmp(bag, "HKAKS001", 8) &&
        aks_get32(bag + 8) == 1 && aks_get32(bag + 12) == AKS_ROUNDS;
}
static int aks_seal_bag(const uint8_t *pass, size_t len, const uint8_t uuid[16],
                        const uint8_t master[32], uint8_t bag[AKS_BAG_SIZE]) {
    uint8_t derived[64] = {0}; int rc = -1;
    memset(bag, 0, AKS_BAG_SIZE); memcpy(bag, "HKAKS001", 8);
    aks_put32(bag + 8, 1); aks_put32(bag + 12, AKS_ROUNDS);
    memcpy(bag + 48, uuid, 16);
    if (aks_random(bag + 16, 32) || aks_derive(pass, len, bag + 16, AKS_ROUNDS, derived) ||
        aks_wrap(derived, master, 32, bag + 64)) goto done;
    aks_hmac(derived + 32, 32, bag, AKS_BAG_MAC, bag + AKS_BAG_MAC); rc = 0;
done:
    aks_wipe(derived, sizeof(derived)); if (rc) aks_wipe(bag, AKS_BAG_SIZE); return rc;
}
static int aks_open_bag(const uint8_t *bag, size_t size, const uint8_t *pass, size_t len,
                        uint8_t master[32]) {
    uint8_t derived[64] = {0}, tag[32] = {0}; int rc = -1;
    aks_wipe(master, 32);
    if (!aks_bag_format(bag, size) || aks_derive(pass, len, bag + 16, AKS_ROUNDS, derived)) goto done;
    aks_hmac(derived + 32, 32, bag, AKS_BAG_MAC, tag);
    if (!aks_equal(tag, bag + AKS_BAG_MAC, 32) || aks_unwrap(derived, bag + 64, 40, master)) goto done;
    rc = 0;
done:
    aks_wipe(derived, sizeof(derived)); aks_wipe(tag, sizeof(tag));
    if (rc) aks_wipe(master, 32); return rc;
}
static void aks_class_key(const uint8_t master[32], const uint8_t uuid[16],
                           uint32_t protection, uint8_t out[32]) {
    uint8_t info[36] = {0};
    memcpy(info, "HK-AKS-class-v1", 16); memcpy(info + 16, uuid, 16);
    aks_put32(info + 32, protection); aks_hmac(master, 32, info, sizeof(info), out);
    aks_wipe(info, sizeof(info));
}
#endif
