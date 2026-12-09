/* SPDX-License-Identifier: MIT */
/* Based on xiongnemo/hakios-alioth adc1169, 71b3339 and 5e15023 devices/redmi-k40/loader/dsu_data.c. */

#include "dsu_place.c"

#define DSU_DATA_FIRST 256ULL                 /* 1 MiB, after the map marker */
#define DSU_INVALID 0x8000000000000002ULL
#define DSU_DENIED  0x800000000000000fULL
#define DSU_CORRUPT 0x800000000000000aULL
#define DSU_ARCHIVE_FIRST (8ULL << 30)        /* userland/src/var_store.c */
#define DSU_ARCHIVE_SECOND (10ULL << 30)
#define DSU_DATA_MARK "HKDSUDAT"

enum dsu_action { DSU_NONE, DSU_HFS, DSU_ARCHIVE, DSU_UPDATE };

static struct dsu_map dsu_map;
static efi_block_io *dsu_host;
static uint8_t dsu_binding[16];
static char dsu_backing[DSU_DEVICE_NAME];
static int dsu_bound;
static enum dsu_action dsu_planned, dsu_data_mode;
static int dsu_data_fresh;

static efi_block_io *
dsu_partition(const char *name)
{
	static const efi_guid part_guid = EFI_PARTITION_INFO_GUID;
	static const efi_guid bio_guid = EFI_BLOCK_IO_GUID;
	efi_handle *handles;
	uint64_t count;
	efi_block_io *found = NULL;

	if (EFI_ERROR(BS->locate_handle_buffer(ByProtocol, &part_guid, NULL, &count, &handles))) {
		return NULL;
	}
	for (uint64_t i = 0; i < count; i++) {
		efi_partition_info *info;
		efi_block_io *bio;
		char label[36];

		if (EFI_ERROR(BS->handle_protocol(handles[i], &part_guid, (void **)&info)) || info->type != 2) {
			continue;
		}
		ufs_name(info, label, sizeof(label));
		if (!str_eq(label, name)) {
			continue;
		}
		if (found != NULL || EFI_ERROR(BS->handle_protocol(handles[i], &bio_guid, (void **)&bio)) ||
		    !bio->media->logical || !bio->media->present || !bio->read_blocks ||
		    bio->media->block_size < DSU_SECTOR || DSU_BLOCK % bio->media->block_size ||
		    bio->media->io_align > DSU_BLOCK || info->end_lba < info->start_lba ||
		    bio->media->last_block != info->end_lba - info->start_lba ||
		    bio->media->last_block >= UINT64_MAX / bio->media->block_size) {
			found = NULL;
			break;
		}
		found = bio;
	}
	BS->free_pool(handles);
	return found;
}

static int
dsu_find(void)
{
	static struct dsu_map candidate;
	efi_block_io *meta, *data;
	const uint64_t step = sizeof(ufs_buffer) - DSU_MAP_WINDOW;
	uint64_t total, bs, data_size;
	int found = 0;

	dsu_host = NULL;
	if (!hc_list_is_uefis()) {
		print("dsu: UEFI does not own the UFS request list\n");
		return 0;
	}
	meta = dsu_partition("metadata");
	data = dsu_partition("userdata");
	if (meta == NULL || data == NULL || meta == data) {
		print("dsu: metadata or userdata GPT partition unavailable\n");
		return 0;
	}
	bs = meta->media->block_size;
	total = (meta->media->last_block + 1) * bs;
	data_size = (data->media->last_block + 1) * data->media->block_size;
	for (uint64_t offset = 0; offset < total;) {
		uint64_t n = total - offset < sizeof(ufs_buffer) ? total - offset : sizeof(ufs_buffer);
		int last = n == total - offset;

		if (EFI_ERROR(meta->read_blocks(meta, meta->media->media_id, offset / bs, n, ufs_buffer))) {
			print("dsu: metadata read failed at %x\n", offset);
			return 0;
		}
		for (uint64_t b = 0; b + DSU_BLOCK <= n && (last || b < step); b += DSU_BLOCK) {
			if (!dsu_parse_map(ufs_buffer + b, n - b, data_size, dsu_bound ? dsu_binding : NULL,
			    dsu_bound ? dsu_backing : NULL, &candidate)) {
				continue;
			}
			if (!found) {
				memcpy(&dsu_map, &candidate, sizeof(dsu_map));
				found = 1;
			} else if (!dsu_same_image(&dsu_map.system, &candidate.system) ||
			    !dsu_same_image(&dsu_map.data, &candidate.data)) {
				print("dsu: inconsistent copies of the DSU map\n");
				return 0;
			}
		}
		wdt_pet();
		if (last) {
			break;
		}
		offset += step;
	}
	if (!found) {
		print("dsu: no matching lp_metadata in metadata\n");
		return 0;
	}
	dsu_host = data;
	return 1;
}

static efi_status
dsu_io(const struct dsu_image *img, int write, uint64_t offset, uint64_t length, void *buffer)
{
	uint8_t *p = buffer;
	efi_block_io *host = dsu_host;
	uint64_t at, take, bs;

	if (!host || !dsu_piece(img, offset, length, &at, &take)) {
		return DSU_INVALID;
	}
	if (write && (!dsu_bound || host->media->read_only || !host->write_blocks || !host->flush_blocks)) {
		return DSU_DENIED;
	}
	bs = host->media->block_size;
	while (length) {
		efi_status status;

		if (!dsu_piece(img, offset, length, &at, &take)) {
			return DSU_INVALID;
		}
		if (take > sizeof(ufs_buffer)) {
			take = sizeof(ufs_buffer);
		}
		status = write ? host->write_blocks(host, host->media->media_id, at / bs, take, p) :
		    host->read_blocks(host, host->media->media_id, at / bs, take, p);
		if (EFI_ERROR(status)) {
			return status;
		}
		p += take;
		offset += take;
		length -= take;
		wdt_pet();
	}
	return 0;
}

static uint64_t
dsu_system_size(void)
{
	if (!dsu_find() || dsu_io(&dsu_map.system, 0, 0, DSU_BLOCK, ufs_buffer) != 0) {
		return 0;
	}
	return dsu_apfs_size(ufs_buffer, dsu_map.system.size);
}

static efi_status EFIAPI
dsu_data_read(efi_block_io *self, uint32_t id, uint64_t lba, uint64_t length, void *p)
{
	(void)self;
	(void)id;
	if (lba >= dsu_map.data.size / DSU_BLOCK) {
		return DSU_INVALID;
	}
	return dsu_io(&dsu_map.data, 0, lba * DSU_BLOCK, length, p);
}

static efi_status EFIAPI
dsu_data_write(efi_block_io *self, uint32_t id, uint64_t lba, uint64_t length, void *p)
{
	(void)self;
	(void)id;
	if (dsu_data_mode == DSU_NONE || lba < DSU_DATA_FIRST || lba >= dsu_map.data.size / DSU_BLOCK) {
		return DSU_DENIED;
	}
	if (dsu_data_mode == DSU_ARCHIVE && (lba < DSU_ARCHIVE_FIRST / DSU_BLOCK ||
	    lba >= DSU_MIN_DATA / DSU_BLOCK || length > DSU_MIN_DATA - lba * DSU_BLOCK)) {
		return DSU_DENIED;
	}
	return dsu_io(&dsu_map.data, 1, lba * DSU_BLOCK, length, p);
}

static efi_status EFIAPI
dsu_data_flush(efi_block_io *self)
{
	(void)self;
	return dsu_host->flush_blocks(dsu_host);
}

static efi_block_media dsu_data_media = { .block_size = DSU_BLOCK, .io_align = DSU_BLOCK, .present = 1, .logical = 1 };
static efi_block_io dsu_data_bio = {
	.media = &dsu_data_media, .read_blocks = dsu_data_read,
	.write_blocks = dsu_data_write, .flush_blocks = dsu_data_flush,
};

/*
 * A zeroed first block is a fresh or reset data image. Its claim identifies both
 * extent maps and the selected data layout, so an old map or a switch between
 * archive and HFS cannot silently reinterpret the same bytes.
 */
static efi_block_io *
dsu_open_data(enum dsu_action mode, int allow_format)
{
	static uint8_t expected[DSU_BLOCK] __attribute__((aligned(DSU_BLOCK)));
	static uint8_t zero[DSU_BLOCK] __attribute__((aligned(DSU_BLOCK)));
	struct sha256 hash;

	dsu_data_fresh = 0;
	if (!dsu_bound || !dsu_system_size() || dsu_map.system.size != DSU_SYSTEM_BYTES ||
	    dsu_map.data.size < DSU_MIN_DATA || dsu_host->media->read_only ||
	    !dsu_host->write_blocks || !dsu_host->flush_blocks) {
		return NULL;
	}
	memcpy(expected, DSU_DATA_MARK, 8);
	expected[8] = (uint8_t)mode;
	sha256_init(&hash);
	sha256_add(&hash, dsu_map.system.extent, dsu_map.system.count * sizeof(struct dsu_extent));
	sha256_add(&hash, dsu_map.data.extent, dsu_map.data.count * sizeof(struct dsu_extent));
	sha256_end(&hash, expected + 16);

	if (dsu_io(&dsu_map.data, 0, 0, DSU_BLOCK, ufs_buffer) != 0) {
		return NULL;
	}
	if (memcmp(ufs_buffer, expected, DSU_BLOCK) != 0) {
		if (memcmp(ufs_buffer, zero, DSU_BLOCK) != 0 || (mode == DSU_HFS && !allow_format)) {
			print("dsu: userdata_gsi marker differs or formatting was not requested\n");
			return NULL;
		}
		/* Invalidate old headers before committing the claim, even after an interrupted reset. */
		if ((mode == DSU_HFS && dsu_io(&dsu_map.data, 1, DSU_DATA_FIRST * DSU_BLOCK, DSU_BLOCK, zero) != 0) ||
		    (mode == DSU_ARCHIVE && (dsu_io(&dsu_map.data, 1, DSU_ARCHIVE_FIRST, DSU_BLOCK, zero) != 0 ||
		    dsu_io(&dsu_map.data, 1, DSU_ARCHIVE_SECOND, DSU_BLOCK, zero) != 0)) ||
		    EFI_ERROR(dsu_data_flush(NULL)) ||
		    dsu_io(&dsu_map.data, 1, 0, DSU_BLOCK, expected) != 0 || EFI_ERROR(dsu_data_flush(NULL)) ||
		    dsu_io(&dsu_map.data, 0, 0, DSU_BLOCK, ufs_buffer) != 0 ||
		    memcmp(ufs_buffer, expected, DSU_BLOCK) != 0) {
			print("dsu: userdata_gsi claim failed\n");
			return NULL;
		}
		dsu_data_fresh = 1;
	}
	dsu_data_media.last_block = dsu_map.data.size / DSU_BLOCK - 1;
	return &dsu_data_bio;
}
