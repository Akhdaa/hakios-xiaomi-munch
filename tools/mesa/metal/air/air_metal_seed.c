/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 * Ported from xiongnemo/hakios-alioth 89ed784 (tools/mesa/metal/air-ir3.patch), MIT.
 */

#include "air_metal_cache.h"
#include "freedreno_dev_info.h"
#include "ir3/ir3_compiler.h"
#include "nir.h"
#include "util/ralloc.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>

_Static_assert(sizeof(void *) == 8, "The AIR seed uses the 64-bit device blob layout");

static bool
seed_library(const char *path, struct air_disk_cache *cache, const nir_shader_compiler_options *nir_options,
             bool verify)
{
   FILE *file = fopen(path, "rb");
   if (!file) {
      perror(path);
      return false;
   }

   struct stat st;
   if (fstat(fileno(file), &st) != 0 || st.st_size <= 0) {
      fprintf(stderr, "%s: cannot size metallib\n", path);
      fclose(file);
      return false;
   }
   size_t size = st.st_size;
   void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fileno(file), 0);
   fclose(file);
   if (data == MAP_FAILED) {
      perror(path);
      return false;
   }

   void *mem_ctx = ralloc_context(NULL);
   const char *error;
   struct air_metallib lib;
   bool ok = air_metallib_parse(mem_ctx, data, size, &lib, &error);
   if (!ok) {
      fprintf(stderr, "%s: %s\n", path, error);
      goto done;
   }

   unsigned supported = 0, hits = 0, unsupported = 0;
   for (unsigned i = 0; i < lib.num_functions; i++) {
      const struct air_metallib_function *fn = &lib.functions[i];
      /* MTLB TYPE 0/1/2 are the vertex, fragment and kernel pipeline stages. */
      if (fn->type < 0 || fn->type > 2)
         continue;
      struct air_to_nir_options opts = air_pipeline_options(fn->type == 2, false);
      struct air_shader_info info = {0};
      void *shader_ctx = ralloc_context(mem_ctx);
      uint64_t before = cache->counts[AIR_DISK_SEED_HITS];
      nir_shader *nir = air_translate_disk(cache, shader_ctx, fn->bitcode, fn->bitcode_size, fn->name,
                                          &opts, nir_options, false, verify, &info, &error);
      if (nir) {
         supported++;
         hits += cache->counts[AIR_DISK_SEED_HITS] != before;
      } else {
         unsupported++;
      }
      ralloc_free(shader_ctx);
   }

   if (verify) {
      printf("%s: %u seed hits, %u translatable misses, %u unsupported\n",
             path, hits, supported - hits, unsupported);
      ok = supported == hits;
   } else {
      printf("%s: %u translatable, %u unsupported\n", path, supported, unsupported);
   }

done:
   ralloc_free(mem_ctx);
   munmap(data, size);
   return ok;
}

int
main(int argc, char **argv)
{
   if (argc < 4 || (strcmp(argv[1], "--write") && strcmp(argv[1], "--verify"))) {
      fprintf(stderr, "Usage: %s (--write|--verify) SEED_DIR FILE.metallib ...\n", argv[0]);
      return 2;
   }

   bool verify = !strcmp(argv[1], "--verify");
   struct air_disk_cache cache = {0};
   if (verify) {
      air_disk_cache_open(&cache, argv[2], (void *)main);
      if (!cache.seed_dir[0] || !cache.app_dir[0]) {
         fprintf(stderr, "Verification needs a matching seed and an empty MESA_SHADER_CACHE_DIR\n");
         return 1;
      }
   } else if (!air_disk_seed_path(cache.app_dir, argv[2]) ||
              (mkdir(cache.app_dir, 0755) && errno != EEXIST)) {
      fprintf(stderr, "Cannot create the build-specific seed directory\n");
      return 1;
   }

   /* Munch reports both IDs through the MSM shim. Match the compiler option
    * ir3_screen_init uses for A6xx. Remaining Gallium options affect backend
    * compilation, which runs on the device after AIR deserialization.
    */
   const struct fd_dev_id id = { .gpu_id = 650, .chip_id = 0x06050002 };
   const char *name = fd_dev_name(&id);
   if (!name || strcmp(name, AIR_SEED_GPU)) {
      fprintf(stderr, "Mesa could not identify the Munch GPU as %s\n", AIR_SEED_GPU);
      return 1;
   }
   const struct fd_dev_info dev_info = fd_dev_info(&id);
   const struct ir3_compiler_options options = { .lower_base_vertex = true, .disable_cache = true };
   struct ir3_compiler *compiler = ir3_compiler_create(NULL, &id, &dev_info, &options);
   const nir_shader_compiler_options *nir_options = ir3_get_compiler_options(compiler);

   glsl_type_singleton_init_or_ref();
   bool ok = true;
   for (int i = 3; i < argc; i++)
      ok = seed_library(argv[i], &cache, nir_options, verify) && ok;
   glsl_type_singleton_decref();
   ir3_compiler_destroy(compiler);
   return !(ok && (verify ? cache.counts[AIR_DISK_SEED_HITS] > 0 : cache.puts > 0));
}
