/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 * Ported from xiongnemo/hakios-alioth 89ed784 (tools/mesa/metal/air/air_metal.c), MIT.
 * Ported from xiongnemo/hakios-alioth 6156297 (tools/mesa/metal/air/air_metal.c), MIT.
 */

#include "air_metal_cache.h"
#include "air_seed_build.h"

#include "util/blob.h"
#include "util/crc32.h"
#include "util/disk_cache.h"
#include "util/mesa-sha1.h"
#include "util/os_time.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define XLAT_FILE_MAGIC 0x43524941u /* AIRC */

bool
air_disk_seed_path(char path[AIR_DISK_PATH_MAX], const char *base)
{
   int n = snprintf(path, AIR_DISK_PATH_MAX, "%s/hakios-air-%s", base, AIR_SEED_BUILD_ID);
   return n > 0 && n < AIR_DISK_PATH_MAX;
}

void
air_disk_cache_open(struct air_disk_cache *cache, const char *seed_base, void *library_symbol)
{
   const char *e = getenv("HAKIOS_AIR_DISK"), *base = getenv("MESA_SHADER_CACHE_DIR");
   const char *off = getenv("MESA_SHADER_CACHE_DISABLE");
   if ((e && e[0] == '0') || (off && (off[0] == 't' || off[0] == '1')))
      return;

   char dir[AIR_DISK_PATH_MAX];
   struct stat st;
   if (air_disk_seed_path(dir, seed_base) && stat(dir, &st) == 0 && S_ISDIR(st.st_mode))
      strcpy(cache->seed_dir, dir);

   uint32_t t = 0;
   if (!base || !*base || !disk_cache_get_function_timestamp(library_symbol, &t))
      return;
   int n = snprintf(dir, sizeof(dir), "%s/hakios-air-%08x", base, t);
   if (n < 0 || n >= sizeof(dir))
      return;
   if ((mkdir(base, 0755) != 0 && errno != EEXIST) || (mkdir(dir, 0755) != 0 && errno != EEXIST))
      return;
   strcpy(cache->app_dir, dir);
}

/* the file's bytes after its header, malloc'd, when it is whole; NULL otherwise */
static void *
xlat_file_read(const char *path, size_t *size)
{
   int fd = open(path, O_RDONLY);
   if (fd < 0)
      return NULL;
   uint32_t head[3];
   void *data = NULL;
   if (read(fd, head, sizeof(head)) == (ssize_t)sizeof(head) && head[0] == XLAT_FILE_MAGIC && head[1] != 0 &&
       head[1] < (64u << 20) && (data = malloc(head[1])) != NULL) {
      if (read(fd, data, head[1]) != (ssize_t)head[1] || util_hash_crc32(data, head[1]) != head[2]) {
         free(data);
         data = NULL;
      } else {
         *size = head[1];
      }
   }
   close(fd);
   return data;
}

static void
xlat_file_write(struct air_disk_cache *cache, const char *path, const void *data, size_t size)
{
   if (__atomic_fetch_add(&cache->puts, 1, __ATOMIC_RELAXED) >= 4096)
      return;
   char tmp[AIR_DISK_PATH_MAX + 96];
   snprintf(tmp, sizeof(tmp), "%s.%d.%p.tmp", path, (int)getpid(), (void *)pthread_self());
   int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0644);
   if (fd < 0)
      return;
   const uint32_t head[3] = { XLAT_FILE_MAGIC, (uint32_t)size, util_hash_crc32(data, size) };
   bool ok = write(fd, head, sizeof(head)) == (ssize_t)sizeof(head) && write(fd, data, size) == (ssize_t)size;
   close(fd);
   if (!ok || rename(tmp, path) != 0)
      unlink(tmp);
}

static nir_shader *
xlat_lookup(const char *dir, const char *hex, void *mem_ctx, const nir_shader_compiler_options *nir_options,
            struct air_shader_info *info)
{
   if (!*dir)
      return NULL;
   char path[AIR_DISK_PATH_MAX + SHA1_DIGEST_STRING_LENGTH + 1];
   snprintf(path, sizeof(path), "%s/%s", dir, hex);
   size_t size;
   void *data = xlat_file_read(path, &size);
   if (!data)
      return NULL;
   nir_shader *nir = air_translation_deserialize(mem_ctx, nir_options, data, size, info);
   free(data);
   return nir;
}

nir_shader *
air_translate_disk(struct air_disk_cache *cache, void *mem_ctx, const void *bitcode, size_t size,
                   const char *entry, const struct air_to_nir_options *opts,
                   const nir_shader_compiler_options *nir_options, bool software, bool use_seed,
                   struct air_shader_info *info, const char **error)
{
   use_seed = use_seed && cache->seed_dir[0];
   if (!info || !opts || (!cache->app_dir[0] && !use_seed))
      return air_to_nir(mem_ctx, bitcode, size, entry, opts, nir_options, info, error);

   struct mesa_sha1 sha;
   uint8_t digest[SHA1_DIGEST_LENGTH];
   char hex[SHA1_DIGEST_STRING_LENGTH];
   const char *e = entry ? entry : "";
   const uint8_t flags[4] = { opts->module_constants, opts->grid_inputs, opts->library_wrapper, software };

   _mesa_sha1_init(&sha);
   _mesa_sha1_update(&sha, bitcode, size);
   _mesa_sha1_update(&sha, e, strlen(e) + 1);
   _mesa_sha1_update(&sha, flags, sizeof(flags));
   /* Preserve the baseline key when both switches are off. */
   if (air_pointer_slots_enabled())
      _mesa_sha1_update(&sha, "ptr-slots", 9);
   if (air_out_once_enabled())
      _mesa_sha1_update(&sha, "out-once", 8);
   if (air_fc_locations_enabled())    /* (metal_fc_locations=1: the same) */
      _mesa_sha1_update(&sha, "fc-locations", 12);
   if (!opts->module_constants && opts->num_constants)
      _mesa_sha1_update(&sha, opts->constants, opts->num_constants * sizeof(*opts->constants));
   _mesa_sha1_final(&sha, digest);
   _mesa_sha1_format(hex, digest);

   uint64_t began = os_time_get_nano();
   nir_shader *nir = xlat_lookup(cache->app_dir, hex, mem_ctx, nir_options, info);
   if (!nir && use_seed) {
      nir = xlat_lookup(cache->seed_dir, hex, mem_ctx, nir_options, info);
      if (nir)
         __atomic_fetch_add(&cache->counts[AIR_DISK_SEED_HITS], 1, __ATOMIC_RELAXED);
   }
   if (nir) {
      __atomic_fetch_add(&cache->counts[AIR_DISK_HITS], 1, __ATOMIC_RELAXED);
      __atomic_fetch_add(&cache->counts[AIR_DISK_HIT_NS], os_time_get_nano() - began, __ATOMIC_RELAXED);
      if (error)
         *error = NULL;
      return nir;
   }

   __atomic_fetch_add(&cache->counts[AIR_DISK_MISSES], 1, __ATOMIC_RELAXED);
   nir = air_to_nir(mem_ctx, bitcode, size, entry, opts, nir_options, info, error);
   if (nir && cache->app_dir[0]) {
      struct blob b;
      blob_init(&b);
      if (air_translation_serialize(&b, nir, info)) {
         char path[AIR_DISK_PATH_MAX + SHA1_DIGEST_STRING_LENGTH + 1];
         snprintf(path, sizeof(path), "%s/%s", cache->app_dir, hex);
         xlat_file_write(cache, path, b.data, b.size);
      }
      blob_finish(&b);
   }
   return nir;
}
