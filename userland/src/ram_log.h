/* RAM-only trace destination for xiongnemo/hakios-alioth 62a484f, MIT. */
#ifndef HAKIOS_RAM_LOG_H
#define HAKIOS_RAM_LOG_H

#include <fcntl.h>
#include <stdbool.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static inline void
ram_log(const char *name, const char *line, size_t length, bool save_enabled)
{
	if (save_enabled) {
		return;
	}
	int dir = open("/private/var/tmp", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	struct statfs fs;
	struct stat meta;

	if (dir < 0) {
		return;
	}
	if (fstatfs(dir, &fs) == 0 && strcmp(fs.f_fstypename, "ramfs") == 0) {
		int file = openat(dir, name, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0644);

		if (file >= 0) {
			if (fstat(file, &meta) == 0 && S_ISREG(meta.st_mode) && meta.st_nlink == 1) {
				(void)write(file, line, length);
			}
			close(file);
		}
	}
	close(dir);
}

#endif
