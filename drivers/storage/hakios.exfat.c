/* Ported from xiongnemo/hakios-alioth 5fe68aa. */
/*
 * hakios.exfat: exFAT for a USB disk, read only (2026-12-02) -- the kernel's file system "exfat" around the on-disk
 * core (hakios.exfat_core.c, tested on the computer: work/wsl/test-exfat.sh). usbmount mounts a partition with it
 * (usbmsc=1); it is registered at boot from hakios_fs_init() (hakios.fs.c) with vfs_fsadd(), as a kext would.
 *
 * Apple's exFAT is not open source; iOS's own is a user-space file system over a kernel extension this kernel does not
 * have. This one reads: directories (readdir, plain and extended), names (UTF-16 on the disk, UTF-8 here, compared
 * through the volume's up-case table; a name looked up as given and composed, NFC), files through the cluster layer
 * (read, mmap: blockmap maps a file's offsets to the disk, past its ValidDataLength a hole of zeros), attributes and
 * times (the entry's UTC offset when it has one, else the local time usbmount gives). It never writes: the mount is
 * read only whatever is asked. Vnodes are found again through a hash of their entry's place on the disk; ".." is the
 * parent the VFS keeps (vnode_getparent).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <sys/buf.h>
#include <sys/ubc.h>
#include <sys/uio.h>
#include <sys/dirent.h>
#include <sys/namei.h>
#include <sys/stat.h>
#include <sys/disk.h>
#include <sys/fcntl.h>
#include <sys/unistd.h>
#include <sys/utfconv.h>
#include <sys/vnode_if.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <stdint.h>
#include "hakios.exfat.h"

#define EXFAT_ROOT_ID   2
#define EXFAT_BUCKETS   256
#define EXFAT_LBLK      PAGE_SIZE       /* (the logical block of a file's buffers: any fixed size does) */

/* the mount arguments after the device path (which the VFS takes): usbmount's */
struct exfat_args {
	uint32_t uid, gid;
	int32_t seconds_west;
	uint32_t flags;
};

struct exnode;
LIST_HEAD(exnode_list, exnode);

struct exmount {
	mount_t mp;
	vnode_t devvp;
	dev_t dev;
	uint32_t blksize;
	struct exfat_vol vol;
	uint16_t *upcase;
	struct exfat_run root;
	struct exfat_args args;
	struct exnode_list hash[EXFAT_BUCKETS];
};

struct exnode {
	LIST_ENTRY(exnode) link;
	struct exmount *xmp;
	vnode_t vp;
	uint64_t id, parent_id;
	enum vtype type;
	uint16_t attr;
	struct exfat_run run;
	uint64_t size, valid;
	struct timespec ctime, mtime, atime;
	int initializing, waiting;
	lck_mtx_t lock;                 /* (the walk below: the last place blockmap found) */
	struct exfat_walk walk;
};

static LCK_GRP_DECLARE(exfat_lck_grp, "hakios.exfat");
static LCK_MTX_DECLARE(exfat_hash_mtx, &exfat_lck_grp);

#define VTOX(vp)        ((struct exnode *)vnode_fsnode(vp))
#define MPTOX(mp)       ((struct exmount *)vfs_fsprivate(mp))

int (**exfat_vnodeop_p)(void *);

/* ------------------------------------------------------------------------------------------------ the device */

static int
exfat_dev_read(void *ctx, uint64_t off, void *out, uint32_t len)
{
	struct exmount *xmp = ctx;
	uint8_t *o = out;

	while (len > 0) {
		daddr64_t blk = (daddr64_t)(off / xmp->blksize);
		uint32_t in = (uint32_t)(off % xmp->blksize), n = MIN(len, xmp->blksize - in);
		buf_t bp = NULL;
		int err = buf_meta_bread(xmp->devvp, blk, (int)xmp->blksize, NOCRED, &bp);

		if (err != 0) {
			if (bp != NULL) {
				buf_brelse(bp);
			}
			return err;
		}
		memcpy(o, (const uint8_t *)buf_dataptr(bp) + in, n);
		buf_brelse(bp);
		o += n, off += n, len -= n;
	}
	return 0;
}

/* ------------------------------------------------------------------------------------------------ nodes */

static void
exfat_times(struct exmount *xmp, struct exnode *n, const struct exfat_ent *e)
{
	uint32_t ns;

	n->ctime.tv_sec = exfat_unix_time(e->ctime, e->c10ms, e->ctz, xmp->args.seconds_west, &ns);
	n->ctime.tv_nsec = ns;
	n->mtime.tv_sec = exfat_unix_time(e->mtime, e->m10ms, e->mtz, xmp->args.seconds_west, &ns);
	n->mtime.tv_nsec = ns;
	n->atime.tv_sec = exfat_unix_time(e->atime, 0, e->atz, xmp->args.seconds_west, &ns);
	n->atime.tv_nsec = 0;
}

/*
 * The vnode of entry E in DVP (E NULL: the root), with an iocount. Found in the hash if it is there (waiting while
 * another thread makes it), else made.
 */
static int
exfat_get(struct exmount *xmp, vnode_t dvp, struct componentname *cnp, const struct exfat_ent *e, vnode_t *vpp)
{
	uint64_t id = e != NULL ? e->pos / 32 : EXFAT_ROOT_ID;
	struct exnode_list *bucket = &xmp->hash[id % EXFAT_BUCKETS];
	struct vnode_fsparam p;
	struct exnode *n;
	int err;

	*vpp = NULLVP;
again:
	lck_mtx_lock(&exfat_hash_mtx);
	LIST_FOREACH(n, bucket, link) {
		if (n->id != id) {
			continue;
		}
		if (n->initializing) {
			n->waiting = 1;
			msleep(n, &exfat_hash_mtx, PINOD | PDROP, "exfat", NULL);
			goto again;
		}
		vnode_t vp = n->vp;
		uint32_t vid = vnode_vid(vp);

		lck_mtx_unlock(&exfat_hash_mtx);
		if (vnode_getwithvid(vp, vid) != 0) {
			goto again;         /* (it was being reclaimed: made anew) */
		}
		if (dvp != NULLVP && cnp != NULL && (cnp->cn_flags & MAKEENTRY)) {
			cache_enter(dvp, vp, cnp);
		}
		*vpp = vp;
		return 0;
	}
	n = kalloc_type(struct exnode, Z_WAITOK | Z_ZERO);
	n->xmp = xmp;
	n->id = id;
	n->initializing = 1;
	lck_mtx_init(&n->lock, &exfat_lck_grp, LCK_ATTR_NULL);
	LIST_INSERT_HEAD(bucket, n, link);
	lck_mtx_unlock(&exfat_hash_mtx);

	if (e == NULL) {
		n->type = VDIR;
		n->attr = EXFAT_ATTR_DIRECTORY;
		n->run = xmp->root;
		n->size = n->valid = xmp->root.len;
		n->parent_id = EXFAT_ROOT_ID;
	} else {
		n->type = (e->attr & EXFAT_ATTR_DIRECTORY) ? VDIR : VREG;
		n->attr = e->attr;
		n->run = e->run;
		n->size = e->run.len;
		n->valid = n->type == VDIR ? e->run.len : e->valid;
		n->parent_id = dvp != NULLVP ? VTOX(dvp)->id : EXFAT_ROOT_ID;
		exfat_times(xmp, n, e);
	}
	bzero(&p, sizeof(p));
	p.vnfs_mp = xmp->mp;
	p.vnfs_vtype = n->type;
	p.vnfs_str = "exfat";
	p.vnfs_dvp = dvp;
	p.vnfs_fsnode = n;
	p.vnfs_cnp = cnp;
	p.vnfs_vops = exfat_vnodeop_p;
	p.vnfs_rdev = 0;
	p.vnfs_filesize = (off_t)n->size;
	p.vnfs_flags = (cnp != NULL && (cnp->cn_flags & MAKEENTRY)) ? 0 : VNFS_NOCACHE;
	p.vnfs_markroot = e == NULL;
	p.vnfs_marksystem = 0;
	err = vnode_create(VNCREATE_FLAVOR, VCREATESIZE, &p, &n->vp);

	lck_mtx_lock(&exfat_hash_mtx);
	n->initializing = 0;
	if (n->waiting) {
		n->waiting = 0;
		wakeup(n);
	}
	if (err != 0) {
		LIST_REMOVE(n, link);
		lck_mtx_unlock(&exfat_hash_mtx);
		lck_mtx_destroy(&n->lock, &exfat_lck_grp);
		kfree_type(struct exnode, n);
		return err;
	}
	lck_mtx_unlock(&exfat_hash_mtx);
	vnode_addfsref(n->vp);
	*vpp = n->vp;
	return 0;
}

/* ------------------------------------------------------------------------------------------------ vnode operations */

/* a name of the VFS (UTF-8) as UTF-16, as given or composed (NFC); its length in units, or -1 */
static int
exfat_name16(const char *name, size_t len, uint16_t *out, int compose)
{
	size_t got = 0;

	if (utf8_decodestr((const u_int8_t *)name, len, out, &got, EXFAT_NAME_MAX * 2, 0,
	    compose ? UTF_PRECOMPOSED : 0) != 0) {
		return -1;
	}
	return (int)(got / 2);
}

static int
exfat_vnop_lookup(struct vnop_lookup_args *ap)
{
	vnode_t dvp = ap->a_dvp, vp = NULLVP;
	struct componentname *cnp = ap->a_cnp;
	struct exnode *dn = VTOX(dvp);
	struct exmount *xmp = dn->xmp;
	int last = (cnp->cn_flags & ISLASTCN) != 0, err;
	uint16_t *want, *want_nfc;
	int wlen, nlen;

	*ap->a_vpp = NULLVP;
	if (dn->type != VDIR) {
		return ENOTDIR;
	}
	if (last && (cnp->cn_nameiop == DELETE || cnp->cn_nameiop == RENAME)) {
		return EROFS;
	}
	if (cnp->cn_namelen == 1 && cnp->cn_nameptr[0] == '.') {
		vnode_get(dvp);
		*ap->a_vpp = dvp;
		return 0;
	}
	if (cnp->cn_flags & ISDOTDOT) {
		vp = vnode_getparent(dvp);
		if (vp == NULLVP) {
			return ENOENT;
		}
		*ap->a_vpp = vp;
		return 0;
	}
	err = cache_lookup(dvp, &vp, cnp);
	if (err == -1) {
		*ap->a_vpp = vp;
		return 0;
	}
	if (err == ENOENT) {
		return (last && cnp->cn_nameiop == CREATE) ? EROFS : ENOENT;
	}
	want = kalloc_data(2 * EXFAT_NAME_MAX * 2, Z_WAITOK);
	want_nfc = want + EXFAT_NAME_MAX;
	wlen = exfat_name16(cnp->cn_nameptr, cnp->cn_namelen, want, 0);
	nlen = exfat_name16(cnp->cn_nameptr, cnp->cn_namelen, want_nfc, 1);
	err = ENOENT;
	if (wlen > 0) {
		uint16_t h = exfat_name_hash(&xmp->vol, want, (unsigned)wlen);
		uint16_t hn = nlen > 0 ? exfat_name_hash(&xmp->vol, want_nfc, (unsigned)nlen) : 0;
		struct exfat_ent *e = kalloc_type(struct exfat_ent, Z_WAITOK);
		struct exfat_walk w = { 0, 0 };
		uint64_t index = 0;
		int r;

		while ((r = exfat_dir_next(&xmp->vol, &dn->run, &index, e, &w)) == 0) {
			if ((e->hash == h && exfat_name_eq(&xmp->vol, e->name, e->name_len, want, (unsigned)wlen)) ||
			    (nlen > 0 && e->hash == hn && exfat_name_eq(&xmp->vol, e->name, e->name_len, want_nfc, (unsigned)nlen))) {
				err = exfat_get(xmp, dvp, cnp, e, &vp);
				break;
			}
		}
		if (r != 0 && r != ENOENT) {
			err = r;
		}
		kfree_type(struct exfat_ent, e);
	}
	kfree_data(want, 2 * EXFAT_NAME_MAX * 2);
	if (err == 0) {
		*ap->a_vpp = vp;
		return 0;
	}
	if (err == ENOENT && (cnp->cn_flags & MAKEENTRY) && !(last && cnp->cn_nameiop == CREATE)) {
		cache_enter(dvp, NULLVP, cnp);
	}
	if (err == ENOENT && last && (cnp->cn_nameiop == CREATE || cnp->cn_nameiop == RENAME)) {
		return EROFS;
	}
	return err;
}

static int
exfat_vnop_open(struct vnop_open_args *ap)
{
	return (ap->a_mode & (FWRITE | O_TRUNC)) ? EROFS : 0;
}

static int
exfat_vnop_close(__unused struct vnop_close_args *ap)
{
	return 0;
}

static int
exfat_vnop_getattr(struct vnop_getattr_args *ap)
{
	struct vnode_attr *vap = ap->a_vap;
	struct exnode *n = VTOX(ap->a_vp);
	struct exmount *xmp = n->xmp;
	uint32_t flags = 0;

	if (n->attr & EXFAT_ATTR_HIDDEN) {
		flags |= UF_HIDDEN;
	}
	VATTR_RETURN(vap, va_type, n->type);
	VATTR_RETURN(vap, va_rdev, 0);
	VATTR_RETURN(vap, va_nlink, n->type == VDIR ? 2 : 1);
	VATTR_RETURN(vap, va_total_size, (off_t)n->size);
	VATTR_RETURN(vap, va_total_alloc, (off_t)n->run.len);
	VATTR_RETURN(vap, va_data_size, (off_t)n->size);
	VATTR_RETURN(vap, va_data_alloc, (off_t)n->run.len);
	VATTR_RETURN(vap, va_iosize, 128 * 1024);
	VATTR_RETURN(vap, va_uid, xmp->args.uid);
	VATTR_RETURN(vap, va_gid, xmp->args.gid);
	VATTR_RETURN(vap, va_mode, n->type == VDIR ? (S_IFDIR | 0755) : (S_IFREG | 0644));
	VATTR_RETURN(vap, va_flags, flags);
	VATTR_RETURN(vap, va_create_time, n->ctime);
	VATTR_RETURN(vap, va_modify_time, n->mtime);
	VATTR_RETURN(vap, va_change_time, n->mtime);
	VATTR_RETURN(vap, va_access_time, n->atime);
	VATTR_RETURN(vap, va_fileid, n->id);
	VATTR_RETURN(vap, va_linkid, n->id);
	VATTR_RETURN(vap, va_parentid, n->parent_id);
	VATTR_RETURN(vap, va_fsid, xmp->dev);
	VATTR_RETURN(vap, va_filerev, 0);
	VATTR_RETURN(vap, va_gen, 0);
	VATTR_RETURN(vap, va_encoding, 0x7e);   /* (kTextEncodingMacUnicode: names are Unicode) */
	return 0;
}

static int
exfat_vnop_setattr(__unused struct vnop_setattr_args *ap)
{
	return EROFS;
}

static int
exfat_vnop_read(struct vnop_read_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct exnode *n = VTOX(vp);

	if (n->type == VDIR) {
		return EISDIR;
	}
	if (uio_offset(ap->a_uio) < 0) {
		return EINVAL;
	}
	if (uio_resid(ap->a_uio) == 0 || uio_offset(ap->a_uio) >= (off_t)n->size) {
		return 0;
	}
	return cluster_read(vp, ap->a_uio, (off_t)n->size, ap->a_ioflag);
}

/* one directory entry out to UIO, in the form asked for: 0, -1 (no room left: stop) or an errno */
static int
exfat_emit(uio_t uio, int extended, uint64_t ino, uint8_t type, const char *name, size_t len, off_t next)
{
	if (extended) {
		struct direntry d;
		size_t reclen = (offsetof(struct direntry, d_name) + len + 1 + 7) & ~(size_t)7;

		if (len >= sizeof(d.d_name)) {
			return 0;               /* (cannot be: 255 UTF-16 units are at most 765 bytes) */
		}
		if ((user_ssize_t)reclen > uio_resid(uio)) {
			return -1;
		}
		bzero(&d, reclen);
		d.d_ino = ino;
		d.d_seekoff = (uint64_t)next;
		d.d_reclen = (uint16_t)reclen;
		d.d_namlen = (uint16_t)len;
		d.d_type = type;
		memcpy(d.d_name, name, len);
		return uiomove((caddr_t)&d, (int)reclen, uio);
	} else {
		struct {
			uint32_t d_ino;
			uint16_t d_reclen;
			uint8_t d_type, d_namlen;
			char d_name[256];
		} d;
		size_t reclen = (offsetof(__typeof__(d), d_name) + len + 1 + 3) & ~(size_t)3;

		if (len > 255) {
			return 0;               /* (a name the old form cannot carry: left out) */
		}
		if ((user_ssize_t)reclen > uio_resid(uio)) {
			return -1;
		}
		bzero(&d, reclen);
		d.d_ino = (uint32_t)ino;
		d.d_reclen = (uint16_t)reclen;
		d.d_namlen = (uint8_t)len;
		d.d_type = type;
		memcpy(d.d_name, name, len);
		return uiomove((caddr_t)&d, (int)reclen, uio);
	}
}

/*
 * The offsets of a directory, in 32-byte steps: 0 is ".", 32 is "..", 32 * (2 + i) the entry set that starts at entry
 * i. Each entry carries the next one's offset (d_seekoff), so a listing goes on where it was left.
 */
static int
exfat_vnop_readdir(struct vnop_readdir_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct exnode *n = VTOX(vp);
	struct exmount *xmp = n->xmp;
	uio_t uio = ap->a_uio;
	int extended = (ap->a_flags & VNODE_READDIR_EXTENDED) != 0, count = 0, err = 0, r;
	off_t off = uio_offset(uio);
	struct exfat_ent *e;
	struct exfat_walk w = { 0, 0 };
	uint64_t index;
	char *name;

	if (n->type != VDIR) {
		return ENOTDIR;
	}
	if (ap->a_eofflag != NULL) {
		*ap->a_eofflag = 0;
	}
	if (off < 0 || (off & 31) != 0) {
		return EINVAL;
	}
	/* (uiomove moves the offset by the bytes it copied: each entry sets it to the next one's place instead) */
	if (off == 0) {
		if ((r = exfat_emit(uio, extended, n->id, DT_DIR, ".", 1, 32)) != 0) {
			uio_setoffset(uio, 0);
			return r < 0 ? 0 : r;
		}
		uio_setoffset(uio, 32);
		count++, off = 32;
	}
	if (off == 32) {
		if ((r = exfat_emit(uio, extended, n->parent_id, DT_DIR, "..", 2, 64)) != 0) {
			uio_setoffset(uio, 32);
			if (ap->a_numdirent != NULL) {
				*ap->a_numdirent = count;
			}
			return r < 0 ? 0 : r;
		}
		uio_setoffset(uio, 64);
		count++, off = 64;
	}
	e = kalloc_type(struct exfat_ent, Z_WAITOK);
	name = kalloc_data(EXFAT_NAME_MAX * 3 + 1, Z_WAITOK);
	index = (uint64_t)off / 32 - 2;
	for (;;) {
		uint64_t at = index;
		size_t len = 0;

		if ((err = exfat_dir_next(&xmp->vol, &n->run, &index, e, &w)) != 0) {
			if (err == ENOENT) {
				err = 0;
				if (ap->a_eofflag != NULL) {
					*ap->a_eofflag = 1;
				}
				uio_setoffset(uio, (off_t)(index + 2) * 32);
			}
			break;
		}
		if (utf8_encodestr(e->name, e->name_len * 2u, (u_int8_t *)name, &len, EXFAT_NAME_MAX * 3 + 1, 0, 0) != 0) {
			uio_setoffset(uio, (off_t)(index + 2) * 32);
			continue;               /* (a name not valid UTF-16: left out) */
		}
		r = exfat_emit(uio, extended, e->pos / 32, (e->attr & EXFAT_ATTR_DIRECTORY) ? DT_DIR : DT_REG, name, len,
		    (off_t)(index + 2) * 32);
		if (r != 0) {
			uio_setoffset(uio, (off_t)(at + 2) * 32);       /* (this one again, next time) */
			err = r < 0 ? 0 : r;
			break;
		}
		uio_setoffset(uio, (off_t)(index + 2) * 32);
		count++;
	}
	kfree_data(name, EXFAT_NAME_MAX * 3 + 1);
	kfree_type(struct exfat_ent, e);
	if (ap->a_numdirent != NULL) {
		*ap->a_numdirent = count;
	}
	return err;
}

static int
exfat_vnop_blockmap(struct vnop_blockmap_args *ap)
{
	struct exnode *n = VTOX(ap->a_vp);
	struct exmount *xmp = n->xmp;
	uint64_t off = (uint64_t)ap->a_foffset, phys = 0, run = 0;
	int err;

	if (ap->a_poff != NULL) {
		*(int *)ap->a_poff = 0;
	}
	if (ap->a_bpn == NULL) {
		return 0;
	}
	if (off >= n->valid) {
		/* (past ValidDataLength, or past the end: a hole, which the cluster layer fills with zeros) */
		*ap->a_bpn = -1;
		if (ap->a_run != NULL) {
			*ap->a_run = ap->a_size;
		}
		return 0;
	}
	lck_mtx_lock(&n->lock);
	err = exfat_map(&xmp->vol, &n->run, off, &phys, &run, &n->walk);
	lck_mtx_unlock(&n->lock);
	if (err != 0) {
		return err;
	}
	if (run > n->valid - off) {
		run = n->valid - off;
	}
	*ap->a_bpn = (daddr64_t)(phys / xmp->blksize);
	if (ap->a_run != NULL) {
		*ap->a_run = (size_t)MIN(run, (uint64_t)ap->a_size);
	}
	return 0;
}

static int
exfat_vnop_strategy(struct vnop_strategy_args *ap)
{
	buf_t bp = ap->a_bp;
	struct exnode *n = VTOX(buf_vnode(bp));

	if (!(buf_flags(bp) & B_READ)) {
		buf_seterror(bp, EROFS);
		buf_biodone(bp);
		return EROFS;
	}
	return buf_strategy(n->xmp->devvp, ap);
}

static int
exfat_vnop_pagein(struct vnop_pagein_args *ap)
{
	struct exnode *n = VTOX(ap->a_vp);

	return cluster_pagein(ap->a_vp, ap->a_pl, ap->a_pl_offset, ap->a_f_offset, (int)ap->a_size, (off_t)n->size,
	           ap->a_flags);
}

static int
exfat_vnop_pageout(struct vnop_pageout_args *ap)
{
	/* (a read-only volume has no dirty pages; should one come, its pages are given back, not kept) */
	if (ap->a_pl != NULL && !(ap->a_flags & UPL_NOCOMMIT)) {
		ubc_upl_abort_range(ap->a_pl, ap->a_pl_offset, (upl_size_t)ap->a_size, UPL_ABORT_FREE_ON_EMPTY | UPL_ABORT_ERROR);
	}
	return EROFS;
}

static int
exfat_vnop_blktooff(struct vnop_blktooff_args *ap)
{
	*ap->a_offset = (off_t)ap->a_lblkno * EXFAT_LBLK;
	return 0;
}

static int
exfat_vnop_offtoblk(struct vnop_offtoblk_args *ap)
{
	*ap->a_lblkno = (daddr64_t)(ap->a_offset / EXFAT_LBLK);
	return 0;
}

static int
exfat_vnop_mmap(__unused struct vnop_mmap_args *ap)
{
	return 0;
}

static int
exfat_vnop_fsync(__unused struct vnop_fsync_args *ap)
{
	return 0;
}

static int
exfat_vnop_inactive(__unused struct vnop_inactive_args *ap)
{
	return 0;
}

static int
exfat_vnop_reclaim(struct vnop_reclaim_args *ap)
{
	vnode_t vp = ap->a_vp;
	struct exnode *n = VTOX(vp);

	cache_purge(vp);
	lck_mtx_lock(&exfat_hash_mtx);
	LIST_REMOVE(n, link);
	lck_mtx_unlock(&exfat_hash_mtx);
	vnode_removefsref(vp);
	vnode_clearfsnode(vp);
	lck_mtx_destroy(&n->lock, &exfat_lck_grp);
	kfree_type(struct exnode, n);
	return 0;
}

static int
exfat_vnop_pathconf(struct vnop_pathconf_args *ap)
{
	switch (ap->a_name) {
	case _PC_LINK_MAX:
		*ap->a_retval = 1;
		return 0;
	case _PC_NAME_MAX:
		*ap->a_retval = NAME_MAX;
		return 0;
	case _PC_PATH_MAX:
		*ap->a_retval = PATH_MAX;
		return 0;
	case _PC_CHOWN_RESTRICTED:
	case _PC_NO_TRUNC:
	case _PC_CASE_PRESERVING:
		*ap->a_retval = 1;
		return 0;
	case _PC_CASE_SENSITIVE:
		*ap->a_retval = 0;
		return 0;
	case _PC_FILESIZEBITS:
		*ap->a_retval = 64;
		return 0;
	default:
		return EINVAL;
	}
}

static int
exfat_vnop_rofs(__unused void *ap)
{
	return EROFS;
}

static const struct vnodeopv_entry_desc exfat_vnodeop_entries[] = {
	{ &vnop_default_desc, (int (*)(void *))vn_default_error },
	{ &vnop_lookup_desc, (int (*)(void *))exfat_vnop_lookup },
	{ &vnop_create_desc, (int (*)(void *))exfat_vnop_rofs },
	{ &vnop_mknod_desc, (int (*)(void *))exfat_vnop_rofs },
	{ &vnop_open_desc, (int (*)(void *))exfat_vnop_open },
	{ &vnop_close_desc, (int (*)(void *))exfat_vnop_close },
	{ &vnop_getattr_desc, (int (*)(void *))exfat_vnop_getattr },
	{ &vnop_setattr_desc, (int (*)(void *))exfat_vnop_setattr },
	{ &vnop_read_desc, (int (*)(void *))exfat_vnop_read },
	{ &vnop_write_desc, (int (*)(void *))exfat_vnop_rofs },
	{ &vnop_fsync_desc, (int (*)(void *))exfat_vnop_fsync },
	{ &vnop_remove_desc, (int (*)(void *))exfat_vnop_rofs },
	{ &vnop_rename_desc, (int (*)(void *))exfat_vnop_rofs },
	{ &vnop_mkdir_desc, (int (*)(void *))exfat_vnop_rofs },
	{ &vnop_rmdir_desc, (int (*)(void *))exfat_vnop_rofs },
	{ &vnop_symlink_desc, (int (*)(void *))exfat_vnop_rofs },
	{ &vnop_readdir_desc, (int (*)(void *))exfat_vnop_readdir },
	{ &vnop_inactive_desc, (int (*)(void *))exfat_vnop_inactive },
	{ &vnop_reclaim_desc, (int (*)(void *))exfat_vnop_reclaim },
	{ &vnop_pathconf_desc, (int (*)(void *))exfat_vnop_pathconf },
	{ &vnop_pagein_desc, (int (*)(void *))exfat_vnop_pagein },
	{ &vnop_pageout_desc, (int (*)(void *))exfat_vnop_pageout },
	{ &vnop_mmap_desc, (int (*)(void *))exfat_vnop_mmap },
	{ &vnop_blktooff_desc, (int (*)(void *))exfat_vnop_blktooff },
	{ &vnop_offtoblk_desc, (int (*)(void *))exfat_vnop_offtoblk },
	{ &vnop_blockmap_desc, (int (*)(void *))exfat_vnop_blockmap },
	{ &vnop_strategy_desc, (int (*)(void *))exfat_vnop_strategy },
	{ NULL, NULL }
};

static struct vnodeopv_desc exfat_vnodeop_opv_desc = { &exfat_vnodeop_p, exfat_vnodeop_entries };
static struct vnodeopv_desc *exfat_opvdescs[] = { &exfat_vnodeop_opv_desc };

/* ------------------------------------------------------------------------------------------------ the volume */

static int
exfat_vfs_mount(mount_t mp, vnode_t devvp, user_addr_t data, vfs_context_t ctx)
{
	struct exmount *xmp;
	struct exfat_args args = { .uid = 501, .gid = 501, .seconds_west = 0, .flags = 0 };
	uint64_t blocks = 0;
	uint32_t blksize = 0;
	buf_t bp = NULL;
	char why[160] = "";
	int err;

	if (vfs_isupdate(mp)) {
		return vfs_iswriteupgrade(mp) ? EROFS : 0;
	}
	if (data != USER_ADDR_NULL && (err = copyin(data, &args, sizeof(args))) != 0) {
		return err;
	}
	vfs_setflags(mp, MNT_RDONLY);           /* (whatever was asked: this driver reads only) */
	if ((err = VNOP_IOCTL(devvp, DKIOCGETBLOCKSIZE, (caddr_t)&blksize, 0, ctx)) != 0 ||
	    (err = VNOP_IOCTL(devvp, DKIOCGETBLOCKCOUNT, (caddr_t)&blocks, 0, ctx)) != 0) {
		return err;
	}
	if (blksize < 512 || blksize > 4096 || (blksize & (blksize - 1)) ||
	    blocks == 0 || blocks > UINT64_MAX / blksize) {
		return EINVAL;
	}
	xmp = kalloc_type(struct exmount, Z_WAITOK | Z_ZERO);
	xmp->mp = mp;
	xmp->devvp = devvp;
	xmp->dev = vnode_specrdev(devvp);
	xmp->blksize = blksize;
	xmp->args = args;
	for (int i = 0; i < EXFAT_BUCKETS; i++) {
		LIST_INIT(&xmp->hash[i]);
	}
	xmp->vol.read = exfat_dev_read;
	xmp->vol.ctx = xmp;
	if ((err = buf_meta_bread(devvp, 0, (int)MAX(blksize, 512u), NOCRED, &bp)) != 0) {
		goto fail;
	}
	err = exfat_parse_boot(&xmp->vol, (const uint8_t *)buf_dataptr(bp), blocks * blksize, why, sizeof(why));
	buf_brelse(bp);
	bp = NULL;
	if (err != 0) {
		printf("hakios.exfat: %s\n", why);
		goto fail;
	}
	if ((xmp->vol.heap_off % blksize) != 0 || (1u << xmp->vol.cluster_shift) < blksize) {
		printf("hakios.exfat: clusters (%u bytes from %llu) not in %u-byte blocks\n", 1u << xmp->vol.cluster_shift,
		    (unsigned long long)xmp->vol.heap_off, blksize);
		err = EINVAL;
		goto fail;
	}
	xmp->upcase = kalloc_data(65536 * sizeof(uint16_t), Z_WAITOK);
	if ((err = exfat_scan_root(&xmp->vol, xmp->upcase)) != 0 || (err = exfat_root_run(&xmp->vol, &xmp->root)) != 0) {
		printf("hakios.exfat: the root directory cannot be read (%d)\n", err);
		goto fail;
	}
	vfs_setfsprivate(mp, xmp);
	{
		struct vfsstatfs *sf = vfs_statfs(mp);

		sf->f_bsize = 1u << xmp->vol.cluster_shift;
		sf->f_iosize = 128 * 1024;
		sf->f_blocks = xmp->vol.cluster_count;
		sf->f_bfree = sf->f_bavail = xmp->vol.percent_in_use <= 100 ?
		    (uint64_t)xmp->vol.cluster_count * (100 - xmp->vol.percent_in_use) / 100 : 0;
		sf->f_fsid.val[0] = (int32_t)xmp->dev;
		sf->f_fsid.val[1] = vfs_typenum(mp);
	}
	vfs_setflags(mp, MNT_IGNORE_OWNERSHIP);
	printf("hakios.exfat: mounted read only: %u clusters of %u bytes, %u%% in use, %s up-case table\n",
	    xmp->vol.cluster_count, 1u << xmp->vol.cluster_shift, xmp->vol.percent_in_use,
	    xmp->vol.upcase != NULL ? "its" : "NO");
	return 0;
fail:
	if (xmp->upcase != NULL) {
		kfree_data(xmp->upcase, 65536 * sizeof(uint16_t));
	}
	kfree_type(struct exmount, xmp);
	return err != 0 ? err : EINVAL;
}

static int
exfat_vfs_start(__unused mount_t mp, __unused int flags, __unused vfs_context_t ctx)
{
	return 0;
}

static int
exfat_vfs_unmount(mount_t mp, int mntflags, __unused vfs_context_t ctx)
{
	struct exmount *xmp = MPTOX(mp);
	int err = vflush(mp, NULLVP, (mntflags & MNT_FORCE) ? FORCECLOSE : 0);

	if (err != 0 && !(mntflags & MNT_FORCE)) {
		return err;
	}
	vfs_setfsprivate(mp, NULL);
	if (xmp != NULL) {
		kfree_data(xmp->upcase, 65536 * sizeof(uint16_t));
		kfree_type(struct exmount, xmp);
	}
	return 0;
}

static int
exfat_vfs_root(mount_t mp, vnode_t *vpp, __unused vfs_context_t ctx)
{
	return exfat_get(MPTOX(mp), NULLVP, NULL, NULL, vpp);
}

static int
exfat_vfs_getattr(mount_t mp, struct vfs_attr *fsap, __unused vfs_context_t ctx)
{
	struct exmount *xmp = MPTOX(mp);
	struct vfsstatfs *sf = vfs_statfs(mp);

	VFSATTR_RETURN(fsap, f_bsize, sf->f_bsize);
	VFSATTR_RETURN(fsap, f_iosize, sf->f_iosize);
	VFSATTR_RETURN(fsap, f_blocks, sf->f_blocks);
	VFSATTR_RETURN(fsap, f_bfree, sf->f_bfree);
	VFSATTR_RETURN(fsap, f_bavail, sf->f_bavail);
	VFSATTR_RETURN(fsap, f_bused, sf->f_blocks - sf->f_bfree);
	VFSATTR_RETURN(fsap, f_fssubtype, 0);
	if (VFSATTR_IS_ACTIVE(fsap, f_fsid)) {
		fsap->f_fsid = sf->f_fsid;
		VFSATTR_SET_SUPPORTED(fsap, f_fsid);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_capabilities)) {
		vol_capabilities_attr_t *c = &fsap->f_capabilities;

		c->capabilities[VOL_CAPABILITIES_FORMAT] = VOL_CAP_FMT_CASE_PRESERVING | VOL_CAP_FMT_FAST_STATFS |
		    VOL_CAP_FMT_2TB_FILESIZE | VOL_CAP_FMT_HIDDEN_FILES | VOL_CAP_FMT_NO_PERMISSIONS;
		c->capabilities[VOL_CAPABILITIES_INTERFACES] = 0;
		c->capabilities[VOL_CAPABILITIES_RESERVED1] = c->capabilities[VOL_CAPABILITIES_RESERVED2] = 0;
		c->valid[VOL_CAPABILITIES_FORMAT] = VOL_CAP_FMT_PERSISTENTOBJECTIDS | VOL_CAP_FMT_SYMBOLICLINKS |
		    VOL_CAP_FMT_HARDLINKS | VOL_CAP_FMT_JOURNAL | VOL_CAP_FMT_JOURNAL_ACTIVE | VOL_CAP_FMT_NO_ROOT_TIMES |
		    VOL_CAP_FMT_SPARSE_FILES | VOL_CAP_FMT_ZERO_RUNS | VOL_CAP_FMT_CASE_SENSITIVE | VOL_CAP_FMT_CASE_PRESERVING |
		    VOL_CAP_FMT_FAST_STATFS | VOL_CAP_FMT_2TB_FILESIZE | VOL_CAP_FMT_HIDDEN_FILES | VOL_CAP_FMT_NO_PERMISSIONS;
		c->valid[VOL_CAPABILITIES_INTERFACES] = VOL_CAP_INT_SEARCHFS | VOL_CAP_INT_ATTRLIST | VOL_CAP_INT_NFSEXPORT |
		    VOL_CAP_INT_READDIRATTR | VOL_CAP_INT_EXCHANGEDATA | VOL_CAP_INT_COPYFILE | VOL_CAP_INT_ALLOCATE |
		    VOL_CAP_INT_VOL_RENAME | VOL_CAP_INT_ADVLOCK | VOL_CAP_INT_FLOCK;
		c->valid[VOL_CAPABILITIES_RESERVED1] = c->valid[VOL_CAPABILITIES_RESERVED2] = 0;
		VFSATTR_SET_SUPPORTED(fsap, f_capabilities);
	}
	if (VFSATTR_IS_ACTIVE(fsap, f_vol_name)) {
		size_t len = 0;

		if (xmp->vol.label_len == 0 || utf8_encodestr(xmp->vol.label, xmp->vol.label_len * 2u,
		    (u_int8_t *)fsap->f_vol_name, &len, MAXPATHLEN, 0, 0) != 0) {
			strlcpy(fsap->f_vol_name, "USB disk", MAXPATHLEN);
		}
		VFSATTR_SET_SUPPORTED(fsap, f_vol_name);
	}
	return 0;
}

static int
exfat_vfs_sync(__unused mount_t mp, __unused int waitfor, __unused vfs_context_t ctx)
{
	return 0;
}

static int
exfat_vfs_vget(__unused mount_t mp, __unused ino64_t ino, __unused vnode_t *vpp, __unused vfs_context_t ctx)
{
	return ENOTSUP;
}

static int
exfat_vfs_init(__unused struct vfsconf *vfsp)
{
	return 0;
}

static struct vfsops exfat_vfsops = {
	.vfs_mount = exfat_vfs_mount,
	.vfs_start = exfat_vfs_start,
	.vfs_unmount = exfat_vfs_unmount,
	.vfs_root = exfat_vfs_root,
	.vfs_getattr = exfat_vfs_getattr,
	.vfs_sync = exfat_vfs_sync,
	.vfs_vget = exfat_vfs_vget,
	.vfs_init = exfat_vfs_init,
};

static vfstable_t exfat_vfsconf;

int
hakios_exfat_register(void)
{
	struct vfs_fsentry vfe;

	bzero(&vfe, sizeof(vfe));
	vfe.vfe_vfsops = &exfat_vfsops;
	vfe.vfe_vopcnt = 1;
	vfe.vfe_opvdescs = exfat_opvdescs;
	strlcpy(vfe.vfe_fsname, "exfat", sizeof(vfe.vfe_fsname));
	vfe.vfe_flags = VFS_TBLTHREADSAFE | VFS_TBLNOTYPENUM | VFS_TBLLOCALVOL | VFS_TBL64BITREADY | VFS_TBLREADDIR_EXTENDED;
	return vfs_fsadd(&vfe, &exfat_vfsconf);
}
