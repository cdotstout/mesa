/*
 * Copyright 2026 The Magma GPU Project
 * SPDX-License-Identifier: MIT
 */

#ifndef VK_MAGMA_FORMAT_H
#define VK_MAGMA_FORMAT_H

#include <stdint.h>
#include <vulkan/vulkan_core.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t vk_magma_format_to_drm_format(VkFormat format);

#ifdef __cplusplus
}
#endif

#endif /* VK_MAGMA_FORMAT_H */
