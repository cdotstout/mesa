/*
 * Copyright 2026 The Magma GPU Project
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <magma.h>

#include "anv_private.h"
#include "anv_measure.h"
#include "dev/magma/intel_device_info.h"
#include "util/detect_os.h"
#if DETECT_OS_FUCHSIA
#include <zircon/syscalls.h>
#include <zircon/syscalls/object.h>
#endif
#include "vk_icd_fuchsia.h"
#include "vk_magma_format.h"
#include "magma/anv_magma.h"

magma_buffer_t
anv_magma_get_buffer(struct anv_device *device, uint32_t gem_handle)
{
   if (!device->magma || gem_handle == 0)
      return NULL;

   simple_mtx_lock(&device->magma->bo_mutex);
   magma_buffer_t buf = NULL;
   if (gem_handle < device->magma->buffers_capacity)
      buf = device->magma->buffers[gem_handle].buffer;
   simple_mtx_unlock(&device->magma->bo_mutex);

   return buf;
}

uint32_t
anv_magma_register_buffer(struct anv_device *device, magma_buffer_t buf)
{
   if (!device->magma)
      return 0;

   simple_mtx_lock(&device->magma->bo_mutex);
   uint32_t id = util_idalloc_alloc(&device->magma->bo_ids) + 1;

   if (id >= device->magma->buffers_capacity) {
      uint32_t new_cap = MAX2(device->magma->buffers_capacity * 2, 64);
      while (new_cap <= id)
         new_cap *= 2;
      struct anv_magma_buffer *new_buffers =
         realloc(device->magma->buffers,
                 sizeof(struct anv_magma_buffer) * new_cap);
      if (!new_buffers) {
         util_idalloc_free(&device->magma->bo_ids, id - 1);
         simple_mtx_unlock(&device->magma->bo_mutex);
         return 0;
      }
      device->magma->buffers = new_buffers;
      memset(&device->magma->buffers[device->magma->buffers_capacity], 0,
             sizeof(struct anv_magma_buffer) * (new_cap - device->magma->buffers_capacity));
      device->magma->buffers_capacity = new_cap;
   }

   device->magma->buffers[id] = (struct anv_magma_buffer) {
      .buffer = buf,
   };
   simple_mtx_unlock(&device->magma->bo_mutex);

   return id;
}

static void
magma_unregister_buffer(struct anv_device *device, uint32_t gem_handle)
{
   if (!device->magma || gem_handle == 0)
      return;

   simple_mtx_lock(&device->magma->bo_mutex);
   if (gem_handle < device->magma->buffers_capacity) {
      struct anv_magma_buffer *entry = &device->magma->buffers[gem_handle];
      if (entry->map_count > 0 && entry->buffer)
         magma_buffer_unmap(entry->buffer);
      free(entry->vmas);
      memset(entry, 0, sizeof(*entry));
   }
   util_idalloc_free(&device->magma->bo_ids, gem_handle - 1);
   simple_mtx_unlock(&device->magma->bo_mutex);
}

static void
magma_buffer_add_sparse_vma(struct anv_device *device, uint32_t gem_handle,
                            uint64_t gpu_va, uint64_t size)
{
   if (!device->magma || gem_handle == 0 || size == 0)
      return;

   simple_mtx_lock(&device->magma->bo_mutex);
   if (gem_handle >= device->magma->buffers_capacity ||
       !device->magma->buffers[gem_handle].buffer) {
      simple_mtx_unlock(&device->magma->bo_mutex);
      return;
   }

   struct anv_magma_buffer *entry = &device->magma->buffers[gem_handle];
   for (uint32_t i = 0; i < entry->vmas_count; i++) {
      if (entry->vmas[i].gpu_va == gpu_va && entry->vmas[i].size == size) {
         simple_mtx_unlock(&device->magma->bo_mutex);
         return;
      }
   }

   if (entry->vmas_count >= entry->vmas_capacity) {
      uint32_t new_cap = MAX2(entry->vmas_capacity * 2, 4);
      struct anv_magma_vma *new_vmas =
         realloc(entry->vmas, sizeof(struct anv_magma_vma) * new_cap);
      if (!new_vmas) {
         simple_mtx_unlock(&device->magma->bo_mutex);
         return;
      }
      entry->vmas = new_vmas;
      entry->vmas_capacity = new_cap;
   }

   entry->vmas[entry->vmas_count++] = (struct anv_magma_vma) {
      .gpu_va = gpu_va,
      .size = size,
   };
   simple_mtx_unlock(&device->magma->bo_mutex);
}

static void
magma_buffer_remove_sparse_vma(struct anv_device *device, uint32_t gem_handle,
                               uint64_t gpu_va, uint64_t size)
{
   if (!device->magma || gem_handle == 0)
      return;

   simple_mtx_lock(&device->magma->bo_mutex);
   if (gem_handle < device->magma->buffers_capacity) {
      struct anv_magma_buffer *entry = &device->magma->buffers[gem_handle];
      for (uint32_t i = 0; i < entry->vmas_count; i++) {
         if (entry->vmas[i].gpu_va == gpu_va && entry->vmas[i].size == size) {
            entry->vmas[i] = entry->vmas[--entry->vmas_count];
            break;
         }
      }
   }
   simple_mtx_unlock(&device->magma->bo_mutex);
}

static magma_status_t
anv_magma_enumerate_devices(magma_physical_device_t **devs_out,
                            uint32_t *count_out)
{
   struct magma_enumerate_physical_devices_info enum_info = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_ENUMERATE_PHYSICAL_DEVICES_INFO,
         .size = sizeof(enum_info),
         .p_next = NULL,
      },
      .device_types = MAGMA_DEVICE_TYPE_GPU,
      .vendor_id = MAGMA_VENDOR_ID_INTEL,
   };

#if DETECT_OS_FUCHSIA
   uint32_t dir_channel = 0;
   if (vk_fuchsia_open_in_namespace(VK_FUCHSIA_MAGMA_DEVICES_PATH,
                                    &dir_channel) != VK_SUCCESS)
      return MAGMA_STATUS_INTERNAL_ERROR;

   struct magma_fuchsia_enumerate_info fuchsia_info = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_FUCHSIA_ENUMERATE_INFO,
         .size = sizeof(fuchsia_info),
         .p_next = NULL,
      },
      .directory_channel = dir_channel,
   };
   enum_info.header.p_next = &fuchsia_info;
#endif

   uint32_t num_devices = 0;
   magma_status_t status =
      magma_enumerate_physical_devices(&enum_info, &num_devices, NULL);
   magma_physical_device_t *devs = NULL;
   if (status == MAGMA_STATUS_SUCCESS && num_devices > 0) {
      devs = calloc(num_devices, sizeof(*devs));
      if (!devs) {
         status = MAGMA_STATUS_MEMORY_ERROR;
      } else {
         status =
            magma_enumerate_physical_devices(&enum_info, &num_devices, devs);
         if (status == MAGMA_STATUS_INCOMPLETE)
            status = MAGMA_STATUS_SUCCESS;
         if (status != MAGMA_STATUS_SUCCESS) {
            for (uint32_t i = 0; i < num_devices; i++) {
               if (devs[i])
                  magma_physical_device_release(&devs[i]);
            }
            free(devs);
            devs = NULL;
            num_devices = 0;
         }
      }
   }

#if DETECT_OS_FUCHSIA
   vk_fuchsia_close_handle(dir_channel);
#endif

   *devs_out = devs;
   *count_out = num_devices;
   return status;
}

VkResult
anv_magma_enumerate_physical_devices(struct vk_instance *vk_instance)
{
   struct anv_instance *instance =
      container_of(vk_instance, struct anv_instance, vk);
   magma_physical_device_t *phys_devs = NULL;
   uint32_t num_devices = 0;
   magma_status_t status = anv_magma_enumerate_devices(&phys_devs, &num_devices);
   if (status != MAGMA_STATUS_SUCCESS || num_devices == 0) {
      free(phys_devs);
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   uint32_t count = 0;
   for (uint32_t i = 0; i < num_devices; i++) {
      struct intel_device_info devinfo;
      if (!intel_device_info_magma_get_info(phys_devs[i], &devinfo, 9, -1)) {
         magma_physical_device_release(&phys_devs[i]);
         continue;
      }

      if (devinfo.ver < 9) {
         vk_errorf(instance, VK_ERROR_INCOMPATIBLE_DRIVER,
                   "Vulkan not yet supported on %s", devinfo.name);
         magma_physical_device_release(&phys_devs[i]);
         continue;
      }

      if (devinfo.verx10 == 120)
         BITSET_CLEAR(devinfo.workarounds, INTEL_WA_16013994831);

      if (!devinfo.has_context_isolation) {
         vk_errorf(instance, VK_ERROR_INCOMPATIBLE_DRIVER,
                   "Vulkan requires context isolation for %s", devinfo.name);
         magma_physical_device_release(&phys_devs[i]);
         continue;
      }

      struct vk_physical_device *pdevice = NULL;
      VkResult result = anv_physical_device_create(instance, &devinfo, NULL, NULL, -1, &pdevice);
      if (result != VK_SUCCESS) {
         magma_physical_device_release(&phys_devs[i]);
         if (result == VK_ERROR_INCOMPATIBLE_DRIVER)
            continue;
         for (uint32_t j = i + 1; j < num_devices; j++)
            magma_physical_device_release(&phys_devs[j]);
         free(phys_devs);
         return result;
      }

      struct anv_physical_device *anv_device =
         container_of(pdevice, struct anv_physical_device, vk);
      anv_device->magma_physical_device = phys_devs[i];

      anv_magma_physical_device_init_queue_families(anv_device);

      list_addtail(&pdevice->link, &instance->vk.physical_devices.list);
      count++;
   }

   free(phys_devs);

   if (count == 0)
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   return VK_SUCCESS;
}

void
anv_magma_physical_device_init_queue_families(struct anv_physical_device *device)
{
   uint32_t family_count = 0;
   VkQueueFlags sparse_flags = device->sparse_type != ANV_SPARSE_TYPE_NOT_SUPPORTED ?
                               VK_QUEUE_SPARSE_BINDING_BIT : 0;
   VkQueueFlags protected_flag = device->has_protected_contexts ?
                                 VK_QUEUE_PROTECTED_BIT : 0;

   struct magma_physical_device_info info = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_PHYSICAL_DEVICE_INFO,
         .size = sizeof(info),
         .p_next = NULL,
      },
   };
   if (device->magma_physical_device)
      magma_physical_device_query(device->magma_physical_device, &info);

   if (info.queue_family_count > 0) {
      for (uint32_t i = 0; i < info.queue_family_count && family_count < ANV_MAX_QUEUE_FAMILIES; i++) {
         struct magma_queue_family_properties *qf = &info.queue_families[i];
         VkQueueFlags vk_flags = 0;
         enum intel_engine_class engine_class = INTEL_ENGINE_CLASS_RENDER;

         if (qf->queue_flags & MAGMA_QUEUE_FLAGS_GRAPHICS) {
            vk_flags |= VK_QUEUE_GRAPHICS_BIT;
            engine_class = INTEL_ENGINE_CLASS_RENDER;
         }
         if (qf->queue_flags & MAGMA_QUEUE_FLAGS_COMPUTE) {
            vk_flags |= VK_QUEUE_COMPUTE_BIT;
            if (!(vk_flags & VK_QUEUE_GRAPHICS_BIT))
               engine_class = INTEL_ENGINE_CLASS_COMPUTE;
         }
         if (qf->queue_flags & MAGMA_QUEUE_FLAGS_TRANSFER) {
            vk_flags |= VK_QUEUE_TRANSFER_BIT;
            if (!(vk_flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)))
               engine_class = INTEL_ENGINE_CLASS_COPY;
         }
         if ((qf->queue_flags & MAGMA_QUEUE_FLAGS_SPARSE_BINDING) && sparse_flags)
            vk_flags |= VK_QUEUE_SPARSE_BINDING_BIT;
         if ((qf->queue_flags & MAGMA_QUEUE_FLAGS_PROTECTED) && protected_flag)
            vk_flags |= VK_QUEUE_PROTECTED_BIT;

         device->queue.families[family_count++] = (struct anv_queue_family) {
            .queueFlags = vk_flags,
            .queueCount = qf->queue_count ? qf->queue_count : 1,
            .engine_class = engine_class,
            .supports_perf = (engine_class == INTEL_ENGINE_CLASS_RENDER),
         };
      }
   }

   if (family_count == 0) {
      /* Default fallback queue families */
      device->queue.families[family_count++] = (struct anv_queue_family) {
         .queueFlags = VK_QUEUE_GRAPHICS_BIT |
                       VK_QUEUE_COMPUTE_BIT |
                       VK_QUEUE_TRANSFER_BIT |
                       sparse_flags |
                       protected_flag,
         .queueCount = 1,
         .engine_class = INTEL_ENGINE_CLASS_RENDER,
         .supports_perf = true,
      };
      device->queue.families[family_count++] = (struct anv_queue_family) {
         .queueFlags = VK_QUEUE_COMPUTE_BIT |
                       VK_QUEUE_TRANSFER_BIT |
                       sparse_flags,
         .queueCount = 1,
         .engine_class = INTEL_ENGINE_CLASS_COMPUTE,
      };
      device->queue.families[family_count++] = (struct anv_queue_family) {
         .queueFlags = VK_QUEUE_TRANSFER_BIT |
                       protected_flag,
         .queueCount = 1,
         .engine_class = INTEL_ENGINE_CLASS_COPY,
      };
   }

   assert(family_count <= ANV_MAX_QUEUE_FAMILIES);
   device->queue.family_count = family_count;

   if (device->vk.wsi_device) {
      device->vk.wsi_device->queue_family_count = family_count;
      for (uint32_t i = 0; i < family_count; i++) {
         if (device->queue.families[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
            device->vk.wsi_device->queue_supports_blit |= BITFIELD64_BIT(i);
      }
   }
}

VkResult
anv_magma_physical_device_get_parameters(struct anv_physical_device *device)
{
   if (!device->magma_physical_device) {
      magma_physical_device_t *phys_devs = NULL;
      uint32_t num_devices = 0;
      magma_status_t status = anv_magma_enumerate_devices(&phys_devs, &num_devices);
      if (status != MAGMA_STATUS_SUCCESS || num_devices == 0) {
         free(phys_devs);
         return vk_errorf(device, VK_ERROR_INCOMPATIBLE_DRIVER,
                          "No Magma physical devices found");
      }

      for (uint32_t i = 0; i < num_devices; i++) {
         if (device->magma_physical_device) {
            magma_physical_device_release(&phys_devs[i]);
            continue;
         }

         struct intel_device_info devinfo;
         if (!intel_device_info_magma_get_info(phys_devs[i], &devinfo, 9, -1)) {
            magma_physical_device_release(&phys_devs[i]);
            continue;
         }

         if (device->info.pci_device_id &&
             device->info.pci_device_id != devinfo.pci_device_id) {
            magma_physical_device_release(&phys_devs[i]);
            continue;
         }

         device->info = devinfo;
         device->magma_physical_device = phys_devs[i];
      }

      free(phys_devs);

      if (!device->magma_physical_device)
         return vk_errorf(device, VK_ERROR_INCOMPATIBLE_DRIVER,
                          "No compatible Intel Magma physical device found");
   }

   bool has_sparse_queue = false;
   bool has_protected_queue = false;
   struct magma_sync_properties sync_props = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_SYNC_PROPERTIES,
         .size = sizeof(sync_props),
         .p_next = NULL,
      },
   };
   struct magma_physical_device_info qinfo = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_PHYSICAL_DEVICE_INFO,
         .size = sizeof(qinfo),
         .p_next = &sync_props,
      },
   };
   device->magma_dedicated_image_alloc = false;
   if (magma_physical_device_query(device->magma_physical_device, &qinfo) == MAGMA_STATUS_SUCCESS) {
      device->magma_dedicated_image_alloc =
         (qinfo.flags & MAGMA_PHYSICAL_DEVICE_FLAGS_IMAGE_ALLOC) != 0;
      if (qinfo.queue_family_count > 0) {
         bool has_timeline = (sync_props.capabilities & MAGMA_SYNC_CAPABILITY_TIMELINE) != 0;
         for (uint32_t i = 0; i < qinfo.queue_family_count; i++) {
            if ((qinfo.queue_families[i].queue_flags & MAGMA_QUEUE_FLAGS_SPARSE_BINDING) &&
                has_timeline)
               has_sparse_queue = true;
            if (qinfo.queue_families[i].queue_flags & MAGMA_QUEUE_FLAGS_PROTECTED)
               has_protected_queue = true;
         }
      } else {
         has_sparse_queue = true;
         has_protected_queue = (device->info.ver >= 12);
      }
   } else {
      has_sparse_queue = true;
      has_protected_queue = (device->info.ver >= 12);
   }

   device->has_vm_control = true;
   device->max_context_priority = VK_QUEUE_GLOBAL_PRIORITY_MEDIUM;
   device->has_protected_contexts = has_protected_queue && (device->info.ver >= 12);
   device->sparse_type = has_sparse_queue ? ANV_SPARSE_TYPE_VM_BIND : ANV_SPARSE_TYPE_NOT_SUPPORTED;

   return VK_SUCCESS;
}

VkResult
anv_magma_physical_device_init_memory_types(struct anv_physical_device *device)
{
   if (!device->magma_physical_device)
      return vk_error(device, VK_ERROR_INITIALIZATION_FAILED);

   struct magma_memory_properties props = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_MEMORY_PROPERTIES,
         .size = sizeof(props),
         .p_next = NULL,
      },
   };
   magma_status_t status = magma_physical_device_query(device->magma_physical_device, &props);
   if (status != MAGMA_STATUS_SUCCESS)
      return vk_error(device, VK_ERROR_INITIALIZATION_FAILED);

   device->magma_sysmem_heap_mask = 0;
   device->magma_vram_vis_heap_mask = 0;
   device->magma_vram_invis_heap_mask = 0;
   device->magma_sysmem_cache_modes = 0;
   device->magma_vram_cache_modes = 0;
   device->magma_sysmem_flags = 0;

   const bool has_vram = anv_physical_device_has_vram(device);
   for (uint32_t i = 0; i < props.memory_heap_count; i++) {
      const struct magma_heap *h = &props.memory_heaps[i];
      const uint32_t bit = 1u << i;
      if (has_vram && (h->heap_flags & MAGMA_HEAP_FLAG_DEVICE_LOCAL_BIT)) {
         if (h->heap_flags & MAGMA_HEAP_FLAG_CPU_VISIBLE_BIT) {
            device->magma_vram_vis_heap_mask |= bit;
            device->magma_vram_cache_modes |= h->supported_cache_modes;
         } else {
            device->magma_vram_invis_heap_mask |= bit;
         }
      } else {
         device->magma_sysmem_heap_mask |= bit;
         device->magma_sysmem_cache_modes |= h->supported_cache_modes;
         device->magma_sysmem_flags |= h->supported_flags;
      }
   }

   device->memory.type_count = 0;
   if (has_vram) {
      device->memory.types[device->memory.type_count++] = (struct anv_memory_type) {
         .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
         .heapIndex = 0, /* lmem */
      };

      if (device->magma_sysmem_cache_modes & MAGMA_CACHE_MODE_WRITE_BACK_COHERENT) {
         device->memory.types[device->memory.type_count++] = (struct anv_memory_type) {
            .propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                             VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
            .heapIndex = 1, /* smem */
         };
      } else {
         if (device->magma_sysmem_cache_modes &
             (MAGMA_CACHE_MODE_WRITE_COMBINING | MAGMA_CACHE_MODE_UNCACHED)) {
            device->memory.types[device->memory.type_count++] = (struct anv_memory_type) {
               .propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
               .heapIndex = 1, /* smem */
            };
         }
         if (device->magma_sysmem_cache_modes & MAGMA_CACHE_MODE_WRITE_BACK) {
            device->memory.types[device->memory.type_count++] = (struct anv_memory_type) {
               .propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
               .heapIndex = 1, /* smem */
            };
         }
      }

      if (device->magma_vram_vis_heap_mask != 0 &&
          (device->magma_vram_cache_modes &
           (MAGMA_CACHE_MODE_WRITE_COMBINING |
            MAGMA_CACHE_MODE_WRITE_BACK_COHERENT |
            MAGMA_CACHE_MODE_UNCACHED))) {
         device->memory.types[device->memory.type_count++] = (struct anv_memory_type) {
            .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            .heapIndex = device->vram_non_mappable.size > 0 ? 2 : 0,
         };
      }
   } else {
      const uint32_t sysmem_modes = device->magma_sysmem_cache_modes;
      const bool has_wc_or_uc =
         (sysmem_modes & (MAGMA_CACHE_MODE_WRITE_COMBINING |
                          MAGMA_CACHE_MODE_UNCACHED)) != 0;
      const bool has_wb_coherent =
         (sysmem_modes & MAGMA_CACHE_MODE_WRITE_BACK_COHERENT) != 0;
      const bool has_wb =
         (sysmem_modes & MAGMA_CACHE_MODE_WRITE_BACK) != 0;

      device->memory.types[device->memory.type_count++] = (struct anv_memory_type) {
         .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
         .heapIndex = 0,
      };
      if (has_wc_or_uc && (!device->info.has_llc || !has_wb_coherent)) {
         device->memory.types[device->memory.type_count++] = (struct anv_memory_type) {
            .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            .heapIndex = 0,
         };
      }
      if (has_wb_coherent) {
         device->memory.types[device->memory.type_count++] = (struct anv_memory_type) {
            .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                             VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
            .heapIndex = 0,
         };
      } else if (has_wb) {
         device->memory.types[device->memory.type_count++] = (struct anv_memory_type) {
            .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
            .heapIndex = 0,
         };
      }
   }

   return VK_SUCCESS;
}

static VkResult
anv_magma_sync_init(struct vk_device *device,
                    struct vk_sync *sync,
                    uint64_t initial_value)
{
   struct anv_device *anv_dev = container_of(device, struct anv_device, vk);
   return vk_magma_sync_init(device,
                             anv_dev->magma ? anv_dev->magma->device : NULL,
                             sync, initial_value);
}

void
anv_magma_physical_device_init_sync(struct anv_physical_device *device)
{
   device->sync_syncobj_type =
      vk_magma_sync_get_type(device->magma_physical_device,
                             anv_magma_sync_init);

   assert(device->sync_syncobj_type.features & VK_SYNC_FEATURE_CPU_WAIT);

   device->sync_types[0] = &device->sync_syncobj_type;
   if (!(device->sync_syncobj_type.features & VK_SYNC_FEATURE_TIMELINE)) {
      device->sync_timeline_type =
         vk_sync_timeline_get_type(&device->sync_syncobj_type);
      device->sync_types[1] = &device->sync_timeline_type.sync;
      device->sync_types[2] = NULL;
   } else {
      device->sync_types[1] = NULL;
   }
   device->vk.supported_sync_types = device->sync_types;
}

static bool
anv_magma_physical_device_has_async_bind(const struct anv_physical_device *pdevice)
{
   if (!(pdevice->sync_syncobj_type.features & VK_SYNC_FEATURE_TIMELINE))
      return false;

   for (uint32_t i = 0; i < pdevice->queue.family_count; i++) {
      if (pdevice->queue.families[i].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT)
         return true;
   }
   return false;
}

VkResult
anv_magma_device_setup_vm(struct anv_device *device,
                          const VkDeviceCreateInfo *pCreateInfo,
                          const uint32_t num_queues)
{
   if (!device->physical->magma_physical_device)
      return vk_error(device, VK_ERROR_INITIALIZATION_FAILED);

   struct anv_magma_device *magma = vk_zalloc(&device->vk.alloc, sizeof(*magma), 8,
                                              VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!magma)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   simple_mtx_init(&magma->bo_mutex, mtx_plain);
   util_idalloc_init(&magma->bo_ids, 64);
   device->magma = magma;

   if (num_queues > 0) {
      magma->bind_timelines =
         vk_zalloc(&device->vk.alloc,
                   sizeof(struct anv_magma_bind_timeline) * num_queues, 8,
                   VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
      magma->companion_rcs_queues =
         vk_zalloc(&device->vk.alloc, sizeof(magma_queue_t) * num_queues, 8,
                   VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
      if (!magma->bind_timelines || !magma->companion_rcs_queues) {
         anv_magma_device_destroy_vm(device);
         return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
      magma->bind_timelines_capacity = num_queues;
      magma->companion_rcs_queues_capacity = num_queues;
   }

   magma_status_t status = magma_physical_device_create_device(device->physical->magma_physical_device,
                                                               &magma->device);
   if (status != MAGMA_STATUS_SUCCESS) {
      anv_magma_device_destroy_vm(device);
      return vk_errorf(device, VK_ERROR_INITIALIZATION_FAILED,
                       "magma_physical_device_create_device failed: %d", status);
   }

   status = magma_device_create_address_space(magma->device, &magma->address_space);
   if (status != MAGMA_STATUS_SUCCESS) {
      anv_magma_device_destroy_vm(device);
      return vk_errorf(device, VK_ERROR_INITIALIZATION_FAILED,
                       "magma_device_create_address_space failed: %d", status);
   }

   if (anv_magma_physical_device_has_async_bind(device->physical)) {
      struct magma_create_queue_info bind_queue_info = {
         .queue_family_idx = 0,
         .priority = MAGMA_QUEUE_PRIORITY_MEDIUM,
         .flags = MAGMA_QUEUE_FLAGS_SPARSE_BINDING,
      };
      status = magma_device_create_queue(magma->device, magma->address_space,
                                         &bind_queue_info, &magma->bind_queue);
      if (status != MAGMA_STATUS_SUCCESS) {
         anv_magma_device_destroy_vm(device);
         return vk_errorf(device, VK_ERROR_INITIALIZATION_FAILED,
                          "magma_device_create_queue for bind_queue failed: %d", status);
      }

      struct magma_create_semaphore_info sync_info = {
         .header = {
            .s_type = MAGMA_STRUCTURE_TYPE_CREATE_SEMAPHORE_INFO,
            .size = sizeof(sync_info),
            .p_next = NULL,
         },
         .semaphore_type = MAGMA_SEMAPHORE_TYPE_TIMELINE,
         .use_flags = 0,
         .initial_point = 0,
      };
      status = magma_device_create_semaphore(magma->device, &sync_info, &magma->bind_timeline_sync);
      if (status != MAGMA_STATUS_SUCCESS) {
         anv_magma_device_destroy_vm(device);
         return vk_errorf(device, VK_ERROR_INITIALIZATION_FAILED,
                          "magma_device_create_semaphore failed: %d", status);
      }
   }

   simple_mtx_init(&device->bind_timeline.mutex, mtx_plain);
   device->bind_timeline.point = 0;
   device->bind_timeline.syncobj = 0;

   return VK_SUCCESS;
}

bool
anv_magma_device_destroy_vm(struct anv_device *device)
{
   if (!device->magma)
      return true;

   if (device->magma->bind_timeline_sync) {
      simple_mtx_lock(&device->bind_timeline.mutex);
      uint64_t point = device->bind_timeline.point;
      simple_mtx_unlock(&device->bind_timeline.mutex);
      if (point > 0) {
         magma_semaphore_timeline_wait(device->magma->bind_timeline_sync,
                                       point,
                                       MAGMA_TIMEOUT_INFINITE,
                                       0);
      }
      magma_semaphore_release(&device->magma->bind_timeline_sync);
   }

   simple_mtx_destroy(&device->bind_timeline.mutex);

   if (device->magma->bind_queue)
      magma_queue_release(&device->magma->bind_queue);

   if (device->magma->address_space)
      magma_address_space_release(&device->magma->address_space);

   if (device->magma->device) {
      magma_device_release(&device->magma->device);
   }

   for (uint32_t i = 0; i < device->magma->buffers_capacity; i++)
      free(device->magma->buffers[i].vmas);

   simple_mtx_destroy(&device->magma->bo_mutex);
   util_idalloc_fini(&device->magma->bo_ids);
   vk_free(&device->vk.alloc, device->magma->bind_timelines);
   vk_free(&device->vk.alloc, device->magma->companion_rcs_queues);
   free(device->magma->buffers);
   vk_free(&device->vk.alloc, device->magma);
   device->magma = NULL;

   return true;
}

static inline struct anv_magma_bind_timeline *
anv_magma_get_queue_bind_timeline(const struct anv_queue *queue)
{
   if (!queue || !queue->device || !queue->device->magma ||
       queue->bind_queue_id == 0 ||
       queue->bind_queue_id > queue->device->magma->bind_timelines_count)
      return NULL;
   return &queue->device->magma->bind_timelines[queue->bind_queue_id - 1];
}

static inline magma_queue_t
anv_magma_get_companion_rcs_queue(const struct anv_queue *queue)
{
   if (!queue || !queue->device || !queue->device->magma ||
       queue->companion_rcs_id == 0 ||
       queue->companion_rcs_id > queue->device->magma->companion_rcs_queues_count)
      return NULL;
   return queue->device->magma->companion_rcs_queues[queue->companion_rcs_id - 1];
}

VkResult
anv_magma_device_check_status(struct vk_device *vk_device)
{
   struct anv_device *device = container_of(vk_device, struct anv_device, vk);
   VkResult result = VK_SUCCESS;

   for (uint32_t i = 0; i < device->queue_count; i++) {
      struct anv_queue *queue = &device->queues[i];
      if (queue->magma_queue) {
         magma_status_t status = magma_queue_check_status(queue->magma_queue);
         if (status == MAGMA_STATUS_CONTEXT_KILLED) {
            result = anv_queue_set_lost(queue, ECANCELED, "Queue context killed/reset");
            goto done;
         } else if (status != MAGMA_STATUS_SUCCESS) {
            result = anv_queue_set_lost(queue, EIO, "magma_queue_check_status failed: %d", status);
            goto done;
         }
      }
      if (queue->magma_bind_queue) {
         magma_status_t status = magma_queue_check_status(queue->magma_bind_queue);
         if (status == MAGMA_STATUS_CONTEXT_KILLED) {
            result = anv_queue_set_lost(queue, ECANCELED, "Bind queue context killed/reset");
            goto done;
         } else if (status != MAGMA_STATUS_SUCCESS) {
            result = anv_queue_set_lost(queue, EIO, "magma_queue_check_status failed on bind queue: %d", status);
            goto done;
         }
      }
      magma_queue_t companion_rcs_queue = anv_magma_get_companion_rcs_queue(queue);
      if (companion_rcs_queue) {
         magma_status_t status = magma_queue_check_status(companion_rcs_queue);
         if (status == MAGMA_STATUS_CONTEXT_KILLED) {
            result = anv_queue_set_lost(queue, ECANCELED, "Companion RCS queue context killed/reset");
            goto done;
         } else if (status != MAGMA_STATUS_SUCCESS) {
            result = anv_queue_set_lost(queue, EIO, "magma_queue_check_status failed on companion RCS queue: %d", status);
            goto done;
         }
      }
   }

done:
   if (anv_needs_printf_buffer()) {
      VkResult print_result = vk_check_printf_status(vk_device, &device->printf);
      result = result != VK_SUCCESS ? result : print_result;
   }

   return result;
}

struct intel_pagefault_buffer *
anv_magma_device_alloc_get_vm_faults(struct anv_device *device)
{
   return NULL;
}

VkResult
anv_magma_create_engine(struct anv_device *device,
                        struct anv_queue *queue,
                        const VkDeviceQueueCreateInfo *pCreateInfo)
{
   if (!device->magma || !device->magma->device || !device->magma->address_space)
      return VK_SUCCESS;

   uint32_t flags = 0;
   if (pCreateInfo->flags & VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT)
      flags |= MAGMA_QUEUE_FLAGS_PROTECTED;

   const VkDeviceQueueGlobalPriorityCreateInfo *queue_priority =
      vk_find_struct_const(pCreateInfo->pNext,
                           DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO);
   VkQueueGlobalPriority vk_priority = queue_priority ?
                                       queue_priority->globalPriority :
                                       VK_QUEUE_GLOBAL_PRIORITY_MEDIUM;
   if (device->physical->max_context_priority >= VK_QUEUE_GLOBAL_PRIORITY_MEDIUM &&
       vk_priority > device->physical->max_context_priority)
      return vk_error(device, VK_ERROR_NOT_PERMITTED_KHR);

   magma_queue_priority_t priority = MAGMA_QUEUE_PRIORITY_MEDIUM;
   switch (vk_priority) {
   case VK_QUEUE_GLOBAL_PRIORITY_LOW:
      priority = MAGMA_QUEUE_PRIORITY_LOW;
      break;
   case VK_QUEUE_GLOBAL_PRIORITY_HIGH:
      priority = MAGMA_QUEUE_PRIORITY_HIGH;
      break;
   case VK_QUEUE_GLOBAL_PRIORITY_REALTIME:
      priority = MAGMA_QUEUE_PRIORITY_REALTIME;
      break;
   case VK_QUEUE_GLOBAL_PRIORITY_MEDIUM:
   default:
      priority = MAGMA_QUEUE_PRIORITY_MEDIUM;
      break;
   }

   struct magma_create_queue_info info = {
      .queue_family_idx = pCreateInfo->queueFamilyIndex,
      .priority = priority,
      .flags = flags,
   };

   magma_status_t status = magma_device_create_queue(device->magma->device,
                                                     device->magma->address_space,
                                                     &info,
                                                     &queue->magma_queue);
   if (status != MAGMA_STATUS_SUCCESS)
      return vk_error(device, VK_ERROR_INITIALIZATION_FAILED);

   if (queue->family && (queue->family->queueFlags & VK_QUEUE_SPARSE_BINDING_BIT)) {
      struct magma_create_queue_info bind_info = {
         .queue_family_idx = pCreateInfo->queueFamilyIndex,
         .priority = info.priority,
         .flags = flags | MAGMA_QUEUE_FLAGS_SPARSE_BINDING,
      };
      status = magma_device_create_queue(device->magma->device,
                                         device->magma->address_space,
                                         &bind_info,
                                         &queue->magma_bind_queue);
      if (status != MAGMA_STATUS_SUCCESS) {
         magma_queue_release(&queue->magma_queue);
         return vk_errorf(device, VK_ERROR_INITIALIZATION_FAILED,
                          "magma_device_create_queue for sparse bind queue failed: %d", status);
      }

      if ((device->physical->sync_syncobj_type.features & VK_SYNC_FEATURE_TIMELINE) &&
          device->magma->bind_timelines_count < device->magma->bind_timelines_capacity) {
         struct magma_create_semaphore_info sync_info = {
            .header = {
               .s_type = MAGMA_STRUCTURE_TYPE_CREATE_SEMAPHORE_INFO,
               .size = sizeof(sync_info),
               .p_next = NULL,
            },
            .semaphore_type = MAGMA_SEMAPHORE_TYPE_TIMELINE,
            .use_flags = 0,
            .initial_point = 0,
         };
         magma_semaphore_t bind_sync = NULL;
         status = magma_device_create_semaphore(device->magma->device, &sync_info, &bind_sync);
         if (status != MAGMA_STATUS_SUCCESS) {
            magma_queue_release(&queue->magma_bind_queue);
            magma_queue_release(&queue->magma_queue);
            return vk_errorf(device, VK_ERROR_INITIALIZATION_FAILED,
                             "magma_device_create_semaphore for sparse bind queue failed: %d", status);
         }
         uint32_t idx = device->magma->bind_timelines_count++;
         struct anv_magma_bind_timeline *bt = &device->magma->bind_timelines[idx];
         simple_mtx_init(&bt->mutex, mtx_plain);
         bt->sync = bind_sync;
         bt->point = 0;
         queue->bind_queue_id = idx + 1;
      }
   }

   if (queue->family &&
       (queue->family->engine_class == INTEL_ENGINE_CLASS_COPY ||
        queue->family->engine_class == INTEL_ENGINE_CLASS_COMPUTE) &&
       device->magma->companion_rcs_queues_count < device->magma->companion_rcs_queues_capacity) {
      struct magma_create_queue_info rcs_info = {
         .queue_family_idx = anv_get_first_render_queue_index(device->physical),
         .priority = info.priority,
         .flags = flags,
      };
      magma_queue_t rcs_queue = NULL;
      status = magma_device_create_queue(device->magma->device,
                                         device->magma->address_space,
                                         &rcs_info,
                                         &rcs_queue);
      if (status != MAGMA_STATUS_SUCCESS) {
         struct anv_magma_bind_timeline *bt = anv_magma_get_queue_bind_timeline(queue);
         if (bt && bt->sync) {
            magma_semaphore_release(&bt->sync);
            simple_mtx_destroy(&bt->mutex);
            queue->bind_queue_id = 0;
         }
         if (queue->magma_bind_queue)
            magma_queue_release(&queue->magma_bind_queue);
         magma_queue_release(&queue->magma_queue);
         return vk_errorf(device, VK_ERROR_INITIALIZATION_FAILED,
                          "magma_device_create_queue for companion rcs queue failed: %d", status);
      }
      uint32_t idx = device->magma->companion_rcs_queues_count++;
      device->magma->companion_rcs_queues[idx] = rcs_queue;
      queue->companion_rcs_id = idx + 1;
   }

   return VK_SUCCESS;
}

void
anv_magma_destroy_engine(struct anv_device *device, struct anv_queue *queue)
{
   if (device && device->magma &&
       queue->companion_rcs_id > 0 &&
       queue->companion_rcs_id <= device->magma->companion_rcs_queues_count) {
      magma_queue_t *rcs_queue =
         &device->magma->companion_rcs_queues[queue->companion_rcs_id - 1];
      if (*rcs_queue)
         magma_queue_release(rcs_queue);
      queue->companion_rcs_id = 0;
   }
   struct anv_magma_bind_timeline *bt = anv_magma_get_queue_bind_timeline(queue);
   if (bt && bt->sync) {
      simple_mtx_lock(&bt->mutex);
      uint64_t point = bt->point;
      simple_mtx_unlock(&bt->mutex);
      if (point > 0) {
         magma_semaphore_timeline_wait(bt->sync, point, MAGMA_TIMEOUT_INFINITE, 0);
      }
      magma_semaphore_release(&bt->sync);
      simple_mtx_destroy(&bt->mutex);
      queue->bind_queue_id = 0;
   }
   if (queue->magma_bind_queue)
      magma_queue_release(&queue->magma_bind_queue);
   if (queue->magma_queue)
      magma_queue_release(&queue->magma_queue);
}

static void
anv_magma_init_submit_info(struct magma_submit_info *submit_info,
                           struct magma_submit_address_space_info *addr_info,
                           struct anv_device *device,
                           uint64_t command_va,
                           uint64_t length)
{
   memset(submit_info, 0, sizeof(*submit_info));
   memset(addr_info, 0, sizeof(*addr_info));

   addr_info->header = (struct magma_structure_type_header) {
      .s_type = MAGMA_STRUCTURE_TYPE_SUBMIT_ADDRESS_SPACE_INFO,
      .size = sizeof(*addr_info),
      .p_next = NULL,
   };
   addr_info->command_va = command_va;
   addr_info->length = length;

   submit_info->header = (struct magma_structure_type_header) {
      .s_type = MAGMA_STRUCTURE_TYPE_SUBMIT_INFO,
      .size = sizeof(*submit_info),
      .p_next = addr_info,
   };
   submit_info->flags = 0;
   submit_info->sync_info.header = (struct magma_structure_type_header) {
      .s_type = MAGMA_STRUCTURE_TYPE_SUBMIT_SYNC_INFO,
      .size = sizeof(submit_info->sync_info),
      .p_next = NULL,
   };
}

static void
anv_magma_submit_add_raw_sync(struct magma_submit_sync_info *sync_info,
                              magma_semaphore_t magma_sync,
                              uint64_t point,
                              bool is_signal)
{
   if (!magma_sync)
      return;

   if (is_signal) {
      uint32_t idx = sync_info->num_signal_semaphores++;
      sync_info->signal_semaphores[idx] = magma_sync;
      sync_info->signal_points[idx] = point;
   } else {
      uint32_t idx = sync_info->num_wait_semaphores++;
      sync_info->wait_semaphores[idx] = magma_sync;
      sync_info->wait_points[idx] = point;
   }
}

static void
anv_magma_submit_add_sync(struct magma_submit_sync_info *sync_info,
                          struct vk_sync *sync,
                          uint64_t point,
                          bool is_signal)
{
   if (!sync)
      return;

   struct vk_magma_sync *msync = vk_sync_as_magma_sync(sync);
   if (!msync || !msync->semaphore)
      return;

   anv_magma_submit_add_raw_sync(sync_info, msync->semaphore, point, is_signal);
}

static void
anv_magma_submit_add_device_bind_wait(struct anv_device *device,
                                      struct magma_submit_sync_info *sync_info)
{
   if (!device || !device->magma || !device->magma->bind_timeline_sync)
      return;

   simple_mtx_lock(&device->bind_timeline.mutex);
   uint64_t point = device->bind_timeline.point;
   simple_mtx_unlock(&device->bind_timeline.mutex);

   if (point > 0)
      anv_magma_submit_add_raw_sync(sync_info, device->magma->bind_timeline_sync, point, false);
}

static void
anv_magma_submit_add_queue_bind_wait(struct anv_queue *queue,
                                     struct magma_submit_sync_info *sync_info)
{
   struct anv_magma_bind_timeline *bt = anv_magma_get_queue_bind_timeline(queue);
   if (!bt || !bt->sync)
      return;

   simple_mtx_lock(&bt->mutex);
   uint64_t point = bt->point;
   simple_mtx_unlock(&bt->mutex);

   if (point > 0)
      anv_magma_submit_add_raw_sync(sync_info, bt->sync, point, false);
}

static VkResult
anv_magma_companion_rcs_queue_exec_locked(struct anv_queue *queue,
                                          struct anv_cmd_buffer *companion_rcs_cmd_buffer,
                                          uint32_t wait_count,
                                          const struct vk_sync_wait *waits)
{
   struct anv_device *device = queue->device;

   if (unlikely(device->physical->measure_device.config))
      anv_measure_submit(companion_rcs_cmd_buffer);

#ifdef SUPPORT_INTEL_INTEGRATED_GPUS
   if (device->physical->memory.need_flush &&
       anv_bo_needs_host_cache_flush(device->batch_bo_pool.bo_alloc_flags))
      anv_cmd_buffer_clflush(&companion_rcs_cmd_buffer, 1);
#endif

   struct anv_batch_bo *batch_bo =
      list_first_entry(&companion_rcs_cmd_buffer->batch_bos,
                       struct anv_batch_bo, link);
   uint64_t command_va = batch_bo->bo->offset;
   uint64_t length = batch_bo->length;

   if (INTEL_DEBUG(DEBUG_SUBMIT)) {
      fprintf(stderr, "Magma companion RCS batch offset=0x%016"PRIx64" on queue %u\n",
              command_va, queue->vk.index_in_family);
   }

   anv_cmd_buffer_exec_batch_debug(queue, 1, &companion_rcs_cmd_buffer, NULL, 0);

   struct magma_submit_info submit_info;
   struct magma_submit_address_space_info addr_info;
   anv_magma_init_submit_info(&submit_info, &addr_info, device, command_va, length);

   const uint32_t max_waits = wait_count + 1;
   STACK_ARRAY(magma_semaphore_t, wait_sems, max_waits);
   STACK_ARRAY(uint64_t, wait_pts, max_waits);
   magma_semaphore_t sig_sem = NULL;
   uint64_t sig_pt = 0;

   submit_info.sync_info.wait_semaphores = wait_sems;
   submit_info.sync_info.wait_points = wait_pts;
   submit_info.sync_info.signal_semaphores = &sig_sem;
   submit_info.sync_info.signal_points = &sig_pt;

   for (uint32_t i = 0; i < wait_count; i++)
      anv_magma_submit_add_sync(&submit_info.sync_info, waits[i].sync, waits[i].wait_value, false);

   anv_magma_submit_add_device_bind_wait(device, &submit_info.sync_info);

   if (queue->companion_sync)
      anv_magma_submit_add_sync(&submit_info.sync_info, queue->companion_sync, 0, true);

   magma_status_t status = MAGMA_STATUS_SUCCESS;
   magma_queue_t companion_rcs_queue = anv_magma_get_companion_rcs_queue(queue);
   if (companion_rcs_queue)
      status = magma_queue_submit(companion_rcs_queue, &submit_info);

   STACK_ARRAY_FINISH(wait_pts);
   STACK_ARRAY_FINISH(wait_sems);

   if (status != MAGMA_STATUS_SUCCESS)
      return anv_queue_set_lost(queue, EIO, "magma_queue_submit companion RCS failed: %d", status);

   return VK_SUCCESS;
}

VkResult
anv_magma_queue_exec_locked(struct anv_queue *queue,
                            uint32_t wait_count,
                            const struct vk_sync_wait *waits,
                            uint32_t cmd_buffer_count,
                            struct anv_cmd_buffer **cmd_buffers,
                            uint32_t signal_count,
                            const struct vk_sync_signal *signals,
                            struct anv_query_pool *perf_query_pool,
                            uint32_t perf_query_pass,
                            struct anv_utrace_submit *utrace_submit)
{
   struct anv_device *device = queue->device;

   uint64_t command_va = 0;
   uint64_t length = 0;
   if (cmd_buffer_count) {
      if (unlikely(device->physical->measure_device.config)) {
         for (uint32_t i = 0; i < cmd_buffer_count; i++)
            anv_measure_submit(cmd_buffers[i]);
      }

      anv_cmd_buffer_chain_command_buffers(cmd_buffers, cmd_buffer_count);

#ifdef SUPPORT_INTEL_INTEGRATED_GPUS
      if (device->physical->memory.need_flush &&
          anv_bo_needs_host_cache_flush(device->batch_bo_pool.bo_alloc_flags))
         anv_cmd_buffer_clflush(cmd_buffers, cmd_buffer_count);
#endif

      struct anv_cmd_buffer *first_cmd_buffer = cmd_buffers[0];
      struct anv_batch_bo *first_batch_bo = list_first_entry(&first_cmd_buffer->batch_bos,
                                                             struct anv_batch_bo, link);
      command_va = first_batch_bo->bo->offset;
      length = first_batch_bo->length;
   } else {
      command_va = device->trivial_batch_bo ? device->trivial_batch_bo->offset : 0;
      length = device->trivial_batch_bo ? device->trivial_batch_bo->size : 0;
   }

   if (INTEL_DEBUG(DEBUG_SUBMIT)) {
      fprintf(stderr, "Magma batch offset=0x%016"PRIx64" on queue %u\n",
              command_va, queue->vk.index_in_family);
   }

   anv_cmd_buffer_exec_batch_debug(queue, cmd_buffer_count, cmd_buffers,
                                   perf_query_pool, perf_query_pass);

   /* If there is a utrace submission with no batch BOs, the main submission
    * signals the utrace sync directly; otherwise utrace_submit is executed
    * via anv_magma_queue_exec_async after the main submission.
    */
   const bool has_utrace_sync =
      utrace_submit &&
      util_dynarray_num_elements(&utrace_submit->base.batch_bos, struct anv_bo *) == 0;

   struct magma_submit_info submit_info;
   struct magma_submit_address_space_info addr_info;
   anv_magma_init_submit_info(&submit_info, &addr_info, device, command_va, length);

   const uint32_t max_waits = wait_count + 1;
   const uint32_t max_signals = signal_count + 2;
   STACK_ARRAY(magma_semaphore_t, wait_sems, max_waits);
   STACK_ARRAY(uint64_t, wait_pts, max_waits);
   STACK_ARRAY(magma_semaphore_t, sig_sems, max_signals);
   STACK_ARRAY(uint64_t, sig_pts, max_signals);

   submit_info.sync_info.wait_semaphores = wait_sems;
   submit_info.sync_info.wait_points = wait_pts;
   submit_info.sync_info.signal_semaphores = sig_sems;
   submit_info.sync_info.signal_points = sig_pts;

   if (has_utrace_sync) {
      anv_magma_submit_add_sync(&submit_info.sync_info,
                                utrace_submit->base.signal.sync,
                                utrace_submit->base.signal.signal_value,
                                true);
      utrace_submit = NULL;
   }

   for (uint32_t i = 0; i < wait_count; i++)
      anv_magma_submit_add_sync(&submit_info.sync_info, waits[i].sync, waits[i].wait_value, false);

   if (cmd_buffer_count > 0)
      anv_magma_submit_add_device_bind_wait(device, &submit_info.sync_info);
   else
      anv_magma_submit_add_queue_bind_wait(queue, &submit_info.sync_info);

   for (uint32_t i = 0; i < signal_count; i++)
      anv_magma_submit_add_sync(&submit_info.sync_info, signals[i].sync, signals[i].signal_value, true);

   if (queue->sync)
      anv_magma_submit_add_sync(&submit_info.sync_info, queue->sync, 0, true);

   magma_status_t status = MAGMA_STATUS_SUCCESS;
   if (queue->magma_queue)
      status = magma_queue_submit(queue->magma_queue, &submit_info);

   STACK_ARRAY_FINISH(sig_pts);
   STACK_ARRAY_FINISH(sig_sems);
   STACK_ARRAY_FINISH(wait_pts);
   STACK_ARRAY_FINISH(wait_sems);

   if (status != MAGMA_STATUS_SUCCESS)
      return anv_queue_set_lost(queue, EIO, "magma_queue_submit failed: %d", status);

   VkResult result = VK_SUCCESS;
   if (cmd_buffer_count != 0 && cmd_buffers[0]->companion_rcs_cmd_buffer) {
      assert(cmd_buffer_count == 1);
      result = anv_magma_companion_rcs_queue_exec_locked(queue,
                                                         cmd_buffers[0]->companion_rcs_cmd_buffer,
                                                         wait_count, waits);
   }

   result = anv_queue_post_submit(queue, result);

   if (result == VK_SUCCESS && utrace_submit) {
      struct vk_sync_signal signal = {
         .sync = utrace_submit->base.signal.sync,
         .signal_value = utrace_submit->base.signal.signal_value,
      };
      result = anv_magma_queue_exec_async(&utrace_submit->base,
                                          0, NULL, 1, &signal);
   }

   return result;
}

VkResult
anv_magma_queue_exec_async(struct anv_async_submit *submit,
                           uint32_t wait_count,
                           const struct vk_sync_wait *waits,
                           uint32_t signal_count,
                           const struct vk_sync_signal *signals)
{
   struct anv_queue *queue = submit->queue;
   struct anv_device *device = queue->device;

#ifdef SUPPORT_INTEL_INTEGRATED_GPUS
   if (device->physical->memory.need_flush &&
       anv_bo_needs_host_cache_flush(device->utrace.bo_pool.bo_alloc_flags)) {
      util_dynarray_foreach(&submit->batch_bos, struct anv_bo *, bo) {
         if ((*bo)->map)
            util_flush_range((*bo)->map, (*bo)->size);
      }
   }
#endif

   struct anv_bo *batch_bo = *util_dynarray_element(&submit->batch_bos, struct anv_bo *, 0);
   if (INTEL_DEBUG(DEBUG_SUBMIT)) {
      fprintf(stderr, "Magma async batch offset=0x%016"PRIx64" on queue %u\n",
              batch_bo->offset, queue->vk.index_in_family);
   }
   anv_async_submit_print_batch(submit);

   struct magma_submit_info submit_info;
   struct magma_submit_address_space_info addr_info;
   anv_magma_init_submit_info(&submit_info, &addr_info, device, batch_bo->offset, batch_bo->size);

   const uint32_t max_waits = wait_count + 1;
   const uint32_t max_signals = signal_count + 2;
   STACK_ARRAY(magma_semaphore_t, wait_sems, max_waits);
   STACK_ARRAY(uint64_t, wait_pts, max_waits);
   STACK_ARRAY(magma_semaphore_t, sig_sems, max_signals);
   STACK_ARRAY(uint64_t, sig_pts, max_signals);

   submit_info.sync_info.wait_semaphores = wait_sems;
   submit_info.sync_info.wait_points = wait_pts;
   submit_info.sync_info.signal_semaphores = sig_sems;
   submit_info.sync_info.signal_points = sig_pts;

   for (uint32_t i = 0; i < wait_count; i++)
      anv_magma_submit_add_sync(&submit_info.sync_info, waits[i].sync, waits[i].wait_value, false);

   anv_magma_submit_add_device_bind_wait(device, &submit_info.sync_info);

   for (uint32_t i = 0; i < signal_count; i++)
      anv_magma_submit_add_sync(&submit_info.sync_info, signals[i].sync, signals[i].signal_value, true);

   if (submit->signal.sync)
      anv_magma_submit_add_sync(&submit_info.sync_info, submit->signal.sync, submit->signal.signal_value, true);

   if (queue->sync)
      anv_magma_submit_add_sync(&submit_info.sync_info, queue->sync, 0, true);

   magma_status_t status = MAGMA_STATUS_SUCCESS;
   magma_queue_t target_queue = submit->use_companion_rcs ?
                                anv_magma_get_companion_rcs_queue(queue) :
                                queue->magma_queue;
   if (target_queue)
      status = magma_queue_submit(target_queue, &submit_info);

   STACK_ARRAY_FINISH(sig_pts);
   STACK_ARRAY_FINISH(sig_sems);
   STACK_ARRAY_FINISH(wait_pts);
   STACK_ARRAY_FINISH(wait_sems);

   if (status != MAGMA_STATUS_SUCCESS)
      return anv_queue_set_lost(queue, EIO, "magma_queue_submit async failed: %d", status);

   return anv_queue_post_submit(queue, VK_SUCCESS);
}

static magma_cache_mode_t
anv_magma_pick_cache_mode(uint32_t supported_modes,
                          enum anv_bo_alloc_flags alloc_flags,
                          bool has_llc,
                          bool cpu_visible)
{
   if ((alloc_flags & ANV_BO_ALLOC_PROTECTED) || !cpu_visible)
      return MAGMA_CACHE_MODE_NONE;

   if (alloc_flags & ANV_BO_ALLOC_SCANOUT) {
      if (supported_modes & MAGMA_CACHE_MODE_WRITE_COMBINING)
         return MAGMA_CACHE_MODE_WRITE_COMBINING;
      if (supported_modes & MAGMA_CACHE_MODE_UNCACHED)
         return MAGMA_CACHE_MODE_UNCACHED;
      return MAGMA_CACHE_MODE_NONE;
   }

   const bool want_cached =
      ((alloc_flags & ANV_BO_ALLOC_HOST_CACHED) != 0) || has_llc;
   const bool want_coherent = (alloc_flags & ANV_BO_ALLOC_HOST_COHERENT) != 0;

   if (want_cached && want_coherent) {
      if (supported_modes & MAGMA_CACHE_MODE_WRITE_BACK_COHERENT)
         return MAGMA_CACHE_MODE_WRITE_BACK_COHERENT;
      if (supported_modes & MAGMA_CACHE_MODE_WRITE_COMBINING)
         return MAGMA_CACHE_MODE_WRITE_COMBINING;
      if (supported_modes & MAGMA_CACHE_MODE_WRITE_BACK)
         return MAGMA_CACHE_MODE_WRITE_BACK;
   } else if (want_cached) {
      if (supported_modes & MAGMA_CACHE_MODE_WRITE_BACK)
         return MAGMA_CACHE_MODE_WRITE_BACK;
      if (supported_modes & MAGMA_CACHE_MODE_WRITE_BACK_COHERENT)
         return MAGMA_CACHE_MODE_WRITE_BACK_COHERENT;
      if (supported_modes & MAGMA_CACHE_MODE_WRITE_COMBINING)
         return MAGMA_CACHE_MODE_WRITE_COMBINING;
   } else {
      if (supported_modes & MAGMA_CACHE_MODE_WRITE_COMBINING)
         return MAGMA_CACHE_MODE_WRITE_COMBINING;
      if (supported_modes & MAGMA_CACHE_MODE_UNCACHED)
         return MAGMA_CACHE_MODE_UNCACHED;
      if (supported_modes & MAGMA_CACHE_MODE_WRITE_BACK_COHERENT)
         return MAGMA_CACHE_MODE_WRITE_BACK_COHERENT;
      if (supported_modes & MAGMA_CACHE_MODE_WRITE_BACK)
         return MAGMA_CACHE_MODE_WRITE_BACK;
   }

   return MAGMA_CACHE_MODE_NONE;
}

static uint32_t
magma_gem_create(struct anv_device *device,
                 const struct intel_memory_class_instance **regions,
                 uint16_t regions_count, uint64_t size,
                 enum anv_bo_alloc_flags alloc_flags,
                 uint64_t *actual_size)
{
   const struct anv_physical_device *pdev = device->physical;
   uint64_t aligned_size = align64(size, device->info->mem_alignment);

   magma_buffer_flag_t buf_flags = 0;
   if (alloc_flags & ANV_BO_ALLOC_EXTERNAL)
      buf_flags |= MAGMA_BUFFER_FLAG_EXTERNAL;
   if (alloc_flags & ANV_BO_ALLOC_SCANOUT)
      buf_flags |= MAGMA_BUFFER_FLAG_SCANOUT;
   if (alloc_flags & ANV_BO_ALLOC_PROTECTED)
      buf_flags |= MAGMA_BUFFER_FLAG_PROTECTED;

   uint32_t heap_mask = 0;
   magma_cache_mode_t cache_mode = MAGMA_CACHE_MODE_NONE;

   if (anv_physical_device_has_vram(pdev)) {
      if (alloc_flags & ANV_BO_ALLOC_NO_LOCAL_MEM) {
         heap_mask = pdev->magma_sysmem_heap_mask;
         cache_mode = anv_magma_pick_cache_mode(pdev->magma_sysmem_cache_modes,
                                                alloc_flags, false, true);
      } else {
         const bool want_spill =
            (alloc_flags & (ANV_BO_ALLOC_MAPPED | ANV_BO_ALLOC_LOCAL_MEM_CPU_VISIBLE)) != 0;
         const bool want_cpu_visible =
            !(alloc_flags & ANV_BO_ALLOC_PROTECTED) &&
            (want_spill || pdev->vram_non_mappable.size == 0);

         if (want_cpu_visible && pdev->magma_vram_vis_heap_mask != 0) {
            const uint32_t common_modes =
               pdev->magma_vram_cache_modes & pdev->magma_sysmem_cache_modes;
            if (want_spill && pdev->magma_sysmem_heap_mask != 0 &&
                common_modes != 0 &&
                (pdev->magma_sysmem_flags & buf_flags) == buf_flags) {
               heap_mask = pdev->magma_vram_vis_heap_mask | pdev->magma_sysmem_heap_mask;
               cache_mode = anv_magma_pick_cache_mode(common_modes, alloc_flags, false, true);
            } else {
               heap_mask = pdev->magma_vram_vis_heap_mask;
               cache_mode = anv_magma_pick_cache_mode(pdev->magma_vram_cache_modes,
                                                      alloc_flags, false, true);
            }
         } else {
            heap_mask = pdev->magma_vram_invis_heap_mask ?
                        pdev->magma_vram_invis_heap_mask :
                        pdev->magma_vram_vis_heap_mask;
            cache_mode = MAGMA_CACHE_MODE_NONE;
         }
      }
   } else {
      heap_mask = pdev->magma_sysmem_heap_mask;
      cache_mode = anv_magma_pick_cache_mode(pdev->magma_sysmem_cache_modes,
                                             alloc_flags,
                                             device->info->has_llc,
                                             !(alloc_flags & ANV_BO_ALLOC_PROTECTED));
   }

   struct magma_create_buffer_info info = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_CREATE_BUFFER_INFO,
         .size = sizeof(info),
         .p_next = NULL,
      },
      .size = aligned_size,
      .alignment = device->info->mem_alignment,
      .heap_mask = heap_mask,
      .cache_mode = cache_mode,
      .flags = buf_flags,
      .vendor_flags = 0,
   };

   magma_buffer_t magma_buf = NULL;
   if (device->magma && device->magma->device) {
      magma_status_t status = magma_device_create_buffer(device->magma->device, &info, &magma_buf);
      if (status != MAGMA_STATUS_SUCCESS)
         return 0;
   }

   uint32_t gem_handle = anv_magma_register_buffer(device, magma_buf);
   if (!gem_handle) {
      if (magma_buf)
         magma_buffer_release(&magma_buf);
      return 0;
   }

   *actual_size = aligned_size;
   return gem_handle;
}

static uint32_t
magma_gem_create_userptr(struct anv_device *device, void *mem, uint64_t size)
{
   return 0;
}

static void
magma_gem_close(struct anv_device *device, struct anv_bo *bo)
{
   if (bo->from_host_ptr || !bo->gem_handle)
      return;

   magma_buffer_t magma_buf = anv_magma_get_buffer(device, bo->gem_handle);
   magma_unregister_buffer(device, bo->gem_handle);
   magma_buffer_release(&magma_buf);
}

#ifndef MAP_FAILED
#define MAP_FAILED ((void *)(intptr_t)-1)
#endif

static void *
magma_gem_mmap(struct anv_device *device, struct anv_bo *bo, uint64_t offset,
               uint64_t size, void *placed_addr)
{
   if (!device->magma || bo->gem_handle == 0)
      return MAP_FAILED;

#if DETECT_OS_LINUX
   if (placed_addr != NULL)
      return anv_magma_linux_gem_mmap_placed(device, bo, offset, size, placed_addr);
#endif

   simple_mtx_lock(&device->magma->bo_mutex);
   if (bo->gem_handle >= device->magma->buffers_capacity ||
       !device->magma->buffers[bo->gem_handle].buffer) {
      simple_mtx_unlock(&device->magma->bo_mutex);
      return MAP_FAILED;
   }

   struct anv_magma_buffer *entry = &device->magma->buffers[bo->gem_handle];
   if (entry->map_count == 0) {
      struct magma_mapping mapping = { 0 };
      if (magma_buffer_map(entry->buffer, &mapping) != MAGMA_STATUS_SUCCESS ||
          !mapping.ptr) {
         simple_mtx_unlock(&device->magma->bo_mutex);
         return MAP_FAILED;
      }
      entry->map_ptr = mapping.ptr;
      entry->map_size = mapping.size;
   }

   entry->map_count++;
   void *ret = (void *)((uintptr_t)entry->map_ptr + offset);
   simple_mtx_unlock(&device->magma->bo_mutex);
   return ret;
}

static VkResult
magma_bo_unmap(struct anv_device *device, struct anv_bo *bo,
               void *map, size_t map_size, bool replace)
{
   if (!device->magma || bo->gem_handle == 0)
      return VK_SUCCESS;

   simple_mtx_lock(&device->magma->bo_mutex);
   if (bo->gem_handle >= device->magma->buffers_capacity ||
       !device->magma->buffers[bo->gem_handle].buffer) {
      simple_mtx_unlock(&device->magma->bo_mutex);
      return VK_SUCCESS;
   }

   struct anv_magma_buffer *entry = &device->magma->buffers[bo->gem_handle];
#if DETECT_OS_LINUX
   uintptr_t map_addr = (uintptr_t)map;
   uintptr_t base_addr = (uintptr_t)entry->map_ptr;
   bool is_shared_map = entry->map_ptr != NULL &&
                        map_addr >= base_addr &&
                        map_addr < base_addr + entry->map_size;

   if (replace || !is_shared_map) {
      simple_mtx_unlock(&device->magma->bo_mutex);
      return anv_linux_bo_unmap(device, bo, map, map_size, replace);
   }
#endif

   if (entry->map_count > 0) {
      entry->map_count--;
      if (entry->map_count == 0) {
         magma_buffer_unmap(entry->buffer);
         entry->map_ptr = NULL;
         entry->map_size = 0;
      }
   }
   simple_mtx_unlock(&device->magma->bo_mutex);
   return VK_SUCCESS;
}

union anv_magma_submit_bind_ext {
   struct magma_structure_type_header header;
   struct magma_submit_map_buffer_info map;
   struct magma_submit_unmap_buffer_info unmap;
};

static VkResult
magma_vm_bind(struct anv_device *device, struct anv_sparse_submission *submit,
              enum anv_vm_bind_flags flags)
{
   if (!device->magma || !device->magma->address_space)
      return VK_SUCCESS;

   magma_queue_t bind_queue = submit->queue ?
      (submit->queue->magma_bind_queue ? submit->queue->magma_bind_queue : submit->queue->magma_queue) :
      device->magma->bind_queue;
   const bool use_direct_map = !bind_queue;

   uint32_t max_exts = 0;
   for (uint32_t i = 0; i < submit->binds_len; i++) {
      struct anv_vm_bind *bind = &submit->binds[i];
      if (bind->op == ANV_VM_UNBIND_ALL && bind->bo && bind->bo->gem_handle > 0) {
         max_exts += 1;
         simple_mtx_lock(&device->magma->bo_mutex);
         if (bind->bo->gem_handle < device->magma->buffers_capacity)
            max_exts += device->magma->buffers[bind->bo->gem_handle].vmas_count;
         simple_mtx_unlock(&device->magma->bo_mutex);
      } else {
         max_exts += 1;
      }
   }

   STACK_ARRAY(union anv_magma_submit_bind_ext, bind_exts, max_exts);
   if (max_exts > 0 && !bind_exts)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   uint32_t ext_count = 0;
   for (uint32_t i = 0; i < submit->binds_len; i++) {
      struct anv_vm_bind *bind = &submit->binds[i];
      uint64_t gpu_va = intel_uncanonical_address(device->info, bind->address);
      if (bind->op == ANV_VM_BIND) {
         if (bind->bo) {
            struct anv_bo *real_bo = anv_bo_get_real(bind->bo);
            uint64_t obj_offset =
               (bind->bo->offset - real_bo->offset) + bind->bo_offset;
            magma_buffer_t magma_buf = anv_magma_get_buffer(device, real_bo->gem_handle);
            if (magma_buf) {
               bind_exts[ext_count++].map = (struct magma_submit_map_buffer_info) {
                  .header = {
                     .s_type = MAGMA_STRUCTURE_TYPE_SUBMIT_MAP_BUFFER_INFO,
                     .size = sizeof(struct magma_submit_map_buffer_info),
                     .p_next = NULL,
                  },
                  .buffer = magma_buf,
                  .buffer_offset = obj_offset,
                  .gpu_va = gpu_va,
                  .size = bind->size,
                  .flags = MAGMA_GPU_MAP_FLAGS_READ | MAGMA_GPU_MAP_FLAGS_WRITE |
                           MAGMA_GPU_MAP_FLAGS_EXECUTE,
               };
               if (gpu_va != intel_uncanonical_address(device->info, real_bo->offset))
                  magma_buffer_add_sparse_vma(device, real_bo->gem_handle,
                                              gpu_va, bind->size);
            }
         } else if (bind->size > 0) {
            bind_exts[ext_count++].unmap = (struct magma_submit_unmap_buffer_info) {
               .header = {
                  .s_type = MAGMA_STRUCTURE_TYPE_SUBMIT_UNMAP_BUFFER_INFO,
                  .size = sizeof(struct magma_submit_unmap_buffer_info),
                  .p_next = NULL,
               },
               .gpu_va = gpu_va,
               .size = bind->size,
            };
         }
      } else if (bind->op == ANV_VM_UNBIND) {
         if (bind->bo) {
            struct anv_bo *real_bo = anv_bo_get_real(bind->bo);
            magma_buffer_remove_sparse_vma(device, real_bo->gem_handle,
                                           gpu_va, bind->size);
         }
         bind_exts[ext_count++].unmap = (struct magma_submit_unmap_buffer_info) {
            .header = {
               .s_type = MAGMA_STRUCTURE_TYPE_SUBMIT_UNMAP_BUFFER_INFO,
               .size = sizeof(struct magma_submit_unmap_buffer_info),
               .p_next = NULL,
            },
            .gpu_va = gpu_va,
            .size = bind->size,
         };
      } else if (bind->op == ANV_VM_UNBIND_ALL) {
         if (bind->bo) {
            uint64_t bo_va = intel_uncanonical_address(device->info, bind->bo->offset);
            if (bo_va != 0 && bind->bo->actual_size > 0) {
               bind_exts[ext_count++].unmap = (struct magma_submit_unmap_buffer_info) {
                  .header = {
                     .s_type = MAGMA_STRUCTURE_TYPE_SUBMIT_UNMAP_BUFFER_INFO,
                     .size = sizeof(struct magma_submit_unmap_buffer_info),
                     .p_next = NULL,
                  },
                  .gpu_va = bo_va,
                  .size = bind->bo->actual_size,
               };
            }
            if (bind->bo->gem_handle > 0) {
               simple_mtx_lock(&device->magma->bo_mutex);
               if (bind->bo->gem_handle < device->magma->buffers_capacity) {
                  struct anv_magma_buffer *entry =
                     &device->magma->buffers[bind->bo->gem_handle];
                  for (uint32_t v = 0; v < entry->vmas_count && ext_count < max_exts; v++) {
                     bind_exts[ext_count++].unmap = (struct magma_submit_unmap_buffer_info) {
                        .header = {
                           .s_type = MAGMA_STRUCTURE_TYPE_SUBMIT_UNMAP_BUFFER_INFO,
                           .size = sizeof(struct magma_submit_unmap_buffer_info),
                           .p_next = NULL,
                        },
                        .gpu_va = entry->vmas[v].gpu_va,
                        .size = entry->vmas[v].size,
                     };
                  }
                  entry->vmas_count = 0;
               }
               simple_mtx_unlock(&device->magma->bo_mutex);
            }
         }
      }
   }

   if (use_direct_map) {
      for (uint32_t i = 0; i < ext_count; i++) {
         magma_status_t status;
         if (bind_exts[i].header.s_type == MAGMA_STRUCTURE_TYPE_SUBMIT_MAP_BUFFER_INFO) {
            status = magma_address_space_map_buffer(device->magma->address_space,
                                                    bind_exts[i].map.buffer,
                                                    bind_exts[i].map.buffer_offset,
                                                    bind_exts[i].map.gpu_va,
                                                    bind_exts[i].map.size,
                                                    bind_exts[i].map.flags);
         } else {
            status = magma_address_space_unmap_buffer(device->magma->address_space,
                                                      bind_exts[i].unmap.gpu_va,
                                                      bind_exts[i].unmap.size);
         }
         if (status != MAGMA_STATUS_SUCCESS) {
            STACK_ARRAY_FINISH(bind_exts);
            return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                             "magma_address_space_{map,unmap}_buffer failed: %d", status);
         }
      }
      STACK_ARRAY_FINISH(bind_exts);
      ANV_RMV(vm_binds, device, submit->binds, submit->binds_len);
      return VK_SUCCESS;
   }

   for (uint32_t i = 0; i + 1 < ext_count; i++)
      bind_exts[i].header.p_next = &bind_exts[i + 1].header;

   if (ext_count > 0 || submit->wait_count > 0 || submit->signal_count > 0) {
      const uint32_t max_waits = submit->wait_count;
      const uint32_t max_signals = submit->signal_count + 2;
      STACK_ARRAY(magma_semaphore_t, wait_sems, max_waits);
      STACK_ARRAY(uint64_t, wait_pts, max_waits);
      STACK_ARRAY(magma_semaphore_t, sig_sems, max_signals);
      STACK_ARRAY(uint64_t, sig_pts, max_signals);

      struct magma_submit_info submit_info = {
         .header = {
            .s_type = MAGMA_STRUCTURE_TYPE_SUBMIT_INFO,
            .size = sizeof(submit_info),
            .p_next = ext_count > 0 ? &bind_exts[0].header : NULL,
         },
         .flags = 0,
         .sync_info = {
            .header = {
               .s_type = MAGMA_STRUCTURE_TYPE_SUBMIT_SYNC_INFO,
               .size = sizeof(struct magma_submit_sync_info),
               .p_next = NULL,
            },
            .wait_semaphores = wait_sems,
            .wait_points = wait_pts,
            .signal_semaphores = sig_sems,
            .signal_points = sig_pts,
         },
      };

      for (uint32_t i = 0; i < submit->wait_count; i++)
         anv_magma_submit_add_sync(&submit_info.sync_info, submit->waits[i].sync, submit->waits[i].wait_value, false);

      for (uint32_t i = 0; i < submit->signal_count; i++)
         anv_magma_submit_add_sync(&submit_info.sync_info, submit->signals[i].sync, submit->signals[i].signal_value, true);

      const bool signal_device_timeline =
         (flags & ANV_VM_BIND_FLAG_SIGNAL_BIND_TIMELINE) &&
         device->magma && device->magma->bind_timeline_sync;
      struct anv_magma_bind_timeline *queue_bt =
         submit->queue ? anv_magma_get_queue_bind_timeline(submit->queue) : NULL;
      const bool signal_queue_timeline = queue_bt && queue_bt->sync;

      if (signal_device_timeline) {
         simple_mtx_lock(&device->bind_timeline.mutex);
         uint64_t point = ++device->bind_timeline.point;
         anv_magma_submit_add_raw_sync(&submit_info.sync_info,
                                       device->magma->bind_timeline_sync,
                                       point, true);
      }
      if (signal_queue_timeline) {
         simple_mtx_lock(&queue_bt->mutex);
         uint64_t point = ++queue_bt->point;
         anv_magma_submit_add_raw_sync(&submit_info.sync_info,
                                       queue_bt->sync,
                                       point, true);
      }

      magma_status_t status = magma_queue_submit(bind_queue, &submit_info);

      if (signal_queue_timeline)
         simple_mtx_unlock(&queue_bt->mutex);
      if (signal_device_timeline)
         simple_mtx_unlock(&device->bind_timeline.mutex);

      STACK_ARRAY_FINISH(sig_pts);
      STACK_ARRAY_FINISH(sig_sems);
      STACK_ARRAY_FINISH(wait_pts);
      STACK_ARRAY_FINISH(wait_sems);

      if (status != MAGMA_STATUS_SUCCESS) {
         STACK_ARRAY_FINISH(bind_exts);
         if (submit->queue)
            return anv_queue_set_lost(submit->queue, EIO, "magma_queue_submit on bind queue failed: %d", status);
         return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "magma_queue_submit for vm_bind failed: %d", status);
      }
   }

   STACK_ARRAY_FINISH(bind_exts);

   ANV_RMV(vm_binds, device, submit->binds, submit->binds_len);

   return VK_SUCCESS;
}

static VkResult
magma_vm_bind_bo(struct anv_device *device, struct anv_bo *bo)
{
   struct anv_vm_bind bind = {
      .bo = bo,
      .address = bo->offset,
      .bo_offset = 0,
      .size = bo->actual_size,
      .op = ANV_VM_BIND,
   };
   struct anv_sparse_submission submit = {
      .queue = NULL,
      .binds = &bind,
      .binds_len = 1,
      .binds_capacity = 1,
      .wait_count = 0,
      .signal_count = 0,
   };
   return magma_vm_bind(device, &submit, ANV_VM_BIND_FLAG_SIGNAL_BIND_TIMELINE);
}

static VkResult
magma_vm_unbind_bo(struct anv_device *device, struct anv_bo *bo)
{
   struct anv_vm_bind bind;
   if (bo->alloc_flags & ANV_BO_ALLOC_NULL_INITIALIZED_HEAP) {
      bind = (struct anv_vm_bind) {
         .address = bo->offset,
         .size = bo->actual_size,
         .op = ANV_VM_BIND,
      };
   } else if (bo->from_host_ptr) {
      bind = (struct anv_vm_bind) {
         .bo = bo,
         .address = bo->offset,
         .size = bo->actual_size,
         .op = ANV_VM_UNBIND,
      };
   } else {
      bind = (struct anv_vm_bind) {
         .bo = bo,
         .op = ANV_VM_UNBIND_ALL,
      };
   }
   struct anv_sparse_submission submit = {
      .queue = NULL,
      .binds = &bind,
      .binds_len = 1,
      .binds_capacity = 1,
      .wait_count = 0,
      .signal_count = 0,
   };
   return magma_vm_bind(device, &submit, ANV_VM_BIND_FLAG_SIGNAL_BIND_TIMELINE);
}

static uint32_t
magma_bo_alloc_flags_to_bo_flags(struct anv_device *device,
                                 enum anv_bo_alloc_flags alloc_flags)
{
   return 0;
}

static VkResult
magma_import_bo_alloc_flags_to_bo_flags(struct anv_device *device,
                                        struct anv_bo *bo,
                                        enum anv_bo_alloc_flags alloc_flags,
                                        uint32_t *bo_flags)
{
   *bo_flags = magma_bo_alloc_flags_to_bo_flags(device, alloc_flags);
   return VK_SUCCESS;
}

#if !DETECT_OS_LINUX
static void
anv_magma_physical_device_init_fd(struct anv_physical_device *device,
                                  const char *primary_path,
                                  const char *path,
                                  int fd)
{
}

static void
anv_magma_physical_device_finish_fd(struct anv_physical_device *device)
{
}
#endif

static bool
anv_magma_update_memory_info(struct intel_device_info *devinfo, int fd)
{
   return false;
}

static VkResult
anv_magma_device_open(struct anv_device *device,
                      const struct anv_physical_device *physical_device)
{
   device->fd = -1;
   return VK_SUCCESS;
}

static void
anv_magma_device_close(struct anv_device *device)
{
}

static bool
anv_magma_read_render_timestamp(int fd, enum intel_kmd_type kmd_type,
                                uint64_t *timestamp)
{
   return false;
}

static bool
anv_magma_read_correlate_cpu_gpu_timestamp(int fd,
                                           enum intel_kmd_type kmd_type,
                                           enum intel_engine_class engine_class,
                                           uint16_t engine_instance,
                                           int cpu_clock_id,
                                           uint64_t *cpu_timestamp,
                                           uint64_t *gpu_timestamp,
                                           uint64_t *cpu_delta_timestamp)
{
   return false;
}

static uint32_t
anv_magma_queue_get_exec_id(struct anv_queue *queue)
{
   return 0;
}

static bool
anv_mod_list_contains(const VkImageDrmFormatModifierListCreateInfoEXT *mod_list,
                      uint64_t modifier)
{
   if (!mod_list)
      return true;
   for (uint32_t i = 0; i < mod_list->drmFormatModifierCount; i++) {
      if (mod_list->pDrmFormatModifiers[i] == modifier)
         return true;
   }
   return false;
}

VkResult
anv_magma_alloc_dedicated_image(
   struct anv_device *device,
   struct anv_image *image,
   const VkImageCreateInfo *pCreateInfo,
   VkImageDrmFormatModifierExplicitCreateInfoEXT *explicit_layout_out,
   VkSubresourceLayout *plane_layouts_out,
   bool *allocated_out)
{
   *allocated_out = false;

   if (!device->physical->magma_dedicated_image_alloc ||
       !device->magma || !device->magma->device)
      return VK_SUCCESS;

   if (pCreateInfo->imageType != VK_IMAGE_TYPE_2D ||
       pCreateInfo->mipLevels != 1 ||
       pCreateInfo->arrayLayers != 1 ||
       pCreateInfo->samples != VK_SAMPLE_COUNT_1_BIT ||
       (pCreateInfo->flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT))
      return VK_SUCCESS;

   const VkExternalMemoryImageCreateInfo *ext_info =
      vk_find_struct_const(pCreateInfo->pNext, EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
   const struct wsi_image_create_info *wsi_info =
      vk_find_struct_const(pCreateInfo->pNext, WSI_IMAGE_CREATE_INFO_MESA);
   const VkImageDrmFormatModifierExplicitCreateInfoEXT *mod_explicit =
      vk_find_struct_const(pCreateInfo->pNext,
                           IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT);
   const VkImageDrmFormatModifierListCreateInfoEXT *mod_list =
      vk_find_struct_const(pCreateInfo->pNext,
                           IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT);

   if (mod_explicit)
      return VK_SUCCESS;
   if (ext_info &&
       (ext_info->handleTypes &
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID))
      return VK_SUCCESS;

   const bool is_external =
      ext_info &&
      (ext_info->handleTypes &
       (VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT |
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT));
   if (!wsi_info && !is_external)
      return VK_SUCCESS;

   uint32_t drm_format = vk_magma_format_to_drm_format(pCreateInfo->format);
   if (drm_format == DRM_FORMAT_INVALID)
      return VK_SUCCESS;

   const bool mod_allows_linear =
      anv_mod_list_contains(mod_list, DRM_FORMAT_MOD_LINEAR);
   bool mod_only_linear = false;
   if (mod_list) {
      mod_only_linear = mod_allows_linear;
      for (uint32_t i = 0; i < mod_list->drmFormatModifierCount; i++) {
         if (mod_list->pDrmFormatModifiers[i] != DRM_FORMAT_MOD_LINEAR) {
            mod_only_linear = false;
            break;
         }
      }
   }

   bool force_linear =
      pCreateInfo->tiling == VK_IMAGE_TILING_LINEAR ||
      (wsi_info && wsi_info->scanout) ||
      mod_only_linear ||
      (pCreateInfo->usage & VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT) != 0;

   if (force_linear && !mod_allows_linear)
      return VK_SUCCESS;

   magma_image_usage_flags_t usage = 0;
   if (pCreateInfo->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                             VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                             VK_IMAGE_USAGE_STORAGE_BIT))
      usage |= MAGMA_IMAGE_USAGE_FLAGS_RENDER;
   if (pCreateInfo->usage & (VK_IMAGE_USAGE_SAMPLED_BIT |
                             VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                             VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
      usage |= MAGMA_IMAGE_USAGE_FLAGS_SAMPLED;
   if (!wsi_info &&
       (usage & (MAGMA_IMAGE_USAGE_FLAGS_RENDER |
                 MAGMA_IMAGE_USAGE_FLAGS_SAMPLED)) == 0)
      usage |= MAGMA_IMAGE_USAGE_FLAGS_SAMPLED;

   bool try_linear = force_linear;
   for (int attempt = 0; attempt < 2; attempt++) {
      magma_image_usage_flags_t req_usage = usage;
      if (try_linear)
         req_usage |= MAGMA_IMAGE_USAGE_FLAGS_LINEAR;

      struct magma_image_create_info img_create = {
         .header = {
            .s_type = MAGMA_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .size = sizeof(img_create),
            .p_next = NULL,
         },
         .width = pCreateInfo->extent.width,
         .height = pCreateInfo->extent.height,
         .layers = pCreateInfo->arrayLayers,
         .drm_format = drm_format,
         .usage = req_usage,
         .modifier = 0,
      };
      struct magma_create_buffer_info create_info = {
         .header = {
            .s_type = MAGMA_STRUCTURE_TYPE_CREATE_BUFFER_INFO,
            .size = sizeof(create_info),
            .p_next = &img_create,
         },
         .size = 0,
         .alignment = 0,
         .heap_mask = 0,
         .cache_mode = MAGMA_CACHE_MODE_NONE,
         .flags = MAGMA_BUFFER_FLAG_EXTERNAL |
            (wsi_info ? MAGMA_BUFFER_FLAG_SCANOUT : 0u) |
            ((pCreateInfo->flags & VK_IMAGE_CREATE_PROTECTED_BIT) ?
             MAGMA_BUFFER_FLAG_PROTECTED : 0u),
         .vendor_flags = 0,
      };

      magma_buffer_t magma_buf = NULL;
      magma_status_t status = magma_device_create_buffer(
         device->magma->device, &create_info, &magma_buf);
      if (status == MAGMA_STATUS_UNIMPLEMENTED)
         return VK_SUCCESS;
      if (status != MAGMA_STATUS_SUCCESS || !magma_buf)
         return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "magma_device_create_buffer (image) failed: %d",
                          status);

      struct magma_image_properties img_props = {
         .header = {
            .s_type = MAGMA_STRUCTURE_TYPE_IMAGE_PROPERTIES,
            .size = sizeof(img_props),
            .p_next = NULL,
         },
      };
      struct magma_buffer_properties buf_props = {
         .header = {
            .s_type = MAGMA_STRUCTURE_TYPE_BUFFER_PROPERTIES,
            .size = sizeof(buf_props),
            .p_next = &img_props,
         },
      };
      status = magma_buffer_get_properties(magma_buf, &buf_props);
      if (status != MAGMA_STATUS_SUCCESS) {
         magma_buffer_release(&magma_buf);
         return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "magma_buffer_get_properties failed: %d", status);
      }

      const struct isl_drm_modifier_info *isl_mod =
         isl_drm_modifier_get_info(img_props.modifier);
      bool valid_mod =
         isl_mod != NULL &&
         isl_drm_modifier_get_score(device->info, img_props.modifier) > 0 &&
         anv_mod_list_contains(mod_list, img_props.modifier) &&
         (!force_linear || img_props.modifier == DRM_FORMAT_MOD_LINEAR);
      if (valid_mod && pCreateInfo->tiling != VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT &&
          isl_drm_modifier_has_aux(img_props.modifier))
         valid_mod = false;

      uint32_t expected_planes = valid_mod ?
         isl_drm_modifier_get_plane_count(device->info, img_props.modifier, 1) : 0;
      const bool valid_layout =
         valid_mod &&
         buf_props.size > 0 &&
         img_props.num_planes == expected_planes &&
         img_props.num_planes <= ISL_MODIFIER_MAX_PLANES &&
         img_props.strides[0] > 0;

      if (!valid_layout) {
         magma_buffer_release(&magma_buf);
         if (!try_linear && mod_allows_linear) {
            try_linear = true;
            continue;
         }
         return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "host image alloc returned incompatible layout "
                          "(mod=0x%" PRIx64 ", planes=%u, size=%" PRIu64 ")",
                          img_props.modifier, img_props.num_planes, buf_props.size);
      }

      memset(plane_layouts_out, 0,
             sizeof(*plane_layouts_out) * ISL_MODIFIER_MAX_PLANES);
      for (uint32_t p = 0; p < img_props.num_planes; p++) {
         plane_layouts_out[p].offset = img_props.offsets[p];
         plane_layouts_out[p].rowPitch = img_props.strides[p];
         plane_layouts_out[p].size = buf_props.size;
      }

      *explicit_layout_out = (VkImageDrmFormatModifierExplicitCreateInfoEXT) {
         .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
         .pNext = NULL,
         .drmFormatModifier = img_props.modifier,
         .drmFormatModifierPlaneCount = img_props.num_planes,
         .pPlaneLayouts = plane_layouts_out,
      };

      image->magma_dedicated_buf = magma_buf;
      image->magma_dedicated_size = buf_props.size;
      image->magma_dedicated_cache_mode = buf_props.cache_mode;
      *allocated_out = true;
      return VK_SUCCESS;
   }

   return VK_SUCCESS;
}

void
anv_magma_release_dedicated_image(struct anv_image *image)
{
   if (image->magma_dedicated_buf) {
      magma_buffer_release(&image->magma_dedicated_buf);
      image->magma_dedicated_buf = NULL;
      image->magma_dedicated_size = 0;
      image->magma_dedicated_cache_mode = 0;
   }
}

VkResult
anv_magma_adopt_dedicated_bo(struct anv_device *device,
                             struct anv_image *image,
                             enum anv_bo_alloc_flags alloc_flags,
                             uint64_t client_address,
                             struct anv_bo **bo_out)
{
   magma_buffer_t magma_buf = image->magma_dedicated_buf;
   if (!magma_buf)
      return vk_error(device, VK_ERROR_OUT_OF_DEVICE_MEMORY);

   uint32_t gem_handle = anv_magma_register_buffer(device, magma_buf);
   if (gem_handle == 0)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   /* Ownership of magma_buf now belongs to gem_handle (closed on failure). */
   image->magma_dedicated_buf = NULL;

   uint64_t size = align64(image->magma_dedicated_size, 4096);
   uint32_t alignment =
      anv_bo_vma_calc_alignment_requirement(device, alloc_flags, size);
   struct anv_bo new_bo = {
      .name = "dedicated-image",
      .gem_handle = gem_handle,
      .refcount = 1,
      .offset = -1,
      .size = size,
      .actual_size = size,
      .flags = device->kmd_backend->bo_alloc_flags_to_bo_flags(device, alloc_flags),
      .alloc_flags = alloc_flags,
   };

   VkResult result = anv_bo_vma_alloc_or_close(device, &new_bo, alloc_flags,
                                               client_address, alignment);
   if (result != VK_SUCCESS)
      return result;

   result = device->kmd_backend->vm_bind_bo(device, &new_bo);
   if (result != VK_SUCCESS) {
      anv_bo_vma_free(device, &new_bo);
      device->kmd_backend->gem_close(device, &new_bo);
      return result;
   }

   struct anv_bo *bo = anv_device_lookup_bo(device, new_bo.gem_handle);
   *bo = new_bo;
   *bo_out = bo;

   ANV_RMV(bo_allocate, device, bo);
   return VK_SUCCESS;
}

#if DETECT_OS_FUCHSIA
VkResult
anv_magma_import_fuchsia_vmo(struct anv_device *device,
                             uint32_t vmo_handle,
                             uint64_t alloc_size,
                             enum anv_bo_alloc_flags alloc_flags,
                             bool is_cache_coherent,
                             uint64_t client_address,
                             struct anv_bo **bo_out)
{
   if (!device->magma || !device->magma->device || vmo_handle == ZX_HANDLE_INVALID)
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   uint64_t vmo_size = 0;
   zx_status_t zx_status = zx_vmo_get_size(vmo_handle, &vmo_size);
   if (zx_status != ZX_OK || vmo_size < alloc_size) {
      zx_handle_close(vmo_handle);
      return vk_errorf(device, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                       "Invalid Fuchsia VMO (status=%d, vmo_size=%" PRIu64 ", alloc_size=%" PRIu64 ")",
                       zx_status, vmo_size, alloc_size);
   }

   const struct anv_physical_device *pdev = device->physical;
   uint32_t heap_mask = pdev->magma_sysmem_heap_mask;
   if (heap_mask == 0)
      heap_mask = pdev->magma_vram_vis_heap_mask;

   magma_cache_mode_t cache_mode =
      is_cache_coherent ? MAGMA_CACHE_MODE_WRITE_BACK_COHERENT
                        : MAGMA_CACHE_MODE_WRITE_COMBINING;

   struct magma_import_handle_info import_info = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_IMPORT_HANDLE_INFO,
         .size = sizeof(import_info),
         .p_next = NULL,
      },
      .handle = {
         .os_handle = (int64_t)vmo_handle,
         .handle_type = MAGMA_HANDLE_TYPE_MEM_ZIRCON,
      },
   };
   struct magma_create_buffer_info info = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_CREATE_BUFFER_INFO,
         .size = sizeof(info),
         .p_next = &import_info,
      },
      .size = vmo_size,
      .alignment = device->info->mem_alignment,
      .heap_mask = heap_mask,
      .cache_mode = cache_mode,
      .flags = MAGMA_BUFFER_FLAG_EXTERNAL,
      .vendor_flags = 0,
   };

   magma_buffer_t magma_buf = NULL;
   magma_status_t status = magma_device_create_buffer(device->magma->device,
                                                      &info,
                                                      &magma_buf);
   if (status != MAGMA_STATUS_SUCCESS || !magma_buf)
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   uint32_t gem_handle = anv_magma_register_buffer(device, magma_buf);
   if (gem_handle == 0) {
      magma_buffer_release(&magma_buf);
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   uint64_t size = align64(vmo_size, 4096);
   uint32_t alignment =
      anv_bo_vma_calc_alignment_requirement(device, alloc_flags, size);
   struct anv_bo new_bo = {
      .name = "fuchsia-vmo-import",
      .gem_handle = gem_handle,
      .refcount = 1,
      .offset = -1,
      .size = size,
      .actual_size = size,
      .alloc_flags = alloc_flags,
   };

   VkResult result = device->kmd_backend->import_bo_alloc_flags_to_bo_flags(
      device, &new_bo, alloc_flags, &new_bo.flags);
   if (result != VK_SUCCESS) {
      device->kmd_backend->gem_close(device, &new_bo);
      return result;
   }

   result = anv_bo_vma_alloc_or_close(device, &new_bo, alloc_flags,
                                      client_address, alignment);
   if (result != VK_SUCCESS)
      return result;

   result = device->kmd_backend->vm_bind_bo(device, &new_bo);
   if (result != VK_SUCCESS) {
      anv_bo_vma_free(device, &new_bo);
      device->kmd_backend->gem_close(device, &new_bo);
      return result;
   }

   struct anv_bo *bo = anv_device_lookup_bo(device, new_bo.gem_handle);
   *bo = new_bo;
   *bo_out = bo;

   ANV_RMV(bo_allocate, device, bo);
   return VK_SUCCESS;
}

#ifdef VK_USE_PLATFORM_FUCHSIA
VkResult
anv_GetMemoryZirconHandleFUCHSIA(
   VkDevice vk_device,
   const VkMemoryGetZirconHandleInfoFUCHSIA *pGetZirconHandleInfo,
   zx_handle_t *pZirconHandle)
{
   ANV_FROM_HANDLE(anv_device, device, vk_device);
   ANV_FROM_HANDLE(anv_device_memory, memory, pGetZirconHandleInfo->memory);

   assert(pGetZirconHandleInfo->sType ==
          VK_STRUCTURE_TYPE_MEMORY_GET_ZIRCON_HANDLE_INFO_FUCHSIA);
   assert(pGetZirconHandleInfo->handleType ==
          VK_EXTERNAL_MEMORY_HANDLE_TYPE_ZIRCON_VMO_BIT_FUCHSIA);

   if (!device->magma || !memory->bo || memory->bo->gem_handle == 0)
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   magma_buffer_t magma_buf = anv_magma_get_buffer(device, memory->bo->gem_handle);
   if (!magma_buf)
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   struct magma_handle handle = { 0 };
   magma_status_t status = magma_buffer_export(magma_buf, &handle);
   zx_handle_t zx_h = (zx_handle_t)handle.os_handle;
   if (status != MAGMA_STATUS_SUCCESS || zx_h == ZX_HANDLE_INVALID)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);

   *pZirconHandle = zx_h;
   return VK_SUCCESS;
}

VkResult
anv_GetMemoryZirconHandlePropertiesFUCHSIA(
   VkDevice vk_device,
   VkExternalMemoryHandleTypeFlagBits handleType,
   zx_handle_t zirconHandle,
   VkMemoryZirconHandlePropertiesFUCHSIA *pMemoryZirconHandleProperties)
{
   ANV_FROM_HANDLE(anv_device, device, vk_device);

   assert(handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_ZIRCON_VMO_BIT_FUCHSIA);
   assert(pMemoryZirconHandleProperties->sType ==
          VK_STRUCTURE_TYPE_MEMORY_ZIRCON_HANDLE_PROPERTIES_FUCHSIA);

   zx_info_handle_basic_t handle_info;
   zx_status_t status = zx_object_get_info(zirconHandle, ZX_INFO_HANDLE_BASIC,
                                           &handle_info, sizeof(handle_info),
                                           NULL, NULL);
   if (status != ZX_OK)
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   const uint32_t needed_rights = ZX_RIGHT_MAP | ZX_RIGHT_READ | ZX_RIGHT_WRITE;
   if ((handle_info.rights & needed_rights) != needed_rights) {
      pMemoryZirconHandleProperties->memoryTypeBits = 0;
   } else {
      struct anv_physical_device *pdevice = device->physical;
      pMemoryZirconHandleProperties->memoryTypeBits =
         (1u << pdevice->memory.type_count) - 1;
   }

   return VK_SUCCESS;
}
#endif
#endif

const struct anv_kmd_backend *
anv_magma_kmd_backend_get(void)
{
   static const struct anv_kmd_backend magma_backend = {
      .gem_create = magma_gem_create,
      .gem_create_userptr = magma_gem_create_userptr,
      .gem_close = magma_gem_close,
      .gem_mmap = magma_gem_mmap,
      .bo_unmap = magma_bo_unmap,
      .vm_bind = magma_vm_bind,
      .vm_bind_bo = magma_vm_bind_bo,
      .vm_unbind_bo = magma_vm_unbind_bo,
      .queue_exec_locked = anv_magma_queue_exec_locked,
      .queue_exec_async = anv_magma_queue_exec_async,
      .queue_get_exec_id = anv_magma_queue_get_exec_id,
      .bo_alloc_flags_to_bo_flags = magma_bo_alloc_flags_to_bo_flags,
      .import_bo_alloc_flags_to_bo_flags = magma_import_bo_alloc_flags_to_bo_flags,
#if DETECT_OS_LINUX
      .physical_device_init_fd = anv_magma_linux_physical_device_init_fd,
      .physical_device_finish_fd = anv_magma_linux_physical_device_finish_fd,
#else
      .physical_device_init_fd = anv_magma_physical_device_init_fd,
      .physical_device_finish_fd = anv_magma_physical_device_finish_fd,
#endif
      .physical_device_get_parameters = anv_magma_physical_device_get_parameters,
      .physical_device_init_memory_types = anv_magma_physical_device_init_memory_types,
      .physical_device_init_sync = anv_magma_physical_device_init_sync,
      .device_open = anv_magma_device_open,
      .device_close = anv_magma_device_close,
      .device_setup_context_or_vm = anv_magma_device_setup_vm,
      .device_destroy_context_or_vm = anv_magma_device_destroy_vm,
      .device_check_status = anv_magma_device_check_status,
      .device_alloc_get_vm_faults = anv_magma_device_alloc_get_vm_faults,
      .create_engine = anv_magma_create_engine,
      .destroy_engine = anv_magma_destroy_engine,
      .update_memory_info = anv_magma_update_memory_info,
      .read_render_timestamp = anv_magma_read_render_timestamp,
      .read_correlate_cpu_gpu_timestamp = anv_magma_read_correlate_cpu_gpu_timestamp,
#if DETECT_OS_LINUX
      .linux_sys_driver_ops = &anv_magma_linux_sys_driver_ops,
#endif
   };
   return &magma_backend;
}

