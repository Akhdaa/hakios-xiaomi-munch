/* Ported from xiongnemo/hakios-alioth 5fe68aa. */
/*
 * hakios.exfat: exFAT, read only, for a USB disk (2026-12-02) -- the on-disk part (hakios.exfat_core.c).
 *
 * Apple's exFAT driver is not open source, so this one is the port's own, written from Microsoft's exFAT file
 * system specification (published 2019 for anyone to implement). The core knows the format and nothing of the kernel:
 * it reads the volume through a function it is given, so the same file is tested on the computer against images
 * mkfs.exfat made (work/wsl/test-exfat.sh). hakios.exfat.c is the kernel's file system around it.
 */
#ifndef HAKIOS_EXFAT_H
#define HAKIOS_EXFAT_H

#ifdef KERNEL
#include <sys/types.h>
#include <sys/errno.h>
#else
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#endif

#define EXFAT_NAME_MAX          255     /* UTF-16 units of a name */
#define EXFAT_ATTR_READ_ONLY    0x01
#define EXFAT_ATTR_HIDDEN       0x02
#define EXFAT_ATTR_SYSTEM       0x04
#define EXFAT_ATTR_DIRECTORY    0x10
#define EXFAT_ATTR_ARCHIVE      0x20

/* read LEN bytes at byte OFF of the volume into BUF: 0, or an errno */
typedef int (*exfat_read_fn)(void *ctx, uint64_t off, void *buf, uint32_t len);

struct exfat_vol {
	exfat_read_fn read;
	void *ctx;
	uint32_t sector_shift;          /* bytes per sector, log2 (9..12) */
	uint32_t cluster_shift;         /* bytes per cluster, log2 */
	uint64_t fat_off;               /* the active FAT, bytes from the volume's start */
	uint64_t heap_off;              /* cluster 2 */
	uint32_t cluster_count;
	uint32_t root_cluster;
	uint32_t serial;
	uint64_t vol_bytes;
	uint8_t percent_in_use;         /* 0..100, or 0xff: not known */
	uint16_t volume_flags;
	uint16_t label[11];
	uint8_t label_len;
	uint16_t *upcase;               /* 65536 entries (exfat_scan_root fills it), or NULL: ASCII only */
};

/* where a file's or a directory's clusters are */
struct exfat_run {
	uint32_t first;                 /* first cluster; 0: none (an empty file) */
	uint8_t contig;                 /* NoFatChain: one run of clusters, the FAT says nothing of them */
	uint64_t len;                   /* bytes allocated (DataLength; the root's: its chain's) */
};

/* the last step of a walk along a FAT chain: the INDEX-th cluster of a run is CLUSTER (cluster 0: no step yet) */
struct exfat_walk {
	uint64_t index;
	uint32_t cluster;
};

/* a file or directory, as its directory entry set says */
struct exfat_ent {
	uint64_t index;                 /* its file entry's index in the directory (32-byte entries) */
	uint64_t pos;                   /* its file entry's byte offset on the volume: an identity */
	uint16_t attr;
	uint32_t ctime, mtime, atime;   /* exFAT timestamps (local time; see the utc offsets) */
	uint8_t c10ms, m10ms;
	uint8_t ctz, mtz, atz;
	struct exfat_run run;
	uint64_t valid;                 /* ValidDataLength: past it the file reads as zeros */
	uint16_t name[EXFAT_NAME_MAX];
	uint8_t name_len;
	uint16_t hash;                  /* NameHash */
};

#ifdef KERNEL
int hakios_exfat_register(void);
#endif

int exfat_parse_boot(struct exfat_vol *v, const uint8_t *boot, uint64_t dev_bytes, char *why, size_t whylen);
int exfat_scan_root(struct exfat_vol *v, uint16_t *upcase_buf);
int exfat_root_run(struct exfat_vol *v, struct exfat_run *r);
int exfat_map(struct exfat_vol *v, const struct exfat_run *r, uint64_t off, uint64_t *phys, uint64_t *run,
    struct exfat_walk *w);
int exfat_dir_next(struct exfat_vol *v, const struct exfat_run *dir, uint64_t *index, struct exfat_ent *e,
    struct exfat_walk *w);
uint16_t exfat_upcase(const struct exfat_vol *v, uint16_t c);
uint16_t exfat_name_hash(const struct exfat_vol *v, const uint16_t *name, unsigned len);
int exfat_name_eq(const struct exfat_vol *v, const uint16_t *a, unsigned alen, const uint16_t *b, unsigned blen);
int64_t exfat_unix_time(uint32_t ts, uint8_t ms10, uint8_t tz, int32_t seconds_west, uint32_t *nsec);

#endif
