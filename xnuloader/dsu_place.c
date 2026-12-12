/* SPDX-License-Identifier: MIT */
/* Based on xiongnemo/hakios-alioth 0f39638, adc1169 and 5e15023 devices/redmi-k40/loader/dsu_place.c. */

#include <stdint.h>
#include "dsu_sha256.h"

/*
 * (from xiongnemo/hakios-alioth 5e6f66a, issue #8) 4096 until 2026-12-12: MIUI's gsi_tool / libfiemap can lay a large
 * userdata_gsi out in more (7692 extents for 48 GiB there), and it was refused, so /private/var stayed in memory. 16384
 * is the value tested on alioth. The metadata window grows with it: 16384 extents are 384 KiB of lp_metadata tables.
 */
#define DSU_MAX_EXTENTS 16384
#define DSU_BLOCK 4096u
#define DSU_SECTOR 512u
#define DSU_MAP_WINDOW (DSU_BLOCK + 512u * 1024)
#define DSU_SYSTEM_BYTES (4ULL << 30)
#define DSU_MIN_DATA (12ULL << 30)
#define DSU_DEVICE_NAME 36
#define LP_GEOMETRY_MAGIC 0x616c4467u
#define LP_HEADER_MAGIC 0x414c5030u

struct dsu_extent {
	uint64_t offset, length;       /* bytes relative to the GPT userdata partition */
};

struct dsu_image {
	uint64_t size;
	unsigned count;
	struct dsu_extent extent[DSU_MAX_EXTENTS];
};

struct dsu_map {
	struct dsu_image system, data;
};

static uint32_t
dsu_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t
dsu_u64(const uint8_t *p)
{
	return (uint64_t)dsu_u32(p) | (uint64_t)dsu_u32(p + 4) << 32;
}

static int
dsu_name_is(const uint8_t *field, const char *name)
{
	unsigned i = 0;
	for (; i < DSU_DEVICE_NAME && name[i] && field[i] == (uint8_t)name[i]; i++) {
	}
	return i < DSU_DEVICE_NAME && !name[i] && !field[i];
}

struct dsu_table {
	const uint8_t *entries;
	uint32_t count;
};

static int
dsu_table(const uint8_t *tables, uint32_t size, const uint8_t *desc, uint32_t entry_size, struct dsu_table *out)
{
	uint32_t offset = dsu_u32(desc), count = dsu_u32(desc + 4);
	if (dsu_u32(desc + 8) != entry_size || offset > size || count > (size - offset) / entry_size) {
		return 0;
	}
	out->entries = tables + offset;
	out->count = count;
	return 1;
}

/* The caller has already checked all intervals for overflow and clipped their ends to userdata. */
static int
dsu_overlap(const struct dsu_image *img, uint64_t offset, uint64_t length)
{
	for (unsigned i = 0; i < img->count; i++) {
		const struct dsu_extent *ex = &img->extent[i];
		if (ex->offset < offset + length && offset < ex->offset + ex->length) {
			return 1;
		}
	}
	return 0;
}

/*
 * Android's standalone liblp format is geometry + header + tables. Require the complete,
 * checksummed tables and a single userdata backing device. A binding from live Android
 * supplies the name of its userdata block device and the first 128 bits of the file's SHA-256.
 */
static int
dsu_parse_map(const uint8_t *p, uint64_t room, uint64_t userdata_size, const uint8_t *binding,
    const char *device_name, struct dsu_map *out)
{
	const uint8_t *h, *tables;
	uint8_t copy[256], hash[32];
	uint32_t hs, ts;
	uint64_t first_sector, sectors = userdata_size / DSU_SECTOR;
	struct dsu_table parts, extents, groups, devices;

	out->system.count = out->data.count = 0;
	out->system.size = out->data.size = 0;
	if (room < DSU_BLOCK + 128 || dsu_u32(p) != LP_GEOMETRY_MAGIC || dsu_u32(p + 4) != 52) {
		return 0;
	}
	h = p + DSU_BLOCK;
	hs = dsu_u32(h + 8);
	ts = dsu_u32(h + 44);
	if (dsu_u32(h) != LP_HEADER_MAGIC || h[4] != 10 || h[5] != 0 || h[6] > 2 || h[7] != 0 ||
	    (hs != 128 && hs != 256) || hs > room - DSU_BLOCK || ts > room - DSU_BLOCK - hs ||
	    hs + ts > DSU_MAP_WINDOW - DSU_BLOCK || hs + ts > dsu_u32(p + 40) ||
	    dsu_u32(p + 44) != 1 || dsu_u32(p + 48) != DSU_BLOCK) {
		return 0;
	}
	if (binding != NULL) {
		sha256(p, DSU_BLOCK + hs + ts, hash);
		if (memcmp(hash, binding, 16) != 0) {
			return 0;
		}
	}
	memcpy(copy, p, 52);
	memset(copy + 8, 0, 32);
	sha256(copy, 52, hash);
	if (memcmp(hash, p + 8, 32) != 0) {
		return 0;
	}
	memcpy(copy, h, hs);
	memset(copy + 12, 0, 32);
	sha256(copy, hs, hash);
	if (memcmp(hash, h + 12, 32) != 0) {
		return 0;
	}
	tables = h + hs;
	sha256(tables, ts, hash);
	if (memcmp(hash, h + 48, 32) != 0 ||
	    !dsu_table(tables, ts, h + 80, 52, &parts) || !dsu_table(tables, ts, h + 92, 24, &extents) ||
	    !dsu_table(tables, ts, h + 104, 48, &groups) || !dsu_table(tables, ts, h + 116, 64, &devices) ||
	    parts.count == 0 || parts.count > 2 || devices.count != 1 ||
	    dsu_u64(devices.entries + 16) != userdata_size) {
		return 0;
	}
	if (device_name != NULL && !dsu_name_is(devices.entries + 24, device_name) &&
	    !dsu_name_is(devices.entries + 24, "userdata")) {
		return 0;
	}
	first_sector = dsu_u64(devices.entries);
	for (unsigned i = 0; i < parts.count; i++) {
		const uint8_t *part = parts.entries + i * 52;
		struct dsu_image *img, *other;
		uint32_t first = dsu_u32(part + 40), count = dsu_u32(part + 44);

		if (dsu_name_is(part, "system_gsi")) {
			img = &out->system;
			other = &out->data;
		} else if (dsu_name_is(part, "userdata_gsi")) {
			img = &out->data;
			other = &out->system;
		} else {
			return 0;
		}
		if (img->count || !count || count > DSU_MAX_EXTENTS || first > extents.count ||
		    count > extents.count - first || dsu_u32(part + 48) >= groups.count) {
			return 0;
		}
		for (unsigned j = 0; j < count; j++) {
			const uint8_t *ex = extents.entries + (first + j) * 24;
			uint64_t length = dsu_u64(ex), sector = dsu_u64(ex + 12);

			if (dsu_u32(ex + 8) != 0 || dsu_u32(ex + 20) != 0 || !length || sector < first_sector ||
			    sector > sectors || length > sectors - sector || (sector | length) % (DSU_BLOCK / DSU_SECTOR)) {
				return 0;
			}
			sector *= DSU_SECTOR;
			length *= DSU_SECTOR;
			if (dsu_overlap(img, sector, length) || dsu_overlap(other, sector, length) ||
			    length > userdata_size - img->size) {
				return 0;
			}
			img->extent[img->count++] = (struct dsu_extent){ sector, length };
			img->size += length;
		}
	}
	return out->system.count != 0;
}

static int
dsu_same_image(const struct dsu_image *a, const struct dsu_image *b)
{
	return a->count == b->count && a->size == b->size &&
	    memcmp(a->extent, b->extent, a->count * sizeof(a->extent[0])) == 0;
}

/* Translate one aligned request into the next contiguous physical piece. */
static int
dsu_piece(const struct dsu_image *image, uint64_t offset, uint64_t length, uint64_t *at, uint64_t *take)
{
	if (!length || (offset | length) % DSU_BLOCK || offset > image->size || length > image->size - offset) {
		return 0;
	}
	for (unsigned i = 0; i < image->count; i++) {
		const struct dsu_extent *ex = &image->extent[i];
		if (offset < ex->length) {
			*at = ex->offset + offset;
			*take = ex->length - offset < length ? ex->length - offset : length;
			return 1;
		}
		offset -= ex->length;
	}
	return 0;
}

static uint64_t
dsu_apfs_size(const uint8_t *block, uint64_t available)
{
	uint32_t bs = dsu_u32(block + 36);
	uint64_t count = dsu_u64(block + 40);

	if (memcmp(block + 32, "NXSB", 4) || bs < DSU_BLOCK || bs > 65536 || (bs & (bs - 1)) ||
	    !count || count > available / bs) {
		return 0;
	}
	return count * bs;
}
