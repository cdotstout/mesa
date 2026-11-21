/*
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * SPDX-License-Identifier: MIT
 *
 * based in part on anv driver which is:
 * Copyright © 2015 Intel Corporation
 */

#include "util/cache_ops.h"
#include "vk_debug_utils.h"

#include "tu_device.h"
#include "tu_knl.h"
#include "tu_linux.h"
#include "tu_queue.h"
#include "tu_rmv.h"

VkResult
tu_allocate_userspace_iova(struct tu_device *dev,
                           uint64_t size,
                           uint64_t align,
                           uint64_t client_iova,
                           enum tu_bo_alloc_flags flags,
                           uint64_t *iova)
{
   *iova = 0;

   if (flags & TU_BO_ALLOC_NO_32B_ROLLOVER)
      dev->vma.nospan_shift = 32;
   else
      dev->vma.nospan_shift = 0;

   if (flags & TU_BO_ALLOC_REPLAYABLE) {
      if (client_iova) {
         if (util_vma_heap_alloc_addr(&dev->vma, client_iova, size)) {
            *iova = client_iova;
         } else {
            return VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS;
         }
      } else {
         /* We have to separate replayable IOVAs from ordinary one in order to
          * for them not to clash. The easiest way to do this is to allocate
          * them from the other end of the address space.
          */
         dev->vma.alloc_high = true;
         *iova = util_vma_heap_alloc(&dev->vma, size, MAX2(os_page_size, align));
      }
   } else {
      dev->vma.alloc_high = false;
      *iova = util_vma_heap_alloc(&dev->vma, size, MAX2(os_page_size, align));
   }

   if (!*iova)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   return VK_SUCCESS;
}

VkResult
tu_bo_init_new_explicit_iova(struct tu_device *dev,
                             struct vk_object_base *base,
                             struct tu_bo **out_bo,
                             uint64_t size,
                             uint64_t align,
                             uint64_t client_iova,
                             VkMemoryPropertyFlags mem_property,
                             enum tu_bo_alloc_flags flags,
                             struct tu_sparse_vma *lazy_vma,
                             const char *name)
{
   MESA_TRACE_FUNC();
   struct tu_instance *instance = dev->physical_device->instance;

   size = align64(size, os_page_size);

   const VkMemoryPropertyFlags replace_flags_mask =
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
      VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

   const VkMemoryPropertyFlags replace_flags_match =
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

   if (dev->physical_device->preferred_uncached_as_cached_index >= 0 &&
      (mem_property & replace_flags_mask) == replace_flags_match) {
      /* Override the memory type if the requested type was uncached, only replacing
       * if the device supports cached-coherent memory type.
       */
      mem_property =
          dev->physical_device->memory.types[dev->physical_device->preferred_uncached_as_cached_index];
   }

   VkResult result =
      dev->instance->knl->bo_init(dev, base, out_bo, size, align, client_iova,
                                  mem_property, flags, lazy_vma, name);
   if (result != VK_SUCCESS)
      return result;

   if ((mem_property & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) &&
       !(mem_property & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
      (*out_bo)->cached_non_coherent = true;

   vk_address_binding_report(&instance->vk, base ? base : &dev->vk.base,
                             (*out_bo)->iova, (*out_bo)->size,
                             VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT);

   (*out_bo)->dump = flags & TU_BO_ALLOC_ALLOW_DUMP;

   if (!(*out_bo)->unique_id)
      (*out_bo)->unique_id = (*out_bo)->gem_handle;

   return VK_SUCCESS;
}

VkResult
tu_bo_init_dmabuf(struct tu_device *dev,
                  struct tu_bo **bo,
                  uint64_t size,
                  uint64_t align,
                  enum tu_bo_alloc_flags flags,
                  int fd)
{
   assert(!(flags & ~TU_BO_ALLOC_REPLAYABLE));
   size = align64(size, os_page_size);
   VkResult result = dev->instance->knl->bo_init_dmabuf(dev, bo, size, align, flags, fd);
   if (result != VK_SUCCESS)
      return result;

   /* If we have non-coherent cached memory, then defensively assume that it
    * may need to be invalidated/flushed. If not, then we just have to assume
    * that whatever dma-buf producer didn't allocate it non-coherent cached
    * because we have no way of handling that.
    */
   if (dev->physical_device->has_cached_non_coherent_memory)
      (*bo)->cached_non_coherent = true;

   if (!(*bo)->unique_id)
      (*bo)->unique_id = (*bo)->gem_handle;

   return VK_SUCCESS;
}

int
tu_bo_export_dmabuf(struct tu_device *dev, struct tu_bo *bo)
{
   return dev->instance->knl->bo_export_dmabuf(dev, bo);
}

void
tu_bo_finish(struct tu_device *dev, struct tu_bo *bo)
{
   MESA_TRACE_FUNC();
   struct tu_instance *instance = dev->physical_device->instance;

   vk_address_binding_report(&instance->vk, bo->base ? bo->base : &dev->vk.base,
                             bo->iova, bo->size,
                             VK_DEVICE_ADDRESS_BINDING_TYPE_UNBIND_EXT);

   dev->instance->knl->bo_finish(dev, bo);
}

VkResult
tu_bo_map(struct tu_device *dev, struct tu_bo *bo, void *placed_addr)
{
   if (bo->map && (placed_addr == NULL || placed_addr == bo->map))
      return VK_SUCCESS;
   else if (bo->map)
      /* The BO is already mapped, but with a different address. */
      return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED, "Cannot remap BO to a different address");

   return dev->instance->knl->bo_map(dev, bo, placed_addr);
}

VkResult
tu_bo_unmap(struct tu_device *dev, struct tu_bo *bo, bool reserve)
{
   if (!bo->map || bo->never_unmap)
      return VK_SUCCESS;

   TU_RMV(bo_unmap, dev, bo);

   return dev->instance->knl->bo_unmap(dev, bo, reserve);
}

void
tu_bo_sync_cache(struct tu_device *dev,
                 struct tu_bo *bo,
                 VkDeviceSize offset,
                 VkDeviceSize size,
                 enum tu_mem_sync_op op)
{
   char *start = static_cast<char *>(bo->map) + offset;

   size = size == VK_WHOLE_SIZE ? (bo->size - offset) : size;
   if (op == TU_MEM_SYNC_CACHE_TO_GPU) {
      util_flush_range(start, size);
   } else {
      util_flush_inval_range(start, size);
   }
}

void tu_bo_allow_dump(struct tu_device *dev, struct tu_bo *bo)
{
   dev->instance->knl->bo_allow_dump(dev, bo);

   p_atomic_set(&bo->dump, true);
}

void
tu_bo_set_metadata(struct tu_device *dev, struct tu_bo *bo,
                   void *metadata, uint32_t metadata_size)
{
   if (!dev->instance->knl->bo_set_metadata)
      return;
   dev->instance->knl->bo_set_metadata(dev, bo, metadata, metadata_size);
}

VkResult
tu_sparse_vma_init(struct tu_device *dev,
                   struct vk_object_base *base,
                   struct tu_sparse_vma *out_vma,
                   uint64_t *out_iova,
                   enum tu_sparse_vma_flags flags,
                   uint64_t size, uint64_t align, uint64_t client_iova)
{
   size = align64(size, os_page_size);

   out_vma->flags = flags;
   return dev->instance->knl->sparse_vma_init(dev, base, out_vma, out_iova,
                                              flags, size, align, client_iova);

}

void
tu_sparse_vma_finish(struct tu_device *dev,
                     struct tu_sparse_vma *vma)
{
   dev->instance->knl->sparse_vma_finish(dev, vma);
}

int
tu_bo_get_metadata(struct tu_device *dev, struct tu_bo *bo,
                   void *metadata, uint32_t metadata_size)
{
   if (!dev->instance->knl->bo_get_metadata)
      return -ENOSYS;
   return dev->instance->knl->bo_get_metadata(dev, bo, metadata, metadata_size);
}

VkResult
tu_drm_device_init(struct tu_device *dev)
{
   return dev->instance->knl->device_init(dev);
}

void
tu_drm_device_finish(struct tu_device *dev)
{
   dev->instance->knl->device_finish(dev);
}

int
tu_device_get_gpu_timestamp(struct tu_device *dev,
                            uint64_t *ts)
{
   return dev->instance->knl->device_get_gpu_timestamp(dev, ts);
}

VkResult
tu_device_get_calibrated_timestamps(struct tu_device *dev,
                                    uint32_t count,
                                    const VkCalibratedTimestampInfoKHR *infos,
                                    uint64_t *ts,
                                    uint64_t *max_deviation)
{
   if (!dev->instance->knl->device_get_calibrated_timestamps)
      return VK_ERROR_FEATURE_NOT_PRESENT;

   return dev->instance->knl->device_get_calibrated_timestamps(dev, count, infos, ts, max_deviation);
}

int
tu_device_get_suspend_count(struct tu_device *dev,
                            uint64_t *suspend_count)
{
   return dev->instance->knl->device_get_suspend_count(dev, suspend_count);
}

VkResult
tu_queue_wait_fence(struct tu_queue *queue, uint32_t fence,
                    uint64_t timeout_ns)
{
   return queue->device->instance->knl->queue_wait_fence(queue, fence,
                                                         timeout_ns);
}

VkResult
tu_device_check_status(struct vk_device *vk_device)
{
   struct tu_device *dev = container_of(vk_device, struct tu_device, vk);
   return dev->instance->knl->device_check_status(dev);
}

int
tu_drm_submitqueue_new(struct tu_device *dev, struct tu_queue *queue)
{
   return dev->instance->knl->submitqueue_new(dev, queue);
}

void
tu_device_trace_submission_complete(struct tu_device *dev,
                                    struct tu_u_trace_submission_data *u_trace_submission_data)
{
   if (!dev->instance->knl->device_trace_submission_complete)
      return;
   dev->instance->knl->device_trace_submission_complete(dev, u_trace_submission_data);
}

void
tu_drm_submitqueue_close(struct tu_device *dev, struct tu_queue *queue)
{
   dev->instance->knl->submitqueue_close(dev, queue);
}

void *
tu_submit_create(struct tu_device *dev)
{
   return dev->instance->knl->submit_create(dev);
}

void
tu_submit_finish(struct tu_device *dev, void *submit)
{
   return dev->instance->knl->submit_finish(dev, submit);
}

void
tu_submit_add_entries(struct tu_device *dev, void *submit,
                      struct tu_cs_entry *entries,
                      unsigned num_entries)
{
   return dev->instance->knl->submit_add_entries(dev, submit, entries,
                                                 num_entries);
}

void
tu_submit_add_bind(struct tu_device *dev,
                   void *_submit,
                   struct tu_sparse_vma *vma, uint64_t vma_offset,
                   struct tu_bo *bo, uint64_t bo_offset,
                   uint64_t size)
{
   assert(vma_offset % 4096 == 0);
   assert(bo_offset % 4096 == 0);
   return dev->instance->knl->submit_add_bind(dev, _submit, vma, vma_offset,
                                              bo, bo_offset, size);
}

VkResult
tu_queue_submit(struct tu_queue *queue, void *submit,
                struct vk_sync_wait *waits, uint32_t wait_count,
                struct vk_sync_signal *signals, uint32_t signal_count,
                struct tu_u_trace_submission_data *u_trace_submission_data)
{
   return queue->device->instance->knl->queue_submit(queue, submit,
                                                     waits, wait_count,
                                                     signals, signal_count,
                                                     u_trace_submission_data);
}

/**
 * Enumeration entrypoint specific to non-drm devices (ie. kgsl)
 */
VkResult
tu_enumerate_devices(struct vk_instance *vk_instance)
{
   struct tu_instance *instance =
      container_of(vk_instance, struct tu_instance, vk);
   VkResult result = tu_linux_enumerate_kgsl(instance);
   if (result != VK_ERROR_INCOMPATIBLE_DRIVER)
      return result;

#ifdef TU_HAS_MAGMA
#if !defined(HAVE_LIBDRM) || !DETECT_OS_LINUX
   const bool try_magma = true;
#else
   const bool try_magma = getenv("VIRTGPU_KUMQUAT") != NULL;
#endif
   if (try_magma) {
      struct tu_physical_device *device = NULL;
      result = tu_knl_magma_load(instance, -1, NULL, &device);
      if (result != VK_SUCCESS)
         return result;

      device->master_fd = -1;
      device->kgsl_dma_fd = -1;

      result = tu_physical_device_init(device, instance);
      if (result != VK_SUCCESS) {
         tu_knl_magma_physical_device_finish(device);
         vk_free(&instance->vk.alloc, device);
         return result;
      }

      list_addtail(&device->vk.link, &instance->vk.physical_devices.list);
      return VK_SUCCESS;
   }
#endif
   return VK_ERROR_INCOMPATIBLE_DRIVER;
}
