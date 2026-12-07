/* GNSS boot-argument defaults follow xiongnemo/hakios-alioth (b0b440c). */
#ifndef HAKIOS_GNSS_BOOTARGS_H
#define HAKIOS_GNSS_BOOTARGS_H

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/sysctl.h>

static inline unsigned
boot_arg_number_default(const char *args, const char *key, unsigned otherwise)
{
	size_t length = strlen(key);
	unsigned result = otherwise;

	for (const char *p = args; (p = strstr(p, key)) != NULL; p += length) {
		if (p != args && !isspace((unsigned char)p[-1])) {
			continue;
		}
		const char *value = p + length;
		char *end;
		if (*value < '0' || *value > '9') {
			continue;
		}
		errno = 0;
		unsigned long n = strtoul(value, &end, 10);
		if (errno == 0 && n <= UINT_MAX && (*end == 0 || isspace((unsigned char)*end))) {
			result = (unsigned)n;
		}
	}
	return result;
}

static inline unsigned
boot_arg_number(const char *args, const char *key)
{
	return boot_arg_number_default(args, key, 0);
}

/* Location Services preferences may only be changed on a volatile /private/var. */
static inline int
gnss_ram_var(const char *args)
{
	struct statfs fs;

	return boot_arg_number(args, "var_store=") == 0 && statfs("/private/var", &fs) == 0 &&
	       strcmp(fs.f_fstypename, "ramfs") == 0;
}

#endif
