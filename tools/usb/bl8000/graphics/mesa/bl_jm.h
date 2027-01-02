/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BL_STRIDE 4352u
#define BL_FRAME_BYTES (BL_STRIDE * 2464u)
#define BL_MAX_BO 4096u
#define BL_SCAN_FLAG (1u << 10)
#define BL_STREAM_DEVICE "bl8000-mt6877"
struct bl_chip {
   uint32_t product, revision, mem, mmu, tiler, thread, group, features, tls;
   uint32_t texture[4];
   uint64_t shaders;
};
struct bl_jm {
   struct bl_chip chip;
   int fd, stream;
   void *tracking;
   uint32_t epoch, serial;
   bool failed;
};
struct bl_memory {
   void *va;
   size_t size;
   bool cache, executable, cpu;
};
int bl_jm_open(struct bl_jm *jm);
void bl_jm_close(struct bl_jm *jm);
int bl_jm_alloc(struct bl_jm *jm, struct bl_memory *bo, size_t size,
                bool executable, bool cpu);
int bl_jm_import(struct bl_jm *jm, struct bl_memory *bo, int prime);
int bl_jm_free(struct bl_memory *bo);
int bl_jm_cache(struct bl_jm *jm, const struct bl_memory *bo, bool upload);
int bl_jm_run(struct bl_jm *jm, uint64_t chain, bool fragment, bool tiler,
              const struct bl_memory *surface, int *out);
