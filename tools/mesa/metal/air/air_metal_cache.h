/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef AIR_METAL_CACHE_H
#define AIR_METAL_CACHE_H

#include "nir_air.h"

#define AIR_DISK_PATH_MAX 1024
#define AIR_SEED_GPU "FD650"

enum air_disk_counter {
   AIR_DISK_HITS,
   AIR_DISK_MISSES,
   AIR_DISK_HIT_NS,
   AIR_DISK_SEED_HITS,
   AIR_DISK_COUNTERS,
};

struct air_disk_cache {
   char app_dir[AIR_DISK_PATH_MAX];
   char seed_dir[AIR_DISK_PATH_MAX];
   uint64_t counts[AIR_DISK_COUNTERS];
   unsigned puts;
};

static inline struct air_to_nir_options
air_pipeline_options(bool compute, bool software)
{
   return (struct air_to_nir_options) {
      .module_constants = true,
      .grid_inputs = compute && !software,
   };
}

bool air_disk_seed_path(char path[AIR_DISK_PATH_MAX], const char *base);
void air_disk_cache_open(struct air_disk_cache *cache, const char *seed_base, void *library_symbol);
nir_shader *air_translate_disk(struct air_disk_cache *cache, void *mem_ctx, const void *bitcode, size_t size,
                              const char *entry, const struct air_to_nir_options *opts,
                              const nir_shader_compiler_options *nir_options, bool software, bool use_seed,
                              struct air_shader_info *info, const char **error);

#endif
