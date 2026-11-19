/*
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * SPDX-License-Identifier: MIT
 */

#ifndef TU_LINUX_H
#define TU_LINUX_H

#include "tu_common.h"

struct _drmDevice;
struct tu_bo;
struct tu_device;
struct tu_instance;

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
#else
static inline VkResult
tu_linux_enumerate_kgsl(struct tu_instance *instance)
{
   return VK_ERROR_INCOMPATIBLE_DRIVER;
}
#endif

#endif /* TU_LINUX_H */
