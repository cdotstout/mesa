/*
 * Copyright 2026 The Magma GPU Project
 * SPDX-License-Identifier: MIT
 */

#include "vk_magma_format.h"

#include "drm-uapi/drm_fourcc.h"

uint32_t
vk_magma_format_to_drm_format(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_R8G8B8A8_UNORM:
   case VK_FORMAT_R8G8B8A8_SRGB:
      return DRM_FORMAT_ABGR8888;
   case VK_FORMAT_B8G8R8A8_UNORM:
   case VK_FORMAT_B8G8R8A8_SRGB:
      return DRM_FORMAT_ARGB8888;
   case VK_FORMAT_R8G8B8_UNORM:
   case VK_FORMAT_R8G8B8_SRGB:
      return DRM_FORMAT_BGR888;
   case VK_FORMAT_R5G6B5_UNORM_PACK16:
      return DRM_FORMAT_RGB565;
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      return DRM_FORMAT_ABGR2101010;
   case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
      return DRM_FORMAT_ARGB2101010;
   case VK_FORMAT_R16G16B16A16_SFLOAT:
      return DRM_FORMAT_ABGR16161616F;
   case VK_FORMAT_R8_UNORM:
      return DRM_FORMAT_R8;
   default:
      return DRM_FORMAT_INVALID;
   }
}
