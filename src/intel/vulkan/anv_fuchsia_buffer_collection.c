/*
 * Copyright © 2019-2026 Google, LLC
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#include "anv_private.h"
#include "drm-uapi/drm_fourcc.h"
#include "isl/isl.h"
#include "vk_icd_fuchsia.h"
#include "vk_util.h"

#ifdef VK_USE_PLATFORM_FUCHSIA

#include "fuchsia_sysmem.h"

#define MAX_FORMAT_INDICES 128

struct anv_buffer_collection {
   struct vk_object_base base;

   fuchsia_sysmem_buffer_collection_t buffer_collection;
   fuchsia_sysmem_buffer_constraints_t constraints;

   uint32_t format_index_input_index_map[MAX_FORMAT_INDICES];
};

VK_DEFINE_NONDISP_HANDLE_CASTS(anv_buffer_collection, base,
                              VkBufferCollectionFUCHSIA,
                              VK_OBJECT_TYPE_BUFFER_COLLECTION_FUCHSIA)

static VkResult
anv_fuchsia_get_sysmem_connection(struct anv_device *device,
                                  fuchsia_sysmem_connection_t *conn_out)
{
   simple_mtx_lock(&device->mutex);
   if (!device->fuchsia_sysmem_connection) {
      uint32_t channel = ZX_HANDLE_INVALID;
      VkResult res = vk_fuchsia_open_in_namespace("/svc/fuchsia.sysmem2.Allocator",
                                                  &channel);
      if (res != VK_SUCCESS) {
         simple_mtx_unlock(&device->mutex);
         return vk_errorf(device, VK_ERROR_DEVICE_LOST,
                          "Failed to open /svc/fuchsia.sysmem2.Allocator");
      }

      fuchsia_sysmem_connection_t conn = NULL;
      zx_status_t status = fuchsia_sysmem_connection_import(channel, &conn);
      if (status != ZX_OK) {
         simple_mtx_unlock(&device->mutex);
         return vk_errorf(device, VK_ERROR_DEVICE_LOST,
                          "fuchsia_sysmem_connection_import failed: %d", status);
      }
      device->fuchsia_sysmem_connection = conn;
   }
   *conn_out = device->fuchsia_sysmem_connection;
   simple_mtx_unlock(&device->mutex);
   return VK_SUCCESS;
}

void
anv_fuchsia_sysmem_finish(struct anv_device *device)
{
   if (device->fuchsia_sysmem_connection) {
      fuchsia_sysmem_connection_release(device->fuchsia_sysmem_connection);
      device->fuchsia_sysmem_connection = NULL;
   }
}

VkResult
anv_CreateBufferCollectionFUCHSIA(
   VkDevice vk_device,
   const VkBufferCollectionCreateInfoFUCHSIA *pCreateInfo,
   const VkAllocationCallbacks *pAllocator,
   VkBufferCollectionFUCHSIA *pCollection)
{
   ANV_FROM_HANDLE(anv_device, device, vk_device);

   fuchsia_sysmem_connection_t sysmem_conn = NULL;
   VkResult result = anv_fuchsia_get_sysmem_connection(device, &sysmem_conn);
   if (result != VK_SUCCESS)
      return result;

   fuchsia_sysmem_buffer_collection_t sysmem_collection = NULL;
   zx_status_t status = fuchsia_sysmem_connection_import_buffer_collection(
      sysmem_conn, pCreateInfo->collectionToken, &sysmem_collection);
   if (status != ZX_OK)
      return vk_errorf(device, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                       "import_buffer_collection failed: %d", status);

   struct anv_buffer_collection *collection =
      vk_object_zalloc(&device->vk, pAllocator, sizeof(*collection),
                       VK_OBJECT_TYPE_BUFFER_COLLECTION_FUCHSIA);
   if (!collection) {
      fuchsia_sysmem_buffer_collection_release(sysmem_collection);
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   collection->buffer_collection = sysmem_collection;
   collection->constraints = NULL;

   *pCollection = anv_buffer_collection_to_handle(collection);
   return VK_SUCCESS;
}

void
anv_DestroyBufferCollectionFUCHSIA(
   VkDevice vk_device,
   VkBufferCollectionFUCHSIA vk_collection,
   const VkAllocationCallbacks *pAllocator)
{
   ANV_FROM_HANDLE(anv_device, device, vk_device);
   ANV_FROM_HANDLE(anv_buffer_collection, collection, vk_collection);

   if (!collection)
      return;

   if (collection->constraints)
      fuchsia_sysmem_buffer_constraints_release(collection->constraints);

   if (collection->buffer_collection)
      fuchsia_sysmem_buffer_collection_release(collection->buffer_collection);

   vk_object_free(&device->vk, pAllocator, collection);
}

static VkFormatFeatureFlags
get_image_format_features(struct anv_device *device,
                          VkFormat format,
                          VkImageTiling tiling)
{
   VkFormatProperties2 props = {
      .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2,
   };
   anv_GetPhysicalDeviceFormatProperties2(
      anv_physical_device_to_handle(device->physical), format, &props);
   return tiling == VK_IMAGE_TILING_LINEAR
             ? props.formatProperties.linearTilingFeatures
             : props.formatProperties.optimalTilingFeatures;
}

static VkResult
get_image_format_constraints(
   struct anv_device *device,
   VkFormat format,
   const VkImageCreateInfo *pImageInfo,
   fuchsia_sysmem_image_format_constraints_t *image_constraints_out,
   isl_tiling_flags_t isl_tiling_flags,
   bool aux_buffer,
   const VkImageFormatConstraintsInfoFUCHSIA *format_constraints)
{
   const struct anv_format_plane plane_format =
      anv_get_format_plane(device->physical, format, 0, pImageInfo->tiling);
   if (plane_format.isl_format == ISL_FORMAT_UNSUPPORTED)
      return VK_ERROR_FORMAT_NOT_SUPPORTED;

   const VkImageFormatListCreateInfo *fmt_list =
      vk_find_struct_const(pImageInfo->pNext, IMAGE_FORMAT_LIST_CREATE_INFO);

   const isl_surf_usage_flags_t isl_surf_usage =
      anv_image_choose_isl_surf_usage(device->physical, format, fmt_list,
                                      pImageInfo->flags, pImageInfo->usage, 0,
                                      VK_IMAGE_ASPECT_COLOR_BIT,
                                      VK_IMAGE_COMPRESSION_DEFAULT_EXT);

   enum isl_surf_dim dim;
   switch (pImageInfo->imageType) {
   case VK_IMAGE_TYPE_1D:
      dim = ISL_SURF_DIM_1D;
      break;
   case VK_IMAGE_TYPE_2D:
      dim = ISL_SURF_DIM_2D;
      break;
   default:
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   }

   struct isl_surf_init_info isl_surf_init_info = {
      .dim = dim,
      .format = plane_format.isl_format,
      .width = pImageInfo->extent.width,
      .height = pImageInfo->extent.height,
      .depth = pImageInfo->extent.depth,
      .levels = pImageInfo->mipLevels,
      .array_len = pImageInfo->arrayLayers,
      .samples = pImageInfo->samples,
      .min_alignment_B = 0,
      .row_pitch_B = 0,
      .usage = isl_surf_usage,
      .tiling_flags = isl_tiling_flags,
   };

   struct isl_surf isl_surf;
   if (!isl_surf_init_s(&device->isl_dev, &isl_surf, &isl_surf_init_info)) {
      mesa_loge("get_image_format_constraints: isl_surf_init_s failed");
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   }

   assert(pImageInfo->extent.width > 0);
   fuchsia_sysmem_image_format_constraints_t image_constraints = {
      .width = pImageInfo->extent.width,
      .height = pImageInfo->extent.height,
      .plane_count = 1,
      .bytes_per_row_divisor = 1,
      .min_bytes_per_row = isl_surf.row_pitch_B,
   };

   bool is_yuv_format = false;
   switch (format) {
   case VK_FORMAT_B8G8R8A8_SINT:
   case VK_FORMAT_B8G8R8A8_UNORM:
   case VK_FORMAT_B8G8R8A8_SRGB:
   case VK_FORMAT_B8G8R8A8_SNORM:
   case VK_FORMAT_B8G8R8A8_SSCALED:
   case VK_FORMAT_B8G8R8A8_USCALED:
      image_constraints.image_format = FUCHSIA_SYSMEM_FORMAT_BGRA32;
      break;
   case VK_FORMAT_R8G8B8A8_SINT:
   case VK_FORMAT_R8G8B8A8_UNORM:
   case VK_FORMAT_R8G8B8A8_SRGB:
   case VK_FORMAT_R8G8B8A8_SNORM:
   case VK_FORMAT_R8G8B8A8_SSCALED:
   case VK_FORMAT_R8G8B8A8_USCALED:
      image_constraints.image_format = FUCHSIA_SYSMEM_FORMAT_R8G8B8A8;
      break;
   case VK_FORMAT_G8_B8R8_2PLANE_420_UNORM:
      image_constraints.image_format = FUCHSIA_SYSMEM_FORMAT_NV12;
      is_yuv_format = true;
      break;
   case VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM:
      image_constraints.image_format = FUCHSIA_SYSMEM_FORMAT_I420;
      if (format_constraints && format_constraints->sysmemPixelFormat) {
         if (format_constraints->sysmemPixelFormat == FUCHSIA_SYSMEM_FORMAT_YV12) {
            image_constraints.image_format = FUCHSIA_SYSMEM_FORMAT_YV12;
         } else if (format_constraints->sysmemPixelFormat != FUCHSIA_SYSMEM_FORMAT_I420) {
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
         }
      }
      is_yuv_format = true;
      break;
   case VK_FORMAT_R8_UNORM:
      image_constraints.image_format = FUCHSIA_SYSMEM_FORMAT_R8;
      if (format_constraints && format_constraints->sysmemPixelFormat) {
         if (format_constraints->sysmemPixelFormat == FUCHSIA_SYSMEM_FORMAT_L8) {
            image_constraints.image_format = FUCHSIA_SYSMEM_FORMAT_L8;
         } else if (format_constraints->sysmemPixelFormat != FUCHSIA_SYSMEM_FORMAT_R8) {
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
         }
      }
      break;
   case VK_FORMAT_R8G8_UNORM:
      image_constraints.image_format = FUCHSIA_SYSMEM_FORMAT_R8G8;
      break;
   case VK_FORMAT_R5G6B5_UNORM_PACK16:
      image_constraints.image_format = FUCHSIA_SYSMEM_FORMAT_RGB565;
      break;
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      image_constraints.image_format = FUCHSIA_SYSMEM_FORMAT_A2B10G10R10;
      break;
   default:
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   }

   switch (isl_surf.tiling) {
   case ISL_TILING_LINEAR:
      image_constraints.has_format_modifier = false;
      assert(!aux_buffer);
      break;
   case ISL_TILING_X:
      image_constraints.has_format_modifier = true;
      image_constraints.format_modifier = FUCHSIA_SYSMEM_FORMAT_MODIFIER_INTEL_X_TILED;
      assert(!aux_buffer);
      break;
   case ISL_TILING_Y0:
      image_constraints.has_format_modifier = true;
      if (aux_buffer) {
         if (isl_drm_modifier_get_score(device->info, I915_FORMAT_MOD_Y_TILED_CCS) == 0)
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
         image_constraints.format_modifier =
            FUCHSIA_SYSMEM_FORMAT_MODIFIER_INTEL_Y_TILED_CCS;
      } else {
         image_constraints.format_modifier =
            FUCHSIA_SYSMEM_FORMAT_MODIFIER_INTEL_Y_TILED;
      }
      if (device->info->ver >= 12 && !is_yuv_format) {
         /* On Gen12, images need to be a multiple of 4 tiles wide to be usable
          * with RC CCS. Only do this size increase on non-YUV images, since YUV
          * images won't take advantage of RC CCS.
          */
         image_constraints.bytes_per_row_divisor = 512;
      }
      break;
   default:
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   }

   *image_constraints_out = image_constraints;
   return VK_SUCCESS;
}

VkResult
anv_SetBufferCollectionBufferConstraintsFUCHSIA(
   VkDevice vk_device,
   VkBufferCollectionFUCHSIA vk_collection,
   const VkBufferConstraintsInfoFUCHSIA *pConstraints)
{
   ANV_FROM_HANDLE(anv_device, device, vk_device);
   ANV_FROM_HANDLE(anv_buffer_collection, collection, vk_collection);

   fuchsia_sysmem_connection_t sysmem_conn = NULL;
   VkResult result = anv_fuchsia_get_sysmem_connection(device, &sysmem_conn);
   if (result != VK_SUCCESS)
      return result;

   fuchsia_sysmem_buffer_format_constraints_t format_constraints = {
      .count = pConstraints->bufferCollectionConstraints.minBufferCount,
      .usage = 0,
      .secure_permitted = false,
      .secure_required = false,
      .ram_domain_supported = true,
      .cpu_domain_supported = true,
      .min_size_bytes = pConstraints->createInfo.size,
      .options = FUCHSIA_SYSMEM_BUFFER_FORMAT_CONSTRAINT_OPTIONS_EXTRA_COUNTS,
      .max_buffer_count = pConstraints->bufferCollectionConstraints.maxBufferCount,
      .min_buffer_count_for_camping =
         pConstraints->bufferCollectionConstraints.minBufferCountForCamping,
      .min_buffer_count_for_dedicated_slack =
         pConstraints->bufferCollectionConstraints.minBufferCountForDedicatedSlack,
      .min_buffer_count_for_shared_slack =
         pConstraints->bufferCollectionConstraints.minBufferCountForSharedSlack,
   };

   fuchsia_sysmem_buffer_constraints_t constraints = NULL;
   zx_status_t status = fuchsia_sysmem_connection_create_buffer_constraints(
      sysmem_conn, &format_constraints, &constraints);
   if (status != ZX_OK)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   status = fuchsia_sysmem_buffer_collection_set_constraints(
      collection->buffer_collection, constraints);
   fuchsia_sysmem_buffer_constraints_release(constraints);

   if (status != ZX_OK)
      return vk_error(device, VK_ERROR_FORMAT_NOT_SUPPORTED);

   return VK_SUCCESS;
}

static VkFormat
sysmem_to_vk_format(uint32_t sysmem_format)
{
   switch (sysmem_format) {
   case FUCHSIA_SYSMEM_FORMAT_BGRA32:
      return VK_FORMAT_B8G8R8A8_UNORM;
   case FUCHSIA_SYSMEM_FORMAT_R8G8B8A8:
      return VK_FORMAT_R8G8B8A8_UNORM;
   case FUCHSIA_SYSMEM_FORMAT_NV12:
      return VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
   case FUCHSIA_SYSMEM_FORMAT_I420:
   case FUCHSIA_SYSMEM_FORMAT_YV12:
      return VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM;
   case FUCHSIA_SYSMEM_FORMAT_L8:
   case FUCHSIA_SYSMEM_FORMAT_R8:
      return VK_FORMAT_R8_UNORM;
   case FUCHSIA_SYSMEM_FORMAT_R8G8:
      return VK_FORMAT_R8G8_UNORM;
   case FUCHSIA_SYSMEM_FORMAT_RGB565:
      return VK_FORMAT_R5G6B5_UNORM_PACK16;
   case FUCHSIA_SYSMEM_FORMAT_A2B10G10R10:
      return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
   default:
      return VK_FORMAT_UNDEFINED;
   }
}

VkResult
anv_GetBufferCollectionPropertiesFUCHSIA(
   VkDevice vk_device,
   VkBufferCollectionFUCHSIA vk_collection,
   VkBufferCollectionPropertiesFUCHSIA *pProperties)
{
   ANV_FROM_HANDLE(anv_device, device, vk_device);
   ANV_FROM_HANDLE(anv_buffer_collection, collection, vk_collection);

   fuchsia_sysmem_collection_info_t collection_info = NULL;
   zx_status_t status = fuchsia_sysmem_buffer_collection_get_collection_info(
      collection->buffer_collection, &collection_info);
   if (status != ZX_OK)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   uint32_t count = 0;
   status = fuchsia_sysmem_collection_info_get_buffer_count(collection_info, &count);
   if (status != ZX_OK) {
      fuchsia_sysmem_collection_info_release(collection_info);
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   uint32_t sysmem_format = FUCHSIA_SYSMEM_FORMAT_INVALID;
   status = fuchsia_sysmem_collection_info_get_format(collection_info, &sysmem_format);
   if (status != ZX_OK) {
      fuchsia_sysmem_collection_info_release(collection_info);
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   pProperties->sysmemPixelFormat = sysmem_format;

   bool has_format_modifier = false;
   uint64_t format_modifier = FUCHSIA_SYSMEM_FORMAT_MODIFIER_LINEAR;
   status = fuchsia_sysmem_collection_info_get_format_modifier(
      collection_info, &has_format_modifier, &format_modifier);
   if (status != ZX_OK) {
      fuchsia_sysmem_collection_info_release(collection_info);
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   uint32_t color_space = FUCHSIA_SYSMEM_COLORSPACE_INVALID;
   /* Colorspace may be invalid for non-images, so ignore error. */
   (void)fuchsia_sysmem_collection_info_get_color_space(collection_info, &color_space);

   pProperties->sysmemColorSpaceIndex.colorSpace = color_space;
   if (sysmem_format == FUCHSIA_SYSMEM_FORMAT_YV12) {
      pProperties->samplerYcbcrConversionComponents.r = VK_COMPONENT_SWIZZLE_B;
      pProperties->samplerYcbcrConversionComponents.g = VK_COMPONENT_SWIZZLE_IDENTITY;
      pProperties->samplerYcbcrConversionComponents.b = VK_COMPONENT_SWIZZLE_R;
      pProperties->samplerYcbcrConversionComponents.a = VK_COMPONENT_SWIZZLE_IDENTITY;
   } else {
      pProperties->samplerYcbcrConversionComponents.r = VK_COMPONENT_SWIZZLE_IDENTITY;
      pProperties->samplerYcbcrConversionComponents.g = VK_COMPONENT_SWIZZLE_IDENTITY;
      pProperties->samplerYcbcrConversionComponents.b = VK_COMPONENT_SWIZZLE_IDENTITY;
      pProperties->samplerYcbcrConversionComponents.a = VK_COMPONENT_SWIZZLE_IDENTITY;
   }

   pProperties->suggestedYcbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;
   pProperties->suggestedXChromaOffset = VK_CHROMA_LOCATION_COSITED_EVEN;
   pProperties->suggestedYChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;

   switch (color_space) {
   case FUCHSIA_SYSMEM_COLORSPACE_REC601_NTSC:
   case FUCHSIA_SYSMEM_COLORSPACE_REC601_PAL:
      pProperties->suggestedYcbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601;
      break;
   case FUCHSIA_SYSMEM_COLORSPACE_REC601_NTSC_FULL_RANGE:
   case FUCHSIA_SYSMEM_COLORSPACE_REC601_PAL_FULL_RANGE:
      pProperties->suggestedYcbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601;
      pProperties->suggestedYcbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
      break;
   case FUCHSIA_SYSMEM_COLORSPACE_REC709:
      pProperties->suggestedYcbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
      break;
   case FUCHSIA_SYSMEM_COLORSPACE_REC2020:
      pProperties->suggestedYcbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020;
      break;
   case FUCHSIA_SYSMEM_COLORSPACE_SRGB:
   default:
      pProperties->suggestedYcbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY;
      pProperties->suggestedYcbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
      break;
   }

   pProperties->createInfoIndex = 0;

   if (collection->constraints) {
      bool format_valid[MAX_FORMAT_INDICES];
      status = fuchsia_sysmem_collection_info_get_format_index(
         collection_info, collection->constraints, format_valid, MAX_FORMAT_INDICES);
      if (status != ZX_OK) {
         fuchsia_sysmem_collection_info_release(collection_info);
         return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
      }

      for (uint32_t i = 0; i < MAX_FORMAT_INDICES; i++) {
         if (format_valid[i]) {
            pProperties->createInfoIndex = collection->format_index_input_index_map[i];
            break;
         }
      }
   }

   if (!has_format_modifier)
      format_modifier = FUCHSIA_SYSMEM_FORMAT_MODIFIER_LINEAR;

   VkFormat vk_format = sysmem_to_vk_format(sysmem_format);
   if (vk_format != VK_FORMAT_UNDEFINED) {
      VkImageTiling tiling =
         format_modifier == FUCHSIA_SYSMEM_FORMAT_MODIFIER_LINEAR
            ? VK_IMAGE_TILING_LINEAR
            : VK_IMAGE_TILING_OPTIMAL;
      pProperties->formatFeatures = get_image_format_features(device, vk_format, tiling);
   } else {
      pProperties->formatFeatures = 0;
   }

   uint32_t coherency_domain = FUCHSIA_SYSMEM_COHERENCY_DOMAIN_CPU;
   (void)fuchsia_sysmem_collection_info_get_coherency_domain(
      collection_info, &coherency_domain);

   bool is_secure = false;
   (void)fuchsia_sysmem_collection_info_get_is_secure(collection_info, &is_secure);

   fuchsia_sysmem_collection_info_release(collection_info);

   pProperties->bufferCount = count;

   if (pProperties->bufferCount < 1) {
      pProperties->memoryTypeBits = 0u;
   } else {
      struct anv_physical_device *pdevice = device->physical;
      uint32_t type_bits = 0;
      for (uint32_t i = 0; i < pdevice->memory.type_count; i++) {
         VkMemoryPropertyFlags flags = pdevice->memory.types[i].propertyFlags;
         bool type_is_protected = (flags & VK_MEMORY_PROPERTY_PROTECTED_BIT) != 0;
         if (type_is_protected != is_secure)
            continue;

         if (coherency_domain == FUCHSIA_SYSMEM_COHERENCY_DOMAIN_INACCESSIBLE) {
            if (!(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
               type_bits |= 1u << i;
         } else if (coherency_domain == FUCHSIA_SYSMEM_COHERENCY_DOMAIN_CPU) {
            if ((flags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                          VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) ==
                (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                 VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) {
               type_bits |= 1u << i;
            }
         } else {
            if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
               type_bits |= 1u << i;
         }
      }
      /* Fall back to any host-visible type if no host-cached type matched. */
      if (type_bits == 0 &&
          coherency_domain == FUCHSIA_SYSMEM_COHERENCY_DOMAIN_CPU) {
         for (uint32_t i = 0; i < pdevice->memory.type_count; i++) {
            VkMemoryPropertyFlags flags = pdevice->memory.types[i].propertyFlags;
            if ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
                !(flags & VK_MEMORY_PROPERTY_PROTECTED_BIT)) {
               type_bits |= 1u << i;
            }
         }
      }
      pProperties->memoryTypeBits = type_bits;
   }

   return VK_SUCCESS;
}

VkResult
anv_SetBufferCollectionImageConstraintsFUCHSIA(
   VkDevice vk_device,
   VkBufferCollectionFUCHSIA vk_collection,
   const VkImageConstraintsInfoFUCHSIA *pImageConstraintsInfo)
{
   ANV_FROM_HANDLE(anv_device, device, vk_device);
   ANV_FROM_HANDLE(anv_buffer_collection, collection, vk_collection);

   if (collection->constraints)
      return vk_error(device, VK_ERROR_INITIALIZATION_FAILED);

   fuchsia_sysmem_connection_t sysmem_conn = NULL;
   VkResult result = anv_fuchsia_get_sysmem_connection(device, &sysmem_conn);
   if (result != VK_SUCCESS)
      return result;

   if (pImageConstraintsInfo->formatConstraintsCount < 1)
      return vk_error(device, VK_ERROR_FORMAT_NOT_SUPPORTED);

   const bool have_format_constraints =
      (pImageConstraintsInfo->pFormatConstraints != NULL);

   /* Secure formats not supported. */
   for (uint32_t i = 0; i < pImageConstraintsInfo->formatConstraintsCount; ++i) {
      if (pImageConstraintsInfo->pFormatConstraints[i].imageCreateInfo.flags &
          VK_IMAGE_CREATE_PROTECTED_BIT) {
         return vk_error(device, VK_ERROR_FORMAT_NOT_SUPPORTED);
      }
   }

   fuchsia_sysmem_buffer_constraints_t constraints = NULL;
   {
      fuchsia_sysmem_buffer_format_constraints_t format_constraints = {
         .count = pImageConstraintsInfo->bufferCollectionConstraints.minBufferCount,
         .usage = 0,
         .secure_permitted = false,
         .secure_required = false,
         .ram_domain_supported = true,
         .cpu_domain_supported = true,
         .min_size_bytes = 0,
         .options = FUCHSIA_SYSMEM_BUFFER_FORMAT_CONSTRAINT_OPTIONS_EXTRA_COUNTS,
         .max_buffer_count =
            pImageConstraintsInfo->bufferCollectionConstraints.maxBufferCount,
         .min_buffer_count_for_camping =
            pImageConstraintsInfo->bufferCollectionConstraints.minBufferCountForCamping,
         .min_buffer_count_for_dedicated_slack =
            pImageConstraintsInfo->bufferCollectionConstraints.minBufferCountForDedicatedSlack,
         .min_buffer_count_for_shared_slack =
            pImageConstraintsInfo->bufferCollectionConstraints.minBufferCountForSharedSlack,
      };

      zx_status_t status = fuchsia_sysmem_connection_create_buffer_constraints(
         sysmem_conn, &format_constraints, &constraints);
      if (status != ZX_OK)
         return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   uint32_t format_index = 0;

   for (uint32_t i = 0; i < pImageConstraintsInfo->formatConstraintsCount; ++i) {
      const VkImageCreateInfo *pCreateInfo =
         &pImageConstraintsInfo->pFormatConstraints[i].imageCreateInfo;
      VkFormat format = pCreateInfo->format;

      const VkFormatFeatureFlags linear_flags =
         get_image_format_features(device, format, VK_IMAGE_TILING_LINEAR);
      const VkFormatFeatureFlags optimal_flags =
         get_image_format_features(device, format, VK_IMAGE_TILING_OPTIMAL);

      const VkImageFormatConstraintsInfoFUCHSIA *format_constraints =
         have_format_constraints ? &pImageConstraintsInfo->pFormatConstraints[i] : NULL;

      const uint32_t color_space_count =
         format_constraints ? format_constraints->colorSpaceCount : 0;
      uint32_t color_spaces[64];
      if (color_space_count > ARRAY_SIZE(color_spaces)) {
         fuchsia_sysmem_buffer_constraints_release(constraints);
         return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
      for (uint32_t j = 0; j < color_space_count; ++j)
         color_spaces[j] = format_constraints->pColorSpaces[j].colorSpace;

      enum { SLOT0_LINEAR, SLOT1_X_TILED, SLOT2_TILED, SLOT3_TILED, SLOT_COUNT };
      fuchsia_sysmem_image_format_constraints_t image_constraints[SLOT_COUNT];
      bool image_constraints_valid[SLOT_COUNT];

      result = get_image_format_constraints(device, format, pCreateInfo,
                                            &image_constraints[SLOT0_LINEAR],
                                            ISL_TILING_LINEAR_BIT, false,
                                            format_constraints);
      if (result != VK_SUCCESS)
         continue;

      /* Sysmem can't handle certain formats tiled, so don't attempt it. */
      bool skip_optimal =
         (pCreateInfo->tiling == VK_IMAGE_TILING_LINEAR) ||
         (image_constraints[SLOT0_LINEAR].image_format == FUCHSIA_SYSMEM_FORMAT_NV12) ||
         (image_constraints[SLOT0_LINEAR].image_format == FUCHSIA_SYSMEM_FORMAT_I420) ||
         (image_constraints[SLOT0_LINEAR].image_format == FUCHSIA_SYSMEM_FORMAT_YV12) ||
         (image_constraints[SLOT0_LINEAR].image_format == FUCHSIA_SYSMEM_FORMAT_L8) ||
         (image_constraints[SLOT0_LINEAR].image_format == FUCHSIA_SYSMEM_FORMAT_R8) ||
         (image_constraints[SLOT0_LINEAR].image_format == FUCHSIA_SYSMEM_FORMAT_R8G8) ||
         (image_constraints[SLOT0_LINEAR].image_format == FUCHSIA_SYSMEM_FORMAT_RGB565) ||
         (image_constraints[SLOT0_LINEAR].image_format == FUCHSIA_SYSMEM_FORMAT_A2B10G10R10);

      image_constraints_valid[SLOT0_LINEAR] =
         !format_constraints ||
         !(~linear_flags & format_constraints->requiredFormatFeatures);

      if (skip_optimal) {
         image_constraints_valid[SLOT1_X_TILED] = false;
      } else {
         image_constraints_valid[SLOT1_X_TILED] =
            !format_constraints ||
            !(~optimal_flags & format_constraints->requiredFormatFeatures);
      }

      image_constraints_valid[SLOT2_TILED] = image_constraints_valid[SLOT1_X_TILED];
      image_constraints_valid[SLOT3_TILED] = image_constraints_valid[SLOT1_X_TILED];

      for (uint32_t slot = 0; slot < SLOT_COUNT; slot++) {
         if (!image_constraints_valid[slot])
            continue;

         switch (slot) {
         case SLOT0_LINEAR:
            result = VK_SUCCESS;
            break;
         case SLOT1_X_TILED:
            result = get_image_format_constraints(device, format, pCreateInfo,
                                                  &image_constraints[SLOT1_X_TILED],
                                                  ISL_TILING_X_BIT, false,
                                                  format_constraints);
            break;
         case SLOT2_TILED:
            result = get_image_format_constraints(device, format, pCreateInfo,
                                                  &image_constraints[SLOT2_TILED],
                                                  ISL_TILING_ANY_MASK, false,
                                                  format_constraints);
            break;
         case SLOT3_TILED: {
            const VkImageFormatListCreateInfo *fmt_list =
               vk_find_struct_const(pCreateInfo->pNext, IMAGE_FORMAT_LIST_CREATE_INFO);

            if ((pCreateInfo->usage & VK_IMAGE_USAGE_STORAGE_BIT) ||
                !anv_formats_ccs_e_compatible(device->physical, pCreateInfo->flags,
                                              pCreateInfo->format, pCreateInfo->tiling,
                                              fmt_list)) {
               continue;
            }

            result = get_image_format_constraints(device, format, pCreateInfo,
                                                  &image_constraints[SLOT3_TILED],
                                                  ISL_TILING_ANY_MASK, true,
                                                  format_constraints);
            break;
         }
         default:
            UNREACHABLE("Invalid slot");
         }

         if (result != VK_SUCCESS)
            continue;

         if (format_constraints && format_constraints->sysmemPixelFormat &&
             (format_constraints->sysmemPixelFormat != image_constraints[slot].image_format)) {
            continue;
         }

         if (format_index >= MAX_FORMAT_INDICES) {
            fuchsia_sysmem_buffer_constraints_release(constraints);
            return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
         }

         collection->format_index_input_index_map[format_index] = i;

         zx_status_t status = fuchsia_sysmem_buffer_constraints_set_format(
            constraints, format_index, &image_constraints[slot]);
         if (status != ZX_OK) {
            fuchsia_sysmem_buffer_constraints_release(constraints);
            return vk_error(device, VK_ERROR_FORMAT_NOT_SUPPORTED);
         }

         if (color_space_count > 0) {
            fuchsia_sysmem_buffer_constraints_set_colorspaces(
               constraints, format_index, color_space_count, color_spaces);
         }

         format_index += 1;
      }
   }

   if (format_index == 0) {
      fuchsia_sysmem_buffer_constraints_release(constraints);
      return vk_error(device, VK_ERROR_FORMAT_NOT_SUPPORTED);
   }

   zx_status_t status = fuchsia_sysmem_buffer_collection_set_constraints(
      collection->buffer_collection, constraints);
   if (status != ZX_OK) {
      fuchsia_sysmem_buffer_constraints_release(constraints);
      return vk_error(device, VK_ERROR_FORMAT_NOT_SUPPORTED);
   }

   collection->constraints = constraints;
   return VK_SUCCESS;
}

static VkResult
anv_image_params_from_collection_info(
   struct anv_device *device,
   fuchsia_sysmem_collection_info_t collection_info,
   uint32_t width,
   uint32_t height,
   VkImageDrmFormatModifierExplicitCreateInfoEXT *modifier_info_out,
   VkSubresourceLayout *subresource_layout_out)
{
   bool has_format_modifier = false;
   uint64_t format_modifier = FUCHSIA_SYSMEM_FORMAT_MODIFIER_LINEAR;
   fuchsia_sysmem_image_plane_t planes_info[FUCHSIA_SYSMEM_MAX_IMAGE_PLANES];

   zx_status_t status = fuchsia_sysmem_collection_info_get_plane_info_with_size(
      collection_info, width, height, planes_info);
   if (status == ZX_OK) {
      status = fuchsia_sysmem_collection_info_get_format_modifier(
         collection_info, &has_format_modifier, &format_modifier);
   }
   uint32_t sysmem_format = FUCHSIA_SYSMEM_FORMAT_INVALID;
   if (status == ZX_OK) {
      status = fuchsia_sysmem_collection_info_get_format(collection_info, &sysmem_format);
   }

   fuchsia_sysmem_collection_info_release(collection_info);

   if (status != ZX_OK)
      return vk_error(device, VK_ERROR_FORMAT_NOT_SUPPORTED);

   uint64_t drm_format_modifier = DRM_FORMAT_MOD_LINEAR;
   bool has_aux = false;
   if (has_format_modifier) {
      switch (format_modifier) {
      case FUCHSIA_SYSMEM_FORMAT_MODIFIER_INTEL_X_TILED:
         drm_format_modifier = I915_FORMAT_MOD_X_TILED;
         break;
      case FUCHSIA_SYSMEM_FORMAT_MODIFIER_INTEL_Y_TILED:
         drm_format_modifier = I915_FORMAT_MOD_Y_TILED;
         break;
      case FUCHSIA_SYSMEM_FORMAT_MODIFIER_INTEL_YF_TILED:
         drm_format_modifier = I915_FORMAT_MOD_Yf_TILED;
         break;
      case FUCHSIA_SYSMEM_FORMAT_MODIFIER_INTEL_Y_TILED_CCS:
         drm_format_modifier = I915_FORMAT_MOD_Y_TILED_CCS;
         has_aux = true;
         break;
      case FUCHSIA_SYSMEM_FORMAT_MODIFIER_INTEL_YF_TILED_CCS:
         drm_format_modifier = I915_FORMAT_MOD_Yf_TILED_CCS;
         has_aux = true;
         break;
      case FUCHSIA_SYSMEM_FORMAT_MODIFIER_LINEAR:
         break;
      default:
         return vk_error(device, VK_ERROR_FORMAT_NOT_SUPPORTED);
      }
   }

   uint32_t planes = has_aux ? 2 : 1;
   switch (sysmem_format) {
   case FUCHSIA_SYSMEM_FORMAT_I420:
   case FUCHSIA_SYSMEM_FORMAT_YV12:
      planes = 3;
      break;
   case FUCHSIA_SYSMEM_FORMAT_NV12:
      planes = 2;
      break;
   default:
      break;
   }

   for (uint32_t i = 0; i < FUCHSIA_SYSMEM_MAX_IMAGE_PLANES; i++) {
      subresource_layout_out[i].rowPitch = planes_info[i].bytes_per_row;
      subresource_layout_out[i].offset = planes_info[i].byte_offset;
      subresource_layout_out[i].size = (VkDeviceSize)planes_info[i].bytes_per_row * height;
      subresource_layout_out[i].arrayPitch = 0;
      subresource_layout_out[i].depthPitch = 0;
   }

   if (has_aux) {
      /* Sysmem puts the CCS surface in plane 3, while ANV expects it in plane 1. */
      subresource_layout_out[1] = subresource_layout_out[3];
   }

   modifier_info_out->sType =
      VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
   modifier_info_out->pNext = NULL;
   modifier_info_out->drmFormatModifier = drm_format_modifier;
   modifier_info_out->drmFormatModifierPlaneCount = planes;
   modifier_info_out->pPlaneLayouts = subresource_layout_out;

   return VK_SUCCESS;
}

VkResult
anv_image_params_from_buffer_collection(
   struct anv_device *device,
   VkBufferCollectionFUCHSIA vk_collection,
   const VkExtent3D *extent,
   VkImageDrmFormatModifierExplicitCreateInfoEXT *modifier_info_out,
   VkSubresourceLayout *subresource_layout_out)
{
   ANV_FROM_HANDLE(anv_buffer_collection, collection, vk_collection);

   fuchsia_sysmem_collection_info_t collection_info = NULL;
   zx_status_t status = fuchsia_sysmem_buffer_collection_get_collection_info(
      collection->buffer_collection, &collection_info);
   if (status != ZX_OK)
      return vk_error(device, VK_ERROR_DEVICE_LOST);

   uint32_t width = extent ? extent->width : 0u;
   uint32_t height = extent ? extent->height : 0u;

   return anv_image_params_from_collection_info(
      device, collection_info, width, height, modifier_info_out, subresource_layout_out);
}

VkResult
anv_memory_params_from_buffer_collection(
   struct anv_device *device,
   VkBufferCollectionFUCHSIA vk_collection,
   bool *is_cache_coherent_out)
{
   ANV_FROM_HANDLE(anv_buffer_collection, collection, vk_collection);

   fuchsia_sysmem_collection_info_t collection_info = NULL;
   zx_status_t status = fuchsia_sysmem_buffer_collection_get_collection_info(
      collection->buffer_collection, &collection_info);
   if (status != ZX_OK)
      return vk_error(device, VK_ERROR_DEVICE_LOST);

   uint32_t coherency_domain = FUCHSIA_SYSMEM_COHERENCY_DOMAIN_CPU;
   status = fuchsia_sysmem_collection_info_get_coherency_domain(
      collection_info, &coherency_domain);
   fuchsia_sysmem_collection_info_release(collection_info);

   if (status != ZX_OK)
      return vk_error(device, VK_ERROR_FORMAT_NOT_SUPPORTED);

   *is_cache_coherent_out = (coherency_domain == FUCHSIA_SYSMEM_COHERENCY_DOMAIN_CPU);
   return VK_SUCCESS;
}

VkResult
anv_get_buffer_collection_handle(
   struct anv_device *device,
   VkBufferCollectionFUCHSIA vk_collection,
   uint32_t index,
   uint32_t *handle_out,
   uint32_t *offset_out)
{
   ANV_FROM_HANDLE(anv_buffer_collection, collection, vk_collection);

   zx_handle_t vmo = ZX_HANDLE_INVALID;
   zx_status_t status = fuchsia_sysmem_buffer_collection_get_buffer_handle(
      collection->buffer_collection, index, &vmo, offset_out);
   if (status != ZX_OK)
      return vk_error(device, VK_ERROR_DEVICE_LOST);

   *handle_out = vmo;
   return VK_SUCCESS;
}

#endif /* VK_USE_PLATFORM_FUCHSIA */
