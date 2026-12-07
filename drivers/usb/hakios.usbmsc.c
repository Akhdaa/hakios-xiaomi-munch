/*
 * Copyright (C) 2008 coresystems GmbH
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. The name of the author may not be used to endorse or promote products
 *    derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 * Ported from xiongnemo/hakios-alioth ff55025, 48fd0be and b7c8300.
 *
 * USB mass storage -- a disk, an SSD, a stick, a card reader -- on the Munch USB host (hakios.usbhost.c,
 * libpayload's stack), boot-arg usbmsc=1 (off by default). The SCSI over Bulk-Only Transport is coreboot's libpayload
 * usbmsc.c (payloads/libpayload/drivers/usb, the notice above), rewritten for this kernel:
 *   - block numbers of 64 bits, READ(16)/WRITE(16) past 2^32 blocks and READ CAPACITY(16) past 2 TB (libpayload's are
 *     ints: a disk over 1 TB of 512-byte blocks was beyond it);
 *   - the ready check (TEST UNIT READY) once a second, not at every poll of the host thread (2 ms);
 *   - every transfer in the host thread, libpayload being made for one: the disk's readers and writers hand a request
 *     over (one at a time) and sleep; the host thread serves it between its polls (hakios_usbmsc_serve()).
 * The disk is /dev/usbdisk0 (and /dev/rusbdisk0), its partitions -- MBR or GPT -- /dev/usbdisk0sN (/dev/rusbdisk0sN):
 * read only, unless usbmsc_write=1. At attach the disk and each partition's file system (exFAT, FAT32, FAT16, NTFS,
 * HFS+, APFS, by their signatures) are said in the log; nothing mounts it here.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <libkern/OSByteOrder.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include "hakios.lp.usb.h"
#include "hakios.usbmsc.h"

#define MSC_CHUNK       (64 * 1024)     /* one transfer at most: the xHCI's bounce buffer (DMA_SIZE) and libpayload's */
#define MSC_PARTS       16              /* low four minor bits: the whole disk (0) or a partition */
#define MSC_MAX_ATTACH  (0xffffffu / MSC_PARTS)  /* the remaining minor bits identify an attachment */
#define MSC_POLL_NS     1000000000ull   /* the ready check, once a second */

enum { MSC_OK = 0, MSC_FAIL, MSC_DETACHED };
enum { OP_READ, OP_WRITE, OP_SYNC };

typedef struct {
	endpoint_t *bulk_in, *bulk_out;
	u8 num_luns, lun, interface;
	uint32_t blocksize;
	uint64_t numblocks;
	uint64_t polled_at;
	bool disk;              /* the disk below is this device's */
	bool dead;              /* (12-03) it did not answer a reset: left alone until it is unplugged */
	u8 asc;                /* the last REQUEST SENSE's additional code: 0x3a means no medium */
	char product[48];
	uint64_t born;          /* (usbmsc_quiet) when usb_msc_init took it */
	uint32_t commands;      /* commands sent to it */
	bool ever_disk;
} msc_inst_t;
#define MSC_INST(dev) ((msc_inst_t *)(dev)->data)

/*
 * (2026-12-06, PLAN W5; notes/usb-disk-drops-1206.md cause 2: about half the SSD's attaches died 0.03-1.5 s in, with no
 * traffic beyond ours -- does our attach sequence feed its drop loop?) Boot-arg usbmsc_quiet=1: no command until 2 s after
 * enumeration (the first ready check comes from the poll), no START STOP UNIT, an attached disk's ready check every 10 s
 * instead of each second, the GPT's entries in one read (about 7 reads at attach instead of 134), and a device that goes
 * before it became a disk is said ("went before it was used", with its age and its commands). 0 / absent: as before.
 */
static uint32_t msc_quiet;

static uint32_t msc_on, msc_write, msc_looked;
static uint32_t msc_tag;
static uint64_t msc_reads, msc_writes, msc_read_bytes, msc_write_bytes, msc_errors;

/* ---- SCSI over Bulk-Only Transport (libpayload's) ------------------------------------------------------------------ */

static int
reset_transport(usbdev_t *dev)
{
	dev_req_t dr;

	memset(&dr, 0, sizeof(dr));
	dr.data_dir = host_to_device;
	dr.req_type = class_type;
	dr.req_recp = iface_recp;
	dr.wIndex = MSC_INST(dev)->interface;
	dr.bRequest = 0xff;                     /* Bulk-Only Mass Storage Reset */
	/*
	 * if any of these fails the device is lost to us. (12-03) Not detached any more: detached, a hub that still has it on
	 * its port gives it again, it fails again -- run 002653, an adapter's empty card reader (05e3:0749) six times in four
	 * minutes, and each time the host thread with it, so the SSD behind the same hub came 3.7 minutes late. Now it is
	 * left alone, dead, until it is unplugged (libpayload's destroy then); a disk it was goes (its nodes, usbmount's mount).
	 */
	if (dev->controller->control(dev, OUT, sizeof(dr), &dr, 0, 0) < 0 || clear_stall(MSC_INST(dev)->bulk_in) ||
	    clear_stall(MSC_INST(dev)->bulk_out)) {
		lp_say("usbmsc: device %d does not answer a reset: left alone until it is unplugged\n", dev->address);
		MSC_INST(dev)->dead = true;     /* (its disk, if it was one, goes at the next poll: not inside a request) */
		return MSC_DETACHED;
	}
	return MSC_FAIL;
}

static int
get_csw(usbdev_t *dev, u8 *csw)
{
	hci_t *hc = dev->controller;
	endpoint_t *in = MSC_INST(dev)->bulk_in;
	int got = hc->bulk(in, 13, csw, 1);

	if (got == 0) {
		got = hc->bulk(in, 13, csw, 1);         /* (a zero-length packet first, from some sticks) */
	}
	if (got < 0) {
		clear_stall(in);
		got = hc->bulk(in, 13, csw, 1);
		if (got < 0) {
			return reset_transport(dev);
		}
	}
	if (got != 13 || OSReadLittleInt32(csw, 0) != 0x53425355 || OSReadLittleInt32(csw, 4) != msc_tag) {
		lp_say("usbmsc: a malformed status (%d bytes)\n", got);
		return reset_transport(dev);
	}
	return MSC_OK;
}

static int request_sense(usbdev_t *dev, u8 *sense);

static int
execute(usbdev_t *dev, bool data_in, const u8 *cb, int cblen, u8 *buf, int buflen, int minimum)
{
	hci_t *hc = dev->controller;
	u8 cbw[31], csw[13];
	int r;

	if (MSC_INST(dev)->dead) {
		return MSC_DETACHED;                    /* (no more traffic to a device that stopped answering) */
	}
	MSC_INST(dev)->commands++;
	memset(cbw, 0, sizeof(cbw));
	OSWriteLittleInt32(cbw, 0, 0x43425355);
	OSWriteLittleInt32(cbw, 4, ++msc_tag);
	OSWriteLittleInt32(cbw, 8, (uint32_t)buflen);
	cbw[12] = data_in ? 0x80 : 0x00;
	cbw[13] = MSC_INST(dev)->lun & 0xf;
	cbw[14] = (u8)(cblen > 16 ? 16 : cblen);
	memcpy(cbw + 15, cb, cbw[14]);
	if (hc->bulk(MSC_INST(dev)->bulk_out, sizeof(cbw), cbw, 0) != sizeof(cbw)) {
		return reset_transport(dev);
	}
	int transferred = 0;

	if (buflen > 0) {
		endpoint_t *ep = data_in ? MSC_INST(dev)->bulk_in : MSC_INST(dev)->bulk_out;

		transferred = hc->bulk(ep, buflen, buf, 0);
		if (transferred < 0) {
			clear_stall(ep);
		}
	}
	if ((r = get_csw(dev, csw)) != MSC_OK) {
		return r;
	}
	if (csw[12] > 1) {
		return reset_transport(dev);
	}
	if (cb[0] == 0x1b && (cb[4] & 1)) {
		return MSC_OK;                          /* some disks reject START when already ready */
	}
	if (csw[12] == 0) {
		uint32_t residue = OSReadLittleInt32(csw, 8);

		return residue <= (uint32_t)buflen && transferred <= buflen &&
		       transferred >= buflen - (int)residue && buflen - (int)residue >= minimum ? MSC_OK : MSC_FAIL;
	}
	if (cb[0] == 0x03) {
		return MSC_FAIL;                        /* REQUEST SENSE itself failed */
	}
	{
		u8 sense[18];

		r = request_sense(dev, sense);
		return r == MSC_DETACHED ? r : MSC_FAIL;
	}
}

static int
request_sense(usbdev_t *dev, u8 *sense)
{
	u8 cb[6] = { 0x03, 0, 0, 0, 18, 0 };
	int r;

	memset(sense, 0, 18);
	r = execute(dev, true, cb, sizeof(cb), sense, 18, 4);
	if (r == MSC_OK && !MSC_INST(dev)->dead) {
		uint8_t format = sense[0] & 0x7f;

		MSC_INST(dev)->asc = format == 0x72 || format == 0x73 ? sense[2] : sense[12];
	}
	return r;
}

static int
test_unit_ready(usbdev_t *dev)
{
	u8 cb[6] = { 0 };

	return execute(dev, false, cb, sizeof(cb), NULL, 0, 0);
}

static int
read_capacity(usbdev_t *dev)
{
	msc_inst_t *m = MSC_INST(dev);
	u8 cb10[10] = { 0x25 }, buf[32];
	int r = MSC_FAIL;

	for (int i = 0; i < 20 && r == MSC_FAIL; i++) {
		r = execute(dev, true, cb10, sizeof(cb10), buf, 8, 8);
	}
	if (r != MSC_OK) {
		return r;
	}
	m->numblocks = (uint64_t)OSReadBigInt32(buf, 0) + 1;
	m->blocksize = OSReadBigInt32(buf, 4);
	if (OSReadBigInt32(buf, 0) == 0xffffffffu) {
		/* past 2^32 blocks: READ CAPACITY(16), SERVICE ACTION IN(16) / 0x10 */
		u8 cb16[16] = { 0x9e, 0x10 };

		OSWriteBigInt32(cb16, 10, sizeof(buf));
		r = execute(dev, true, cb16, sizeof(cb16), buf, sizeof(buf), 12);
		if (r != MSC_OK) {
			return r;
		}
		m->numblocks = OSReadBigInt64(buf, 0) + 1;
		m->blocksize = OSReadBigInt32(buf, 8);
	}
	if (m->blocksize < 512 || m->blocksize > 4096 || (m->blocksize & (m->blocksize - 1)) != 0) {
		lp_say("usbmsc: device %d says blocks of %u bytes: not used\n", dev->address, m->blocksize);
		return MSC_FAIL;
	}
	if (m->numblocks == 0 || m->numblocks > (uint64_t)INT64_MAX / m->blocksize) {
		lp_say("usbmsc: device %d reported an unsupported capacity\n", dev->address);
		return MSC_FAIL;
	}
	return MSC_OK;
}

/*
 * ready (and spun up, and measured), not ready (no medium), or detached. WAIT (at attach): up to 5 s for a disk that
 * is becoming ready -- but not for "medium not present" (ASC 0x3a, an empty card reader), which is the answer at once;
 * the poll (each second) asks once and does not wait: the host thread serves every device on the port (12-03).
 */
static int
check_ready(usbdev_t *dev, bool wait)
{
	msc_inst_t *m = MSC_INST(dev);
	uint64_t start = mach_absolute_time(), limit;
	int r;

	nanoseconds_to_absolutetime(5ull * NSEC_PER_SEC, &limit);
	m->asc = 0;
	while ((r = test_unit_ready(dev)) == MSC_FAIL && wait && m->asc != 0x3a && mach_absolute_time() - start < limit) {
		mdelay(100);
	}
	if (r == MSC_DETACHED) {
		return r;
	}
	if (r != MSC_OK) {
		return MSC_FAIL;                        /* (an empty card reader: looked at again by the poll) */
	}
	for (int i = 0; i < (msc_quiet == 1 ? 0 : 30); i++) {
		u8 cb[6] = { 0x1b, 0, 0, 0, 1, 0 };     /* START STOP UNIT: start (usbmsc_quiet=1: not sent) */

		if ((r = execute(dev, false, cb, sizeof(cb), NULL, 0, 0)) != MSC_FAIL) {
			break;
		}
		mdelay(100);
	}
	if (r == MSC_DETACHED || (r = read_capacity(dev)) != MSC_OK) {
		return r;
	}
	return MSC_OK;
}

/* blocks [lba, lba + count) read into or written from buf (count * blocksize <= MSC_CHUNK), or synced */
static int
transfer(usbdev_t *dev, int op, uint64_t lba, uint32_t count, u8 *buf)
{
	msc_inst_t *m = MSC_INST(dev);
	u8 cb[16];
	int cblen;

	memset(cb, 0, sizeof(cb));
	if (op == OP_SYNC) {
		cb[0] = 0x35;                           /* SYNCHRONIZE CACHE(10): all of it */
		return execute(dev, false, cb, 10, NULL, 0, 0);
	}
	if (lba <= UINT32_MAX && count - 1 <= UINT32_MAX - lba && count <= UINT16_MAX) {
		cb[0] = op == OP_READ ? 0x28 : 0x2a;    /* READ(10) / WRITE(10) */
		OSWriteBigInt32(cb, 2, (uint32_t)lba);
		OSWriteBigInt16(cb, 7, (uint16_t)count);
		cblen = 10;
	} else {
		cb[0] = op == OP_READ ? 0x88 : 0x8a;    /* READ(16) / WRITE(16) */
		OSWriteBigInt64(cb, 2, lba);
		OSWriteBigInt32(cb, 10, count);
		cblen = 16;
	}
	int size = (int)(count * m->blocksize);

	return execute(dev, op == OP_READ, cb, cblen, buf, size, size);
}

/* ---- the disk ------------------------------------------------------------------------------------------------------ */

static struct {
	usbdev_t *dev;                          /* NULL: no disk */
	uint32_t native;                        /* its block size */
	/*
	 * what each node counts in (512..4096, >= native): per partition, as a file system on one sets it for itself
	 * (HFS asks for 4096) -- one size for the whole disk would move the blocks under another partition's mount
	 */
	uint32_t bsize[MSC_PARTS];
	uint64_t blocks;
	struct { uint64_t first, count; } part[MSC_PARTS];
	unsigned parts;                         /* part[0] the whole disk, 1..parts-1 its partitions */
	unsigned unit;
	bool published;                         /* msc_mtx protects published disk state */
	void *bnode[MSC_PARTS], *cnode[MSC_PARTS];
	void *media[MSC_PARTS];                 /* usb_live=1: its IOMedia in the IOKit registry (iokit/Kernel/hakios.media.cpp) */
	void *lbnode[MSC_PARTS], *lcnode[MSC_PARTS];    /* usb_live=1: the same as disk9[sN] / rdisk9[sN] */
	uint32_t generation;
	bool writable;
	bool live;                              /* usb_live=1 (read at each attach) */
} disk;
static int msc_bmajor = -1, msc_cmajor = -1;
#define MSC_LIVE_DISK   9                       /* usb_live=1: /dev/disk9[sN], for iOS's external-drive chain */

extern void *hakios_media_publish(const char *bsd_name, uint64_t bytes, uint32_t block, int whole, int writable,
    int major, int minor);
extern void hakios_media_remove(void *handle);

static LCK_GRP_DECLARE(msc_grp, "hakios-usbmsc");
static LCK_MTX_DECLARE(msc_mtx, &msc_grp);
static struct {
	bool busy, pending, done;
	int op, error;
	uint64_t lba;
	uint32_t count;
	u8 *buf;
} slot;

/* in the host thread: the request done right here */
static int
disk_rw_here(int op, uint64_t lba, uint32_t count, u8 *buf)
{
	usbdev_t *dev = disk.dev;
	int r;

	if (dev == NULL) {
		return ENXIO;
	}
	if (op != OP_READ && !disk.writable) {
		return EROFS;
	}
	if (op != OP_SYNC && (count == 0 || lba >= disk.blocks || count > disk.blocks - lba ||
	    count > MSC_CHUNK / disk.native)) {
		return EINVAL;
	}
	r = transfer(dev, op, lba, count, buf);
	if (r == MSC_OK) {
		if (op == OP_READ) {
			msc_reads++;
			msc_read_bytes += (uint64_t)count * disk.native;
		} else if (op == OP_WRITE) {
			msc_writes++;
			msc_write_bytes += (uint64_t)count * disk.native;
		}
		return 0;
	}
	msc_errors++;
	if (msc_errors <= 8) {
		lp_say("usbmsc: %s of %u blocks from %llu: %s\n", op == OP_READ ? "a read" : op == OP_WRITE ? "a write" : "a sync",
		    count, (unsigned long long)lba, r == MSC_DETACHED ? "the device is gone" : "failed");
	}
	return r == MSC_DETACHED ? ENXIO : EIO;
}

/* Queue one request from a disk caller and wait for the host thread to finish it. */
static int
disk_rw(unsigned unit, int op, uint64_t lba, uint32_t count, u8 *buf)
{
	int error;

	lck_mtx_lock(&msc_mtx);
	while (slot.busy && disk.published && disk.unit == unit) {
		msleep(&slot, &msc_mtx, PRIBIO, "usbmsc", NULL);
	}
	if (!disk.published || disk.unit != unit) {
		lck_mtx_unlock(&msc_mtx);
		return ENXIO;
	}
	if (op != OP_READ && !disk.writable) {
		lck_mtx_unlock(&msc_mtx);
		return EROFS;
	}
	slot.busy = true;
	slot.op = op;
	slot.lba = lba;
	slot.count = count;
	slot.buf = buf;
	slot.done = false;
	slot.pending = true;
	while (!slot.done) {
		msleep(&slot.done, &msc_mtx, PRIBIO, "usbmsc-io", NULL);
	}
	error = slot.error;
	slot.busy = false;
	wakeup(&slot);
	lck_mtx_unlock(&msc_mtx);
	return error;
}

/* (hakios.usbhost.c's host thread, between its polls) the waiting request, if any: true if one was served */
bool
hakios_usbmsc_serve(void)
{
	int op, error;
	uint64_t lba;
	uint32_t count;
	u8 *buf;

	lck_mtx_lock(&msc_mtx);
	if (!slot.pending) {
		lck_mtx_unlock(&msc_mtx);
		return false;
	}
	slot.pending = false;
	op = slot.op, lba = slot.lba, count = slot.count, buf = slot.buf;
	lck_mtx_unlock(&msc_mtx);
	error = disk_rw_here(op, lba, count, buf);
	lck_mtx_lock(&msc_mtx);
	slot.error = error;
	slot.done = true;
	wakeup(&slot.done);
	lck_mtx_unlock(&msc_mtx);
	return true;
}

/* Called on the host thread, between requests. Refuse new I/O and wake pending callers. */
static void
disk_disable(void)
{
	lck_mtx_lock(&msc_mtx);
	disk.published = false;
	if (slot.pending || (slot.busy && !slot.done)) {
		slot.pending = false;
		slot.error = ENXIO;
		slot.done = true;
		wakeup(&slot.done);
	}
	wakeup(&slot);
	lck_mtx_unlock(&msc_mtx);
}

/* what the file system at the start of [first, first + count) says it is (its first 4 KB: buf) */
static const char *
fs_name(const u8 *b)
{
	if (memcmp(b + 3, "EXFAT   ", 8) == 0) {
		return "exFAT";
	}
	if (memcmp(b + 3, "NTFS    ", 8) == 0) {
		return "NTFS";
	}
	if (memcmp(b + 82, "FAT32   ", 8) == 0) {
		return "FAT32";
	}
	if (memcmp(b + 54, "FAT16   ", 8) == 0 || memcmp(b + 54, "FAT12   ", 8) == 0) {
		return "FAT16/12";
	}
	if (memcmp(b + 32, "NXSB", 4) == 0) {
		return "APFS";
	}
	if (b[1024] == 'H' && (b[1025] == '+' || b[1025] == 'X')) {
		return b[1025] == 'X' ? "HFS+ (case-sensitive)" : "HFS+";
	}
	return "not known here";
}

static void
add_part(uint64_t first, uint64_t count)
{
	if (disk.parts >= MSC_PARTS || count == 0 || first == 0 || first >= disk.blocks ||
	    count > disk.blocks - first) {
		return;
	}
	for (unsigned p = 1; p < disk.parts; p++) {
		if (first < disk.part[p].first + disk.part[p].count &&
		    disk.part[p].first < first + count) {
			return;
		}
	}
	disk.part[disk.parts].first = first;
	disk.part[disk.parts].count = count;
	disk.parts++;
}

/* the partition table (in the host thread): MBR, or the GPT a protective MBR leads to */
static void
read_partitions(u8 *b)
{
	uint32_t n = disk.native;
	bool protective = false;

	disk.parts = 1;
	disk.part[0].first = 0;
	disk.part[0].count = disk.blocks;
	if (disk_rw_here(OP_READ, 0, 1, b) != 0 || b[510] != 0x55 || b[511] != 0xaa) {
		return;
	}
	for (unsigned i = 0; i < 4; i++) {
		protective |= b[446 + 16 * i + 4] == 0xee;
	}
	if (protective) {
		uint64_t entries_lba, entries_blocks, usable_first, usable_last, cached_lba = 0;
		uint32_t count, size;

		if (disk.blocks <= 1 || disk_rw_here(OP_READ, 1, 1, b) != 0 ||
		    memcmp(b, "EFI PART", 8) != 0 || OSReadLittleInt32(b, 12) < 92 ||
		    OSReadLittleInt32(b, 12) > n) {
			return;
		}
		usable_first = OSReadLittleInt64(b, 40);
		usable_last = OSReadLittleInt64(b, 48);
		entries_lba = OSReadLittleInt64(b, 72);
		count = OSReadLittleInt32(b, 80);
		size = OSReadLittleInt32(b, 84);
		if ((size != 128 && size != 256 && size != 512) || count == 0 || count > 128) {
			return;
		}
		entries_blocks = ((uint64_t)count * size + n - 1) / n;
		if (entries_lba < 2 || entries_lba >= disk.blocks || entries_blocks > disk.blocks - entries_lba ||
		    usable_first < entries_lba + entries_blocks || usable_last < usable_first || usable_last >= disk.blocks) {
			return;
		}
		/* (usbmsc_quiet=1: the entries in one read when they fit 16 KB -- 128 of 128 bytes do -- instead of a block each) */
		if (msc_quiet == 1 && (uint64_t)count * size <= 16384 && 16384 % n == 0) {
			u8 *e = kalloc_data(16384, Z_WAITOK | Z_ZERO);
			uint32_t blocks = (uint32_t)(((uint64_t)count * size + n - 1) / n);

			if (e != NULL && disk_rw_here(OP_READ, entries_lba, blocks, e) == 0) {
				for (uint32_t i = 0; i < count && disk.parts < MSC_PARTS; i++) {
					const u8 *p = e + (uint64_t)i * size;
					bool unused = true;

					for (int k = 0; k < 16; k++) {
						unused = unused && p[k] == 0;
					}
					if (!unused && OSReadLittleInt64(p, 40) >= OSReadLittleInt64(p, 32)) {
						add_part(OSReadLittleInt64(p, 32), OSReadLittleInt64(p, 40) - OSReadLittleInt64(p, 32) + 1);
					}
				}
				kfree_data(e, 16384);
				return;
			}
			if (e != NULL) {
				kfree_data(e, 16384);
			}
		}
		for (uint32_t i = 0; i < count && disk.parts < MSC_PARTS; i++) {
			uint64_t at = (uint64_t)i * size, lba = entries_lba + at / n;
			const u8 *entry = b + at % n;
			uint64_t first, last;

			if (lba != cached_lba) {
				if (disk_rw_here(OP_READ, lba, 1, b) != 0) {
					disk.parts = 1;
					return;
				}
				cached_lba = lba;
			}
			if (OSReadLittleInt64(entry, 0) == 0 && OSReadLittleInt64(entry, 8) == 0) {
				continue;
			}
			first = OSReadLittleInt64(entry, 32);
			last = OSReadLittleInt64(entry, 40);
			if (first >= usable_first && last >= first && last <= usable_last) {
				add_part(first, last - first + 1);
			}
		}
		return;
	}
	for (unsigned i = 0; i < 4; i++) {
		const u8 *entry = b + 446 + 16 * i;
		uint8_t type = entry[4];

		/* MBR primary partitions count in native blocks. Extended entries are containers. */
		if (type != 0 && type != 0x05 && type != 0x0f && type != 0x85) {
			add_part(OSReadLittleInt32(entry, 8), OSReadLittleInt32(entry, 12));
		}
	}
}

static const struct bdevsw msc_bdevsw;
static const struct cdevsw msc_cdevsw;

static void disk_detach(usbdev_t *dev);

static void
disk_attach(usbdev_t *dev)
{
	msc_inst_t *m = MSC_INST(dev);
	u8 *b;

	if (disk.dev != NULL) {
		lp_say("usbmsc: device %d: a disk is attached already (one at a time here): not used\n", dev->address);
		return;
	}
	if (disk.unit == MSC_MAX_ATTACH) {
		return;                        /* old mounts must never address a replacement disk */
	}
	if (msc_bmajor < 0) {
		msc_bmajor = bdevsw_add(-1, &msc_bdevsw);
	}
	if (msc_bmajor >= 0 && msc_cmajor < 0) {
		msc_cmajor = cdevsw_add_with_bdev(-1, &msc_cdevsw, msc_bmajor);
	}
	if (msc_cmajor < 0) {
		lp_say("usbmsc: no device switch slot available\n");
		return;
	}
	b = kalloc_data(4096, Z_WAITOK | Z_ZERO);
	if (b == NULL) {
		return;
	}
	disk.unit++;
	disk.native = m->blocksize;
	for (unsigned p = 0; p < MSC_PARTS; p++) {
		disk.bsize[p] = m->blocksize;
	}
	disk.blocks = m->numblocks;
	disk.writable = msc_write == 1;
	disk.dev = dev;                 /* (the host thread: nobody else asks yet -- no nodes) */
	m->disk = true;
	m->ever_disk = true;
	read_partitions(b);
	lp_say("usbmsc: a disk%s%s: %llu MB (%llu blocks of %u bytes), %u partition(s), %s\n", m->product[0] ? ": " : "",
	    m->product, (unsigned long long)(disk.blocks * disk.native >> 20), (unsigned long long)disk.blocks, disk.native,
	    disk.parts - 1, disk.writable ? "READ AND WRITE (usbmsc_write=1)" : "read only");
	int live = 0;
	PE_parse_boot_argn("usb_live", &live, sizeof(live));
	disk.live = live == 1;
	for (unsigned p = 0; p < disk.parts; p++) {
		char name[32];

		memset(b, 0, 4096);
		uint64_t inspect = MIN(disk.part[p].count, 4096 / disk.native);

		if (p > 0 || disk.parts == 1) {
			(void)disk_rw_here(OP_READ, disk.part[p].first, (uint32_t)inspect, b);
		}
		if (p > 0) {
			lp_say("usbmsc:   partition %u: %s, %llu MB from block %llu\n", p, fs_name(b),
			    (unsigned long long)(disk.part[p].count * disk.native >> 20), (unsigned long long)disk.part[p].first);
		} else if (disk.parts == 1) {
			lp_say("usbmsc:   no partition table: the whole disk is %s\n", fs_name(b));
		}
		if (p == 0) {
			snprintf(name, sizeof(name), "usbdisk0");
		} else {
			snprintf(name, sizeof(name), "usbdisk0s%u", p);
		}
		unsigned node_minor = disk.unit * MSC_PARTS + p;
		uid_t owner = disk.live ? 501 : UID_ROOT;
		int mode = disk.writable ? 0640 : 0440;

		disk.bnode[p] = devfs_make_node(makedev(msc_bmajor, node_minor), DEVFS_BLOCK, owner, GID_OPERATOR, mode,
		    "%s", name);
		disk.cnode[p] = devfs_make_node(makedev(msc_cmajor, node_minor), DEVFS_CHAR, owner, GID_OPERATOR, mode,
		    "r%s", name);
		if (disk.live) {
			char live_name[32];

			if (p == 0) {
				snprintf(live_name, sizeof(live_name), "disk%d", MSC_LIVE_DISK);
			} else {
				snprintf(live_name, sizeof(live_name), "disk%ds%u", MSC_LIVE_DISK, p);
			}
			disk.lbnode[p] = devfs_make_node(makedev(msc_bmajor, node_minor), DEVFS_BLOCK, owner, GID_OPERATOR, mode, "%s",
			    live_name);
			disk.lcnode[p] = devfs_make_node(makedev(msc_cmajor, node_minor), DEVFS_CHAR, owner, GID_OPERATOR, mode, "r%s",
			    live_name);
			disk.media[p] = hakios_media_publish(live_name, disk.part[p].count * disk.native, disk.native, p == 0,
			    disk.writable, msc_bmajor, (int)node_minor);
		}
		if (disk.bnode[p] == NULL || disk.cnode[p] == NULL) {
			break;
		}
	}
	kfree_data(b, 4096);
	for (unsigned p = 0; p < disk.parts; p++) {
		if (disk.bnode[p] == NULL || disk.cnode[p] == NULL || m->dead ||
		    (disk.live && (disk.lbnode[p] == NULL || disk.lcnode[p] == NULL || disk.media[p] == NULL))) {
			disk_detach(dev);
			return;
		}
	}
	lck_mtx_lock(&msc_mtx);
	disk.published = true;
	disk.generation++;
	lck_mtx_unlock(&msc_mtx);
	lp_say("usbmsc: /dev/usbdisk0%s and /dev/rusbdisk0%s\n", disk.parts > 1 ? " (+ sN)" : "", disk.parts > 1 ? " (+ sN)" : "");
}

static void
disk_detach(usbdev_t *dev)
{
	if (dev->data == NULL || !MSC_INST(dev)->disk) {
		return;
	}
	MSC_INST(dev)->disk = false;
	disk_disable();
	disk.dev = NULL;
	for (unsigned p = 0; p < MSC_PARTS; p++) {
		if (disk.media[p] != NULL) {
			hakios_media_remove(disk.media[p]);     /* (its watchers told first: the disk goes) */
			disk.media[p] = NULL;
		}
		if (disk.bnode[p] != NULL) {
			devfs_remove(disk.bnode[p]);
		}
		if (disk.cnode[p] != NULL) {
			devfs_remove(disk.cnode[p]);
		}
		if (disk.lbnode[p] != NULL) {
			devfs_remove(disk.lbnode[p]);
		}
		if (disk.lcnode[p] != NULL) {
			devfs_remove(disk.lcnode[p]);
		}
		disk.bnode[p] = disk.cnode[p] = disk.lbnode[p] = disk.lcnode[p] = NULL;
	}
	lck_mtx_lock(&msc_mtx);
	if (disk.generation & 1) {
		disk.generation++;
	}
	lck_mtx_unlock(&msc_mtx);
	lp_say("usbmsc: the disk is gone (%llu reads, %llu MB; %llu writes, %llu MB; %llu errors)\n",
	    (unsigned long long)msc_reads, (unsigned long long)(msc_read_bytes >> 20), (unsigned long long)msc_writes,
	    (unsigned long long)(msc_write_bytes >> 20), (unsigned long long)msc_errors);
}

/* Call from the host thread before shutting down the host controller. */
void
hakios_usbmsc_stop(void)
{
	if (disk.dev != NULL) {
		disk_detach(disk.dev);
	}
}

/* ---- libpayload's driver entry points ------------------------------------------------------------------------------ */

static void
usb_msc_destroy(usbdev_t *dev)
{
	if (dev->data != NULL) {
		if (msc_quiet == 1 && !MSC_INST(dev)->ever_disk) {
			uint64_t ns;

			absolutetime_to_nanoseconds(mach_absolute_time() - MSC_INST(dev)->born, &ns);
			lp_say("usbmsc: device %d went before it was used (%llu ms after enumeration, %u commands)\n", dev->address,
			    (unsigned long long)(ns / NSEC_PER_MSEC), MSC_INST(dev)->commands);
		}
		disk_detach(dev);
		free(dev->data);
	}
	dev->data = NULL;
}

static void
usb_msc_poll(usbdev_t *dev)
{
	msc_inst_t *m = MSC_INST(dev);
	uint64_t now = mach_absolute_time(), interval;

	if (m == NULL) {
		return;
	}
	/* (usbmsc_quiet=1: an attached disk every 10 s, one not yet attached every 2 s) */
	nanoseconds_to_absolutetime(msc_quiet == 1 ? (m->disk ? 10 : 2) * MSC_POLL_NS : MSC_POLL_NS, &interval);
	if (m->dead) {
		disk_detach(dev);
		return;
	}
	nanoseconds_to_absolutetime(MSC_POLL_NS, &interval);
	if (now - m->polled_at < interval) {
		return;
	}
	m->polled_at = now;
	if (m->disk) {
		lck_mtx_lock(&msc_mtx);
		bool pending = slot.pending;
		lck_mtx_unlock(&msc_mtx);
		if (pending) {
			return;
		}
		m->asc = 0;
		if (test_unit_ready(dev) == MSC_DETACHED || m->asc == 0x3a) {
			disk_detach(dev);
		}
		return;
	}
	if (disk.dev != NULL) {
		return;
	}
	if (check_ready(dev, false) == MSC_OK) {
		disk_attach(dev);
	} else if (!m->dead) {
		m->lun = (u8)((m->lun + 1) % m->num_luns);
	}
}

void
usb_msc_init(usbdev_t *dev)
{
	configuration_descriptor_t *cd = (configuration_descriptor_t *)dev->configuration;
	interface_descriptor_t *in;
	msc_inst_t *m;
	dev_req_t dr;

	if (!msc_looked) {
		msc_looked = 1;
		PE_parse_boot_argn("usbmsc", &msc_on, sizeof(msc_on));
		PE_parse_boot_argn("usbmsc_write", &msc_write, sizeof(msc_write));
		if (PE_parse_boot_argn("usbmsc_quiet", &msc_quiet, sizeof(msc_quiet)) && msc_quiet == 1) {
			lp_say("usbmsc: usbmsc_quiet=1: 2 s before the first command, no START STOP UNIT, a disk's check every 10 s, "
			    "the GPT in one read\n");
		}
	}
	if (msc_on != 1) {
		lp_say("usbmsc: device %d is a mass-storage device; not used (usbmsc=1 uses it)\n", dev->address);
		usb_generic_init(dev);
		return;
	}
	if (cd == NULL || cd->bLength < sizeof(*cd) || cd->wTotalLength < cd->bLength + sizeof(*in)) {
		usb_generic_init(dev);
		return;
	}
	in = (interface_descriptor_t *)((char *)cd + cd->bLength);
	if (in->bDescriptorType != 4 || in->bLength < sizeof(*in) || in->bInterfaceProtocol != 0x50 ||
	    (in->bInterfaceSubClass != 2 && in->bInterfaceSubClass != 5 && in->bInterfaceSubClass != 6)) {
		lp_say("usbmsc: device %d: subclass %u, protocol %#x -- only SCSI over Bulk-Only Transport here\n",
		    dev->address, in->bInterfaceSubClass, in->bInterfaceProtocol);
		usb_generic_init(dev);
		return;
	}
	dev->data = NULL;
	dev->destroy = usb_msc_destroy;
	dev->poll = usb_msc_poll;
	dev->data = calloc(1, sizeof(msc_inst_t));
	if (dev->data == NULL) {
		return;
	}
	m = MSC_INST(dev);
	for (int i = 1; i < dev->num_endp; i++) {
		if (dev->endpoints[i].endpoint == 0 || dev->endpoints[i].type != BULK) {
			continue;
		}
		if (dev->endpoints[i].direction == IN && m->bulk_in == NULL) {
			m->bulk_in = &dev->endpoints[i];
		}
		if (dev->endpoints[i].direction == OUT && m->bulk_out == NULL) {
			m->bulk_out = &dev->endpoints[i];
		}
	}
	if (m->bulk_in == NULL || m->bulk_out == NULL) {
		lp_say("usbmsc: device %d has no bulk endpoints in and out\n", dev->address);
		usb_msc_destroy(dev);
		usb_generic_init(dev);
		return;
	}
	if (dev->descriptor != NULL) {
		snprintf(m->product, sizeof(m->product), "%04x:%04x", dev->descriptor->idVendor, dev->descriptor->idProduct);
	}
	udelay(50);
	/* GET MAX LUN (may stall: one LUN then) */
	memset(&dr, 0, sizeof(dr));
	dr.data_dir = device_to_host;
	dr.req_type = class_type;
	dr.req_recp = iface_recp;
	dr.bRequest = 0xfe;
	m->interface = in->bInterfaceNumber;
	dr.wIndex = m->interface;
	dr.wLength = 1;
	if (dev->controller->control(dev, IN, sizeof(dr), &dr, 1, &m->num_luns) != 1 ||
	    m->num_luns > 15) {
		m->num_luns = 0;
	}
	m->num_luns++;
	m->lun = 0;
	lp_say("usbmsc: device %d (%s): SCSI over Bulk-Only, %u LUN(s), %s speed\n", dev->address, m->product, m->num_luns,
	    dev->speed == SUPER_SPEED || dev->speed == SUPER_SPEED_PLUS ? "super" : dev->speed == HIGH_SPEED ? "high" : "full");
	m->polled_at = mach_absolute_time();
	m->born = m->polled_at;
	if (msc_quiet == 1 || disk.dev != NULL) {
		return;
	}
	if (check_ready(dev, true) == MSC_OK) {
		disk_attach(dev);
	} else if (m->asc == 0x3a) {
		lp_say("usbmsc: device %d LUN %u: no medium (an empty card reader?): looked at again each second\n",
		    dev->address, m->lun);
	}
}

/* ---- the devices --------------------------------------------------------------------------------------------------- */

typedef struct {
	unsigned unit;
	uint32_t bsize, native;
	uint64_t first, size;
	bool writable;
} msc_part_t;

/* msc_mtx held: a stale dev_t belongs to an earlier attachment. */
static bool
part_ok(dev_t dev)
{
	return disk.published && ((unsigned)minor(dev) / MSC_PARTS == disk.unit) &&
	       ((unsigned)minor(dev) % MSC_PARTS < disk.parts);
}

bool
hakios_usbmsc_is_device(dev_t dev, bool writable)
{
	lck_mtx_lock(&msc_mtx);
	bool ok = part_ok(dev) && major(dev) == msc_bmajor && (!writable || disk.writable);
	lck_mtx_unlock(&msc_mtx);
	return ok;
}

static int
part_info(dev_t dev, bool write, msc_part_t *part)
{
	unsigned p = (unsigned)minor(dev) % MSC_PARTS;
	int error = 0;

	lck_mtx_lock(&msc_mtx);
	if (!part_ok(dev)) {
		error = ENXIO;
	} else if (write && !disk.writable) {
		error = disk.live ? EACCES : EROFS;
	} else {
		*part = (msc_part_t){
			.unit = disk.unit,
			.bsize = disk.bsize[p],
			.native = disk.native,
			.first = disk.part[p].first,
			.size = disk.part[p].count * disk.native,
			.writable = disk.writable,
		};
	}
	lck_mtx_unlock(&msc_mtx);
	return error;
}

static int
msc_open(dev_t dev, int flags, __unused int devtype, __unused proc_t p)
{
	msc_part_t part;

	return part_info(dev, (flags & FWRITE) != 0, &part);
}

static int
msc_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	return 0;
}

/* Bytes [offset, offset + len) within a partition, in whole native blocks. */
static int
part_rw(const msc_part_t *part, bool write, uint64_t offset, u8 *p, uint64_t len, uint64_t *done)
{
	*done = 0;
	if (offset % part->native != 0 || len % part->native != 0 ||
	    offset > part->size || len > part->size - offset) {
		return EINVAL;
	}
	while (*done < len) {
		uint64_t take = MIN(len - *done, MSC_CHUNK);
		int error = disk_rw(part->unit, write ? OP_WRITE : OP_READ,
		    part->first + (offset + *done) / part->native,
		    (uint32_t)(take / part->native), p + *done);

		if (error != 0) {
			return error;
		}
		*done += take;
	}
	return 0;
}

static void
msc_strategy(buf_t bp)
{
	uint64_t done = 0;
	bool write = !(buf_flags(bp) & B_READ);
	msc_part_t part;
	int error = part_info(buf_device(bp), write, &part);

	if (error == 0) {
		daddr64_t block = buf_blkno(bp);

		if (block < 0 || (uint64_t)block > part.size / part.bsize) {
			error = EINVAL;
		} else {
			uint64_t offset = (uint64_t)block * part.bsize;
			uint64_t len = MIN(buf_count(bp), part.size - offset);
			caddr_t mapped;

			if (write && len != buf_count(bp)) {
				error = ENOSPC;
			} else if (len != 0 && (error = buf_map(bp, &mapped)) == 0) {
				error = part_rw(&part, write, offset, (u8 *)mapped, len, &done);
				buf_unmap(bp);
			}
		}
	}
	buf_setresid(bp, (uint32_t)(buf_count(bp) - done));
	buf_seterror(bp, error);
	buf_biodone(bp);
}

static int
msc_ioctl(dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused proc_t p)
{
	unsigned m = (unsigned)minor(dev) % MSC_PARTS;
	msc_part_t part;
	int error = part_info(dev, false, &part);

	if (error != 0) {
		return error;
	}
	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = part.bsize;
		return 0;
	case DKIOCSETBLOCKSIZE: {
		/* Whole native blocks are what is read. */
		uint32_t bsize = *(uint32_t *)data;

		if (bsize < part.native || bsize > 4096 || (bsize & (bsize - 1)) != 0) {
			return EINVAL;
		}
		lck_mtx_lock(&msc_mtx);
		if (part_ok(dev)) {
			disk.bsize[m] = bsize;
		} else {
			error = ENXIO;
		}
		lck_mtx_unlock(&msc_mtx);
		return error;
	}
	case DKIOCGETPHYSICALBLOCKSIZE:
		*(uint32_t *)data = part.native;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = part.size / part.bsize;
		return 0;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = part.writable;
		return 0;
	case DKIOCISSOLIDSTATE:
		*(uint32_t *)data = 1;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
	case DKIOCGETMAXBLOCKCOUNTWRITE:
		*(uint64_t *)data = MSC_CHUNK / part.bsize;
		return 0;
	case DKIOCGETMAXBYTECOUNTREAD:
	case DKIOCGETMAXBYTECOUNTWRITE:
		*(uint64_t *)data = MSC_CHUNK;
		return 0;
	case DKIOCSYNCHRONIZE:
	case DKIOCSYNCHRONIZECACHE:
		return part.writable ? disk_rw(part.unit, OP_SYNC, 0, 0, NULL) : 0;
	default:
		return ENOTTY;
	}
}

static int
msc_psize(dev_t dev)
{
	msc_part_t part;

	return part_info(dev, false, &part) == 0 ? (int)part.bsize : -1;
}

/* Raw nodes transfer whole native blocks through a kernel buffer. */
static int
msc_crw(dev_t dev, struct uio *uio, bool write)
{
	msc_part_t part;
	off_t offset = uio_offset(uio);
	user_ssize_t length = uio_resid(uio);
	int error = part_info(dev, write, &part);

	if (error != 0) {
		return error;
	}
	if (offset < 0 || length < 0 || (uint64_t)offset % part.native != 0 || (uint64_t)length % part.native != 0) {
		return EINVAL;
	}
	if (write && ((uint64_t)offset > part.size || (uint64_t)length > part.size - (uint64_t)offset)) {
		return ENOSPC;
	}
	if (length == 0 || (uint64_t)offset >= part.size) {
		return 0;
	}
	u8 *bounce = kalloc_data(MSC_CHUNK, Z_WAITOK);
	if (bounce == NULL) {
		return ENOMEM;
	}
	uio_t copy = write ? uio_duplicate(uio) : NULL;
	if (write && copy == NULL) {
		kfree_data(bounce, MSC_CHUNK);
		return ENOMEM;
	}
	while (error == 0 && uio_resid(uio) > 0 && (uint64_t)uio_offset(uio) < part.size) {
		uint64_t at = (uint64_t)uio_offset(uio);
		uint64_t want = MIN((uint64_t)uio_resid(uio), (uint64_t)MSC_CHUNK);
		uint64_t done;

		want = MIN(want, part.size - at);
		if (write) {
			error = uiomove((caddr_t)bounce, (int)want, copy);
			if (error == 0) {
				error = part_rw(&part, true, at, bounce, want, &done);
				uio_update(uio, done);
			}
		} else {
			error = part_rw(&part, false, at, bounce, want, &done);
			if (error == 0) {
				error = uiomove((caddr_t)bounce, (int)want, uio);
			}
		}
	}
	if (copy != NULL) {
		uio_free(copy);
	}
	kfree_data(bounce, MSC_CHUNK);
	return error;
}

static int
msc_cread(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return msc_crw(dev, uio, false);
}

static int
msc_cwrite(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return msc_crw(dev, uio, true);
}

static const struct bdevsw msc_bdevsw = {
	.d_open     = msc_open,
	.d_close    = msc_close,
	.d_strategy = msc_strategy,
	.d_ioctl    = msc_ioctl,
	.d_dump     = eno_dump,
	.d_psize    = msc_psize,
	.d_type     = D_DISK,
};

static const struct cdevsw msc_cdevsw = {
	.d_open       = msc_open,
	.d_close      = msc_close,
	.d_read       = msc_cread,
	.d_write      = msc_cwrite,
	.d_ioctl      = msc_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

/* kern.hakios.usbdisk is odd while a disk is attached. */
static int
msc_generation SYSCTL_HANDLER_ARGS
{
	lck_mtx_lock(&msc_mtx);
	unsigned generation = disk.generation;
	lck_mtx_unlock(&msc_mtx);
	return SYSCTL_OUT(req, &generation, sizeof(generation));
}

SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, usbdisk, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, msc_generation, "IU", "USB disk attach and detach count (usbmsc=1)");
