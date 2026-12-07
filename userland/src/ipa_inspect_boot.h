/* RAM-only gate for IPA inspection from xiongnemo/hakios-alioth 86bbc2b, MIT. */
#ifndef HAKIOS_IPA_INSPECT_BOOT_H
#define HAKIOS_IPA_INSPECT_BOOT_H

#include <stdbool.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/sysctl.h>

#define IPA_INSPECTION_SPOOL "/private/var/run/hakios-ipa-install"

static inline const char *
ipa_arg_value(const char *args, const char *prefix)
{
	size_t length = strlen(prefix);

	for (const char *p = args; *(p += strspn(p, " \t\r\n")) != '\0';) {
		size_t word = strcspn(p, " \t\r\n");

		if (word >= length && strncmp(p, prefix, length) == 0) {
			return p + length;
		}
		p += word;
	}
	return NULL;
}

static inline bool
ipa_arg_equals(const char *value, char digit)
{
	return value != NULL && value[0] == digit && strcspn(value, " \t\r\n") == 1;
}

static inline bool
boot_arg_number_default(const char *args, const char *prefix, bool otherwise)
{
	const char *value = ipa_arg_value(args, prefix);

	return value == NULL ? otherwise : ipa_arg_equals(value, '1');
}

static inline bool
ipa_ram_path(const char *path)
{
	struct statfs fs;

	return statfs(path, &fs) == 0 && strcmp(fs.f_fstypename, "ramfs") == 0;
}

/*
 * ipa_inspect=1  Show an IPA compatibility report before installation (RAM-only, default 0).
 * The app and service use the same boot state. A saved or flash data volume disables inspection.
 */
static inline bool
ipa_inspect_enabled(void)
{
	char args[4096] = "";
	size_t size = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 ||
	    !boot_arg_number_default(args, "ipa_inspect=", false) || !ipa_ram_path("/private/var") ||
	    !ipa_ram_path("/private/var/run")) {
		return false;
	}
	for (const char *store = ipa_arg_value(args, "var_store="); store != NULL;
	    store = ipa_arg_value(store + 1, "var_store=")) {
		if (!ipa_arg_equals(store, '0')) {
			return false;
		}
	}
	return ipa_arg_value(args, "var_hfs=") == NULL && ipa_arg_value(args, "root_apfs=") == NULL;
}

#endif
