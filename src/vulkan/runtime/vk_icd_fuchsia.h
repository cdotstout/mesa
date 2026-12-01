/*
 * Copyright © 2026 Google LLC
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

#ifndef VK_ICD_FUCHSIA_H
#define VK_ICD_FUCHSIA_H

#include <stdint.h>

#include "util/detect_os.h"
#include "vulkan/vulkan_core.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VK_FUCHSIA_MAGMA_DEVICES_PATH "/loader-gpu-devices/svc/magma/"

#if DETECT_OS_FUCHSIA

VkResult vk_fuchsia_open_in_namespace(const char *path, uint32_t *channel_out);
void vk_fuchsia_close_handle(uint32_t handle);

#else

static inline VkResult
vk_fuchsia_open_in_namespace(const char *path, uint32_t *channel_out)
{
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

static inline void
vk_fuchsia_close_handle(uint32_t handle)
{
}

#endif

#ifdef __cplusplus
}
#endif

#endif /* VK_ICD_FUCHSIA_H */
