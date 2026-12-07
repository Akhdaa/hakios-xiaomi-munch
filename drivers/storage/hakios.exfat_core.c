/* Ported from xiongnemo/hakios-alioth 5fe68aa. */
/*
 * hakios.exfat_core: the exFAT format, read only (2026-12-02; see hakios.exfat.h). From Microsoft's exFAT file system
 * specification: the boot sector (section 3.1), the FAT (4), the cluster heap (5), directory entries (6, 7): the
 * allocation bitmap, the up-case table and the volume label in the root directory, and each file's entry set -- a
 * file directory entry, its stream extension, its file name entries.
 */
#include "hakios.exfat.h"
#include <stdint.h>

#ifdef KERNEL
#include <string.h>
#include <sys/systm.h>
#else
#include <stdio.h>
#include <string.h>
#endif

static uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t
le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t
le64(const uint8_t *p)
{
	return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

#define FAT_END         0xffffffffu
#define FAT_BAD         0xfffffff7u
#define CLUSTER_OK(v, c) ((c) >= 2 && (c) - 2 < (v)->cluster_count)

int
exfat_parse_boot(struct exfat_vol *v, const uint8_t *b, uint64_t dev_bytes, char *why, size_t whylen)
{
	uint32_t fat_off, fat_len, heap_off, nfats;
	uint64_t sectors;

#define REFUSE(...) do { snprintf(why, whylen, __VA_ARGS__); return EINVAL; } while (0)
	if (memcmp(b + 3, "EXFAT   ", 8) != 0) {
		REFUSE("not exFAT (no \"EXFAT\" name)");
	}
	if (b[510] != 0x55 || b[511] != 0xaa) {
		REFUSE("no boot signature");
	}
	for (int i = 11; i < 64; i++) {
		if (b[i] != 0) {
			REFUSE("bytes 11..63 are not zero (a FAT boot sector?)");
		}
	}
	v->sector_shift = b[108];
	v->cluster_shift = b[108] + b[109];
	nfats = b[110];
	if (v->sector_shift < 9 || v->sector_shift > 12 || v->cluster_shift > 25) {
		REFUSE("sector shift %u, cluster shift %u", v->sector_shift, v->cluster_shift);
	}
	if (nfats != 1 && nfats != 2) {
		REFUSE("%u FATs", nfats);
	}
	sectors = le64(b + 72);
	if (sectors > UINT64_MAX >> v->sector_shift) {
		REFUSE("volume sector count overflow");
	}
	fat_off = le32(b + 80);
	fat_len = le32(b + 84);
	heap_off = le32(b + 88);
	v->cluster_count = le32(b + 92);
	v->root_cluster = le32(b + 96);
	v->serial = le32(b + 100);
	v->volume_flags = le16(b + 106);
	v->percent_in_use = b[112];
	v->vol_bytes = sectors << v->sector_shift;
	v->fat_off = (uint64_t)fat_off << v->sector_shift;
	v->heap_off = (uint64_t)heap_off << v->sector_shift;
	if (nfats == 2 && (v->volume_flags & 1)) {
		v->fat_off += (uint64_t)fat_len << v->sector_shift;   /* (ActiveFat: the second) */
	}
	if (fat_off < 24 || (uint64_t)fat_len * ((1u << v->sector_shift) / 4) < (uint64_t)v->cluster_count + 2) {
		REFUSE("FAT at sector %u, %u sectors: too small for %u clusters", fat_off, fat_len, v->cluster_count);
	}
	if (heap_off < (uint64_t)fat_off + (uint64_t)fat_len * nfats || v->heap_off > v->vol_bytes ||
	    ((uint64_t)v->cluster_count << v->cluster_shift) > v->vol_bytes - v->heap_off) {
		REFUSE("cluster heap (sector %u, %u clusters) outside the volume", heap_off, v->cluster_count);
	}
	if (dev_bytes != 0 && v->vol_bytes > dev_bytes) {
		REFUSE("the volume (%llu bytes) is larger than its partition (%llu)", (unsigned long long)v->vol_bytes,
		    (unsigned long long)dev_bytes);
	}
	if (!CLUSTER_OK(v, v->root_cluster)) {
		REFUSE("root directory at cluster %u", v->root_cluster);
	}
#undef REFUSE
	v->upcase = NULL;
	v->label_len = 0;
	return 0;
}

static int
fat_next(struct exfat_vol *v, uint32_t c, uint32_t *next)
{
	uint8_t e[4];
	int err;

	if (!CLUSTER_OK(v, c)) {
		return EIO;
	}
	if ((err = v->read(v->ctx, v->fat_off + (uint64_t)c * 4, e, 4)) != 0) {
		return err;
	}
	*next = le32(e);
	return 0;
}

/* the INDEX-th cluster of R into *C (EIO past its end or on a broken chain); W keeps the walk's place */
static int
cluster_at(struct exfat_vol *v, const struct exfat_run *r, uint64_t index, uint32_t *c, struct exfat_walk *w)
{
	uint64_t i;
	uint32_t cur;
	int err;

	if (!CLUSTER_OK(v, r->first) || r->len == 0 || index >= v->cluster_count ||
	    index > (r->len - 1) >> v->cluster_shift) {
		return EIO;
	}
	if (r->contig) {
		uint64_t remaining = (uint64_t)(v->cluster_count - (r->first - 2)) << v->cluster_shift;

		if (r->len > remaining) {
			return EIO;
		}
		*c = (uint32_t)(r->first + index);
		return 0;
	}
	if (w != NULL && w->cluster != 0 && w->index <= index) {
		i = w->index, cur = w->cluster;
	} else {
		i = 0, cur = r->first;
	}
	while (i < index) {
		uint32_t next;

		if ((err = fat_next(v, cur, &next)) != 0) {
			return err;
		}
		if (!CLUSTER_OK(v, next)) {
			return EIO;         /* (the end, a bad cluster or a broken chain before INDEX) */
		}
		cur = next, i++;
	}
	if (w != NULL) {
		w->index = i, w->cluster = cur;
	}
	*c = cur;
	return 0;
}

int
exfat_root_run(struct exfat_vol *v, struct exfat_run *r)
{
	uint32_t c = v->root_cluster, n = 1;
	int err;

	/* (the root has no stream extension: its length is its chain's) */
	for (;;) {
		uint32_t next;

		if ((err = fat_next(v, c, &next)) != 0) {
			return err;
		}
		if (next == FAT_END) {
			break;
		}
		if (!CLUSTER_OK(v, next) || ++n > v->cluster_count) {
			return EIO;
		}
		c = next;
	}
	r->first = v->root_cluster;
	r->contig = 0;
	r->len = (uint64_t)n << v->cluster_shift;
	return 0;
}

int
exfat_map(struct exfat_vol *v, const struct exfat_run *r, uint64_t off, uint64_t *phys, uint64_t *run,
    struct exfat_walk *w)
{
	uint64_t csize = 1ull << v->cluster_shift, index = off >> v->cluster_shift, got;
	uint32_t c, last;
	int err;

	if (off >= r->len) {
		return EIO;
	}
	if ((err = cluster_at(v, r, index, &c, w)) != 0) {
		return err;
	}
	*phys = v->heap_off + ((uint64_t)(c - 2) << v->cluster_shift) + (off & (csize - 1));
	got = csize - (off & (csize - 1));
	if (r->contig) {
		got = r->len - off;
	} else {
		/* (the clusters that follow on the disk as in the chain: up to 64 of them in one run) */
		for (last = c; got < r->len - off && got < 64 * csize; ) {
			uint32_t next;

			if (fat_next(v, last, &next) != 0 || next != last + 1 || !CLUSTER_OK(v, next)) {
				break;
			}
			last = next, got += csize;
		}
	}
	if (got > r->len - off) {
		got = r->len - off;
	}
	*run = got;
	return 0;
}

/* the 32-byte entry INDEX of DIR into E */
static int
dir_entry(struct exfat_vol *v, const struct exfat_run *dir, uint64_t index, uint8_t *e, uint64_t *pos,
    struct exfat_walk *w)
{
	uint64_t phys, run;
	int err;

	if (index >= dir->len / 32) {
		return ENOENT;
	}
	if ((err = exfat_map(v, dir, index * 32, &phys, &run, w)) != 0) {
		return err;
	}
	if (pos != NULL) {
		*pos = phys;
	}
	return v->read(v->ctx, phys, e, 32);
}

static uint16_t
set_checksum(uint16_t sum, const uint8_t *e, int first)
{
	for (int i = 0; i < 32; i++) {
		if (first && (i == 2 || i == 3)) {
			continue;
		}
		sum = (uint16_t)(((sum & 1) ? 0x8000 : 0) + (sum >> 1) + e[i]);
	}
	return sum;
}

int
exfat_dir_next(struct exfat_vol *v, const struct exfat_run *dir, uint64_t *index, struct exfat_ent *ent,
    struct exfat_walk *w)
{
	uint8_t e[32];
	int err;

	for (;;) {
		uint64_t i = *index, pos;
		unsigned count, got = 0;
		uint16_t sum, stored;
		int stream = 0;

		if ((err = dir_entry(v, dir, i, e, &pos, w)) != 0) {
			return err;
		}
		if (e[0] == 0x00) {
			return ENOENT;              /* (the end of the directory) */
		}
		if (e[0] != 0x85) {
			/* not in use, or a primary entry of another kind (bitmap, up-case table, label, GUID...) */
			*index = i + 1 + ((e[0] & 0xe0) == 0xa0 ? e[1] : 0);
			continue;
		}
		count = e[1];
		*index = i + 1 + count;
		if (count < 2) {
			continue;
		}
		memset(ent, 0, sizeof(*ent));
		ent->index = i;
		ent->pos = pos;
		ent->attr = le16(e + 4);
		ent->ctime = le32(e + 8);
		ent->mtime = le32(e + 12);
		ent->atime = le32(e + 16);
		ent->c10ms = e[20];
		ent->m10ms = e[21];
		ent->ctz = e[22];
		ent->mtz = e[23];
		ent->atz = e[24];
		stored = le16(e + 2);
		sum = set_checksum(0, e, 1);
		for (unsigned k = 1; k <= count; k++) {
			if ((err = dir_entry(v, dir, i + k, e, NULL, w)) != 0) {
				return err == ENOENT ? EIO : err;
			}
			sum = set_checksum(sum, e, 0);
			if (k == 1) {
				if (e[0] != 0xc0) {
					break;              /* (no stream extension: not a valid set) */
				}
				stream = 1;
				ent->run.contig = (e[1] & 2) != 0;
				ent->name_len = e[3];
				ent->hash = le16(e + 4);
				ent->valid = le64(e + 8);
				ent->run.first = le32(e + 20);
				ent->run.len = le64(e + 24);
			} else if (e[0] == 0xc1) {
				for (int c = 0; c < 15 && got < ent->name_len; c++) {
					ent->name[got++] = le16(e + 2 + 2 * c);
				}
			}
		}
		if (!stream || got != ent->name_len || ent->name_len == 0 || sum != stored) {
			continue;                       /* (an incomplete or damaged set: skipped) */
		}
		if (ent->run.len > ((uint64_t)v->cluster_count << v->cluster_shift) ||
		    (ent->run.len != 0 && !CLUSTER_OK(v, ent->run.first))) {
			continue;
		}
		if (ent->valid > ent->run.len) {
			ent->valid = ent->run.len;
		}
		if (ent->run.len == 0) {
			ent->run.first = 0;
		}
		return 0;
	}
}

uint16_t
exfat_upcase(const struct exfat_vol *v, uint16_t c)
{
	if (v->upcase != NULL) {
		return v->upcase[c];
	}
	return (c >= 'a' && c <= 'z') ? (uint16_t)(c - 32) : c;
}

uint16_t
exfat_name_hash(const struct exfat_vol *v, const uint16_t *name, unsigned len)
{
	uint16_t h = 0;

	for (unsigned i = 0; i < len; i++) {
		uint16_t c = exfat_upcase(v, name[i]);

		h = (uint16_t)(((h & 1) ? 0x8000 : 0) + (h >> 1) + (c & 0xff));
		h = (uint16_t)(((h & 1) ? 0x8000 : 0) + (h >> 1) + (c >> 8));
	}
	return h;
}

int
exfat_name_eq(const struct exfat_vol *v, const uint16_t *a, unsigned alen, const uint16_t *b, unsigned blen)
{
	if (alen != blen) {
		return 0;
	}
	for (unsigned i = 0; i < alen; i++) {
		if (exfat_upcase(v, a[i]) != exfat_upcase(v, b[i])) {
			return 0;
		}
	}
	return 1;
}

/* the up-case table (compressed: 0xffff N = N characters that are their own capital) into T, 65536 entries */
static int
load_upcase(struct exfat_vol *v, uint32_t first, uint64_t len, uint16_t *t)
{
	struct exfat_run r = { .first = first, .contig = 0, .len = len };
	struct exfat_walk w = { 0, 0 };
	uint32_t out = 0, ident = 0;
	int want_count = 0;

	for (uint64_t off = 0; off + 2 <= len && out < 65536; off += 2) {
		uint64_t phys, run;
		uint8_t b[2];
		uint16_t u;
		int err;

		if ((err = exfat_map(v, &r, off, &phys, &run, &w)) != 0 || (err = v->read(v->ctx, phys, b, 2)) != 0) {
			return err;
		}
		u = le16(b);
		if (want_count) {
			want_count = 0;
			for (ident = u; ident > 0 && out < 65536; ident--, out++) {
				t[out] = (uint16_t)out;
			}
		} else if (u == 0xffff) {
			want_count = 1;
		} else {
			t[out++] = u;
		}
	}
	for (; out < 65536; out++) {
		t[out] = (uint16_t)out;
	}
	return 0;
}

int
exfat_scan_root(struct exfat_vol *v, uint16_t *upcase_buf)
{
	struct exfat_run root;
	struct exfat_walk w = { 0, 0 };
	int err, have_upcase = 0;

	if ((err = exfat_root_run(v, &root)) != 0) {
		return err;
	}
	for (uint64_t i = 0; i * 32 < root.len; i++) {
		uint8_t e[32];

		if ((err = dir_entry(v, &root, i, e, NULL, &w)) != 0) {
			return err;
		}
		if (e[0] == 0x00) {
			break;
		}
		if (e[0] == 0x82 && !have_upcase && upcase_buf != NULL) {
			if ((err = load_upcase(v, le32(e + 20), le64(e + 24), upcase_buf)) == 0) {
				v->upcase = upcase_buf;
				have_upcase = 1;
			}
		} else if (e[0] == 0x83) {
			v->label_len = e[1] > 11 ? 11 : e[1];
			for (int c = 0; c < v->label_len; c++) {
				v->label[c] = le16(e + 2 + 2 * c);
			}
		}
	}
	return 0;
}

/* days since 1970-01-01 of a civil date (H. Hinnant's days_from_civil) */
static int64_t
days_from_civil(int64_t y, unsigned m, unsigned d)
{
	y -= m <= 2;
	int64_t era = (y >= 0 ? y : y - 399) / 400;
	unsigned yoe = (unsigned)(y - era * 400);
	unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;

	return era * 146097 + (int64_t)doe - 719468;
}

int64_t
exfat_unix_time(uint32_t ts, uint8_t ms10, uint8_t tz, int32_t seconds_west, uint32_t *nsec)
{
	unsigned sec2 = ts & 0x1f, min = (ts >> 5) & 0x3f, hour = (ts >> 11) & 0x1f;
	unsigned day = (ts >> 16) & 0x1f, mon = (ts >> 21) & 0x0f, year = 1980 + (ts >> 25);
	int64_t t;

	if (mon < 1 || mon > 12 || day < 1 || day > 31) {
		if (nsec != NULL) {
			*nsec = 0;
		}
		return days_from_civil(1980, 1, 1) * 86400;
	}
	if (ms10 > 199) {
		ms10 = 0;
	}
	t = days_from_civil(year, mon, day) * 86400 + hour * 3600 + min * 60 + sec2 * 2 + ms10 / 100;
	if (tz & 0x80) {
		int off = (int8_t)(uint8_t)((tz & 0x7f) | ((tz & 0x40) ? 0x80 : 0));   /* (7-bit two's complement) */

		t -= (int64_t)off * 15 * 60;            /* (local = UTC + offset) */
	} else {
		t += seconds_west;
	}
	if (nsec != NULL) {
		*nsec = (uint32_t)(ms10 % 100) * 10000000u;
	}
	return t;
}
