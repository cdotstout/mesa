/*
 * Copyright © 2015 Intel Corporation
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

#include <sys/mman.h>
#include <sys/syscall.h>

#include "util/anon_file.h"
#include "anv_private.h"

static void
stub_gem_close(struct anv_device *device, struct anv_bo *bo)
{
   close(bo->gem_handle);
}

static uint32_t
stub_gem_create(struct anv_device *device,
                const struct intel_memory_class_instance **regions,
                uint16_t num_regions, uint64_t size,
                enum anv_bo_alloc_flags alloc_flags,
                uint64_t *actual_size)
{
   int fd = os_create_anonymous_file(size, "fake bo");
   if (fd == -1)
      return 0;

   assert(fd != 0);

   *actual_size = size;
   return fd;
}

static void *
stub_gem_mmap(struct anv_device *device, struct anv_bo *bo, uint64_t offset,
              uint64_t size, void *placed_addr)
{
   return mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, bo->gem_handle,
               offset);
}

static VkResult
stub_queue_exec_locked(struct anv_queue *queue,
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
   return VK_ERROR_UNKNOWN;
}

static VkResult
stub_queue_exec_async(struct anv_async_submit *submit,
                      uint32_t wait_count,
                      const struct vk_sync_wait *waits,
                      uint32_t signal_count,
                      const struct vk_sync_signal *signals)
{
   return VK_ERROR_UNKNOWN;
}

static uint32_t
stub_bo_alloc_flags_to_bo_flags(struct anv_device *device,
                                enum anv_bo_alloc_flags alloc_flags)
{
   return 0;
}

static uint32_t
stub_gem_create_userptr(struct anv_device *device, void *mem, uint64_t size)
{
   int fd = os_create_anonymous_file(size, "fake bo");
   if (fd == -1)
      return 0;

   assert(fd != 0);

   return fd;
}

int
anv_gem_bo_export_fd(struct anv_device *device, struct anv_bo *bo)
{
   return -1;
}

uint32_t
anv_gem_bo_import_fd(struct anv_device *device, int fd)
{
   return 0;
}

static uint32_t
stub_queue_get_exec_id(struct anv_queue *queue)
{
   return 0;
}

static VkResult
stub_import_bo_alloc_flags_to_bo_flags(struct anv_device *device,
                                       struct anv_bo *bo,
                                       enum anv_bo_alloc_flags alloc_flags,
                                       uint32_t *bo_flags)
{
   return VK_SUCCESS;
}

static VkResult
stub_vm_bind(struct anv_device *device, struct anv_sparse_submission *submit,
             enum anv_vm_bind_flags flags)
{
   return VK_SUCCESS;
}

static VkResult
stub_vm_bind_bo(struct anv_device *device, struct anv_bo *bo)
{
   return VK_SUCCESS;
}

static VkResult
stub_bo_unmap(struct anv_device *device, struct anv_bo *bo,
              void *map, size_t map_size, bool replace)
{
   if (replace)
      return VK_ERROR_MEMORY_MAP_FAILED;

   VG(VALGRIND_FREELIKE_BLOCK(map, 0));
   munmap(map, map_size);
   return VK_SUCCESS;
}

static VkResult
stub_physical_device_get_parameters(struct anv_physical_device *device)
{
   if (device->info.ver >= 12)
      device->sparse_type = ANV_SPARSE_TYPE_TRTT;

   return VK_SUCCESS;
}

static VkResult
stub_physical_device_init_memory_types(struct anv_physical_device *device)
{
   return VK_SUCCESS;
}

static void
stub_physical_device_init_sync(struct anv_physical_device *device)
{
}

static VkResult
stub_device_setup_context_or_vm(struct anv_device *device,
                                const VkDeviceCreateInfo *pCreateInfo,
                                const uint32_t num_queues)
{
   return VK_SUCCESS;
}

static bool
stub_device_destroy_context_or_vm(struct anv_device *device)
{
   return true;
}

static VkResult
stub_device_check_status(struct vk_device *vk_device)
{
   return VK_SUCCESS;
}

static VkResult
stub_create_engine(struct anv_device *device,
                   struct anv_queue *queue,
                   const VkDeviceQueueCreateInfo *pCreateInfo)
{
   return VK_SUCCESS;
}

static void
stub_destroy_engine(struct anv_device *device, struct anv_queue *queue)
{
}

static VkResult
stub_device_open(struct anv_device *device,
                 const struct anv_physical_device *physical_device)
{
   device->fd = -1;
   return VK_SUCCESS;
}

static void
stub_device_close(struct anv_device *device)
{
}

bool
anv_gem_read_render_timestamp(int fd, enum intel_kmd_type kmd_type,
                              uint64_t *timestamp)
{
   return false;
}

bool
anv_gem_read_correlate_cpu_gpu_timestamp(int fd,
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

bool
anv_gem_update_memory_info(struct intel_device_info *devinfo, int fd)
{
   return false;
}

static void
stub_physical_device_init_fd(struct anv_physical_device *device,
                             const char *primary_path,
                             const char *path,
                             int fd)
{
}

static void
stub_physical_device_finish_fd(struct anv_physical_device *device)
{
}

static const struct anv_linux_sys_driver_ops stub_linux_sys_driver_ops = {
   .bo_export_fd = anv_gem_bo_export_fd,
   .bo_import_fd = anv_gem_bo_import_fd,
};

const struct anv_kmd_backend *anv_stub_kmd_backend_get(void)
{
   static const struct anv_kmd_backend stub_backend = {
      .linux_sys_driver_ops = &stub_linux_sys_driver_ops,
      .gem_create = stub_gem_create,
      .gem_create_userptr = stub_gem_create_userptr,
      .gem_close = stub_gem_close,
      .gem_mmap = stub_gem_mmap,
      .bo_unmap = stub_bo_unmap,
      .vm_bind = stub_vm_bind,
      .vm_bind_bo = stub_vm_bind_bo,
      .vm_unbind_bo = stub_vm_bind_bo,
      .queue_exec_locked = stub_queue_exec_locked,
      .queue_exec_async = stub_queue_exec_async,
      .queue_get_exec_id = stub_queue_get_exec_id,
      .bo_alloc_flags_to_bo_flags = stub_bo_alloc_flags_to_bo_flags,
      .import_bo_alloc_flags_to_bo_flags = stub_import_bo_alloc_flags_to_bo_flags,
      .physical_device_init_fd = stub_physical_device_init_fd,
      .physical_device_finish_fd = stub_physical_device_finish_fd,
      .physical_device_get_parameters = stub_physical_device_get_parameters,
      .physical_device_init_memory_types = stub_physical_device_init_memory_types,
      .physical_device_init_sync = stub_physical_device_init_sync,
      .device_open = stub_device_open,
      .device_close = stub_device_close,
      .device_setup_context_or_vm = stub_device_setup_context_or_vm,
      .device_destroy_context_or_vm = stub_device_destroy_context_or_vm,
      .device_check_status = stub_device_check_status,
      .create_engine = stub_create_engine,
      .destroy_engine = stub_destroy_engine,
      .update_memory_info = anv_gem_update_memory_info,
      .read_render_timestamp = anv_gem_read_render_timestamp,
      .read_correlate_cpu_gpu_timestamp = anv_gem_read_correlate_cpu_gpu_timestamp,
   };
   return &stub_backend;
}
