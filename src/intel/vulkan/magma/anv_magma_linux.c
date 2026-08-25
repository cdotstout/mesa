/*
 * Copyright 2026 The Magma GPU Project
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#ifdef MAJOR_IN_SYSMACROS
#include <sys/sysmacros.h>
#endif
#include <unistd.h>
#include <xf86drm.h>

#include "anv_private.h"
#include "anv_linux.h"
#include "util/os_file.h"
#include "util/os_mman.h"
#include "magma/anv_magma.h"

static int
anv_magma_bo_export_fd(struct anv_device *device, struct anv_bo *bo)
{
   if (!device->magma || bo->gem_handle == 0)
      return -EINVAL;

   magma_buffer_t magma_buf = anv_magma_get_buffer(device, bo->gem_handle);
   if (!magma_buf)
      return -ENOENT;

   struct magma_handle handle = { 0 };
   magma_status_t status = magma_buffer_export(magma_buf, &handle);
   if (status != MAGMA_STATUS_SUCCESS || handle.os_handle < 0)
      return -ENOMEM;

   return (int)handle.os_handle;
}

static uint32_t
anv_magma_bo_import_fd(struct anv_device *device, int fd)
{
   if (!device->magma || !device->magma->device || fd < 0)
      return 0;

   off_t raw_size = lseek(fd, 0, SEEK_END);
   if (raw_size <= 0)
      return 0;
   lseek(fd, 0, SEEK_SET);

   int dup_fd = os_dupfd_cloexec(fd);
   if (dup_fd < 0)
      return 0;

   const struct anv_physical_device *pdev = device->physical;
   uint32_t heap_mask = pdev->magma_sysmem_heap_mask;
   uint32_t cache_modes = pdev->magma_sysmem_cache_modes;
   if (heap_mask == 0) {
      heap_mask = pdev->magma_vram_vis_heap_mask;
      cache_modes = pdev->magma_vram_cache_modes;
   }
   magma_cache_mode_t cache_mode = MAGMA_CACHE_MODE_NONE;
   if (cache_modes & MAGMA_CACHE_MODE_WRITE_BACK_COHERENT)
      cache_mode = MAGMA_CACHE_MODE_WRITE_BACK_COHERENT;
   else if (cache_modes & MAGMA_CACHE_MODE_WRITE_COMBINING)
      cache_mode = MAGMA_CACHE_MODE_WRITE_COMBINING;
   else if (cache_modes & MAGMA_CACHE_MODE_WRITE_BACK)
      cache_mode = MAGMA_CACHE_MODE_WRITE_BACK;
   else if (cache_modes & MAGMA_CACHE_MODE_UNCACHED)
      cache_mode = MAGMA_CACHE_MODE_UNCACHED;

   struct magma_import_handle_info import_info = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_IMPORT_HANDLE_INFO,
         .size = sizeof(import_info),
         .p_next = NULL,
      },
      .handle = {
         .os_handle = dup_fd,
         .handle_type = MAGMA_HANDLE_TYPE_MEM_DMABUF,
      },
   };
   struct magma_create_buffer_info info = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_CREATE_BUFFER_INFO,
         .size = sizeof(info),
         .p_next = &import_info,
      },
      .size = (uint64_t)raw_size,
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
      return 0;

   uint32_t gem_handle = anv_magma_register_buffer(device, magma_buf);
   if (!gem_handle) {
      magma_buffer_release(&magma_buf);
      return 0;
   }
   return gem_handle;
}

void *
anv_magma_linux_gem_mmap_placed(struct anv_device *device, struct anv_bo *bo,
                                uint64_t offset, uint64_t size,
                                void *placed_addr)
{
   int prime_fd = anv_magma_bo_export_fd(device, bo);
   if (prime_fd < 0)
      return MAP_FAILED;

   void *map = os_mmap(placed_addr, size, PROT_READ | PROT_WRITE,
                       MAP_FIXED | MAP_SHARED, prime_fd, offset);
   close(prime_fd);
   return map;
}

static VkResult
anv_magma_get_bo_tiling(struct anv_device *device, struct anv_bo *bo,
                        enum isl_tiling *tiling_out)
{
   *tiling_out = ISL_TILING_LINEAR;
   return VK_SUCCESS;
}

static VkResult
anv_magma_set_bo_tiling(struct anv_device *device, struct anv_bo *bo,
                        uint32_t row_pitch_B, enum isl_tiling tiling)
{
   return VK_SUCCESS;
}

static int
anv_magma_perf_open(struct anv_device *device, struct anv_queue *queue,
                    uint64_t metric_id)
{
   return -1;
}

static void
anv_magma_perf_close(struct anv_device *device)
{
}

const struct anv_linux_sys_driver_ops anv_magma_linux_sys_driver_ops = {
   .bo_export_fd = anv_magma_bo_export_fd,
   .bo_import_fd = anv_magma_bo_import_fd,
   .get_bo_tiling = anv_magma_get_bo_tiling,
   .set_bo_tiling = anv_magma_set_bo_tiling,
   .perf_open = anv_magma_perf_open,
   .perf_close = anv_magma_perf_close,
};

void
anv_magma_linux_physical_device_init_fd(struct anv_physical_device *device,
                                        const char *primary_path,
                                        const char *path,
                                        int fd)
{
   (void)fd;
   drmDevicePtr devices[8];
   int num_devices = 0;

   if (!primary_path && !path) {
      num_devices = drmGetDevices2(0, devices, ARRAY_SIZE(devices));
      if (num_devices > 0) {
         drmDevicePtr matched = NULL;
         for (int i = 0; i < num_devices; i++) {
            if (!(devices[i]->available_nodes & (1 << DRM_NODE_RENDER)))
               continue;
            if (devices[i]->bustype == DRM_BUS_PCI &&
                devices[i]->businfo.pci->domain == device->info.pci_domain &&
                devices[i]->businfo.pci->bus == device->info.pci_bus &&
                devices[i]->businfo.pci->dev == device->info.pci_dev &&
                devices[i]->businfo.pci->func == device->info.pci_func) {
               matched = devices[i];
               break;
            }
            if (!matched)
               matched = devices[i];
         }
         if (matched) {
            if (matched->available_nodes & (1 << DRM_NODE_PRIMARY))
               primary_path = matched->nodes[DRM_NODE_PRIMARY];
            if (matched->available_nodes & (1 << DRM_NODE_RENDER))
               path = matched->nodes[DRM_NODE_RENDER];
         }
      } else {
         primary_path = "/dev/dri/card0";
         path = "/dev/dri/renderD128";
      }
   }

   if (path && device->path[0] == '\0') {
      snprintf(device->path, ARRAY_SIZE(device->path), "%s", path);
   }

   int master_fd = -1;
   if (primary_path && device->instance->vk.enabled_extensions.KHR_display) {
      master_fd = open(primary_path, O_RDWR | O_CLOEXEC);
   }
   device->master_fd = master_fd;

   struct stat st;
   if (primary_path && stat(primary_path, &st) == 0) {
      device->has_master = true;
      device->master_major = major(st.st_rdev);
      device->master_minor = minor(st.st_rdev);
   } else {
      device->has_master = false;
      device->master_major = 0;
      device->master_minor = 0;
   }

   if (path && stat(path, &st) == 0) {
      device->has_local = true;
      device->local_major = major(st.st_rdev);
      device->local_minor = minor(st.st_rdev);
   } else {
      device->has_local = false;
      device->local_major = 0;
      device->local_minor = 0;
   }

   if (num_devices > 0)
      drmFreeDevices(devices, num_devices);
}

void
anv_magma_linux_physical_device_finish_fd(struct anv_physical_device *device)
{
   if (device->master_fd >= 0) {
      close(device->master_fd);
      device->master_fd = -1;
   }
}
