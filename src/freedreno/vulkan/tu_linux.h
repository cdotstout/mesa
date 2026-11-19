/*
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * SPDX-License-Identifier: MIT
 */

#ifndef TU_LINUX_H
#define TU_LINUX_H

#include "tu_common.h"
#include "tu_knl.h"

struct _drmDevice;
struct tu_device;
struct tu_device_memory;
struct tu_instance;
struct tu_physical_device;

#if DETECT_OS_LINUX
VkResult
tu_linux_bo_unmap(struct tu_device *dev, struct tu_bo *bo, bool reserve);

VkResult
tu_linux_enumerate_kgsl(struct tu_instance *instance);

#ifdef HAVE_LIBDRM
VkResult
tu_linux_physical_device_try_create(struct vk_instance *vk_instance,
                                    struct _drmDevice *drm_device,
                                    struct vk_physical_device **out);
#endif

void
tu_linux_physical_device_finish_fd(struct tu_physical_device *device);

void
tu_linux_device_finish_fd(struct tu_device *device);

VkResult
tu_linux_import_memory_fd(struct tu_device *device,
                          struct tu_device_memory *mem,
                          uint64_t size,
                          uint64_t alignment,
                          enum tu_bo_alloc_flags alloc_flags,
                          const VkImportMemoryFdInfoKHR *fd_info);
#else
static inline VkResult
tu_linux_enumerate_kgsl(struct tu_instance *instance)
{
   return VK_ERROR_INCOMPATIBLE_DRIVER;
}

static inline void
tu_linux_physical_device_finish_fd(struct tu_physical_device *device)
{
}

static inline void
tu_linux_device_finish_fd(struct tu_device *device)
{
}

static inline VkResult
tu_linux_import_memory_fd(struct tu_device *device,
                          struct tu_device_memory *mem,
                          uint64_t size,
                          uint64_t alignment,
                          enum tu_bo_alloc_flags alloc_flags,
                          const VkImportMemoryFdInfoKHR *fd_info)
{
   return VK_ERROR_FEATURE_NOT_PRESENT;
}
#endif

#endif /* TU_LINUX_H */
