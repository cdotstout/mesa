/*
 * Copyright © 2025 Google, LLC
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

#include "vk_icd_fuchsia.h"

#include "util/macros.h"
#include "util/u_atomic.h"

#include <zircon/syscalls.h>
#include <zircon/types.h>

typedef VkResult(VKAPI_PTR *PFN_vkOpenInNamespaceAddr)(const char *pName, zx_handle_t handle);

static PFN_vkOpenInNamespaceAddr open_in_namespace_callback;

PUBLIC VKAPI_ATTR void VKAPI_CALL
vk_icdInitializeOpenInNamespaceCallback(PFN_vkOpenInNamespaceAddr open_in_namespace_addr);

PUBLIC VKAPI_ATTR void VKAPI_CALL
vk_icdInitializeOpenInNamespaceCallback(PFN_vkOpenInNamespaceAddr open_in_namespace_addr)
{
   p_atomic_set(&open_in_namespace_callback, open_in_namespace_addr);
}

VkResult
vk_fuchsia_open_in_namespace(const char *path, uint32_t *channel_out)
{
   if (!path || !channel_out)
      return VK_ERROR_INITIALIZATION_FAILED;

   PFN_vkOpenInNamespaceAddr callback = p_atomic_read(&open_in_namespace_callback);
   if (!callback)
      return VK_ERROR_INITIALIZATION_FAILED;

   zx_handle_t client_end = ZX_HANDLE_INVALID;
   zx_handle_t server_end = ZX_HANDLE_INVALID;
   zx_status_t status = zx_channel_create(0, &client_end, &server_end);
   if (status != ZX_OK)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   VkResult res = callback(path, server_end);
   if (res != VK_SUCCESS) {
      zx_handle_close(client_end);
      return res;
   }

   *channel_out = client_end;
   return VK_SUCCESS;
}

void
vk_fuchsia_close_handle(uint32_t handle)
{
   if (handle != ZX_HANDLE_INVALID)
      zx_handle_close(handle);
}
