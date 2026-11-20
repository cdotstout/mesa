/*
 * Copyright © 2026 Google LLC
 * SPDX-License-Identifier: MIT
 */

#include "tu_knl.h"

#include <errno.h>
#include "util/detect_os.h"
#if !DETECT_OS_WINDOWS
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <magma.h>
#include <magma_adreno.h>

#include "drm-uapi/drm_fourcc.h"
#include "util/os_file.h"
#include "util/os_time.h"
#include "util/u_dynarray.h"
#include "util/u_idalloc.h"
#include "util/u_memory.h"
#include "vk_debug_utils.h"
#include "vk_icd_fuchsia.h"
#include "vk_magma_format.h"
#include "vk_magma_sync.h"
#include "vk_util.h"

#include "tu_cs.h"
#include "tu_device.h"
#include "tu_image.h"
#include "tu_queue.h"
#include "tu_rmv.h"
#include "tu_wsi.h"

static VkResult
tu_magma_sync_init(struct vk_device *vk_dev,
                   struct vk_sync *vk_sync,
                   uint64_t initial_value)
{
   struct tu_device *dev = container_of(vk_dev, struct tu_device, vk);
   return vk_magma_sync_init(vk_dev,
                             static_cast<magma_device_t>(dev->magma_dev),
                             vk_sync, initial_value);
}

struct tu_magma_state {
   struct util_idalloc bo_ids;
};

static magma_status_t
tu_magma_enumerate_devices(magma_physical_device_t **devs_out,
                           uint32_t *count_out)
{
   struct magma_enumerate_physical_devices_info enum_info = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_ENUMERATE_PHYSICAL_DEVICES_INFO,
         .size = sizeof(enum_info),
         .p_next = NULL,
      },
      .device_types = MAGMA_DEVICE_TYPE_GPU,
      .vendor_id = MAGMA_VENDOR_ID_QUALCOMM,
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
      devs = static_cast<magma_physical_device_t *>(
         calloc(num_devices, sizeof(*devs)));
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

static magma_status_t
magma_vm_map_buffer(struct tu_device *dev,
                    magma_buffer_t buffer,
                    uint64_t gpu_va,
                    uint64_t size,
                    enum tu_bo_alloc_flags flags)
{
   magma_gpu_map_flags_t map_flags =
      MAGMA_GPU_MAP_FLAGS_READ | MAGMA_GPU_MAP_FLAGS_EXECUTE;
   if (!(flags & TU_BO_ALLOC_GPU_READ_ONLY))
      map_flags |= MAGMA_GPU_MAP_FLAGS_WRITE;

   return magma_address_space_map_buffer(
      static_cast<magma_address_space_t>(dev->magma_address_space),
      buffer, 0, gpu_va, size, map_flags);
}

static magma_status_t
magma_vm_unmap_buffer(struct tu_device *dev,
                      uint64_t gpu_va,
                      uint64_t size)
{
   return magma_address_space_unmap_buffer(
      static_cast<magma_address_space_t>(dev->magma_address_space),
      gpu_va, size);
}

static VkResult
magma_device_init(struct tu_device *dev)
{
   struct tu_physical_device *pdevice = dev->physical_device;
   magma_device_t magma_dev = NULL;
   magma_address_space_t magma_as = NULL;

   magma_status_t status = magma_physical_device_create_device(
      static_cast<magma_physical_device_t>(pdevice->magma_physical_device),
      &magma_dev);
   if (status != MAGMA_STATUS_SUCCESS) {
      /* DrmVirtioGpu calls DRM_IOCTL_VIRTGPU_CONTEXT_INIT on its render node
       * fd, which only succeeds once per open fd. If the application creates
       * multiple VkDevice instances from the same VkPhysicalDevice, enumerate
       * a fresh magma_physical_device_t to open a new fd.
       */
      magma_physical_device_t *phys_devs = NULL;
      uint32_t num_devices = 0;
      if (tu_magma_enumerate_devices(&phys_devs, &num_devices) ==
          MAGMA_STATUS_SUCCESS) {
         for (uint32_t i = 0; i < num_devices; i++) {
            if (status != MAGMA_STATUS_SUCCESS) {
               struct magma_physical_device_info info = {
                  .header = {
                     .s_type = MAGMA_STRUCTURE_TYPE_PHYSICAL_DEVICE_INFO,
                     .size = sizeof(info),
                     .p_next = NULL,
                  },
               };
               if (magma_physical_device_query(phys_devs[i], &info) ==
                      MAGMA_STATUS_SUCCESS &&
                   info.vendor_id == MAGMA_VENDOR_ID_QUALCOMM) {
                  status = magma_physical_device_create_device(phys_devs[i],
                                                               &magma_dev);
               }
            }
            magma_physical_device_release(&phys_devs[i]);
         }
         free(phys_devs);
      }
   }
   if (status != MAGMA_STATUS_SUCCESS)
      return vk_startup_errorf(dev->instance, VK_ERROR_INITIALIZATION_FAILED,
                               "magma_physical_device_create_device failed: %d",
                               status);

   status = magma_device_create_address_space(magma_dev, &magma_as);
   if (status != MAGMA_STATUS_SUCCESS) {
      magma_device_release(&magma_dev);
      return vk_startup_errorf(dev->instance, VK_ERROR_INITIALIZATION_FAILED,
                               "magma_device_create_address_space failed: %d",
                               status);
   }

   if (pdevice->magma_dynamic_address_space) {
      struct magma_address_space_properties as_props = {};
      status = magma_address_space_get_properties(magma_as, &as_props);
      if (status != MAGMA_STATUS_SUCCESS || as_props.va_size == 0) {
         magma_address_space_release(&magma_as);
         magma_device_release(&magma_dev);
         return vk_startup_errorf(dev->instance, VK_ERROR_INITIALIZATION_FAILED,
                                  "magma_address_space_get_properties failed: %d",
                                  status);
      }
      uint64_t mem_align = MAX2(as_props.mem_alignment, pdevice->magma_mem_alignment);
      uint64_t va_start = as_props.va_start;
      uint64_t va_size = as_props.va_size;
      if (va_start == 0 && va_size > mem_align) {
         va_start = mem_align;
         va_size -= mem_align;
      }
      dev->va_start = va_start;
      dev->va_size = va_size;
   } else {
      dev->va_start = pdevice->va_start;
      dev->va_size = pdevice->va_size;
   }

   struct tu_magma_state *state = static_cast<struct tu_magma_state *>(
      calloc(1, sizeof(struct tu_magma_state)));
   if (!state) {
      magma_address_space_release(&magma_as);
      magma_device_release(&magma_dev);
      return vk_startup_errorf(dev->instance, VK_ERROR_OUT_OF_HOST_MEMORY,
                               "tu_magma_state alloc failed");
   }

   util_idalloc_init(&state->bo_ids, 512);

   dev->fd = -1;
   dev->magma_dev = static_cast<void *>(magma_dev);
   dev->magma_address_space = static_cast<void *>(magma_as);
   dev->magma_state = static_cast<void *>(state);

   return VK_SUCCESS;
}

static void
magma_device_finish(struct tu_device *dev)
{
   struct tu_magma_state *state =
      static_cast<struct tu_magma_state *>(dev->magma_state);

   if (dev->magma_address_space) {
      magma_address_space_t as =
         static_cast<magma_address_space_t>(dev->magma_address_space);
      magma_address_space_release(&as);
      dev->magma_address_space = NULL;
   }

   if (dev->magma_dev) {
      magma_device_t mdev = static_cast<magma_device_t>(dev->magma_dev);
      magma_device_release(&mdev);
      dev->magma_dev = NULL;
   }

   if (state) {
      util_idalloc_fini(&state->bo_ids);
      free(state);
      dev->magma_state = NULL;
   }
}

static int
magma_device_get_gpu_timestamp(struct tu_device *dev, uint64_t *ts)
{
   uint64_t freq = dev->physical_device->magma_timestamp_freq;
   if (!freq)
      freq = 19200000ULL;

   uint64_t ns = static_cast<uint64_t>(os_time_get_nano());
   uint64_t sec = ns / 1000000000ULL;
   uint64_t rem = ns % 1000000000ULL;
   *ts = sec * freq +
         (rem * (freq / 1000ULL)) / 1000000ULL +
         (rem * (freq % 1000ULL)) / 1000000000ULL;
   return 0;
}

static int
magma_device_get_suspend_count(struct tu_device *dev, uint64_t *suspend_count)
{
   *suspend_count = 0;
   return 0;
}

static VkResult
magma_device_check_status(struct tu_device *dev)
{
   for (unsigned i = 0; i < TU_MAX_QUEUE_FAMILIES; i++) {
      for (int q = 0; q < dev->queue_count[i]; q++) {
         if (dev->queues[i][q].magma_queue) {
            magma_status_t status = magma_queue_check_status(
               static_cast<magma_queue_t>(dev->queues[i][q].magma_queue));
            if (status != MAGMA_STATUS_SUCCESS)
               return vk_device_set_lost(&dev->vk, "magma queue lost: %d",
                                         status);
         }
      }
   }
   return VK_SUCCESS;
}

static int
magma_submitqueue_new(struct tu_device *dev, struct tu_queue *queue)
{
   struct magma_create_queue_info qinfo = {
      .queue_family_idx = 0,
      .priority = MAGMA_QUEUE_PRIORITY_MEDIUM,
      .flags = 0,
   };

   magma_queue_t mqueue = NULL;
   magma_status_t status = magma_device_create_queue(
      static_cast<magma_device_t>(dev->magma_dev),
      static_cast<magma_address_space_t>(dev->magma_address_space),
      &qinfo, &mqueue);
   if (status != MAGMA_STATUS_SUCCESS)
      return -EIO;

   struct magma_create_semaphore_info sinfo = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_CREATE_SEMAPHORE_INFO,
         .size = sizeof(sinfo),
         .p_next = NULL,
      },
      .semaphore_type = MAGMA_SEMAPHORE_TYPE_TIMELINE,
      .use_flags = 0,
      .initial_point = 0,
   };

   magma_semaphore_t fence_sync = NULL;
   status = magma_device_create_semaphore(
      static_cast<magma_device_t>(dev->magma_dev), &sinfo, &fence_sync);
   if (status != MAGMA_STATUS_SUCCESS) {
      magma_queue_release(&mqueue);
      return -ENOMEM;
   }

   queue->magma_queue = static_cast<void *>(mqueue);
   queue->magma_fence_sync = static_cast<void *>(fence_sync);
   queue->msm_queue_id = 1;
   queue->fence = 0;

   return 0;
}

static void
magma_submitqueue_close(struct tu_device *dev, struct tu_queue *queue)
{
   if (queue->magma_fence_sync) {
      magma_semaphore_t fsync =
         static_cast<magma_semaphore_t>(queue->magma_fence_sync);
      magma_semaphore_release(&fsync);
      queue->magma_fence_sync = NULL;
   }
   if (queue->magma_queue) {
      magma_queue_t mqueue = static_cast<magma_queue_t>(queue->magma_queue);
      magma_queue_release(&mqueue);
      queue->magma_queue = NULL;
   }
}

static uint32_t
magma_alloc_bo_handle(struct tu_device *dev)
{
   struct tu_magma_state *state =
      static_cast<struct tu_magma_state *>(dev->magma_state);
   mtx_lock(&dev->bo_mutex);
   uint32_t handle = util_idalloc_alloc(&state->bo_ids) + 1;
   mtx_unlock(&dev->bo_mutex);
   return handle;
}

static void
magma_free_bo_handle(struct tu_device *dev, uint32_t handle)
{
   if (!handle)
      return;
   struct tu_magma_state *state =
      static_cast<struct tu_magma_state *>(dev->magma_state);
   mtx_lock(&dev->bo_mutex);
   util_idalloc_free(&state->bo_ids, handle - 1);
   mtx_unlock(&dev->bo_mutex);
}

static VkResult
magma_bo_init(struct tu_device *dev,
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
   (void)lazy_vma;

   align = MAX2(align, dev->physical_device->magma_mem_alignment);

   uint64_t iova = 0;
   mtx_lock(&dev->vma_mutex);
   VkResult result = tu_allocate_userspace_iova(
      dev, size, align, client_iova, flags, &iova);
   mtx_unlock(&dev->vma_mutex);
   if (result != VK_SUCCESS)
      return result;

   magma_buffer_flag_t buf_flags = 0;
   if (flags & (TU_BO_ALLOC_SHAREABLE | TU_BO_ALLOC_DMABUF))
      buf_flags |= MAGMA_BUFFER_FLAG_EXTERNAL;

   const uint32_t supported = dev->physical_device->magma_supported_cache_modes;
   magma_cache_mode_t cache_mode = MAGMA_CACHE_MODE_NONE;
   if (mem_property & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) {
      if ((mem_property & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) &&
          (supported & MAGMA_CACHE_MODE_WRITE_BACK_COHERENT))
         cache_mode = MAGMA_CACHE_MODE_WRITE_BACK_COHERENT;
      else if (supported & MAGMA_CACHE_MODE_WRITE_BACK)
         cache_mode = MAGMA_CACHE_MODE_WRITE_BACK;
      else if (supported & MAGMA_CACHE_MODE_WRITE_BACK_COHERENT)
         cache_mode = MAGMA_CACHE_MODE_WRITE_BACK_COHERENT;
      else if (supported & MAGMA_CACHE_MODE_WRITE_COMBINING)
         cache_mode = MAGMA_CACHE_MODE_WRITE_COMBINING;
   } else if (supported & MAGMA_CACHE_MODE_WRITE_BACK_COHERENT) {
      /* Prefer cached-coherent when advertised (e.g. KGSL WB + IOCOHERENT
       * dma-bufs) so guest CPU mappings match host cacheability.
       */
      cache_mode = MAGMA_CACHE_MODE_WRITE_BACK_COHERENT;
   } else if (supported & MAGMA_CACHE_MODE_WRITE_COMBINING) {
      cache_mode = MAGMA_CACHE_MODE_WRITE_COMBINING;
   } else if (supported & MAGMA_CACHE_MODE_UNCACHED) {
      cache_mode = MAGMA_CACHE_MODE_UNCACHED;
   }

   struct magma_create_buffer_info create_info = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_CREATE_BUFFER_INFO,
         .size = sizeof(create_info),
         .p_next = NULL,
      },
      .size = size,
      .alignment = static_cast<uint32_t>(
         MIN2(align, static_cast<uint64_t>(UINT32_MAX))),
      .heap_mask = 0,
      .cache_mode = cache_mode,
      .flags = buf_flags,
      .vendor_flags = 0,
   };

   magma_buffer_t magma_buf = NULL;
   magma_status_t status = magma_device_create_buffer(
      static_cast<magma_device_t>(dev->magma_dev), &create_info, &magma_buf);
   if (status != MAGMA_STATUS_SUCCESS) {
      mtx_lock(&dev->vma_mutex);
      util_vma_heap_free(&dev->vma, iova, size);
      mtx_unlock(&dev->vma_mutex);
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "magma_device_create_buffer failed: %d", status);
   }

   status = magma_vm_map_buffer(dev, magma_buf, iova, size, flags);
   if (status != MAGMA_STATUS_SUCCESS) {
      magma_buffer_release(&magma_buf);
      mtx_lock(&dev->vma_mutex);
      util_vma_heap_free(&dev->vma, iova, size);
      mtx_unlock(&dev->vma_mutex);
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "magma_vm_map_buffer failed: %d", status);
   }

   uint32_t handle = magma_alloc_bo_handle(dev);
   struct tu_bo *bo = tu_device_lookup_bo(dev, handle);
   memset(bo, 0, sizeof(*bo));
   bo->gem_handle = handle;
   bo->magma_buf = static_cast<void *>(magma_buf);
   bo->size = size;
   bo->iova = iova;
   bo->name = tu_debug_bos_add(dev, size, name);
   bo->refcnt = 1;
   bo->base = base;

   if (flags & TU_BO_ALLOC_INTERNAL_RESOURCE) {
      TU_RMV(internal_resource_create, dev, bo);
      TU_RMV(resource_name, dev, bo, name);
   }

   *out_bo = bo;
   return VK_SUCCESS;
}

static VkResult
magma_bo_init_dmabuf(struct tu_device *dev,
                     struct tu_bo **out_bo,
                     uint64_t size,
                     uint64_t align,
                     enum tu_bo_alloc_flags flags,
                     int prime_fd)
{
#if DETECT_OS_WINDOWS
   (void)dev;
   (void)out_bo;
   (void)size;
   (void)align;
   (void)flags;
   (void)prime_fd;
   return VK_ERROR_FEATURE_NOT_PRESENT;
#else
   off_t real_size = lseek(prime_fd, 0, SEEK_END);
   lseek(prime_fd, 0, SEEK_SET);
   if (real_size <= 0 || static_cast<uint64_t>(real_size) < size)
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   uint64_t map_size = align64(static_cast<uint64_t>(real_size), os_page_size);
   align = MAX2(align, dev->physical_device->magma_mem_alignment);

   /* Magma takes ownership of the passed fd even if import fails. */
   int dup_fd = os_dupfd_cloexec(prime_fd);
   if (dup_fd < 0)
      return vk_errorf(dev, VK_ERROR_OUT_OF_HOST_MEMORY,
                       "os_dupfd_cloexec failed: %m");

   const uint32_t supported = dev->physical_device->magma_supported_cache_modes;
   magma_cache_mode_t cache_mode = MAGMA_CACHE_MODE_NONE;
   if (supported & MAGMA_CACHE_MODE_WRITE_BACK_COHERENT)
      cache_mode = MAGMA_CACHE_MODE_WRITE_BACK_COHERENT;
   else if (supported & MAGMA_CACHE_MODE_WRITE_COMBINING)
      cache_mode = MAGMA_CACHE_MODE_WRITE_COMBINING;
   else if (supported & MAGMA_CACHE_MODE_WRITE_BACK)
      cache_mode = MAGMA_CACHE_MODE_WRITE_BACK;
   else if (supported & MAGMA_CACHE_MODE_UNCACHED)
      cache_mode = MAGMA_CACHE_MODE_UNCACHED;

   struct magma_import_handle_info import_info = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_IMPORT_HANDLE_INFO,
         .size = sizeof(import_info),
         .p_next = NULL,
      },
      .handle = {
         .os_handle = static_cast<int64_t>(dup_fd),
         .handle_type = MAGMA_HANDLE_TYPE_MEM_DMABUF,
      },
   };

   struct magma_create_buffer_info create_info = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_CREATE_BUFFER_INFO,
         .size = sizeof(create_info),
         .p_next = &import_info,
      },
      .size = map_size,
      .alignment = static_cast<uint32_t>(
         MIN2(align, static_cast<uint64_t>(UINT32_MAX))),
      .heap_mask = 0,
      .cache_mode = cache_mode,
      .flags = MAGMA_BUFFER_FLAG_EXTERNAL,
      .vendor_flags = 0,
   };

   u_rwlock_wrlock(&dev->dma_bo_lock);

   magma_buffer_t magma_buf = NULL;
   magma_status_t status = magma_device_create_buffer(
      static_cast<magma_device_t>(dev->magma_dev), &create_info, &magma_buf);
   if (status != MAGMA_STATUS_SUCCESS) {
      u_rwlock_wrunlock(&dev->dma_bo_lock);
      return vk_errorf(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                       "magma_device_create_buffer (import) failed: %d", status);
   }

   uint64_t iova = 0;
   mtx_lock(&dev->vma_mutex);
   VkResult result = tu_allocate_userspace_iova(
      dev, map_size, align, 0, flags, &iova);
   mtx_unlock(&dev->vma_mutex);
   if (result != VK_SUCCESS) {
      magma_buffer_release(&magma_buf);
      u_rwlock_wrunlock(&dev->dma_bo_lock);
      return result;
   }

   status = magma_vm_map_buffer(dev, magma_buf, iova, map_size, flags);
   if (status != MAGMA_STATUS_SUCCESS) {
      magma_buffer_release(&magma_buf);
      mtx_lock(&dev->vma_mutex);
      util_vma_heap_free(&dev->vma, iova, map_size);
      mtx_unlock(&dev->vma_mutex);
      u_rwlock_wrunlock(&dev->dma_bo_lock);
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "magma_vm_map_buffer failed on dmabuf: %d", status);
   }

   uint32_t handle = magma_alloc_bo_handle(dev);
   struct tu_bo *bo = tu_device_lookup_bo(dev, handle);
   memset(bo, 0, sizeof(*bo));
   bo->gem_handle = handle;
   bo->magma_buf = static_cast<void *>(magma_buf);
   bo->size = map_size;
   bo->iova = iova;
   bo->name = tu_debug_bos_add(dev, map_size, "dmabuf");
   bo->refcnt = 1;

   u_rwlock_wrunlock(&dev->dma_bo_lock);

   *out_bo = bo;
   return VK_SUCCESS;
#endif
}

static int
magma_bo_export_dmabuf(struct tu_device *dev, struct tu_bo *bo)
{
#if DETECT_OS_WINDOWS
   (void)dev;
   (void)bo;
   return -1;
#else
   struct magma_handle handle = {};
   magma_status_t status = magma_buffer_export(
      static_cast<magma_buffer_t>(bo->magma_buf), &handle);
   if (status != MAGMA_STATUS_SUCCESS)
      return -1;

   return static_cast<int>(handle.os_handle);
#endif
}

static VkResult
magma_bo_map(struct tu_device *dev, struct tu_bo *bo, void *placed_addr)
{
   if (placed_addr != NULL) {
#if DETECT_OS_WINDOWS
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                       "placed memory mapping is not supported on Windows");
#else
      int fd = magma_bo_export_dmabuf(dev, bo);
      if (fd < 0)
         return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED,
                          "magma_bo_export_dmabuf failed");
      void *map = mmap(placed_addr, bo->size, PROT_READ | PROT_WRITE,
                       MAP_SHARED | MAP_FIXED, fd, 0);
      close(fd);
      if (map == MAP_FAILED)
         return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED,
                          "placed mmap failed: %m");
      bo->map = map;
      bo->magma_placed_map = true;
      return VK_SUCCESS;
#endif
   }

   struct magma_mapping mapping = {};
   magma_status_t status = magma_buffer_map(
      static_cast<magma_buffer_t>(bo->magma_buf), &mapping);
   if (status != MAGMA_STATUS_SUCCESS || !mapping.ptr)
      return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED,
                       "magma_buffer_map failed: %d", status);

   bo->map = mapping.ptr;
   bo->magma_placed_map = false;
   return VK_SUCCESS;
}

static VkResult
magma_bo_unmap(struct tu_device *dev, struct tu_bo *bo, bool reserve)
{
#if DETECT_OS_WINDOWS
   if (reserve)
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                       "reserved unmap is not supported on Windows");
   magma_buffer_unmap(static_cast<magma_buffer_t>(bo->magma_buf));
#else
   void *old_map = bo->map;

   if (bo->magma_placed_map) {
      if (reserve) {
         void *map = mmap(old_map, bo->size, PROT_NONE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
         if (map == MAP_FAILED)
            return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED,
                             "Failed to replace mapping with reserved memory");
      } else {
         munmap(old_map, bo->size);
      }
   } else {
      magma_buffer_unmap(static_cast<magma_buffer_t>(bo->magma_buf));
      if (reserve) {
         void *map = mmap(old_map, bo->size, PROT_NONE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
         if (map == MAP_FAILED)
            return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED,
                             "Failed to replace mapping with reserved memory");
      }
   }
#endif

   bo->map = NULL;
   bo->magma_placed_map = false;
   return VK_SUCCESS;
}

static void
magma_bo_allow_dump(struct tu_device *dev, struct tu_bo *bo)
{
}

static void
magma_bo_finish(struct tu_device *dev, struct tu_bo *bo)
{
   assert(bo->gem_handle);

   u_rwlock_wrlock(&dev->dma_bo_lock);

   if (!p_atomic_dec_zero(&bo->refcnt)) {
      u_rwlock_wrunlock(&dev->dma_bo_lock);
      return;
   }

   tu_debug_bos_del(dev, bo);

   magma_buffer_t mbuf = static_cast<magma_buffer_t>(bo->magma_buf);
   void *map = bo->map;
   uint64_t size = bo->size;
   uint64_t iova = bo->iova;
#if !DETECT_OS_WINDOWS
   bool placed_map = bo->magma_placed_map;
#endif
   uint32_t handle = bo->gem_handle;

   memset(bo, 0, sizeof(*bo));
   magma_free_bo_handle(dev, handle);

   u_rwlock_wrunlock(&dev->dma_bo_lock);

   if (mbuf) {
      if (map) {
#if !DETECT_OS_WINDOWS
         if (placed_map)
            munmap(map, size);
         else
#endif
            magma_buffer_unmap(mbuf);
      }
      if (iova && dev->magma_address_space)
         magma_vm_unmap_buffer(dev, iova, size);
      magma_buffer_release(&mbuf);
   }

   if (iova) {
      mtx_lock(&dev->vma_mutex);
      util_vma_heap_free(&dev->vma, iova, size);
      mtx_unlock(&dev->vma_mutex);
   }
}

struct tu_magma_cmd_entry {
   uint64_t iova;
   uint64_t size;
};

struct tu_magma_submit {
   struct util_dynarray entries;
};

static void *
magma_submit_create(struct tu_device *device)
{
   struct tu_magma_submit *submit = static_cast<struct tu_magma_submit *>(
      vk_zalloc(&device->vk.alloc, sizeof(*submit), 8,
                VK_SYSTEM_ALLOCATION_SCOPE_DEVICE));
   if (!submit)
      return NULL;

   util_dynarray_init(&submit->entries, NULL);
   return submit;
}

static void
magma_submit_finish(struct tu_device *device, void *_submit)
{
   struct tu_magma_submit *submit =
      static_cast<struct tu_magma_submit *>(_submit);
   util_dynarray_fini(&submit->entries);
   vk_free(&device->vk.alloc, submit);
}

static void
magma_submit_add_entries(struct tu_device *device, void *_submit,
                         struct tu_cs_entry *entries, unsigned num_entries)
{
   struct tu_magma_submit *submit =
      static_cast<struct tu_magma_submit *>(_submit);
   for (unsigned i = 0; i < num_entries; i++) {
      if (!entries[i].bo || !entries[i].size)
         continue;
      struct tu_magma_cmd_entry entry = {
         .iova = entries[i].bo->iova + entries[i].offset,
         .size = entries[i].size,
      };
      util_dynarray_append(&submit->entries, entry);
   }
}

static VkResult
magma_queue_submit(struct tu_queue *queue, void *_submit,
                   struct vk_sync_wait *waits, uint32_t wait_count,
                   struct vk_sync_signal *signals, uint32_t signal_count,
                   struct tu_u_trace_submission_data *u_trace_submission_data)
{
   struct tu_device *dev = queue->device;
   struct tu_magma_submit *submit =
      static_cast<struct tu_magma_submit *>(_submit);

   unsigned num_entries = util_dynarray_num_elements(
      &submit->entries, struct tu_magma_cmd_entry);
   struct tu_magma_cmd_entry *entries =
      static_cast<struct tu_magma_cmd_entry *>(submit->entries.data);

   uint32_t final_fence = static_cast<uint32_t>(p_atomic_read(&queue->fence));
   const bool sync_only = (num_entries == 0);
   const bool add_fence_wait =
      sync_only && final_fence > 0 && queue->magma_fence_sync != NULL;
   const bool add_fence_signal =
      !sync_only && queue->magma_fence_sync != NULL;

   const uint32_t total_waits = wait_count + (add_fence_wait ? 1 : 0);
   const uint32_t total_signals = signal_count + (add_fence_signal ? 1 : 0);

   STACK_ARRAY(magma_semaphore_t, wait_sems, total_waits);
   STACK_ARRAY(uint64_t, wait_pts, total_waits);
   STACK_ARRAY(magma_semaphore_t, sig_sems, total_signals);
   STACK_ARRAY(uint64_t, sig_pts, total_signals);
   STACK_ARRAY(struct magma_submit_address_space_info, as_infos, num_entries);

   for (uint32_t i = 0; i < wait_count; i++) {
      struct vk_magma_sync *sync = vk_sync_as_magma_sync(waits[i].sync);
      wait_sems[i] = sync->semaphore;
      wait_pts[i] = waits[i].wait_value;
   }
   if (add_fence_wait) {
      /* Barrier / fence-only submission (e.g. vkQueueWaitIdle): wait on
       * queue->magma_fence_sync instead of advancing it with an empty submit.
       */
      wait_sems[wait_count] =
         static_cast<magma_semaphore_t>(queue->magma_fence_sync);
      wait_pts[wait_count] = static_cast<uint64_t>(final_fence);
   }

   for (uint32_t i = 0; i < signal_count; i++) {
      struct vk_magma_sync *sync = vk_sync_as_magma_sync(signals[i].sync);
      sig_sems[i] = sync->semaphore;
      sig_pts[i] = signals[i].signal_value;
   }

   uint32_t next_fence = final_fence + 1;
   if (add_fence_signal) {
      sig_sems[signal_count] =
         static_cast<magma_semaphore_t>(queue->magma_fence_sync);
      sig_pts[signal_count] = static_cast<uint64_t>(next_fence);
   }

   for (unsigned i = 0; i < num_entries; i++) {
      as_infos[i] = (struct magma_submit_address_space_info) {
         .header = {
            .s_type = MAGMA_STRUCTURE_TYPE_SUBMIT_ADDRESS_SPACE_INFO,
            .size = sizeof(struct magma_submit_address_space_info),
            .p_next = (i + 1 < num_entries) ? &as_infos[i + 1] : NULL,
         },
         .command_va = entries[i].iova,
         .length = entries[i].size,
      };
   }

   struct magma_submit_info submit_info = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_SUBMIT_INFO,
         .size = sizeof(submit_info),
         .p_next = num_entries > 0 ? &as_infos[0] : NULL,
      },
      .flags = 0,
      .sync_info = {
         .header = {
            .s_type = MAGMA_STRUCTURE_TYPE_SUBMIT_SYNC_INFO,
            .size = sizeof(struct magma_submit_sync_info),
            .p_next = NULL,
         },
         .num_wait_semaphores = total_waits,
         .num_signal_semaphores = total_signals,
         .wait_semaphores = total_waits > 0 ? wait_sems : NULL,
         .signal_semaphores = total_signals > 0 ? sig_sems : NULL,
         .wait_points = total_waits > 0 ? wait_pts : NULL,
         .signal_points = total_signals > 0 ? sig_pts : NULL,
      },
   };

   magma_status_t status = magma_queue_submit(
      static_cast<magma_queue_t>(queue->magma_queue), &submit_info);

   STACK_ARRAY_FINISH(as_infos);
   STACK_ARRAY_FINISH(sig_pts);
   STACK_ARRAY_FINISH(sig_sems);
   STACK_ARRAY_FINISH(wait_pts);
   STACK_ARRAY_FINISH(wait_sems);

   if (status != MAGMA_STATUS_SUCCESS)
      return vk_errorf(dev, VK_ERROR_DEVICE_LOST,
                       "magma_queue_submit failed: %d", status);

   if (!sync_only) {
      final_fence = next_fence;
      p_atomic_set(&queue->fence, static_cast<int>(final_fence));
   }

   if (u_trace_submission_data) {
      u_trace_submission_data->queue = queue;
      u_trace_submission_data->fence = final_fence;
   }

   return VK_SUCCESS;
}

static VkResult
magma_queue_wait_fence(struct tu_queue *queue, uint32_t fence,
                       uint64_t timeout_ns)
{
   if (tu_fence_before(static_cast<uint32_t>(p_atomic_read(&queue->fence)), fence))
      return VK_SUCCESS;

   if (!queue->magma_fence_sync)
      return VK_SUCCESS;

   /* timeout_ns is already a relative timeout in nanoseconds (0 = poll,
    * OS_TIMEOUT_INFINITE == MAGMA_TIMEOUT_INFINITE = wait indefinitely).
    */
   uint64_t rel_timeout_ns =
      timeout_ns == OS_TIMEOUT_INFINITE ? MAGMA_TIMEOUT_INFINITE : timeout_ns;

   magma_status_t status = magma_semaphore_timeline_wait(
      static_cast<magma_semaphore_t>(queue->magma_fence_sync),
      static_cast<uint64_t>(fence), rel_timeout_ns, 0);
   if (status == MAGMA_STATUS_TIMED_OUT)
      return VK_TIMEOUT;
   if (status != MAGMA_STATUS_SUCCESS)
      return VK_ERROR_DEVICE_LOST;

   return VK_SUCCESS;
}

static const struct tu_knl magma_knl_funcs = {
   .name = "magma",

   .device_init = magma_device_init,
   .device_finish = magma_device_finish,
   .device_get_gpu_timestamp = magma_device_get_gpu_timestamp,
   .device_get_suspend_count = magma_device_get_suspend_count,
   .device_check_status = magma_device_check_status,
   .submitqueue_new = magma_submitqueue_new,
   .submitqueue_close = magma_submitqueue_close,
   .bo_init = magma_bo_init,
   .bo_init_dmabuf = magma_bo_init_dmabuf,
   .bo_export_dmabuf = magma_bo_export_dmabuf,
   .bo_map = magma_bo_map,
   .bo_unmap = magma_bo_unmap,
   .bo_allow_dump = magma_bo_allow_dump,
   .bo_finish = magma_bo_finish,
   .submit_create = magma_submit_create,
   .submit_finish = magma_submit_finish,
   .submit_add_entries = magma_submit_add_entries,
   .queue_submit = magma_queue_submit,
   .queue_wait_fence = magma_queue_wait_fence,
};

VkResult
tu_knl_magma_load(struct tu_instance *instance,
                  int fd, struct _drmVersion *version,
                  struct tu_physical_device **out)
{
   (void)version;

   magma_physical_device_t *physical_devices = NULL;
   uint32_t num_devices = 0;

   magma_status_t status =
      tu_magma_enumerate_devices(&physical_devices, &num_devices);
   if (status != MAGMA_STATUS_SUCCESS || num_devices == 0) {
      free(physical_devices);
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   magma_physical_device_t chosen_pdev = NULL;
   struct magma_physical_device_info chosen_info = {};
   for (uint32_t i = 0; i < num_devices; i++) {
      struct magma_physical_device_info info = {
         .header = {
            .s_type = MAGMA_STRUCTURE_TYPE_PHYSICAL_DEVICE_INFO,
            .size = sizeof(info),
            .p_next = NULL,
         },
      };
      if (!chosen_pdev &&
          magma_physical_device_query(physical_devices[i], &info) ==
             MAGMA_STATUS_SUCCESS &&
          info.vendor_id == MAGMA_VENDOR_ID_QUALCOMM) {
         chosen_pdev = physical_devices[i];
         chosen_info = info;
      } else {
         magma_physical_device_release(&physical_devices[i]);
      }
   }
   free(physical_devices);

   if (!chosen_pdev)
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   struct magma_memory_properties mem_props = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_MEMORY_PROPERTIES,
         .size = sizeof(mem_props),
         .p_next = NULL,
      },
   };
   struct magma_timestamp_properties ts_props = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_TIMESTAMP_PROPERTIES,
         .size = sizeof(ts_props),
         .p_next = &mem_props,
      },
   };
   struct magma_address_space_properties as_props = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_ADDRESS_SPACE_PROPERTIES,
         .size = sizeof(as_props),
         .p_next = &ts_props,
      },
   };
   struct magma_adreno_device_info adreno_info = {};
   struct magma_vendor_query adreno_query = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_VENDOR_QUERY,
         .size = sizeof(adreno_query),
         .p_next = &as_props,
      },
      .query_id = MAGMA_ADRENO_QUERY_DEVICE_INFO,
      .buffer_size = sizeof(adreno_info),
      .buffer = &adreno_info,
   };

   status = magma_physical_device_query(chosen_pdev, &adreno_query);
   if (status != MAGMA_STATUS_SUCCESS ||
       adreno_query.buffer_size != sizeof(adreno_info)) {
      magma_physical_device_release(&chosen_pdev);
      return vk_startup_errorf(instance, VK_ERROR_INCOMPATIBLE_DRIVER,
                               "magma_physical_device_query failed: %d",
                               status);
   }

   struct tu_physical_device *device = static_cast<struct tu_physical_device *>(
      vk_zalloc(&instance->vk.alloc, sizeof(*device), 8,
                VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE));
   if (!device) {
      magma_physical_device_release(&chosen_pdev);
      return vk_error(instance, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   device->instance = instance;
   device->local_fd = fd;
   device->magma_physical_device = static_cast<void *>(chosen_pdev);

   device->dev_id.chip_id = adreno_info.chip_id;
   device->dev_id.gpu_id = adreno_info.gpu_id ?
      adreno_info.gpu_id : fd_dev_gpu_id(&device->dev_id);

   uint64_t gmem_size = adreno_info.gmem_size ?
      adreno_info.gmem_size : (3ULL * 1024 * 1024);
   device->gmem_size = debug_get_num_option("TU_GMEM", gmem_size);
   device->gmem_base = adreno_info.gmem_base ? adreno_info.gmem_base :
      (((device->dev_id.chip_id >> 24) >= 7) ? 0x1000000ULL : 0x100000ULL);
   device->has_raytracing = adreno_info.raytracing != 0;
   device->magma_dedicated_image_alloc =
      (chosen_info.flags & MAGMA_PHYSICAL_DEVICE_FLAGS_IMAGE_ALLOC) != 0;
   device->magma_dynamic_address_space =
      (chosen_info.flags & MAGMA_PHYSICAL_DEVICE_FLAGS_DYNAMIC_ADDRESS_SPACE) != 0;

   device->uche_trap_base = adreno_info.uche_trap_base ?
      adreno_info.uche_trap_base : 0x1fffffffff000ULL;
   device->submitqueue_priority_count = 1;

   uint64_t mem_align = MAX2(as_props.mem_alignment, 4096ULL);
   device->magma_mem_alignment = mem_align;
   device->magma_timestamp_freq = ts_props.timestamp_frequency;

   uint64_t va_start = as_props.va_start;
   uint64_t va_size = as_props.va_size;
   if (va_size == 0) {
      magma_physical_device_release(&chosen_pdev);
      vk_free(&instance->vk.alloc, device);
      return vk_startup_errorf(instance, VK_ERROR_INITIALIZATION_FAILED,
                               "magma reported empty GPU address space");
   }
   if (va_start == 0 && va_size > mem_align) {
      va_start = mem_align;
      va_size -= mem_align;
   }

   device->has_set_iova = true;
   device->has_vm_bind = true;
   device->has_sparse = false;
   device->has_sparse_prr = false;
   device->has_lazy_bos = false;
   device->has_iova_align = true;
   device->has_gpu_timestamp = false;
   device->va_start = va_start;
   device->va_size = va_size;

   uint32_t supported_cache_modes = 0;
   for (uint32_t i = 0; i < mem_props.memory_heap_count; i++) {
      if (mem_props.memory_heaps[i].heap_flags & MAGMA_HEAP_FLAG_CPU_VISIBLE_BIT)
         supported_cache_modes |= mem_props.memory_heaps[i].supported_cache_modes;
   }
   device->magma_supported_cache_modes = supported_cache_modes;
   device->has_cached_coherent_memory =
      (supported_cache_modes & MAGMA_CACHE_MODE_WRITE_BACK_COHERENT) != 0;

   device->has_preemption = false;
   device->is_perf_cntr_selectable = false;

   device->ubwc_config.highest_bank_bit = adreno_info.highest_bank_bit;
   device->ubwc_config.bank_swizzle_levels =
      adreno_info.ubwc_swizzle ? adreno_info.ubwc_swizzle : ~0u;
   device->ubwc_config.macrotile_mode =
      adreno_info.macrotile_mode <= FDL_MACROTILE_8_CHANNEL ?
      static_cast<enum fdl_macrotile_mode>(adreno_info.macrotile_mode) :
      FDL_MACROTILE_INVALID;

   device->heap.size = tu_get_system_heap_size(device);
   device->heap.flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;

   device->syncobj_type =
      vk_magma_sync_get_type(chosen_pdev, tu_magma_sync_init);
   device->sync_types[0] = &device->syncobj_type;
   if (!(device->syncobj_type.features & VK_SYNC_FEATURE_TIMELINE)) {
      device->timeline_type = vk_sync_timeline_get_type(&device->syncobj_type);
      device->sync_types[1] = &device->timeline_type.sync;
      device->sync_types[2] = NULL;
   } else {
      device->sync_types[1] = NULL;
   }

   instance->knl = &magma_knl_funcs;

   *out = device;
   return VK_SUCCESS;
}

void
tu_knl_magma_physical_device_finish(struct tu_physical_device *device)
{
   if (device->magma_physical_device) {
      magma_physical_device_t pdev =
         static_cast<magma_physical_device_t>(device->magma_physical_device);
      magma_physical_device_release(&pdev);
      device->magma_physical_device = NULL;
   }
}

static bool
tu_mod_list_contains(const VkImageDrmFormatModifierListCreateInfoEXT *mod_info,
                     uint64_t modifier)
{
   if (!mod_info)
      return true;
   for (uint32_t i = 0; i < mod_info->drmFormatModifierCount; i++) {
      if (mod_info->pDrmFormatModifiers[i] == modifier)
         return true;
   }
   return false;
}

VkResult
tu_magma_alloc_dedicated_image(
   struct tu_device *dev,
   struct tu_image *image,
   const VkImageCreateInfo *pCreateInfo,
   const VkImageDrmFormatModifierListCreateInfoEXT *mod_info,
   const struct wsi_image_create_info *wsi_info,
   uint64_t *modifier_out,
   VkSubresourceLayout *plane_layouts_out,
   bool *allocated_out)
{
   *allocated_out = false;

   if (!dev->physical_device->magma_dedicated_image_alloc || !dev->magma_dev)
      return VK_SUCCESS;

   if (pCreateInfo->imageType != VK_IMAGE_TYPE_2D ||
       pCreateInfo->mipLevels != 1 ||
       pCreateInfo->arrayLayers != 1 ||
       pCreateInfo->samples != VK_SAMPLE_COUNT_1_BIT ||
       (pCreateInfo->flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT))
      return VK_SUCCESS;

   const bool is_external =
      (image->vk.external_handle_types &
       (VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT |
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT)) != 0;
   if (!wsi_info && !is_external)
      return VK_SUCCESS;

   uint32_t drm_format = vk_magma_format_to_drm_format(pCreateInfo->format);
   if (drm_format == DRM_FORMAT_INVALID)
      return VK_SUCCESS;

   const bool mod_allows_ubwc =
      tu_mod_list_contains(mod_info, DRM_FORMAT_MOD_QCOM_COMPRESSED);
   const bool mod_allows_linear =
      tu_mod_list_contains(mod_info, DRM_FORMAT_MOD_LINEAR);

   bool force_linear =
      pCreateInfo->tiling == VK_IMAGE_TILING_LINEAR ||
      (wsi_info && wsi_info->scanout) ||
      !mod_allows_ubwc ||
      !tiling_possible(image->vk.format) ||
      (pCreateInfo->usage &
       (VK_IMAGE_USAGE_FRAGMENT_DENSITY_MAP_BIT_EXT |
        VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT)) != 0 ||
      ((pCreateInfo->usage &
        VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR) &&
       image->vk.extent.width < 16) ||
      (image->vk.compr_flags & VK_IMAGE_COMPRESSION_DISABLED_EXT) != 0 ||
      TU_DEBUG(NOUBWC) ||
      ((pCreateInfo->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) &&
       !dev->physical_device->info->props.ubwc_all_formats_compatible) ||
      !ubwc_possible(dev, image->vk.format, pCreateInfo->imageType,
                     pCreateInfo->flags, pCreateInfo->usage,
                     image->vk.stencil_usage,
                     dev->physical_device->info, pCreateInfo->samples,
                     pCreateInfo->mipLevels, dev->use_z24uint_s8uint);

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
         static_cast<magma_device_t>(dev->magma_dev), &create_info, &magma_buf);
      if (status == MAGMA_STATUS_UNIMPLEMENTED)
         return VK_SUCCESS;
      if (status != MAGMA_STATUS_SUCCESS || !magma_buf)
         return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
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
         return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "magma_buffer_get_properties failed: %d", status);
      }

      const bool valid_mod =
         (img_props.modifier == DRM_FORMAT_MOD_LINEAR && mod_allows_linear) ||
         (img_props.modifier == DRM_FORMAT_MOD_QCOM_COMPRESSED &&
          !force_linear && mod_allows_ubwc);
      const bool valid_layout =
         valid_mod &&
         buf_props.size > 0 &&
         img_props.num_planes >= 1 &&
         img_props.num_planes <= TU_MAX_PLANE_COUNT &&
         img_props.strides[0] > 0;

      if (!valid_layout) {
         magma_buffer_release(&magma_buf);
         if (!try_linear && mod_allows_linear) {
            try_linear = true;
            continue;
         }
         return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                          "host image alloc returned incompatible layout "
                          "(mod=0x%" PRIx64 ", planes=%u, size=%" PRIu64 ")",
                          img_props.modifier, img_props.num_planes, buf_props.size);
      }

      memset(plane_layouts_out, 0,
             sizeof(*plane_layouts_out) * TU_MAX_PLANE_COUNT);
      for (uint32_t p = 0; p < img_props.num_planes; p++) {
         plane_layouts_out[p].offset = img_props.offsets[p];
         plane_layouts_out[p].rowPitch = img_props.strides[p];
         plane_layouts_out[p].size = buf_props.size;
      }

      image->magma_dedicated_buf = static_cast<void *>(magma_buf);
      image->magma_dedicated_size = buf_props.size;
      image->magma_dedicated_cache_mode = buf_props.cache_mode;
      *modifier_out = img_props.modifier;
      *allocated_out = true;
      return VK_SUCCESS;
   }

   return VK_SUCCESS;
}

void
tu_magma_release_dedicated_image(struct tu_image *image)
{
   if (image->magma_dedicated_buf) {
      magma_buffer_t mbuf =
         static_cast<magma_buffer_t>(image->magma_dedicated_buf);
      magma_buffer_release(&mbuf);
      image->magma_dedicated_buf = NULL;
      image->magma_dedicated_size = 0;
      image->magma_dedicated_cache_mode = 0;
   }
}

VkResult
tu_magma_bo_init_dedicated(struct tu_device *dev,
                           struct vk_object_base *base,
                           struct tu_bo **out_bo,
                           struct tu_image *image,
                           uint64_t align,
                           uint64_t client_iova,
                           enum tu_bo_alloc_flags flags,
                           const char *name)
{
   struct tu_instance *instance = dev->physical_device->instance;
   magma_buffer_t magma_buf =
      static_cast<magma_buffer_t>(image->magma_dedicated_buf);
   if (!magma_buf)
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

   uint64_t size = align64(image->magma_dedicated_size, os_page_size);
   align = MAX2(align, dev->physical_device->magma_mem_alignment);

   uint64_t iova = 0;
   mtx_lock(&dev->vma_mutex);
   VkResult result = tu_allocate_userspace_iova(
      dev, size, align, client_iova, flags, &iova);
   mtx_unlock(&dev->vma_mutex);
   if (result != VK_SUCCESS)
      return result;

   magma_status_t status = magma_vm_map_buffer(dev, magma_buf, iova, size, flags);
   if (status != MAGMA_STATUS_SUCCESS) {
      mtx_lock(&dev->vma_mutex);
      util_vma_heap_free(&dev->vma, iova, size);
      mtx_unlock(&dev->vma_mutex);
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "magma_vm_map_buffer (dedicated) failed: %d", status);
   }

   uint32_t handle = magma_alloc_bo_handle(dev);
   struct tu_bo *bo = tu_device_lookup_bo(dev, handle);
   memset(bo, 0, sizeof(*bo));
   bo->gem_handle = handle;
   bo->magma_buf = static_cast<void *>(magma_buf);
   bo->size = size;
   bo->iova = iova;
   bo->name = tu_debug_bos_add(dev, size, name);
   bo->refcnt = 1;
   bo->base = base;
   bo->dump = (flags & TU_BO_ALLOC_ALLOW_DUMP) != 0;
   bo->unique_id = bo->gem_handle;
   if (image->magma_dedicated_cache_mode == MAGMA_CACHE_MODE_WRITE_BACK)
      bo->cached_non_coherent = true;

   /* Ownership transferred from image to BO. */
   image->magma_dedicated_buf = NULL;

   vk_address_binding_report(&instance->vk, base ? base : &dev->vk.base,
                             bo->iova, bo->size,
                             VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT);

   *out_bo = bo;
   return VK_SUCCESS;
}
