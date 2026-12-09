/* SPDX-License-Identifier: MIT */
/* Based on xiongnemo/hakios-alioth 0f39638, 77b0936, a456f5b, f0ca949, 5e15023 and
 * 9fa7025 devices/redmi-k40/loader/dsu.c. System images are loaded into RAM.
 * Storage writes require a live Android map binding and a separately requested plan.
 */

static void fb_reply(const char *code, const char *text);
static int download_to_ramdisk;
static int dsu_resident;           /* 0 unknown, 1 from the DSU, 2 completed USB ramdisk download */
static int dsu_verified;

static void
dsu_clear_binding(void)
{
	dsu_bound = 0;
	dsu_planned = DSU_NONE;
	dsu_data_mode = DSU_NONE;
	dsu_host = NULL;
}

static int
dsu_token(const char *line, const char *token)
{
	unsigned n = str_len(token);
	for (const char *s = line; *s; s++) {
		if ((s == line || s[-1] == ' ' || s[-1] == '\t') && starts_with(s, token) &&
		    (s[n] == 0 || s[n] == ' ' || s[n] == '\t')) {
			return 1;
		}
	}
	return 0;
}

static int
dsu_hex_digit(char ch)
{
	if (ch >= '0' && ch <= '9') {
		return ch - '0';
	}
	return ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
}

static int
dsu_bind(const char *command)
{
	unsigned n = str_len(command);

	dsu_clear_binding();
	dsu_verified = 0;
	if (n < 34 || n > 47 || command[32] != ' ') {
		return 0;
	}
	for (unsigned i = 0; i < sizeof(dsu_binding); i++) {
		int hi = dsu_hex_digit(command[2 * i]), lo = dsu_hex_digit(command[2 * i + 1]);
		if (hi < 0 || lo < 0) {
			return 0;
		}
		dsu_binding[i] = (uint8_t)(hi * 16 + lo);
	}
	for (unsigned i = 33; i < n; i++) {
		char c = command[i];
		if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && c != '_') {
			return 0;
		}
		dsu_backing[i - 33] = c;
	}
	dsu_backing[n - 33] = 0;
	dsu_bound = 1;
	if (dsu_system_size() == 0 || dsu_map.system.size != DSU_SYSTEM_BYTES) {
		dsu_clear_binding();
		return 0;
	}
	return 1;
}

static const char *
dsu_load(const struct payload_info *pi, uint64_t want)
{
	uint64_t size = dsu_system_size();
	uint64_t t0 = READ_SYSREG(CNTVCT_EL0);
	uint8_t *dest;

	resident_rd_size = 0;
	dsu_resident = dsu_verified = 0;
	download_to_ramdisk = 0;
	if (!size) {
		return "no plaintext APFS DSU image";
	}
	if (!want) {
		want = size;
	}
	if (want != size || !choose_window(pi) || win_size <= RESIDENT_RD_OFFSET + RESIDENT_RD_RESERVE ||
	    want > win_size - RESIDENT_RD_OFFSET - RESIDENT_RD_RESERVE) {
		return "DSU image size or RAM window mismatch";
	}
	dest = (uint8_t *)(win_base + RESIDENT_RD_OFFSET);
	if (dsu_io(&dsu_map.system, 0, 0, want, dest) != 0) {
		return "system_gsi read failed";
	}
	clean_dcache((uint64_t)(uintptr_t)dest, (uint64_t)(uintptr_t)dest + want);
	resident_rd_size = want;
	dsu_resident = 1;
	print("dsu: %d bytes of system_gsi loaded into RAM in %d ms\n", want,
	    (READ_SYSREG(CNTVCT_EL0) - t0) / (READ_SYSREG(CNTFRQ_EL0) / 1000));
	return NULL;
}

static void
dsu_hex64(char *dest, uint64_t value)
{
	static const char hex[] = "0123456789abcdef";
	for (unsigned i = 0; i < 16; i++) {
		dest[i] = hex[(value >> (60 - i * 4)) & 15];
	}
}

static void
dsu_print_range(const char *name, uint64_t at, uint64_t size)
{
	char line[59];
	unsigned n = str_len(name);

	memcpy(line, name, n);
	memcpy(line + n, " @0x", 4);
	dsu_hex64(line + n + 4, at);
	memcpy(line + n + 20, " +0x", 4);
	dsu_hex64(line + n + 24, size);
	line[n + 40] = 0;
	fb_reply("INFO", line);
}

static int
dsu_plan_range(const struct dsu_image *image, const char *name, uint64_t offset, uint64_t size)
{
	uint64_t at, take;

	while (size) {
		if (!dsu_piece(image, offset, size, &at, &take)) {
			return 0;
		}
		dsu_print_range(name, at, take);
		offset += take;
		size -= take;
	}
	return 1;
}

static const char *
dsu_plan(enum dsu_action action)
{
	uint64_t size = dsu_system_size();
	const uint8_t *src = (const uint8_t *)(win_base + RESIDENT_RD_OFFSET);

	dsu_planned = DSU_NONE;
	if (!dsu_bound || !size || !dsu_verified || dsu_map.system.size != DSU_SYSTEM_BYTES ||
	    dsu_host->media->read_only || !dsu_host->write_blocks || !dsu_host->flush_blocks) {
		return "bind the live Android map and verify the RAM image";
	}
	fb_reply("INFO", "Offsets and lengths below are bytes in GPT userdata.");
	if (action == DSU_UPDATE) {
		if (dsu_resident != 2 || resident_rd_size < DSU_BLOCK ||
		    dsu_apfs_size(src, dsu_map.system.size) != resident_rd_size ||
		    !dsu_plan_range(&dsu_map.system, "system_gsi", 0, resident_rd_size)) {
			return "stage and verify a complete replacement APFS image";
		}
	} else {
		if (dsu_resident != 1 || dsu_map.data.size < DSU_MIN_DATA ||
		    !dsu_plan_range(&dsu_map.data, "userdata_gsi", 0, DSU_BLOCK)) {
			return "load DSU system first; data needs at least 12 GiB";
		}
		if (action == DSU_HFS) {
			if (!dsu_plan_range(&dsu_map.data, "userdata_gsi", DSU_DATA_FIRST * DSU_BLOCK,
			    dsu_map.data.size - DSU_DATA_FIRST * DSU_BLOCK)) {
				return "invalid data range";
			}
		} else if (!dsu_plan_range(&dsu_map.data, "userdata_gsi", DSU_ARCHIVE_FIRST, DSU_MIN_DATA - DSU_ARCHIVE_FIRST)) {
			return "invalid archive range";
		}
	}
	dsu_planned = action;
	return NULL;
}

static const char *
dsu_write_resident(void)
{
	uint8_t *src = (uint8_t *)(win_base + RESIDENT_RD_OFFSET);
	uint64_t size = resident_rd_size;
	const char *why = NULL;

	if (dsu_planned != DSU_UPDATE || !dsu_verified || dsu_resident != 2 ||
	    !dsu_bound || !dsu_system_size() || dsu_map.system.size != DSU_SYSTEM_BYTES ||
	    size < DSU_BLOCK || dsu_apfs_size(src, DSU_SYSTEM_BYTES) != size) {
		return "a verified update plan is required";
	}
	dsu_planned = DSU_NONE;
	/* Write the first block last so a failed bulk transfer retains the old NXSB. */
	if ((size > DSU_BLOCK && dsu_io(&dsu_map.system, 1, DSU_BLOCK, size - DSU_BLOCK, src + DSU_BLOCK) != 0) ||
	    EFI_ERROR(dsu_host->flush_blocks(dsu_host)) ||
	    dsu_io(&dsu_map.system, 1, 0, DSU_BLOCK, src) != 0 || EFI_ERROR(dsu_host->flush_blocks(dsu_host))) {
		why = "system_gsi update interrupted; return to Android and retry";
	} else {
		for (uint64_t at = 0; at < size;) {
			uint64_t n = size - at < sizeof(ufs_buffer) ? size - at : sizeof(ufs_buffer);
			if (dsu_io(&dsu_map.system, 0, at, n, ufs_buffer) != 0 || memcmp(ufs_buffer, src + at, n)) {
				why = "system_gsi read-back differs; retry from Android";
				break;
			}
			at += n;
		}
	}
	dsu_clear_binding();
	return why;
}

/* The computer compares this against the image it assembled before using the resident bytes. */
static void
dsu_verify(void)
{
	static const char hex[] = "0123456789abcdef";
	uint8_t digest[32];
	char line[] = "sha256-0 00000000000000000000000000000000";
	struct sha256 hash;
	const uint8_t *data = (const uint8_t *)(win_base + RESIDENT_RD_OFFSET);

	if (!dsu_resident || !resident_rd_size) {
		fb_reply("FAIL", "no complete resident image");
		return;
	}
	sha256_init(&hash);
	for (uint64_t at = 0; at < resident_rd_size;) {
		uint64_t n = resident_rd_size - at < sizeof(ufs_buffer) ? resident_rd_size - at : sizeof(ufs_buffer);
		sha256_add(&hash, data + at, n);
		at += n;
		wdt_pet();
	}
	sha256_end(&hash, digest);
	for (unsigned half = 0; half < 2; half++) {
		line[7] = '0' + half;
		for (unsigned i = 0; i < 16; i++) {
			uint8_t byte = digest[half * 16 + i];
			line[9 + 2 * i] = hex[byte >> 4];
			line[10 + 2 * i] = hex[byte & 15];
		}
		fb_reply("INFO", line);
	}
	dsu_verified = 1;
	fb_reply("OKAY", "");
}

static void
dsu_command(const char *cmd)
{
	const char *why = NULL;

	if (PLAT != &platform_munch) {
		why = "DSU is available on Munch only";
	} else if (str_eq(cmd, "oem dsu")) {
		uint64_t size = dsu_system_size();
		if (size) {
			char line[] = "system_gsi APFS 0x0000000000000000 bytes";
			dsu_hex64(line + 18, size);
			fb_reply("INFO", line);
			print("dsu: system_gsi is plaintext APFS, %d bytes\n", size);
		} else {
			why = "no plaintext APFS DSU image";
		}
	} else if (starts_with(cmd, "oem dsu bind ")) {
		if (!dsu_bind(cmd + 13)) {
			why = "current Android DSU map not found";
		}
	} else if (str_eq(cmd, "oem dsu unbind")) {
		dsu_clear_binding();
		dsu_verified = 0;
	} else if (str_eq(cmd, "oem dsu write")) {
		why = dsu_write_resident();
	} else if (str_eq(cmd, "oem dsu plan write")) {
		why = dsu_plan(DSU_UPDATE);
	} else if (str_eq(cmd, "oem dsu plan hfs")) {
		why = dsu_plan(DSU_HFS);
	} else if (str_eq(cmd, "oem dsu plan archive")) {
		why = dsu_plan(DSU_ARCHIVE);
	} else if (str_eq(cmd, "oem dsu load") || starts_with(cmd, "oem dsu load ")) {
		struct payload_info pi;
		uint64_t size = 0;

		dsu_planned = DSU_NONE;
		if (cmd[12] == ' ') {
			const char *p = cmd + 13;
			int digit;
			for (; (digit = dsu_hex_digit(*p)) >= 0 && size <= UINT64_MAX >> 4; p++) {
				size = size * 16 + (unsigned)digit;
			}
			if (*p || !size) {
				fb_reply("FAIL", "expected a positive hexadecimal image size");
				return;
			}
		}
		parse_payload(&pi, 0);
		why = dsu_load(&pi, size);
	} else {
		why = "unknown DSU command";
	}
	fb_reply(why ? "FAIL" : "OKAY", why ? why : "");
}
