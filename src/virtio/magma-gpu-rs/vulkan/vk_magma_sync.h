/*
 * Copyright 2026 The Magma GPU Project
 * SPDX-License-Identifier: MIT
 */

#ifndef VK_MAGMA_SYNC_H
#define VK_MAGMA_SYNC_H

#include <stdbool.h>
#include <stdint.h>
#include <magma.h>

#include "vk_sync.h"
#include "util/macros.h"

#ifdef __cplusplus
extern "C" {
#endif

struct vk_device;

struct vk_magma_sync {
   struct vk_sync base;
   magma_semaphore_t semaphore;
};

void vk_magma_sync_finish(struct vk_device *device,
                          struct vk_sync *sync);

static inline bool
vk_sync_type_is_magma_sync(const struct vk_sync_type *type)
{
   return type->finish == vk_magma_sync_finish;
}

static inline struct vk_magma_sync *
vk_sync_as_magma_sync(struct vk_sync *sync)
{
   if (!sync || !vk_sync_type_is_magma_sync(sync->type))
      return NULL;

   return container_of(sync, struct vk_magma_sync, base);
}

VkResult vk_magma_sync_init(struct vk_device *device,
                            magma_device_t magma_dev,
                            struct vk_sync *sync,
                            uint64_t initial_value);

struct vk_sync_type
vk_magma_sync_get_type(magma_physical_device_t physical_device,
                       VkResult (*init)(struct vk_device *device,
                                        struct vk_sync *sync,
                                        uint64_t initial_value));

#ifdef __cplusplus
}
#endif

#endif /* VK_MAGMA_SYNC_H */
