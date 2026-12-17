/*
 * Copyright 2026 The Magma GPU Project
 * SPDX-License-Identifier: MIT
 */

#include "vk_magma_sync.h"

#include <assert.h>
#include <stddef.h>

#include "util/detect_os.h"
#if DETECT_OS_LINUX
#include "util/os_file.h"
#endif
#if DETECT_OS_FUCHSIA
#include <zircon/syscalls.h>
#include <zircon/types.h>
#endif
#include "util/os_time.h"
#include "util/stack_array.h"

#include "vk_device.h"
#include "vk_log.h"
#include "vk_util.h"

static VkResult
vk_magma_status_to_vk_result(magma_status_t status)
{
   switch (status) {
   case MAGMA_STATUS_TIMED_OUT:
      return VK_TIMEOUT;
   case MAGMA_STATUS_MEMORY_ERROR:
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   case MAGMA_STATUS_CONTEXT_KILLED:
   default:
      return VK_ERROR_DEVICE_LOST;
   }
}

static struct vk_magma_sync *
to_magma_sync(struct vk_sync *sync)
{
   assert(vk_sync_type_is_magma_sync(sync->type));
   return container_of(sync, struct vk_magma_sync, base);
}

VkResult
vk_magma_sync_init(struct vk_device *device,
                   magma_device_t magma_dev,
                   struct vk_sync *sync,
                   uint64_t initial_value)
{
   struct vk_magma_sync *msync = to_magma_sync(sync);

   magma_semaphore_use_flags_t use_flags = 0;
   if (sync->flags & VK_SYNC_IS_SHAREABLE)
      use_flags |= MAGMA_SEMAPHORE_USE_FLAGS_EXPORTABLE;

   struct magma_create_semaphore_info info = {
      .header = {
         .s_type = MAGMA_STRUCTURE_TYPE_CREATE_SEMAPHORE_INFO,
         .size = sizeof(info),
         .p_next = NULL,
      },
      .semaphore_type = (sync->flags & VK_SYNC_IS_TIMELINE) ?
                        MAGMA_SEMAPHORE_TYPE_TIMELINE :
                        MAGMA_SEMAPHORE_TYPE_BINARY,
      .use_flags = use_flags,
      .initial_point = initial_value,
   };

   magma_status_t status =
      magma_device_create_semaphore(magma_dev, &info, &msync->semaphore);
   if (status != MAGMA_STATUS_SUCCESS) {
      VkResult err = status == MAGMA_STATUS_CONTEXT_KILLED ?
                     VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_DEVICE_MEMORY;
      return vk_errorf(device, err,
                       "magma_device_create_semaphore failed: %d", status);
   }

   if (!(sync->flags & VK_SYNC_IS_TIMELINE) && initial_value) {
      status = magma_semaphore_signal(msync->semaphore);
      if (status != MAGMA_STATUS_SUCCESS) {
         magma_semaphore_release(&msync->semaphore);
         msync->semaphore = NULL;
         return vk_errorf(device, vk_magma_status_to_vk_result(status),
                          "magma_semaphore_signal failed: %d", status);
      }
   }

   return VK_SUCCESS;
}

void
vk_magma_sync_finish(struct vk_device *device,
                     struct vk_sync *sync)
{
   struct vk_magma_sync *msync = to_magma_sync(sync);

   if (msync->semaphore) {
      magma_semaphore_release(&msync->semaphore);
      msync->semaphore = NULL;
   }
}

static VkResult
vk_magma_sync_reset(struct vk_device *device,
                    struct vk_sync *sync)
{
   struct vk_magma_sync *msync = to_magma_sync(sync);

   magma_status_t status = magma_semaphore_reset(msync->semaphore);
   if (status != MAGMA_STATUS_SUCCESS)
      return vk_errorf(device, vk_magma_status_to_vk_result(status),
                       "magma_semaphore_reset failed: %d", status);

   return VK_SUCCESS;
}

static VkResult
vk_magma_sync_signal(struct vk_device *device,
                     struct vk_sync *sync,
                     uint64_t value)
{
   struct vk_magma_sync *msync = to_magma_sync(sync);

   magma_status_t status;
   if (sync->flags & VK_SYNC_IS_TIMELINE)
      status = magma_semaphore_timeline_signal(msync->semaphore, value);
   else
      status = magma_semaphore_signal(msync->semaphore);

   if (status != MAGMA_STATUS_SUCCESS)
      return vk_errorf(device, vk_magma_status_to_vk_result(status),
                       "magma_semaphore_signal failed: %d", status);

   return VK_SUCCESS;
}

static VkResult
vk_magma_sync_get_value(struct vk_device *device,
                        struct vk_sync *sync,
                        uint64_t *value)
{
   struct vk_magma_sync *msync = to_magma_sync(sync);

   magma_status_t status =
      magma_semaphore_timeline_query(msync->semaphore, value);
   if (status != MAGMA_STATUS_SUCCESS)
      return vk_errorf(device, vk_magma_status_to_vk_result(status),
                       "magma_semaphore_timeline_query failed: %d", status);

   return VK_SUCCESS;
}

/* Magma wait calls take a relative timeout in nanoseconds (0 = poll,
 * MAGMA_TIMEOUT_INFINITE = wait indefinitely), whereas Mesa's vk_sync
 * passes an absolute monotonic deadline.
 */
static uint64_t
vk_magma_abs_to_rel_timeout_ns(uint64_t abs_timeout_ns)
{
   if (abs_timeout_ns == 0)
      return 0;
   if (abs_timeout_ns == OS_TIMEOUT_INFINITE)
      return MAGMA_TIMEOUT_INFINITE;
   uint64_t now_ns = (uint64_t)os_time_get_nano();
   return abs_timeout_ns > now_ns ? abs_timeout_ns - now_ns : 0;
}

static VkResult
vk_magma_sync_wait(struct vk_device *device,
                   struct vk_sync *sync,
                   uint64_t wait_value,
                   enum vk_sync_wait_flags wait_flags,
                   uint64_t abs_timeout_ns)
{
   struct vk_magma_sync *msync = to_magma_sync(sync);
   uint64_t rel_timeout_ns = vk_magma_abs_to_rel_timeout_ns(abs_timeout_ns);

   uint32_t magma_flags = 0;
   if (wait_flags & VK_SYNC_WAIT_PENDING)
      magma_flags |= MAGMA_SEMAPHORE_WAIT_FLAGS_WAIT_PENDING;

   magma_status_t status;
   if ((sync->flags & VK_SYNC_IS_TIMELINE) ||
       (wait_flags & VK_SYNC_WAIT_PENDING)) {
      if ((sync->flags & VK_SYNC_IS_TIMELINE) && wait_value == 0)
         return VK_SUCCESS;

      status = magma_semaphore_timeline_wait(msync->semaphore,
                                             wait_value,
                                             rel_timeout_ns,
                                             magma_flags);
   } else {
      status = magma_semaphore_wait(msync->semaphore, rel_timeout_ns);
   }

   if (status == MAGMA_STATUS_TIMED_OUT)
      return VK_TIMEOUT;
   if (status != MAGMA_STATUS_SUCCESS)
      return vk_errorf(device, vk_magma_status_to_vk_result(status),
                       "magma_semaphore_wait failed: %d", status);

   return VK_SUCCESS;
}

static VkResult
vk_magma_sync_wait_many(struct vk_device *device,
                        uint32_t wait_count,
                        const struct vk_sync_wait *waits,
                        enum vk_sync_wait_flags wait_flags,
                        uint64_t abs_timeout_ns)
{
   if (wait_count == 0)
      return VK_SUCCESS;

   STACK_ARRAY(magma_semaphore_t, semaphores, wait_count);
   STACK_ARRAY(uint64_t, points, wait_count);
   if (!semaphores || !points) {
      STACK_ARRAY_FINISH(semaphores);
      STACK_ARRAY_FINISH(points);
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   uint32_t count = 0;
   bool has_timeline = false;
   for (uint32_t i = 0; i < wait_count; i++) {
      struct vk_magma_sync *msync = to_magma_sync(waits[i].sync);
      if (waits[i].sync->flags & VK_SYNC_IS_TIMELINE) {
         if (waits[i].wait_value == 0) {
            if (wait_flags & VK_SYNC_WAIT_ANY) {
               STACK_ARRAY_FINISH(semaphores);
               STACK_ARRAY_FINISH(points);
               return VK_SUCCESS;
            }
            continue;
         }
         has_timeline = true;
         points[count] = waits[i].wait_value;
      } else {
         points[count] = 0;
      }
      semaphores[count] = msync->semaphore;
      count++;
   }

   if (count == 0) {
      STACK_ARRAY_FINISH(semaphores);
      STACK_ARRAY_FINISH(points);
      return VK_SUCCESS;
   }

   magma_semaphore_wait_flags_t magma_flags = 0;
   if (wait_flags & VK_SYNC_WAIT_PENDING)
      magma_flags |= MAGMA_SEMAPHORE_WAIT_FLAGS_WAIT_PENDING;
   if (wait_flags & VK_SYNC_WAIT_ANY)
      magma_flags |= MAGMA_SEMAPHORE_WAIT_FLAGS_WAIT_ANY;

   uint64_t rel_timeout_ns = vk_magma_abs_to_rel_timeout_ns(abs_timeout_ns);
   magma_status_t status = magma_semaphore_wait_many(
      semaphores, has_timeline ? points : NULL, count, magma_flags,
      rel_timeout_ns);

   STACK_ARRAY_FINISH(semaphores);
   STACK_ARRAY_FINISH(points);

   if (status == MAGMA_STATUS_TIMED_OUT)
      return VK_TIMEOUT;
   if (status != MAGMA_STATUS_SUCCESS)
      return vk_errorf(device, vk_magma_status_to_vk_result(status),
                       "magma_semaphore_wait_many failed: %d", status);

   return VK_SUCCESS;
}

static VkResult
vk_magma_sync_move(struct vk_device *device,
                   struct vk_sync *dst,
                   struct vk_sync *src)
{
   struct vk_magma_sync *dst_msync = to_magma_sync(dst);
   struct vk_magma_sync *src_msync = to_magma_sync(src);

   if (!(dst->flags & VK_SYNC_IS_SHARED) &&
       !(src->flags & VK_SYNC_IS_SHARED)) {
      VkResult result = vk_magma_sync_reset(device, dst);
      if (unlikely(result != VK_SUCCESS))
         return result;

      SWAP(dst_msync->semaphore, src_msync->semaphore);
      return VK_SUCCESS;
   }

   struct magma_handle handle = { 0 };
   magma_status_t status = magma_semaphore_export(src_msync->semaphore, &handle);
   if (status != MAGMA_STATUS_SUCCESS)
      return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "magma_semaphore_export failed: %d", status);

   status = magma_semaphore_import(dst_msync->semaphore, &handle);
   if (status != MAGMA_STATUS_SUCCESS)
      return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "magma_semaphore_import failed: %d", status);

   return vk_magma_sync_reset(device, src);
}

#if DETECT_OS_LINUX
static VkResult
vk_magma_sync_import_sync_file(struct vk_device *device,
                               struct vk_sync *sync,
                               int sync_file)
{
   struct vk_magma_sync *msync = to_magma_sync(sync);

   if (sync_file < 0)
      return vk_magma_sync_signal(device, sync, 0);

   /* The Vulkan runtime closes sync_file upon successful import per the
    * Vulkan specification. Magma takes ownership of the passed fd even if
    * import fails.
    */
   int dup_fd = os_dupfd_cloexec(sync_file);
   if (dup_fd < 0)
      return vk_errorf(device, VK_ERROR_OUT_OF_HOST_MEMORY,
                       "os_dupfd_cloexec failed: %m");

   struct magma_handle handle = {
      .os_handle = (int64_t)dup_fd,
      .handle_type = MAGMA_HANDLE_TYPE_SIGNAL_SYNC_FD,
   };

   magma_status_t status = magma_semaphore_import(msync->semaphore, &handle);
   if (status != MAGMA_STATUS_SUCCESS)
      return vk_errorf(device, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                       "magma_semaphore_import failed: %d", status);

   return VK_SUCCESS;
}

static VkResult
vk_magma_sync_export_sync_file(struct vk_device *device,
                               struct vk_sync *sync,
                               int *sync_file)
{
   struct vk_magma_sync *msync = to_magma_sync(sync);

   struct magma_handle handle = { 0 };
   magma_status_t status = magma_semaphore_export(msync->semaphore, &handle);
   if (status != MAGMA_STATUS_SUCCESS)
      return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "magma_semaphore_export failed: %d", status);

   *sync_file = (int)handle.os_handle;
   return VK_SUCCESS;
}
#endif

#if DETECT_OS_WINDOWS
static VkResult
vk_magma_sync_import_win32_handle(struct vk_device *device,
                                  struct vk_sync *sync,
                                  void *handle,
                                  const wchar_t *name)
{
   struct vk_magma_sync *msync = to_magma_sync(sync);

   struct magma_handle magma_h = {
      .os_handle = (int64_t)(uintptr_t)handle,
      .handle_type = 0,
   };

   magma_status_t status = magma_semaphore_import(msync->semaphore, &magma_h);
   if (status != MAGMA_STATUS_SUCCESS)
      return vk_errorf(device, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                       "magma_semaphore_import failed: %d", status);

   return VK_SUCCESS;
}

static VkResult
vk_magma_sync_export_win32_handle(struct vk_device *device,
                                  struct vk_sync *sync,
                                  void **handle)
{
   struct vk_magma_sync *msync = to_magma_sync(sync);

   struct magma_handle magma_h = { 0 };
   magma_status_t status = magma_semaphore_export(msync->semaphore, &magma_h);
   if (status != MAGMA_STATUS_SUCCESS)
      return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "magma_semaphore_export failed: %d", status);

   *handle = (void *)(uintptr_t)magma_h.os_handle;
   return VK_SUCCESS;
}
#endif

#if DETECT_OS_FUCHSIA
static VkResult
vk_magma_sync_import_zircon_handle(struct vk_device *device,
                                   struct vk_sync *sync,
                                   uint32_t handle)
{
   struct vk_magma_sync *msync = to_magma_sync(sync);

   if (handle == ZX_HANDLE_INVALID)
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   zx_handle_t dup_handle = ZX_HANDLE_INVALID;
   zx_status_t zx_status =
      zx_handle_duplicate(handle, ZX_RIGHT_SAME_RIGHTS, &dup_handle);
   if (zx_status != ZX_OK)
      return vk_errorf(device, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                       "zx_handle_duplicate failed: %d", zx_status);

   struct magma_handle magma_h = {
      .os_handle = (int64_t)dup_handle,
      .handle_type = MAGMA_HANDLE_TYPE_SIGNAL_ZIRCON,
   };

   magma_status_t status = magma_semaphore_import(msync->semaphore, &magma_h);
   if (status != MAGMA_STATUS_SUCCESS)
      return vk_errorf(device, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                       "magma_semaphore_import failed: %d", status);

   /* Per Vulkan spec, ownership of the imported handle transfers on success. */
   zx_handle_close(handle);
   return VK_SUCCESS;
}

static VkResult
vk_magma_sync_export_zircon_handle(struct vk_device *device,
                                   struct vk_sync *sync,
                                   uint32_t *handle)
{
   struct vk_magma_sync *msync = to_magma_sync(sync);

   struct magma_handle magma_h = { 0 };
   magma_status_t status = magma_semaphore_export(msync->semaphore, &magma_h);
   zx_handle_t zx_h = (zx_handle_t)magma_h.os_handle;
   if (status != MAGMA_STATUS_SUCCESS || zx_h == ZX_HANDLE_INVALID)
      return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "magma_semaphore_export failed: %d", status);

   *handle = zx_h;
   return VK_SUCCESS;
}
#endif

struct vk_sync_type
vk_magma_sync_get_type(magma_physical_device_t physical_device,
                       VkResult (*init)(struct vk_device *device,
                                        struct vk_sync *sync,
                                        uint64_t initial_value))
{
   assert(init != NULL);

   struct vk_sync_type type = {
      .size = sizeof(struct vk_magma_sync),
      .features = (enum vk_sync_features)(
         VK_SYNC_FEATURE_BINARY |
         VK_SYNC_FEATURE_GPU_WAIT |
         VK_SYNC_FEATURE_GPU_MULTI_WAIT |
         VK_SYNC_FEATURE_CPU_WAIT |
         VK_SYNC_FEATURE_CPU_RESET |
         VK_SYNC_FEATURE_CPU_SIGNAL),
      .init = init,
      .finish = vk_magma_sync_finish,
      .reset = vk_magma_sync_reset,
      .signal = vk_magma_sync_signal,
      .get_value = vk_magma_sync_get_value,
      .wait = vk_magma_sync_wait,
      .wait_many = vk_magma_sync_wait_many,
      .move = vk_magma_sync_move,
#if DETECT_OS_LINUX
      .import_sync_file = vk_magma_sync_import_sync_file,
      .export_sync_file = vk_magma_sync_export_sync_file,
#endif
#if DETECT_OS_WINDOWS
      .import_win32_handle = vk_magma_sync_import_win32_handle,
      .export_win32_handle = vk_magma_sync_export_win32_handle,
#endif
#if DETECT_OS_FUCHSIA
      .import_zircon_handle = vk_magma_sync_import_zircon_handle,
      .export_zircon_handle = vk_magma_sync_export_zircon_handle,
#endif
   };

   if (physical_device) {
      struct magma_sync_properties sync_props = {
         .header = {
            .s_type = MAGMA_STRUCTURE_TYPE_SYNC_PROPERTIES,
            .size = sizeof(sync_props),
            .p_next = NULL,
         },
      };
      if (magma_physical_device_query(physical_device, &sync_props) ==
             MAGMA_STATUS_SUCCESS) {
         if (sync_props.capabilities & MAGMA_SYNC_CAPABILITY_TIMELINE) {
            type.features = (enum vk_sync_features)(
               type.features | VK_SYNC_FEATURE_TIMELINE | VK_SYNC_FEATURE_WAIT_PENDING);
         }
         if (sync_props.capabilities & MAGMA_SYNC_CAPABILITY_WAIT_ANY) {
            type.features = (enum vk_sync_features)(
               type.features | VK_SYNC_FEATURE_WAIT_ANY);
         }
      }
   }

   return type;
}
