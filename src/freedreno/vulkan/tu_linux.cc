/*
 * Copyright © 2016 Red Hat.
 * Copyright © 2016 Bas Nieuwenhuizen
 * SPDX-License-Identifier: MIT
 *
 * based in part on anv driver which is:
 * Copyright © 2015 Intel Corporation
 */

#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef MAJOR_IN_MKDEV
#include <sys/mkdev.h>
#endif
#ifdef MAJOR_IN_SYSMACROS
#include <sys/sysmacros.h>
#endif

#include "drm-uapi/drm_fourcc.h"
#ifdef HAVE_LIBDRM
#include <xf86drmMode.h>
#include "util/libdrm.h"
#endif

#include "tu_device.h"
#include "tu_image.h"
#include "tu_knl.h"
#include "tu_linux.h"

VkResult
tu_linux_bo_unmap(struct tu_device *dev, struct tu_bo *bo, bool reserve)
{
   if (reserve) {
      void *map = mmap(bo->map, bo->size, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
      if (map == MAP_FAILED)
         return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED,
                          "Failed to replace mapping with reserved memory");
   } else {
      munmap(bo->map, bo->size);
   }

   bo->map = NULL;

   return VK_SUCCESS;
}

VkResult
tu_linux_enumerate_kgsl(struct tu_instance *instance)
{
#ifdef TU_HAS_KGSL
   static const char path[] = "/dev/kgsl-3d0";
   int fd = open(path, O_RDWR | O_CLOEXEC);
   if (fd >= 0) {
      VkResult result = tu_knl_kgsl_load(instance, fd);
      if (result != VK_SUCCESS) {
         close(fd);
         return result;
      }

      if (TU_DEBUG(STARTUP))
         mesa_logi("Found compatible device '%s'.", path);

      return result;
   } else if (errno != ENOENT) {
      return vk_errorf(instance, VK_ERROR_INITIALIZATION_FAILED,
                       "failed to open device %s", path);
   }
#endif
   return VK_ERROR_INCOMPATIBLE_DRIVER;
}

#ifdef HAVE_LIBDRM
/**
 * Enumeration entrypoint for drm devices
 */
VkResult
tu_linux_physical_device_try_create(struct vk_instance *vk_instance,
                                    struct _drmDevice *drm_device,
                                    struct vk_physical_device **out)
{
   struct tu_instance *instance =
      container_of(vk_instance, struct tu_instance, vk);

   /* Note that "msm" is a platform device, but "virtio_gpu" is a pci
    * device.  In general we shouldn't care about the bus type.
    */
   if (!(drm_device->available_nodes & (1 << DRM_NODE_RENDER)))
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   const char *primary_path = drm_device->nodes[DRM_NODE_PRIMARY];
   const char *path = drm_device->nodes[DRM_NODE_RENDER];
   drmVersionPtr version;
   int fd;
   int master_fd = -1;

   fd = open(path, O_RDWR | O_CLOEXEC);
   if (fd < 0) {
      return vk_startup_errorf(instance, VK_ERROR_INCOMPATIBLE_DRIVER,
                               "failed to open device %s", path);
   }

   version = drmGetVersion(fd);
   if (!version) {
      close(fd);
      return vk_startup_errorf(instance, VK_ERROR_INCOMPATIBLE_DRIVER,
                               "failed to query kernel driver version for device %s",
                               path);
   }

   struct tu_physical_device *device = NULL;

   VkResult result = VK_ERROR_INCOMPATIBLE_DRIVER;

#ifdef TU_HAS_VIRTIO
   if (debug_get_bool_option("FD_FORCE_VTEST", false)) {
      result = tu_knl_drm_virtio_load(instance, -1, version, &device);
      path = "";
   } else
#endif
   if (strcmp(version->name, "msm") == 0) {
#ifdef TU_HAS_MSM
      result = tu_knl_drm_msm_load(instance, fd, version, &device);
#endif
   } else if (strcmp(version->name, "virtio_gpu") == 0) {
#ifdef TU_HAS_MAGMA
      result = tu_knl_magma_load(instance, fd, version, &device);
#endif
#ifdef TU_HAS_VIRTIO
      if (result != VK_SUCCESS)
         result = tu_knl_drm_virtio_load(instance, fd, version, &device);
#endif
   } else if (TU_DEBUG(STARTUP)) {
      result = vk_startup_errorf(instance, VK_ERROR_INCOMPATIBLE_DRIVER,
                                 "device %s (%s) is not compatible with turnip",
                                 path, version->name);
   }

   if (result != VK_SUCCESS)
      goto out;

   assert(device);

   if (instance->vk.enabled_extensions.KHR_display) {
      master_fd = open(primary_path, O_RDWR | O_CLOEXEC);
      /* The GPU and display controller can be separate DRM devices. */
      if (master_fd >= 0 && !drmIsKMS(master_fd)) {
         close(master_fd);
         master_fd = -1;
      }
   }

   device->master_fd = master_fd;
   device->kgsl_dma_fd = -1;

   assert(strlen(path) < ARRAY_SIZE(device->fd_path));
   snprintf(device->fd_path, ARRAY_SIZE(device->fd_path), "%s", path);

   struct stat st;

   if (stat(primary_path, &st) == 0) {
      device->has_master = true;
      device->master_major = major(st.st_rdev);
      device->master_minor = minor(st.st_rdev);
   } else {
      device->has_master = false;
      device->master_major = 0;
      device->master_minor = 0;
   }

   if (strlen(path) == 0) {
      /* if vtest, then fake it: */
      device->has_local = true;
      device->local_major = 226;
      device->local_minor = 128;
   } else if (stat(path, &st) == 0) {
      device->has_local = true;
      device->local_major = major(st.st_rdev);
      device->local_minor = minor(st.st_rdev);
   } else {
      result = vk_errorf(instance, VK_ERROR_INITIALIZATION_FAILED,
                         "failed to stat DRM render node %s", path);
      goto out;
   }

   result = tu_physical_device_init(device, instance);
   if (result != VK_SUCCESS)
      goto out;

   if (TU_DEBUG(STARTUP))
      mesa_logi("Found compatible device '%s' (%s).", path, version->name);

   *out = &device->vk;

out:
   if (result != VK_SUCCESS) {
#ifdef TU_HAS_MAGMA
      if (device)
         tu_knl_magma_physical_device_finish(device);
#endif
      if (master_fd != -1)
         close(master_fd);
      close(fd);
      vk_free(&instance->vk.alloc, device);
   }

   drmFreeVersion(version);

   return result;
}
#endif /* HAVE_LIBDRM */

void
tu_linux_physical_device_finish_fd(struct tu_physical_device *device)
{
   if (device->local_fd >= 0)
      close(device->local_fd);
   if (device->master_fd != -1)
      close(device->master_fd);
   if (device->kgsl_dma_fd != -1)
      close(device->kgsl_dma_fd);
}

VkResult
tu_linux_import_memory_fd(struct tu_device *device,
                          struct tu_device_memory *mem,
                          uint64_t size,
                          uint64_t alignment,
                          enum tu_bo_alloc_flags alloc_flags,
                          const VkImportMemoryFdInfoKHR *fd_info)
{
   assert(fd_info->handleType ==
             VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT ||
          fd_info->handleType ==
             VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);

   /*
    * TODO Importing the same fd twice gives us the same handle without
    * reference counting.  We need to maintain a per-instance handle-to-bo
    * table and add reference count to tu_bo.
    */
   VkResult result = tu_bo_init_dmabuf(device, &mem->bo, size, alignment,
                                       alloc_flags, fd_info->fd);
   if (result == VK_SUCCESS) {
      /* take ownership and close the fd */
      close(fd_info->fd);
   }

   return result;
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_GetMemoryFdKHR(VkDevice _device,
                  const VkMemoryGetFdInfoKHR *pGetFdInfo,
                  int *pFd)
{
   VK_FROM_HANDLE(tu_device, device, _device);
   VK_FROM_HANDLE(tu_device_memory, memory, pGetFdInfo->memory);

   assert(pGetFdInfo->sType == VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR);

   /* At the moment, we support only the below handle types. */
   assert(pGetFdInfo->handleType ==
             VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT ||
          pGetFdInfo->handleType ==
             VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);

   int prime_fd = tu_bo_export_dmabuf(device, memory->bo);
   if (prime_fd < 0)
      return vk_error(device, VK_ERROR_OUT_OF_DEVICE_MEMORY);

   *pFd = prime_fd;

   if (memory->image) {
      struct fdl_layout *l = &memory->image->layout[0];
      uint64_t modifier;
      if (l->ubwc) {
         modifier = DRM_FORMAT_MOD_QCOM_COMPRESSED;
      } else if (l->tile_mode == 2) {
         modifier = DRM_FORMAT_MOD_QCOM_TILED2;
      } else if (l->tile_mode == 3) {
         modifier = DRM_FORMAT_MOD_QCOM_TILED3;
      } else {
         assert(!l->tile_mode);
         modifier = DRM_FORMAT_MOD_LINEAR;
      }
      struct fdl_metadata metadata = {
         .modifier = modifier,
      };
      tu_bo_set_metadata(device, memory->bo, &metadata, sizeof(metadata));
   }

   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
tu_GetMemoryFdPropertiesKHR(VkDevice _device,
                            VkExternalMemoryHandleTypeFlagBits handleType,
                            int fd,
                            VkMemoryFdPropertiesKHR *pMemoryFdProperties)
{
   VK_FROM_HANDLE(tu_device, device, _device);
   assert(handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT);
   pMemoryFdProperties->memoryTypeBits =
      (1 << device->physical_device->memory.non_lazy_type_count) - 1;
   return VK_SUCCESS;
}
