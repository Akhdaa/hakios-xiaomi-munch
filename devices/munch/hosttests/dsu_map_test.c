/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "xnuloader/dsu_place.c"

#define IMAGE_SIZE (128ULL << 30)
#define MAP_SIZE (4096 + 128 + 104 + 72 + 48 + 64)
static uint8_t metadata[MAP_SIZE];
static uint8_t *const header = metadata + 4096;
static uint8_t *const tables = metadata + 4096 + 128;
static uint8_t *const extent = metadata + 4096 + 128 + 104;
static struct dsu_map parsed;

static void
put32(uint8_t *p, uint32_t n)
{
	for (unsigned i = 0; i < 4; i++) {
		p[i] = (uint8_t)(n >> (i * 8));
	}
}

static void
put64(uint8_t *p, uint64_t n)
{
	put32(p, (uint32_t)n);
	put32(p + 4, (uint32_t)(n >> 32));
}

static void
table(unsigned at, unsigned offset, unsigned count, unsigned size)
{
	put32(header + at, offset);
	put32(header + at + 4, count);
	put32(header + at + 8, size);
}

static void
seal(void)
{
	memset(header + 12, 0, 32);
	memset(metadata + 8, 0, 32);
	sha256(metadata, 52, metadata + 8);
	sha256(tables, MAP_SIZE - 4096 - 128, header + 48);
	sha256(header, 128, header + 12);
}

static void
make_map(void)
{
	put32(metadata, LP_GEOMETRY_MAGIC);
	put32(metadata + 4, 52);
	put32(metadata + 40, 65536);
	put32(metadata + 44, 1);
	put32(metadata + 48, 4096);
	put32(header, LP_HEADER_MAGIC);
	header[4] = 10;
	put32(header + 8, 128);
	put32(header + 44, MAP_SIZE - 4096 - 128);
	table(80, 0, 2, 52);
	table(92, 104, 3, 24);
	table(104, 176, 1, 48);
	table(116, 224, 1, 64);
	memcpy(tables, "system_gsi", 11);
	put32(tables + 44, 2);
	memcpy(tables + 52, "userdata_gsi", 13);
	put32(tables + 52 + 40, 2);
	put32(tables + 52 + 44, 1);
	put64(extent, (2ULL << 30) / DSU_SECTOR);
	put64(extent + 12, (1ULL << 30) / DSU_SECTOR);
	put64(extent + 24, (2ULL << 30) / DSU_SECTOR);
	put64(extent + 24 + 12, (5ULL << 30) / DSU_SECTOR);
	put64(extent + 48, (16ULL << 30) / DSU_SECTOR);
	put64(extent + 48 + 12, (12ULL << 30) / DSU_SECTOR);
	put64(tables + 224, 2048);
	put64(tables + 224 + 16, IMAGE_SIZE);
	memcpy(tables + 224 + 24, "sda31", 6);
	seal();
}

static int
parse(void)
{
	return dsu_parse_map(metadata, MAP_SIZE, IMAGE_SIZE, NULL, NULL, &parsed);
}

int
main(int argc, char **argv)
{
	static const char *const names[] = {
		"valid", "binding", "checksum", "truncation", "device", "overlap", "bounds", "translation",
		"zero", "alignment", "nonlinear", "apfs", "sha256"
	};

	if (argc != 2) {
		for (unsigned i = 0; i < sizeof(names) / sizeof(*names); i++) {
			puts(names[i]);
		}
		return 0;
	}
	make_map();
	const char *test = argv[1];
	if (!strcmp(test, "valid")) {
		assert(parse());
		assert(parsed.system.size == DSU_SYSTEM_BYTES && parsed.system.count == 2);
		assert(parsed.data.size == 16ULL << 30 && parsed.data.count == 1);
		assert(dsu_same_image(&parsed.system, &parsed.system));
		assert(!dsu_same_image(&parsed.system, &parsed.data));
	} else if (!strcmp(test, "binding")) {
		uint8_t binding[32];
		sha256(metadata, MAP_SIZE, binding);
		assert(dsu_parse_map(metadata, MAP_SIZE, IMAGE_SIZE, binding, "sda31", &parsed));
		assert(!dsu_parse_map(metadata, MAP_SIZE, IMAGE_SIZE, binding, "sda32", &parsed));
		put64(extent + 12, (2ULL << 30) / DSU_SECTOR);
		seal();
		assert(!dsu_parse_map(metadata, MAP_SIZE, IMAGE_SIZE, binding, "sda31", &parsed));
	} else if (!strcmp(test, "checksum")) {
		extent[12] ^= 1;
		assert(!parse());
	} else if (!strcmp(test, "truncation")) {
		for (size_t room = 0; room < MAP_SIZE; room++) {
			assert(!dsu_parse_map(metadata, room, IMAGE_SIZE, NULL, NULL, &parsed));
		}
	} else if (!strcmp(test, "device")) {
		put32(extent + 20, 1);
		seal();
		assert(!parse());
	} else if (!strcmp(test, "overlap")) {
		put64(extent + 48 + 12, (6ULL << 30) / DSU_SECTOR);
		seal();
		assert(!parse());
		put64(extent + 48 + 12, (12ULL << 30) / DSU_SECTOR);
		put64(extent + 24 + 12, (2ULL << 30) / DSU_SECTOR);
		seal();
		assert(!parse());
	} else if (!strcmp(test, "bounds")) {
		put64(extent + 12, UINT64_MAX - 7);
		seal();
		assert(!parse());
		put64(extent + 12, IMAGE_SIZE / DSU_SECTOR - 8);
		seal();
		assert(!parse());
	} else if (!strcmp(test, "translation")) {
		uint64_t physical, available;
		assert(parse());
		assert(dsu_piece(&parsed.system, (2ULL << 30) - 4096, 8192, &physical, &available));
		assert(physical == (3ULL << 30) - 4096 && available == 4096);
		assert(dsu_piece(&parsed.system, 2ULL << 30, 4096, &physical, &available));
		assert(physical == 5ULL << 30 && available == 4096);
		assert(!dsu_piece(&parsed.system, DSU_SYSTEM_BYTES - 4096, 8192, &physical, &available));
		assert(!dsu_piece(&parsed.system, UINT64_MAX - 4095, 8192, &physical, &available));
		assert(!dsu_piece(&parsed.system, 0, 0, &physical, &available));
		assert(!dsu_piece(&parsed.system, 512, 4096, &physical, &available));
	} else if (!strcmp(test, "zero")) {
		put64(extent, 0);
		seal();
		assert(!parse());
	} else if (!strcmp(test, "alignment")) {
		put64(extent, ((2ULL << 30) / DSU_SECTOR) - 1);
		seal();
		assert(!parse());
	} else if (!strcmp(test, "nonlinear")) {
		put32(extent + 8, 1);
		seal();
		assert(!parse());
	} else if (!strcmp(test, "apfs")) {
		uint8_t block[4096] = {0};
		assert(!dsu_apfs_size(block, DSU_SYSTEM_BYTES));
		memcpy(block + 32, "NXSB", 4);
		put32(block + 36, 4096);
		put64(block + 40, 65536);
		assert(dsu_apfs_size(block, DSU_SYSTEM_BYTES) == 256ULL << 20);
		put64(block + 40, UINT64_MAX);
		assert(!dsu_apfs_size(block, DSU_SYSTEM_BYTES));
	} else if (!strcmp(test, "sha256")) {
		static const uint8_t expected[32] = {
			0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
			0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
		};
		uint8_t digest[32];
		sha256("abc", 3, digest);
		assert(memcmp(digest, expected, 32) == 0);
	} else {
		return 1;
	}
	return 0;
}
