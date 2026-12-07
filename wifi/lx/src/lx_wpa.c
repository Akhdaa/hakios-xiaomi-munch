/*
 * SPDX-License-Identifier: APSL-2.0
 * WPA3-SAE portions from dekefake/hackios-op8pro 37f3812.
 */
/* Based on xiongnemo/hakios-alioth a26de6c devices/redmi-k40/overlays/wifi/lx/src/lx_wpa.c. */
/*
 * The arithmetic of WPA2 with a passphrase (lx_wpa.h): SHA-1 and HMAC over it (FIPS 180, RFC
 * 2104), the key of a name and a passphrase (PBKDF2, RFC 8018), the function that makes the
 * handshake's keys out of that key, two addresses and two nonces (IEEE 802.11-2020, 12.7.1.2),
 * AES decryption and the unwrapping of a key with it (FIPS 197, RFC 3394), and the messages of
 * the four-way and the group-key handshake (12.7.6, 12.7.7; figure 12-35 is the layout).
 *
 * Nothing here is taken from another implementation; the tests in tools/wpa-test check it
 * against the standards' own examples and against Python's hashlib and "cryptography".
 * Nothing here is written for speed, and nothing here says a key in a message.
 */
#ifdef _KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#else
#include <stdint.h>
#include <string.h>
#endif

#include "lx_wpa.h"

/*
 * (2026-12-06, W8) Zeros over what held a key or a step of making one, through a volatile pointer: a memset() of a buffer
 * that is not read again before it goes out of scope is a store the compiler may leave out. Used by the strict paths
 * (wifi_wpa_strict, lx_wpa.h) only; what was there before is left as it was.
 * from oosexgang/hakios-xnu-kernel common 90ba7305: wifi: the WPA2 handshake keeps keys only from a message 3 that
 * passed every check ... keys wiped
 */
static void
wipe(void *buffer, unsigned length)
{
	volatile uint8_t *at = buffer;

	while (length-- != 0) {
		*at++ = 0;
	}
}

/* ---- SHA-1 ------------------------------------------------------------------------------------ */

struct sha1 {
	uint32_t h[5];
	uint64_t length;			/* bytes so far */
	uint8_t block[64];
};

static uint32_t
rol(uint32_t x, unsigned n)
{
	return (x << n | x >> (32 - n));
}

static void
sha1_block(uint32_t h[5], const uint8_t *p)
{
	uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];

	for (unsigned t = 0; t < 16; t++) {
		w[t] = (uint32_t)p[4 * t] << 24 | (uint32_t)p[4 * t + 1] << 16 | (uint32_t)p[4 * t + 2] << 8 | p[4 * t + 3];
	}
	for (unsigned t = 16; t < 80; t++) {
		w[t] = rol(w[t - 3] ^ w[t - 8] ^ w[t - 14] ^ w[t - 16], 1);
	}
	for (unsigned t = 0; t < 80; t++) {
		uint32_t f = t < 20 ? ((b & c) | (~b & d)) + 0x5a827999 : t < 40 ? (b ^ c ^ d) + 0x6ed9eba1 : t < 60 ?
		    ((b & c) | (b & d) | (c & d)) + 0x8f1bbcdc : (b ^ c ^ d) + 0xca62c1d6;
		uint32_t next = rol(a, 5) + f + e + w[t];

		e = d;
		d = c;
		c = rol(b, 30);
		b = a;
		a = next;
	}
	h[0] += a;
	h[1] += b;
	h[2] += c;
	h[3] += d;
	h[4] += e;
}

static void
sha1_begin(struct sha1 *s)
{
	s->h[0] = 0x67452301;
	s->h[1] = 0xefcdab89;
	s->h[2] = 0x98badcfe;
	s->h[3] = 0x10325476;
	s->h[4] = 0xc3d2e1f0;
	s->length = 0;
}

static void
sha1_more(struct sha1 *s, const uint8_t *data, unsigned length)
{
	for (unsigned i = 0; i < length; i++) {
		s->block[s->length++ % 64] = data[i];
		if (s->length % 64 == 0) {
			sha1_block(s->h, s->block);
		}
	}
}

static void
sha1_end(struct sha1 *s, uint8_t digest[20])
{
	uint64_t bits = s->length * 8;
	uint8_t tail[8];

	sha1_more(s, (const uint8_t *)"\x80", 1);
	while (s->length % 64 != 56) {
		sha1_more(s, (const uint8_t *)"", 1);
	}
	for (unsigned i = 0; i < 8; i++) {
		tail[i] = (uint8_t)(bits >> (56 - 8 * i));
	}
	sha1_more(s, tail, 8);
	for (unsigned i = 0; i < 20; i++) {
		digest[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
	}
}

/* HMAC-SHA1 of several pieces in a row. */
static void
hmac_sha1(const uint8_t *key, unsigned key_length, const uint8_t *const pieces[], const unsigned lengths[], unsigned count,
    uint8_t digest[20])
{
	uint8_t pad[64], hashed[20], inner[20];
	struct sha1 s;

	if (key_length > 64) {
		sha1_begin(&s);
		sha1_more(&s, key, key_length);
		sha1_end(&s, hashed);
		key = hashed;
		key_length = 20;
	}
	for (unsigned i = 0; i < 64; i++) {
		pad[i] = (i < key_length ? key[i] : 0) ^ 0x36;
	}
	sha1_begin(&s);
	sha1_more(&s, pad, 64);
	for (unsigned i = 0; i < count; i++) {
		sha1_more(&s, pieces[i], lengths[i]);
	}
	sha1_end(&s, inner);
	for (unsigned i = 0; i < 64; i++) {
		pad[i] ^= 0x36 ^ 0x5c;
	}
	sha1_begin(&s);
	sha1_more(&s, pad, 64);
	sha1_more(&s, inner, 20);
	sha1_end(&s, digest);
	memset(pad, 0, sizeof(pad));
	memset(inner, 0, sizeof(inner));
}

/* ---- SHA-256, HMAC-SHA256 and the standard's KDF (for SAE and its key management, AKM 8) ------------------ */

struct sha256 {
	uint32_t h[8];
	uint64_t length;
	uint8_t block[64];
};

static const uint32_t sha256_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
	0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
	0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
	0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
	0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
	0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t
ror(uint32_t x, unsigned n)
{
	return (x >> n | x << (32 - n));
}

static void
sha256_block(uint32_t h[8], const uint8_t *p)
{
	uint32_t w[64], v[8];

	for (unsigned t = 0; t < 16; t++) {
		w[t] = (uint32_t)p[4 * t] << 24 | (uint32_t)p[4 * t + 1] << 16 | (uint32_t)p[4 * t + 2] << 8 | p[4 * t + 3];
	}
	for (unsigned t = 16; t < 64; t++) {
		uint32_t s0 = ror(w[t - 15], 7) ^ ror(w[t - 15], 18) ^ w[t - 15] >> 3;
		uint32_t s1 = ror(w[t - 2], 17) ^ ror(w[t - 2], 19) ^ w[t - 2] >> 10;

		w[t] = w[t - 16] + s0 + w[t - 7] + s1;
	}
	memcpy(v, h, sizeof(v));
	for (unsigned t = 0; t < 64; t++) {
		uint32_t t1 = v[7] + (ror(v[4], 6) ^ ror(v[4], 11) ^ ror(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + sha256_k[t] + w[t];
		uint32_t t2 = (ror(v[0], 2) ^ ror(v[0], 13) ^ ror(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));

		memmove(v + 1, v, 7 * sizeof(v[0]));
		v[4] += t1;
		v[0] = t1 + t2;
	}
	for (unsigned i = 0; i < 8; i++) {
		h[i] += v[i];
	}
}

static void
sha256_begin(struct sha256 *s)
{
	static const uint32_t start[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab,
		                           0x5be0cd19 };

	memcpy(s->h, start, sizeof(start));
	s->length = 0;
}

static void
sha256_more(struct sha256 *s, const uint8_t *data, unsigned length)
{
	for (unsigned i = 0; i < length; i++) {
		s->block[s->length++ % 64] = data[i];
		if (s->length % 64 == 0) {
			sha256_block(s->h, s->block);
		}
	}
}

static void
sha256_end(struct sha256 *s, uint8_t digest[32])
{
	uint64_t bits = s->length * 8;
	uint8_t tail[8];

	sha256_more(s, (const uint8_t *)"\x80", 1);
	while (s->length % 64 != 56) {
		sha256_more(s, (const uint8_t *)"", 1);
	}
	for (unsigned i = 0; i < 8; i++) {
		tail[i] = (uint8_t)(bits >> (56 - 8 * i));
	}
	sha256_more(s, tail, 8);
	for (unsigned i = 0; i < 32; i++) {
		digest[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
	}
}

void
lx_wpa_hmac_sha256(const unsigned char *key, unsigned key_length, const unsigned char *const pieces[], const unsigned lengths[],
    unsigned count, unsigned char digest[32])
{
	uint8_t pad[64], hashed[32], inner[32];
	struct sha256 s;

	if (key_length > 64) {
		sha256_begin(&s);
		sha256_more(&s, key, key_length);
		sha256_end(&s, hashed);
		key = hashed;
		key_length = 32;
	}
	for (unsigned i = 0; i < 64; i++) {
		pad[i] = (i < key_length ? key[i] : 0) ^ 0x36;
	}
	sha256_begin(&s);
	sha256_more(&s, pad, 64);
	for (unsigned i = 0; i < count; i++) {
		sha256_more(&s, pieces[i], lengths[i]);
	}
	sha256_end(&s, inner);
	for (unsigned i = 0; i < 64; i++) {
		pad[i] ^= 0x36 ^ 0x5c;
	}
	sha256_begin(&s);
	sha256_more(&s, pad, 64);
	sha256_more(&s, inner, 32);
	sha256_end(&s, digest);
	memset(pad, 0, sizeof(pad));
	memset(inner, 0, sizeof(inner));
	memset(hashed, 0, sizeof(hashed));
}

/*
 * IEEE 802.11-2020, 12.7.1.6.2, KDF-SHA-256: HMAC-SHA256(key, i || label || context || length) for i = 1, 2, ...,
 * i and length (in bits) as 16-bit little-endian numbers; `bits` of it (a multiple of 8) to `out`.
 */
void
lx_wpa_kdf_sha256(const unsigned char *key, unsigned key_length, const char *label, const unsigned char *context,
    unsigned context_length, unsigned char *out, unsigned bits)
{
	uint8_t i_bytes[2], length_bytes[2] = { (uint8_t)bits, (uint8_t)(bits >> 8) }, digest[32];
	const uint8_t *pieces[4] = { i_bytes, (const uint8_t *)label, context, length_bytes };
	const unsigned lengths[4] = { 2, (unsigned)strlen(label), context_length, 2 };

	for (unsigned i = 1, done = 0; done < bits / 8; i++, done += 32) {
		i_bytes[0] = (uint8_t)i;
		i_bytes[1] = (uint8_t)(i >> 8);
		lx_wpa_hmac_sha256(key, key_length, pieces, lengths, 4, digest);
		memcpy(out + done, digest, bits / 8 - done < 32 ? bits / 8 - done : 32);
	}
	memset(digest, 0, sizeof(digest));
}


/* ---- MD5 and RC4 for RSN's legacy TKIP key descriptor (version 1) ------------------------------ */

struct md5 {
	uint32_t h[4];
	uint64_t length;
	uint8_t block[64];
};

static uint32_t
md5_rol(uint32_t x, unsigned n)
{
	return (x << n) | (x >> (32 - n));
}

static void
md5_block(uint32_t h[4], const uint8_t *p)
{
	static const uint32_t k[64] = {
		0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
		0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
		0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
		0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
		0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
		0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
		0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
		0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391
	};
	static const uint8_t shifts[64] = {
		7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22, 5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
		4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23, 6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
	};
	uint32_t m[16], a = h[0], b = h[1], c = h[2], d = h[3];

	for (unsigned i = 0; i < 16; i++) {
		m[i] = (uint32_t)p[4 * i] | (uint32_t)p[4 * i + 1] << 8 | (uint32_t)p[4 * i + 2] << 16 | (uint32_t)p[4 * i + 3] << 24;
	}
	for (unsigned i = 0; i < 64; i++) {
		uint32_t f;
		unsigned g;

		if (i < 16) {
			f = (b & c) | (~b & d); g = i;
		} else if (i < 32) {
			f = (d & b) | (~d & c); g = (5 * i + 1) & 15;
		} else if (i < 48) {
			f = b ^ c ^ d; g = (3 * i + 5) & 15;
		} else {
			f = c ^ (b | ~d); g = (7 * i) & 15;
		}
		uint32_t next = b + md5_rol(a + f + k[i] + m[g], shifts[i]);
		a = d; d = c; c = b; b = next;
	}
	h[0] += a; h[1] += b; h[2] += c; h[3] += d;
}

static void
md5_begin(struct md5 *s)
{
	s->h[0] = 0x67452301; s->h[1] = 0xefcdab89; s->h[2] = 0x98badcfe; s->h[3] = 0x10325476;
	s->length = 0;
}

static void
md5_more(struct md5 *s, const uint8_t *p, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		s->block[s->length++ % 64] = p[i];
		if (s->length % 64 == 0) md5_block(s->h, s->block);
	}
}

static void
md5_end(struct md5 *s, uint8_t out[16])
{
	uint64_t bits = s->length * 8;
	uint8_t tail[8];
	md5_more(s, (const uint8_t *)"\x80", 1);
	while (s->length % 64 != 56) md5_more(s, (const uint8_t *)"", 1);
	for (unsigned i = 0; i < 8; i++) tail[i] = (uint8_t)(bits >> (8 * i));
	md5_more(s, tail, 8);
	for (unsigned i = 0; i < 16; i++) out[i] = (uint8_t)(s->h[i / 4] >> (8 * (i % 4)));
}

static void
hmac_md5(const uint8_t *key, unsigned key_length, const uint8_t *const pieces[], const unsigned lengths[], unsigned count,
	uint8_t out[16])
{
	uint8_t pad[64] = { 0 }, inner[16];
	struct md5 s;
	if (key_length > sizeof(pad)) {
		md5_begin(&s); md5_more(&s, key, key_length); md5_end(&s, inner); key = inner; key_length = sizeof(inner);
	}
	for (unsigned i = 0; i < sizeof(pad); i++) pad[i] = (i < key_length ? key[i] : 0) ^ 0x36;
	md5_begin(&s); md5_more(&s, pad, sizeof(pad));
	for (unsigned i = 0; i < count; i++) md5_more(&s, pieces[i], lengths[i]);
	md5_end(&s, inner);
	for (unsigned i = 0; i < sizeof(pad); i++) pad[i] ^= 0x36 ^ 0x5c;
	md5_begin(&s); md5_more(&s, pad, sizeof(pad)); md5_more(&s, inner, sizeof(inner)); md5_end(&s, out);
	memset(pad, 0, sizeof(pad)); memset(inner, 0, sizeof(inner));
}

static void
rc4_crypt(const uint8_t *key, unsigned key_length, uint8_t *data, unsigned length)
{
	uint8_t s[256], j = 0, i = 0, t;
	for (unsigned n = 0; n < 256; n++) s[n] = (uint8_t)n;
	for (unsigned n = 0; n < 256; n++) {
		j = (uint8_t)(j + s[n] + key[n % key_length]); t = s[n]; s[n] = s[j]; s[j] = t;
	}
	j = 0;
	for (unsigned n = 0; n < 256 + length; n++) {
		i++; j = (uint8_t)(j + s[i]); t = s[i]; s[i] = s[j]; s[j] = t;
		uint8_t stream = s[(uint8_t)(s[i] + s[j])];
		if (n >= 256) data[n - 256] ^= stream;
	}
	memset(s, 0, sizeof(s));
}

/* ---- the key of a name and a passphrase -------------------------------------------------------- */

/* PBKDF2 with HMAC-SHA1, 4096 rounds, 32 bytes: two blocks of 20, of the second the first 12. */
void
lx_wpa_pmk(const unsigned char *passphrase, unsigned passphrase_length, const unsigned char *name, unsigned name_length,
    unsigned char pmk[32])
{
	for (unsigned block = 1; block <= 2; block++) {
		const uint8_t number[4] = { 0, 0, 0, (uint8_t)block };
		const uint8_t *first[2] = { name, number };
		const unsigned first_lengths[2] = { name_length, 4 };
		uint8_t u[20], sum[20];

		hmac_sha1(passphrase, passphrase_length, first, first_lengths, 2, u);
		memcpy(sum, u, 20);
		for (unsigned round = 1; round < 4096; round++) {
			const uint8_t *again[1] = { u };
			const unsigned again_lengths[1] = { 20 };

			hmac_sha1(passphrase, passphrase_length, again, again_lengths, 1, u);
			for (unsigned i = 0; i < 20; i++) {
				sum[i] ^= u[i];
			}
		}
		memcpy(pmk + 20 * (block - 1), sum, block == 1 ? 20 : 12);
		memset(u, 0, sizeof(u));
		memset(sum, 0, sizeof(sum));
	}
}

/* The standard's PRF: HMAC-SHA1 of (label, a zero byte, data, a counter byte), block after block. */
static void
prf(const uint8_t *key, unsigned key_length, const char *label, const uint8_t *data, unsigned data_length, uint8_t *out,
    unsigned out_length)
{
	uint8_t zero = 0, counter = 0, digest[20];
	const uint8_t *pieces[4] = { (const uint8_t *)label, &zero, data, &counter };
	const unsigned lengths[4] = { (unsigned)strlen(label), 1, data_length, 1 };

	for (unsigned done = 0; done < out_length; done += 20, counter++) {
		hmac_sha1(key, key_length, pieces, lengths, 4, digest);
		memcpy(out + done, digest, out_length - done < 20 ? out_length - done : 20);
	}
	memset(digest, 0, sizeof(digest));
}

/* ---- AES-128, decryption only, and the unwrapping of a key --------------------------------------- */

static uint8_t sbox[256], inverse_sbox[256];

static uint8_t
times(uint8_t a, uint8_t b)			/* in GF(2^8) modulo x^8 + x^4 + x^3 + x + 1 */
{
	uint8_t product = 0;

	for (; b != 0; b >>= 1) {
		if (b & 1) {
			product ^= a;
		}
		a = (uint8_t)(a << 1 ^ (a & 0x80 ? 0x1b : 0));
	}
	return (product);
}

/* FIPS 197, 5.1.1: a byte's inverse in the field, then the affine map. */
static void
aes_tables(void)
{
	if (sbox[0] != 0) {
		return;
	}
	for (unsigned x = 0; x < 256; x++) {
		uint8_t inverse = 0, s;

		for (unsigned y = 1; y < 256 && x != 0; y++) {
			if (times((uint8_t)x, (uint8_t)y) == 1) {
				inverse = (uint8_t)y;
				break;
			}
		}
		s = inverse;
		for (unsigned i = 1; i < 5; i++) {
			s ^= (uint8_t)(inverse << i | inverse >> (8 - i));
		}
		s ^= 0x63;
		sbox[x] = s;
		inverse_sbox[s] = (uint8_t)x;
	}
}

static void
aes_keys(const uint8_t key[16], uint8_t round_keys[176])
{
	uint8_t constant = 1;

	aes_tables();
	memcpy(round_keys, key, 16);
	for (unsigned i = 16; i < 176; i += 4) {
		uint8_t word[4];

		memcpy(word, round_keys + i - 4, 4);
		if (i % 16 == 0) {
			uint8_t first = word[0];

			word[0] = sbox[word[1]] ^ constant;
			word[1] = sbox[word[2]];
			word[2] = sbox[word[3]];
			word[3] = sbox[first];
			constant = times(constant, 2);
		}
		for (unsigned j = 0; j < 4; j++) {
			round_keys[i + j] = round_keys[i - 16 + j] ^ word[j];
		}
	}
}

/* FIPS 197, 5.3: the inverse cipher on one block (bytes in column order: byte r of column c is s[4c + r]). */
static void
aes_decrypt(const uint8_t round_keys[176], uint8_t s[16])
{
	for (unsigned i = 0; i < 16; i++) {
		s[i] ^= round_keys[160 + i];
	}
	for (int round = 9; round >= 0; round--) {
		uint8_t t[16];

		for (unsigned c = 0; c < 4; c++) {		/* the rows shifted back, and the bytes substituted back */
			for (unsigned r = 0; r < 4; r++) {
				t[4 * ((c + r) % 4) + r] = inverse_sbox[s[4 * c + r]];
			}
		}
		for (unsigned i = 0; i < 16; i++) {
			t[i] ^= round_keys[16 * round + i];
		}
		if (round == 0) {
			memcpy(s, t, 16);
			memset(t, 0, sizeof(t));	/* the last block is part of the key unwrapped */
			break;
		}
		for (unsigned c = 0; c < 4; c++) {		/* the columns mixed back */
			const uint8_t *a = t + 4 * c;

			s[4 * c + 0] = times(a[0], 14) ^ times(a[1], 11) ^ times(a[2], 13) ^ times(a[3], 9);
			s[4 * c + 1] = times(a[0], 9) ^ times(a[1], 14) ^ times(a[2], 11) ^ times(a[3], 13);
			s[4 * c + 2] = times(a[0], 13) ^ times(a[1], 9) ^ times(a[2], 14) ^ times(a[3], 11);
			s[4 * c + 3] = times(a[0], 11) ^ times(a[1], 13) ^ times(a[2], 9) ^ times(a[3], 14);
		}
	}
}

static void
aes_encrypt(const uint8_t round_keys[176], uint8_t s[16])
{
	for (unsigned i = 0; i < 16; i++) {
		s[i] ^= round_keys[i];
	}
	for (unsigned round = 1; round <= 10; round++) {
		uint8_t t[16];

		for (unsigned c = 0; c < 4; c++) {		/* the bytes substituted, and the rows shifted */
			for (unsigned r = 0; r < 4; r++) {
				t[4 * c + r] = sbox[s[4 * ((c + r) % 4) + r]];
			}
		}
		if (round != 10) {
			for (unsigned c = 0; c < 4; c++) {	/* the columns mixed */
				const uint8_t a0 = t[4 * c], a1 = t[4 * c + 1], a2 = t[4 * c + 2], a3 = t[4 * c + 3];

				t[4 * c + 0] = times(a0, 2) ^ times(a1, 3) ^ a2 ^ a3;
				t[4 * c + 1] = a0 ^ times(a1, 2) ^ times(a2, 3) ^ a3;
				t[4 * c + 2] = a0 ^ a1 ^ times(a2, 2) ^ times(a3, 3);
				t[4 * c + 3] = times(a0, 3) ^ a1 ^ a2 ^ times(a3, 2);
			}
		}
		for (unsigned i = 0; i < 16; i++) {
			s[i] = t[i] ^ round_keys[16 * round + i];
		}
	}
}


void
lx_wpa_cmac(const unsigned char key[16], const unsigned char *const pieces[], const unsigned lengths[], unsigned count,
    unsigned char mac[16])
{
	uint8_t round_keys[176], k1[16] = { 0 }, k2[16], x[16] = { 0 }, block[16];
	unsigned total = 0, filled = 0, seen = 0;

	aes_keys(key, round_keys);
	aes_encrypt(round_keys, k1);			/* L = AES(K, 0), then the subkeys */
	for (unsigned round = 0; round < 2; round++) {
		uint8_t *k = round == 0 ? k1 : k2, *from = round == 0 ? k1 : k1, carry = from[0] & 0x80;
		uint8_t shifted[16];

		for (unsigned i = 0; i < 16; i++) {
			shifted[i] = (uint8_t)(from[i] << 1 | (i < 15 ? from[i + 1] >> 7 : 0));
		}
		shifted[15] ^= carry ? 0x87 : 0;
		memcpy(k, shifted, 16);
	}
	for (unsigned i = 0; i < count; i++) {
		total += lengths[i];
	}
	/* every block but the last goes through as it is; the last is completed with K1 (whole) or K2 (padded) */
	for (unsigned i = 0; i < count; i++) {
		for (unsigned j = 0; j < lengths[i]; j++) {
			if (filled == 16) {
				for (unsigned b = 0; b < 16; b++) {
					x[b] ^= block[b];
				}
				aes_encrypt(round_keys, x);
				filled = 0;
			}
			block[filled++] = pieces[i][j];
			seen++;
		}
	}
	if (total != 0 && filled == 16) {
		for (unsigned b = 0; b < 16; b++) {
			x[b] ^= block[b] ^ k1[b];
		}
	} else {
		block[filled] = 0x80;
		for (unsigned b = filled + 1; b < 16; b++) {
			block[b] = 0;
		}
		for (unsigned b = 0; b < 16; b++) {
			x[b] ^= block[b] ^ k2[b];
		}
	}
	aes_encrypt(round_keys, x);
	memcpy(mac, x, 16);
	memset(round_keys, 0, sizeof(round_keys));
	memset(k1, 0, sizeof(k1));
	memset(k2, 0, sizeof(k2));
	(void)seen;
}


/*
 * RFC 3394, 2.2.2: `wrapped` is 8 bytes longer than what comes out, which goes to `plain`. 0, or -1
 * if the length is not one a wrapped key has or the check value does not come out.
 */
static int
aes_unwrap(const uint8_t kek[16], const uint8_t *wrapped, unsigned length, uint8_t *plain)
{
	unsigned n = length / 8 - 1;
	uint8_t round_keys[176], a[8], block[16];
	int good = 0;

	if (length % 8 != 0 || length < 24) {
		return (-1);
	}
	aes_keys(kek, round_keys);
	memcpy(a, wrapped, 8);
	memcpy(plain, wrapped + 8, 8 * n);
	for (int j = 5; j >= 0; j--) {
		for (unsigned i = n; i >= 1; i--) {
			uint64_t t = (uint64_t)n * (unsigned)j + i;

			memcpy(block, a, 8);
			for (unsigned k = 0; k < 8; k++) {
				block[7 - k] ^= (uint8_t)(t >> (8 * k));
			}
			memcpy(block + 8, plain + 8 * (i - 1), 8);
			aes_decrypt(round_keys, block);
			memcpy(a, block, 8);
			memcpy(plain + 8 * (i - 1), block + 8, 8);
		}
	}
	for (unsigned i = 0; i < 8; i++) {
		good |= a[i] ^ 0xa6;
	}
	memset(round_keys, 0, sizeof(round_keys));
	memset(block, 0, sizeof(block));
	memset(a, 0, sizeof(a));
	return (good == 0 ? 0 : -1);
}

/* ---- the handshake -------------------------------------------------------------------------------- */

/*
 * A key message, after the four bytes every EAPOL frame begins with (version, type 3, length):
 *   4 the kind of descriptor (2: RSN)     5 what the message is (bits below)     7 key length
 *   9 replay counter (8)     17 nonce (32)     49 IV (16)     65 RSC (8)     73 reserved (8)
 *   81 MIC (16)     97 length of the key data     99 key data
 */
#define AT_KIND		4
#define AT_INFO		5
#define AT_REPLAY	9
#define AT_NONCE	17
#define AT_IV		49
#define AT_RSC		65
#define AT_MIC		81
#define AT_DATA_LENGTH	97
#define AT_DATA		99
#define MESSAGE_MOST	640

#define INFO_VERSION	0x0007			/* descriptor version: 1 legacy RC4/MD5, 2 AES/SHA1 */
#define INFO_PAIRWISE	0x0008
#define INFO_INSTALL	0x0040
#define INFO_ACK	0x0080
#define INFO_MIC	0x0100
#define INFO_SECURE	0x0200
#define INFO_ENCRYPTED	0x1000

static unsigned
version_of(const struct lx_wpa *wpa)
{
	return wpa->akm == LX_WPA_AKM_SAE ? 0 : wpa->descriptor_version == 1 ? 1 : 2;
}

/* A message's MIC with `kck`: the handshake's own (wpa->kck), or (strict) keys not yet the handshake's. */
static void
mic_with(const struct lx_wpa *wpa, const uint8_t kck[16], const uint8_t *message, unsigned length, uint8_t mic[16])
{
	const uint8_t zeros[16] = { 0 };
	const uint8_t *pieces[3] = { message, zeros, message + AT_MIC + 16 };
	const unsigned lengths[3] = { AT_MIC, 16, length - AT_MIC - 16 };
	if (wpa->akm == LX_WPA_AKM_SAE) {
		lx_wpa_cmac(kck, pieces, lengths, 3, mic);
	} else if (wpa->descriptor_version == 1) {
		hmac_md5(kck, 16, pieces, lengths, 3, mic);
	} else {
		uint8_t digest[20];
		hmac_sha1(kck, 16, pieces, lengths, 3, digest);
		memcpy(mic, digest, 16);
		memset(digest, 0, sizeof(digest));
	}
}

/*
 * The keys of the handshake and the pairwise key, from the PMK, both addresses, our nonce and the access point's
 * `peer_nonce`, into `keys`: the KCK (0-15), the KEK (16-31) and the TK (32-47, or 32-63 for TKIP); its length to `*tk`.
 */
static void
derive_keys(const struct lx_wpa *wpa, const uint8_t peer_nonce[32], uint8_t keys[64], unsigned *tk)
{
	uint8_t data[76];
	unsigned key_length = wpa->pairwise_length == 32 ? 32 : 16;
	int own_first = memcmp(wpa->own, wpa->peer, 6) < 0, own_nonce_first = memcmp(wpa->own_nonce, peer_nonce, 32) < 0;

	memcpy(data, own_first ? wpa->own : wpa->peer, 6);
	memcpy(data + 6, own_first ? wpa->peer : wpa->own, 6);
	memcpy(data + 12, own_nonce_first ? wpa->own_nonce : peer_nonce, 32);
	memcpy(data + 44, own_nonce_first ? peer_nonce : wpa->own_nonce, 32);
	if (wpa->akm == LX_WPA_AKM_SAE) {
		lx_wpa_kdf_sha256(wpa->pmk, 32, "Pairwise key expansion", data, sizeof(data), keys, 8 * (32 + key_length));
	} else {
		prf(wpa->pmk, 32, "Pairwise key expansion", data, sizeof(data), keys, 32 + key_length);
	}
	*tk = key_length;
}

/* The keys of the handshake and the pairwise key, from the PMK, both addresses and both nonces. */
static void
derive(struct lx_wpa *wpa)
{
	uint8_t keys[64];
	unsigned key_length;

	derive_keys(wpa, wpa->peer_nonce, keys, &key_length);
	memcpy(wpa->kck, keys, 16);
	memcpy(wpa->kek, keys + 16, 16);
	memcpy(wpa->pairwise, keys + 32, key_length);
	wpa->pairwise_length = key_length;
	memset(keys, 0, sizeof(keys));
	wpa->have_keys = 1;
}

/* Our message in answer to `message`: the same counter, our bits, our nonce and key data if any, signed with `kck`. */
static void
answer_with(const struct lx_wpa *wpa, const uint8_t kck[16], const uint8_t *message, unsigned info, const uint8_t *nonce,
    const uint8_t *data, unsigned data_length, uint8_t *reply, unsigned *reply_length);

/* Our message in answer to `message`: the same counter, our bits, our nonce and key data if any, signed. */
static void
answer(const struct lx_wpa *wpa, const uint8_t *message, unsigned info, const uint8_t *nonce, const uint8_t *data,
    unsigned data_length, uint8_t *reply, unsigned *reply_length)
{
	answer_with(wpa, wpa->kck, message, info, nonce, data, data_length, reply, reply_length);
}

static void
answer_with(const struct lx_wpa *wpa, const uint8_t kck[16], const uint8_t *message, unsigned info, const uint8_t *nonce,
    const uint8_t *data, unsigned data_length, uint8_t *reply, unsigned *reply_length)
{
	unsigned length = AT_DATA + data_length;

	memset(reply, 0, length);
	reply[0] = message[0];
	reply[1] = 3;
	reply[2] = (uint8_t)((length - 4) >> 8);
	reply[3] = (uint8_t)(length - 4);
	reply[AT_KIND] = 2;
	info = (info & ~7u) | version_of(wpa);
	reply[AT_INFO] = (uint8_t)(info >> 8);
	reply[AT_INFO + 1] = (uint8_t)info;
	memcpy(reply + AT_REPLAY, message + AT_REPLAY, 8);
	if (nonce != NULL) {
		memcpy(reply + AT_NONCE, nonce, 32);
	}
	reply[AT_DATA_LENGTH] = (uint8_t)(data_length >> 8);
	reply[AT_DATA_LENGTH + 1] = (uint8_t)data_length;
	if (data_length != 0) {
		memcpy(reply + AT_DATA, data, data_length);
	}
	mic_with(wpa, kck, reply, length, reply + AT_MIC);
	*reply_length = length;
}

/* The group key among what message 3 (or a group message) carries: an element 0xdd of the suite 00-0f-ac, kind 1. */
static int
group_key(struct lx_wpa *wpa, const uint8_t *data, unsigned length, const uint8_t *counter, int pairwise, int strict, int *fresh)
{
	const uint8_t *gtk = NULL, *igtk = NULL;
	int sae = wpa->akm == LX_WPA_AKM_SAE;

	for (unsigned at = 0; at + 2 <= length && at + 2 + data[at + 1] <= length; at += 2 + data[at + 1]) {
		const uint8_t *e = data + at;

		if (e[0] == 0xdd && e[1] == 0) {
			break;
		}
		if (e[0] != 0xdd || e[1] < 4 || e[2] != 0 || e[3] != 0x0f || e[4] != 0xac) {
			continue;
		}
		if (gtk == NULL && e[5] == 1 && (e[1] == 22 || (!sae && e[1] == 38)) && (e[6] & 3) != 0) {
			gtk = e;
			if (!sae) {
				break;
			}
		}
		if (sae && e[5] == 9 && e[1] == 28 && (e[6] == 4 || e[6] == 5) && e[7] == 0) {
			igtk = e;
		}
	}
	if (gtk == NULL || (sae && pairwise && igtk == NULL)) {
		return -1;
	}
	unsigned group_index = gtk[6] & 3, group_length = gtk[1] - 6u;
	unsigned changed = 0;

	for (unsigned i = 0; strict && i < group_length; i++) {
		changed |= gtk[8 + i] ^ wpa->group[i];
	}
	*fresh = !strict || changed != 0 || group_length != wpa->group_length || group_index != wpa->group_index;
	if (*fresh) {
		wpa->group_index = group_index;
		wpa->group_length = group_length;
		memcpy(wpa->group, gtk + 8, group_length);
		memcpy(wpa->group_counter, counter, 8);
	}
	if (igtk != NULL && (!strict || !wpa->have_igtk || wpa->igtk_index != igtk[6] ||
	    memcmp(wpa->igtk, igtk + 14, sizeof(wpa->igtk)) != 0)) {
		wpa->igtk_index = igtk[6];
		memcpy(wpa->igtk_counter, igtk + 8, sizeof(wpa->igtk_counter));
		memcpy(wpa->igtk, igtk + 14, sizeof(wpa->igtk));
		wpa->have_igtk = 1;
	}
	return 0;
}

/* Message 3's RSN element and RSNXE, the first of each in its key data, against the beacon's (IEEE 802.11-2020, 12.7.6.4) */
static int
same_elements(const struct lx_wpa *wpa, const uint8_t *data, unsigned length)
{
	const uint8_t *rsn = NULL, *rsnxe = NULL;

	for (unsigned at = 0; at + 2 <= length && at + 2 + data[at + 1] <= length; at += 2 + data[at + 1]) {
		if (data[at] == 48 && rsn == NULL) {
			rsn = data + at;
		} else if (data[at] == 244 && rsnxe == NULL) {
			rsnxe = data + at;
		}
	}
	if (rsn == NULL || 2u + rsn[1] != wpa->peer_rsn_length || memcmp(rsn, wpa->peer_rsn, wpa->peer_rsn_length) != 0) {
		return (0);
	}
	if ((rsnxe == NULL) != (wpa->peer_rsnxe == NULL)) {
		return (0);
	}
	return (rsnxe == NULL || (2u + rsnxe[1] == wpa->peer_rsnxe_length && memcmp(rsnxe, wpa->peer_rsnxe, wpa->peer_rsnxe_length) == 0));
}

int
lx_wpa_message(struct lx_wpa *wpa, const unsigned char *message, unsigned length, unsigned char *reply, unsigned *reply_length,
    const char **why)
{
	uint8_t mic[16], data[MESSAGE_MOST], made[64];
	unsigned info, body, data_length, difference = 0, made_length = 0;
	const char *nothing;
	/*
	 * (2026-12-06, W8; wifi_wpa_strict 1, lx_wpa.h) The keys of a message 1 sign our message 2 and are then forgotten: they
	 * are not the keys until a message 3 signed with them has passed every check (the standard's temporary PTK, "TPTK").
	 * Message 3 is checked with keys made from the nonce it carries itself -- the access point's, the same in its messages
	 * 1 and 3 -- and from ours, the same in every message 2 we send. One unsigned message 1 forged between the access
	 * point's and its message 3 then neither replaces keys in use nor has the genuine message 3 refused, as it would if
	 * only the last message 1's keys were kept to check it with.
	 * from oosexgang/hakios-xnu-kernel common 90ba7305: wifi: the WPA2 handshake keeps keys only from a message 3 that
	 * passed every check (a forged message 1 between the access point's no longer breaks the join), a group key sent
	 * again is answered and not installed again (its replay counter not set back), message 3's RSN element must be the
	 * beacon's, keys wiped
	 */
	const int strict = (wpa->strict & LX_WPA_STRICT_HANDSHAKE) != 0;
	const uint8_t *kck = wpa->kck, *kek = wpa->kek;
	int first = 0, said = LX_WPA_BAD, fresh = 1;

	why = why != NULL ? why : &nothing;
	*why = "";
	*reply_length = 0;
	if (length < 4 || message[1] != 3) {
		return (LX_WPA_NOTHING);
	}
	body = (unsigned)message[2] << 8 | message[3];
	if (length < AT_DATA || 4 + body > length || 4 + body < AT_DATA || 4 + body > MESSAGE_MOST) {
		*why = "its length is not a key message's";
		return (LX_WPA_BAD);
	}
	length = 4 + body;
	info = (unsigned)message[AT_INFO] << 8 | message[AT_INFO + 1];
	data_length = (unsigned)message[AT_DATA_LENGTH] << 8 | message[AT_DATA_LENGTH + 1];
	if (message[AT_KIND] != 2) {
		*why = "it is not an RSN key message (WPA of the first kind?)";
		return (LX_WPA_BAD);
	}
	if ((info & INFO_VERSION) != version_of(wpa)) {
		*why = "its EAPOL-Key descriptor version does not match the negotiated cipher";
		return (LX_WPA_BAD);
	}
	if (AT_DATA + data_length > length) {
		*why = "its key data is longer than the message";
		return (LX_WPA_BAD);
	}

	/*
	 * message 1: the access point's nonce, unsigned. It starts the four-way handshake and nothing else (IEEE 802.11i
	 * 8.5.3): once a signed message has been accepted (replay_known) the keys are proven and in use, and an unsigned
	 * frame must not make and overwrite the KCK, KEK and TK again. Left alone, as every frame
	 * that is not ours to answer is.
	 */
	if ((info & (INFO_PAIRWISE | INFO_ACK | INFO_MIC)) == (INFO_PAIRWISE | INFO_ACK)) {
		if (wpa->replay_known) {
			*why = "it is a message 1 after the keys were proven (an unsigned frame does not change them)";
			return (LX_WPA_NOTHING);
		}
		if (strict) {
			/* (strict) keys made, our message 2 signed with them, and forgotten: message 3 makes them again */
			derive_keys(wpa, message + AT_NONCE, made, &made_length);
			answer_with(wpa, made, message, 2 | INFO_PAIRWISE | INFO_MIC, wpa->own_nonce, wpa->rsn, wpa->rsn_length, reply,
			    reply_length);
			wipe(made, sizeof(made));
			wpa->answered = 1;
			return (LX_WPA_ANSWER);
		}
		memcpy(wpa->peer_nonce, message + AT_NONCE, 32);
		derive(wpa);
		answer(wpa, message, 2 | INFO_PAIRWISE | INFO_MIC, wpa->own_nonce, wpa->rsn, wpa->rsn_length, reply, reply_length);
		return (LX_WPA_ANSWER);
	}

	/* everything else is signed, by an access point that has shown it has the key */
	if (!(info & INFO_MIC) || !(info & INFO_ACK)) {
		return (LX_WPA_NOTHING);
	}
	if (strict) {
		first = (info & INFO_PAIRWISE) && !wpa->have_keys;
		if (first && !wpa->answered) {
			*why = "it is signed, and there has been no message 1 to make the keys from";
			return (LX_WPA_BAD);
		}
		if (!first && !wpa->have_keys) {
			*why = "it is a group message, and the four-way handshake has not come through";
			return (LX_WPA_BAD);
		}
		if (first) {
			derive_keys(wpa, message + AT_NONCE, made, &made_length);
			kck = made;
			kek = made + 16;
		}
	} else if (!wpa->have_keys) {
		*why = "it is signed, and there has been no message 1 to make the keys from";
		return (LX_WPA_BAD);
	}
	mic_with(wpa, kck, message, length, mic);
	for (unsigned i = 0; i < 16; i++) {
		difference |= mic[i] ^ message[AT_MIC + i];
	}
	if (difference != 0) {
		*why = "its signature is not right (a wrong passphrase gives this)";
		goto done;
	}
	if (wpa->replay_known && memcmp(message + AT_REPLAY, wpa->replay, 8) <= 0) {
		*why = "its counter is not beyond the last one's (a message played again)";
		goto done;
	}
	if ((info & INFO_PAIRWISE) && !first && memcmp(message + AT_NONCE, wpa->peer_nonce, 32) != 0) {
		*why = strict ? "its nonce is not that of the message 3 the keys were made with" : "its nonce is not message 1's";
		goto done;
	}
	if (!(info & INFO_ENCRYPTED) || data_length > sizeof(data)) {
		*why = "its key data does not unwrap";
		goto done;
	}
	unsigned plain_length;
	if (wpa->descriptor_version == 1) {
		uint8_t rc4_key[32];
		memcpy(rc4_key, message + AT_IV, 16);
		memcpy(rc4_key + 16, kek, 16);
		memcpy(data, message + AT_DATA, data_length);
		rc4_crypt(rc4_key, sizeof(rc4_key), data, data_length);
		memset(rc4_key, 0, sizeof(rc4_key));
		plain_length = data_length;
	} else {
		if (aes_unwrap(kek, message + AT_DATA, data_length, data) != 0) {
			*why = "its AES-wrapped key data does not unwrap";	/* (`done` wipes what it left of the key data) */
			goto done;
		}
		if (data_length < 8) {
			*why = "its AES-wrapped key data is too short";
			goto done;
		}
		plain_length = data_length - 8;
	}
	if (info & INFO_PAIRWISE) {
		if (wpa->strict & LX_WPA_STRICT_RSN) {
			const uint8_t *rsn = NULL;

			for (unsigned at = 0; at + 2 <= plain_length && at + 2 + data[at + 1] <= plain_length;
			    at += 2 + data[at + 1]) {
				if (data[at] == 48) {
					rsn = data + at;
					break;
				}
				if (data[at] == 0xdd && data[at + 1] == 0) {
					break;
				}
			}
			if (rsn == NULL || 2u + rsn[1] != wpa->target_rsn_length ||
			    memcmp(rsn, wpa->target_rsn, wpa->target_rsn_length) != 0) {
				*why = "its RSN element differs from the beacon";
				said = LX_WPA_REFUSED;
				goto done;
			}
		}
		if (wpa->peer_rsn != NULL && !same_elements(wpa, data, plain_length)) {
			*why = "its RSN element or RSNXE differs from the beacon";
			goto done;
		}
	}
	if (group_key(wpa, data, plain_length, message + AT_RSC, (info & INFO_PAIRWISE) != 0, strict, &fresh) != 0) {
		*why = "it is missing a required group key";
		goto done;
	}
	if (first) {
		memcpy(wpa->kck, made, 16);
		memcpy(wpa->kek, made + 16, 16);
		memcpy(wpa->pairwise, made + 32, made_length);
		wpa->pairwise_length = made_length;
		memcpy(wpa->peer_nonce, message + AT_NONCE, 32);
		wpa->have_keys = 1;
	}
	memcpy(wpa->replay, message + AT_REPLAY, 8);
	wpa->replay_known = 1;

	/*
	 * message 3 of the four, or message 1 of a new group key. (A message 3 sent again stays LX_WPA_KEYS, strict or not:
	 * lx_80211.c follows its message 4 -- answered again -- by that.)
	 */
	if (info & INFO_PAIRWISE) {
		answer(wpa, message, 2 | INFO_PAIRWISE | INFO_MIC | INFO_SECURE, NULL, NULL, 0, reply, reply_length);
		said = LX_WPA_KEYS;
	} else {
		answer(wpa, message, 2 | INFO_MIC | INFO_SECURE, NULL, NULL, 0, reply, reply_length);
		said = strict && !fresh ? LX_WPA_AGAIN : LX_WPA_GROUP;
	}
done:
	if (strict) {
		wipe(data, sizeof(data));
		wipe(made, sizeof(made));
	} else {
		memset(data, 0, sizeof(data));	/* (as before; a failed unwrap leaves part of the key data in it) */
	}
	return (said);
}
