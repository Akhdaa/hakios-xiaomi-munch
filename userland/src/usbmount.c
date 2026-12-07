/*
 * Ported from xiongnemo/hakios-alioth 63f25b7 and b7c8300, with FAT and NTFS
 * from 6fd3064 and exFAT from 5fe68aa.
 *
 * With usbmsc=1, mount USB volumes in Files' local storage on RAM boots.
 * The kernel reports USB attaches and detaches through kern.hakios.usbdisk.
 * HFS+ and FAT use the kernel's USB write status. NTFS also requires
 * ntfs_write=1. APFS and exFAT are read-only.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <spawn.h>
#include <stdbool.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

/* (the iOS SDK has no sys/disk.h: XNU's bsd/sys/disk.h has it so) */
#define DKIOCISWRITABLE _IOR('d', 29, uint32_t)

#define GROUPS          "/private/var/mobile/Containers/Shared/AppGroup"
#define LOCAL_STORAGE   "group.com.apple.FileProvider.LocalStorage"
#define FALLBACK        "/private/var/mobile/Media/USB"
#define MOBILE          501
#define MAX_PARTS       16

static char mounted[MAX_PARTS][1024];
static int storage_fd = -1;
static FILE *log_file;

static int
ram_fd(int fd)
{
	struct statfs fs;

	return fstatfs(fd, &fs) == 0 && strcmp(fs.f_fstypename, "ramfs") == 0;
}

static int
ram_directory(const char *path)
{
	int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC);

	if (fd >= 0 && !ram_fd(fd)) {
		close(fd);
		errno = EXDEV;
		return -1;
	}
	return fd;
}

static void
open_log(void)
{
	int parent = ram_directory("/private/var/tmp");
	struct stat st;

	if (parent < 0) {
		return;
	}
	int fd = openat(parent, "usbmount.log", O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
	close(parent);
	if (fd < 0) {
		return;
	}
	if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0 && st.st_nlink == 1 && ram_fd(fd)) {
		log_file = fdopen(fd, "a");
	}
	if (log_file == NULL) {
		close(fd);
	}
}

static void
say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void
say(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	printf("usbmount: ");
	vprintf(fmt, ap);
	va_end(ap);
	fflush(stdout);
	if (log_file != NULL) {
		time_t now = time(NULL);
		struct tm tm;
		char stamp[32];

		localtime_r(&now, &tm);
		strftime(stamp, sizeof(stamp), "%H:%M:%S", &tm);
		fprintf(log_file, "%s usbmount: ", stamp);
		va_start(ap, fmt);
		vfprintf(log_file, fmt, ap);
		va_end(ap);
		fflush(log_file);
	}
}

static const char *
boot_value(const char *args, const char *key)
{
	size_t n = strlen(key);
	const char *value = NULL;

	for (const char *p = args; (p = strstr(p, key)) != NULL; p += n) {
		if ((p == args || isspace((unsigned char)p[-1])) && p[n] == '=') {
			value = p + n + 1;
		}
	}
	return value;
}

static int
is_value(const char *value, char digit)
{
	return value != NULL && value[0] == digit &&
	       (value[1] == 0 || isspace((unsigned char)value[1]));
}

static int
make_storage_dir(int parent, const char *name)
{
	int created = mkdirat(parent, name, 0755) == 0;

	if (!created && errno != EEXIST) {
		return -1;
	}
	int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

	if (fd < 0) {
		return -1;
	}
	if (!ram_fd(fd) || (created && fchown(fd, MOBILE, MOBILE) != 0)) {
		close(fd);
		return -1;
	}
	return fd;
}

/* Files' local storage may not have been created yet. Use the RAM Media folder in that case. */
static int
storage_root(char *path, size_t capacity)
{
	int groups = ram_directory(GROUPS);
	DIR *dir = groups >= 0 ? fdopendir(groups) : NULL;

	if (dir != NULL) {
		struct dirent *entry;

		while ((entry = readdir(dir)) != NULL) {
			if (entry->d_name[0] == '.') {
				continue;
			}
			int group = openat(groups, entry->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
			if (group < 0) {
				continue;
			}
			int fd = openat(group, ".com.apple.mobile_container_manager.metadata.plist",
			    O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
			char buf[4096];
			ssize_t got = fd >= 0 ? read(fd, buf, sizeof(buf)) : -1;

			if (fd >= 0) {
				close(fd);
			}
			if (got > 0 && memmem(buf, (size_t)got, LOCAL_STORAGE, strlen(LOCAL_STORAGE)) != NULL) {
				int result = -1;
				int length = snprintf(path, capacity, "%s/%s/File Provider Storage", GROUPS, entry->d_name);

				if (length >= 0 && (size_t)length < capacity && ram_fd(group)) {
					result = make_storage_dir(group, "File Provider Storage");
				}
				close(group);
				if (result >= 0) {
					closedir(dir);
					return result;
				}
				continue;
			}
			close(group);
		}
		closedir(dir);
	} else if (groups >= 0) {
		close(groups);
	}
	int media = ram_directory("/private/var/mobile/Media");

	if (media < 0) {
		return -1;
	}
	int fd = make_storage_dir(media, "USB");
	close(media);
	strlcpy(path, FALLBACK, capacity);
	return fd;
}

static const char *
fs_of(const char *raw, dev_t block, int *writable)
{
	unsigned char b[4096];
	struct stat st;
	uint32_t w = 0;
	int fd = open(raw, O_RDONLY | O_NOFOLLOW_ANY | O_CLOEXEC);
	ssize_t got;

	*writable = 0;
	if (fd < 0) {
		return NULL;
	}
	if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode) || minor(st.st_rdev) != minor(block)) {
		close(fd);
		return NULL;
	}
	got = pread(fd, b, sizeof(b), 0);
	if (ioctl(fd, DKIOCISWRITABLE, &w) == 0) {
		*writable = w != 0;
	}
	close(fd);
	if (got < 512) {
		return NULL;
	}
	if (memcmp(b + 3, "EXFAT   ", 8) == 0) {
		return "exfat";
	}
	if (memcmp(b + 3, "NTFS    ", 8) == 0) {
		return "ntfs";
	}
	if (memcmp(b + 82, "FAT32   ", 8) == 0 || memcmp(b + 54, "FAT16   ", 8) == 0 || memcmp(b + 54, "FAT12   ", 8) == 0) {
		return "msdos";
	}
	if (memcmp(b + 32, "NXSB", 4) == 0) {
		return "apfs";
	}
	if (got >= 1026 && b[1024] == 'H' && (b[1025] == '+' || b[1025] == 'X')) {
		return "hfs";
	}
	return "";
}

static int
disk_generation(unsigned *generation)
{
	size_t len = sizeof(*generation);
	return sysctlbyname("kern.hakios.usbdisk", generation, &len, NULL, 0) == 0 &&
	       len == sizeof(*generation);
}

#define LIVE_PARENT     "/private/var/mobile/Library/LiveFiles"
#define LIVE_ROOT       LIVE_PARENT "/hakios"

/*
 * (12-04) and each partition into the Files app as a Location of its own -- iOS's LiveFS chain, which on an iPhone
 * diskarbitrationd drives: src/livefs_auto.m attach DISK TYPE at an attach (after our own mounts, so the stand-in
 * livefileproviderd finds the one to link), detach DISK before they go. DISK is the kernel's second name of the
 * partition, disk9 / disk9sN (hakios.usbmsc.c MSC_LIVE_DISK, usb_live=1). TYPE is the UserFS plug-in's name.
 */
extern char **environ;

#define LIVE_AUTO       "/redwood/bin/livefs_auto"
#define LIVE_DISK       9

static char live_disk[MAX_PARTS][16], live_type[MAX_PARTS][8];

static bool
live_run(const char *verb, const char *disk, const char *type)
{
	char *argv[] = { (char *)LIVE_AUTO, (char *)verb, (char *)disk, (char *)type, NULL };
	pid_t pid;
	int status = 0, error;

	if (type == NULL) {
		argv[3] = NULL;
	}
	if ((error = posix_spawn(&pid, LIVE_AUTO, NULL, NULL, argv, environ)) != 0) {
		say("%s %s %s: %s\n", LIVE_AUTO, verb, disk, strerror(error));
		return false;
	}
	pid_t child;
	do {
		child = waitpid(pid, &status, 0);
	} while (child < 0 && errno == EINTR);
	if (child < 0) {
		return false;
	}
	say("livefs_auto %s %s%s%s: %s (status %d)\n", verb, disk, type ? " " : "", type ? type : "",
	    WIFEXITED(status) && WEXITSTATUS(status) == 0 ? "done" : "NOT done", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
	return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void
live_attach_all(void)
{
	for (int p = 0; p < MAX_PARTS; p++) {
		if (live_disk[p][0] != 0) {
			live_run("attach", live_disk[p], live_type[p]);
		}
	}
}

static void
live_detach_all(void)
{
	for (int p = 0; p < MAX_PARTS; p++) {
		if (live_disk[p][0] != 0) {
			live_run("detach", live_disk[p], NULL);
			live_disk[p][0] = 0;
		}
	}
}

static int
live_root(char *path, size_t capacity)
{
	int library = ram_directory("/private/var/mobile/Library");
	int parent, root;

	if (library < 0) {
		return -1;
	}
	(void)mkdirat(library, "LiveFiles", 0755);
	parent = openat(library, "LiveFiles", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	close(library);
	if (parent < 0 || !ram_fd(parent)) {
		if (parent >= 0) {
			close(parent);
		}
		return -1;
	}
	(void)fchown(parent, MOBILE, MOBILE);
	(void)mkdirat(parent, "hakios", 0755);
	root = openat(parent, "hakios", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	close(parent);
	if (root >= 0) {
		if (!ram_fd(root) || fchown(root, MOBILE, MOBILE) != 0) {
			close(root);
			return -1;
		}
		strlcpy(path, LIVE_ROOT, capacity);
	}
	return root;
}

static void
disk_path(char *path, size_t capacity, int partition)
{
	if (partition == 0) {
		strlcpy(path, "/dev/usbdisk0", capacity);
	} else {
		snprintf(path, capacity, "/dev/usbdisk0s%d", partition);
	}
}

static void
mount_all(unsigned expected, int ntfs_write, bool live)
{
	char root[1024];
	int found = 0;

	storage_fd = live ? live_root(root, sizeof(root)) : storage_root(root, sizeof(root));
	if (storage_fd < 0) {
		say("cannot open Files storage on RAM: %s\n", strerror(errno));
		return;
	}
	for (int p = 0; p < MAX_PARTS; p++) {
		char dev[64], raw[64], at[1024], folder[32];
		unsigned current;
		const char *fs;
		struct stat st;
		struct vfsconf vfc;
		int writable, r = -1;

		if (!disk_generation(&current) || current != expected) {
			break;
		}
		disk_path(dev, sizeof(dev), p);
		snprintf(raw, sizeof(raw), "/dev/r%s", dev + 5);
		if (lstat(dev, &st) != 0 || !S_ISBLK(st.st_mode)) {
			continue;
		}
		if (p == 0) {
			/* Use the whole disk node for unpartitioned media. */
			struct stat s1;

			if (lstat("/dev/usbdisk0s1", &s1) == 0) {
				continue;
			}
		}
		found++;
		fs = fs_of(raw, st.st_rdev, &writable);
		if (fs == NULL) {
			say("%s cannot be read\n", raw);
			continue;
		}
		if (live && fs[0] != 0) {
			if (p == 0) {
				snprintf(live_disk[p], sizeof(live_disk[p]), "disk%d", LIVE_DISK);
			} else {
				snprintf(live_disk[p], sizeof(live_disk[p]), "disk%ds%d", LIVE_DISK, p);
			}
			strlcpy(live_type[p], fs, sizeof(live_type[p]));
		}
		if (fs[0] == 0 || getvfsbyname(fs, &vfc) != 0) {
			say("%s: %s unavailable\n", dev, fs[0] ? fs : "unknown file system");
			continue;
		}
		snprintf(folder, sizeof(folder), "USB disk %d", p == 0 ? 1 : p);
		int length = snprintf(at, sizeof(at), "%s/%s", root, folder);

		if (length < 0 || (size_t)length >= sizeof(at)) {
			continue;
		}
		if (!disk_generation(&current) || current != expected) {
			break;
		}
		if (mkdirat(storage_fd, folder, 0755) != 0) {
			say("%s: %s\n", at, strerror(errno));
			continue;
		}
		int target = openat(storage_fd, folder, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

		if (target < 0 || !ram_fd(target) || fchown(target, MOBILE, MOBILE) != 0) {
			if (target >= 0) {
				close(target);
			}
			unlinkat(storage_fd, folder, AT_REMOVEDIR);
			continue;
		}
		const int flags = MNT_IGNORE_OWNERSHIP | MNT_NOSUID | MNT_NODEV | MNT_NOEXEC | MNT_NOATIME;
		if (strcmp(fs, "hfs") == 0) {
			/* struct hfs_mount_args (bsd/hfs/hfs_mount.h), its device first */
			struct {
				const char *fspec;
				uint32_t uid, gid;
				uint16_t mask, pad;
				uint32_t encoding;
				int tz[2];
				int flags, journal_tbuffer_size, journal_flags, journal_disable;
			} args;

			memset(&args, 0, sizeof(args));
			args.fspec = dev;
			r = fmount("hfs", target, flags | (writable ? 0 : MNT_RDONLY), &args);
		} else if (strcmp(fs, "msdos") == 0) {
			/* struct msdosfs_args (msdosfs's msdosfsmount.h), as mount_msdos fills it: FAT keeps local time */
			struct {
				const char *fspec;
				uint32_t uid, gid;
				uint16_t mask, pad;
				uint32_t flags, magic;
				int32_t seconds_west;
				uint8_t label[64];
			} args;
			time_t now = time(NULL);
			struct tm tm = {0};

			memset(&args, 0, sizeof(args));
			localtime_r(&now, &tm);
			args.fspec = dev;
			args.uid = MOBILE, args.gid = MOBILE;
			args.mask = 0755;
			args.magic = 0xe4eff301;                  /* MSDOSFS_ARGSMAGIC */
			args.flags = 0x40;                        /* MSDOSFSMNT_SECONDSWEST */
			args.seconds_west = (int32_t)-tm.tm_gmtoff;
			r = fmount("msdos", target, flags | (writable ? 0 : MNT_RDONLY), &args);
		} else if (strcmp(fs, "ntfs") == 0) {
			/*
			 * ntfs_mount_options_header (Apple's ntfs.h: the device, then major/minor 1.0) and, eight-byte aligned
			 * after it, ntfs_mount_options_1_0 (flags: 0, case-insensitive). Read only, as macOS mounts NTFS: the
			 * driver itself writes only on a "nobrowse" mount, and only with ntfs_write=1 is it asked to.
			 */
			struct {
				const char *fspec;
				uint8_t major, minor, pad[6];
				uint32_t flags;
			} __attribute__((packed)) args;

			memset(&args, 0, sizeof(args));
			args.fspec = dev;
			args.major = 1;
			writable = writable && ntfs_write;
			r = fmount("ntfs", target, flags | (writable ? MNT_DONTBROWSE : MNT_RDONLY), &args);
		} else if (strcmp(fs, "exfat") == 0) {
			/* struct exfat_args (the kernel's hakios.exfat.c), the device first: always read only */
			struct {
				const char *fspec;
				uint32_t uid, gid;
				int32_t seconds_west;
				uint32_t flags;
			} args;
			time_t now = time(NULL);
			struct tm tm = {0};

			memset(&args, 0, sizeof(args));
			localtime_r(&now, &tm);
			args.fspec = dev;
			args.uid = MOBILE, args.gid = MOBILE;
			args.seconds_west = (int32_t)-tm.tm_gmtoff;
			writable = 0;
			r = fmount("exfat", target, flags | MNT_RDONLY, &args);
		} else {
			writable = 0;
			r = fmount("apfs", target, flags | MNT_RDONLY, (void *)dev);
		}
		int mount_error = errno;
		close(target);
		if (r != 0) {
			say("%s (%s) on %s: %s\n", dev, fs, at, strerror(mount_error));
			unlinkat(storage_fd, folder, AT_REMOVEDIR);
			continue;
		}
		snprintf(mounted[p], sizeof(mounted[p]), "%s", at);
		say("%s (%s) on %s, %s\n", dev, fs, at, writable ? "read and write" : "read only");
	}
	if (found == 0) {
		say("a disk is there but no /dev/usbdisk0 yet\n");
	}
	if (live) {
		live_attach_all();
	}
}

static int
unmount_all(void)
{
	int clean = 1;

	live_detach_all();

	for (int p = 0; p < MAX_PARTS; p++) {
		if (mounted[p][0] == 0) {
			continue;
		}
		struct statfs fs;
		char dev[64], folder[32];

		disk_path(dev, sizeof(dev), p);
		if (statfs(mounted[p], &fs) == 0 && strcmp(fs.f_mntonname, mounted[p]) == 0 &&
		    strcmp(fs.f_mntfromname, dev) == 0) {
			if (unmount(mounted[p], MNT_FORCE) != 0) {
				say("%s: unmount: %s\n", mounted[p], strerror(errno));
				clean = 0;
				continue;
			}
			say("%s unmounted\n", mounted[p]);
		}
		snprintf(folder, sizeof(folder), "USB disk %d", p == 0 ? 1 : p);
		unlinkat(storage_fd, folder, AT_REMOVEDIR);
		mounted[p][0] = 0;
	}
	if (clean && storage_fd >= 0) {
		close(storage_fd);
		storage_fd = -1;
	}
	return clean;
}

int
main(void)
{
	char args[4096] = "";
	size_t len = sizeof(args) - 1;
	unsigned seen = 0;
	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0 ||
	    !is_value(boot_value(args, "usbmsc"), '1')) {
		return 0;
	}
	const char *store = boot_value(args, "var_store");
	int var = ram_directory("/private/var");

	if (var < 0 || (store != NULL && !is_value(store, '0')) ||
	    boot_value(args, "var_hfs") != NULL || boot_value(args, "root_apfs") != NULL) {
		printf("usbmount: Files storage requires a RAM-only boot\n");
		return 0;
	}
	close(var);
	int ntfs_write = is_value(boot_value(args, "ntfs_write"), '1');
	bool live = is_value(boot_value(args, "usb_live"), '1') && access(LIVE_AUTO, X_OK) == 0;

	open_log();
	if (live) {
		live_run("reconcile", NULL, NULL);
	}
	say("watching kern.hakios.usbdisk for USB disks\n");
	for (;;) {
		unsigned now;

		if (disk_generation(&now) && now != seen && unmount_all()) {
			seen = now;
			if (now & 1) {
				sleep(1);
				mount_all(now, ntfs_write, live);
			}
		}
		sleep(1);
	}
}
