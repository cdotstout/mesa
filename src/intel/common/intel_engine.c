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

#include <stdlib.h>

#include "util/macros.h"

#include "intel_common.h"
#include "intel_engine.h"
#ifdef HAVE_INTEL_I915
#include "i915/intel_engine.h"
#endif
#ifdef HAVE_INTEL_XE
#include "xe/intel_engine.h"
#endif

struct intel_query_engine_info *
intel_engine_get_info(int fd, enum intel_kmd_type type)
{
   switch (type) {
#ifdef HAVE_INTEL_I915
   case INTEL_KMD_TYPE_I915:
      return i915_engine_get_info(fd);
#endif
#ifdef HAVE_INTEL_XE
   case INTEL_KMD_TYPE_XE:
      return xe_engine_get_info(fd);
#endif
   default:
      UNREACHABLE("Missing");
      return NULL;
   }
}

static bool
is_guc_semaphore_functional(int fd, const struct intel_device_info *info)
{
   switch (info->kmd_type) {
#ifdef HAVE_INTEL_I915
   case INTEL_KMD_TYPE_I915:
      return i915_engines_is_guc_semaphore_functional(fd, info);
#endif
#ifdef HAVE_INTEL_XE
   case INTEL_KMD_TYPE_XE:
      return xe_engines_is_guc_semaphore_functional(fd, info);
#endif
   default:
      UNREACHABLE("Missing");
      return false;
   }
}

int
intel_engines_supported_count(int fd, const struct intel_device_info *info,
                              const struct intel_query_engine_info *engine_info,
                              enum intel_engine_class engine_class)
{
   bool supported;

   switch (engine_class) {
   case INTEL_ENGINE_CLASS_COMPUTE:
      supported = is_guc_semaphore_functional(fd, info);
      break;
   default:
      /* There is no restrictions or parameters for other engines */
      supported = true;
   }

   return supported ? intel_engines_count(engine_info, engine_class) : 0;
}

/* Updates intel_device_info fields that has dependencies on intel/common
 * functions.
 */
void intel_common_update_device_info(int fd, struct intel_device_info *devinfo)
{
   struct intel_query_engine_info *engine_info;
   enum intel_engine_class klass;

   engine_info = intel_engine_get_info(fd, devinfo->kmd_type);
   if (!engine_info)
      return;

   devinfo->has_compute_engine = intel_engines_count(engine_info,
                                                     INTEL_ENGINE_CLASS_COMPUTE);

   for (klass = 0; klass < INTEL_ENGINE_CLASS_INVALID; klass++)
      devinfo->engine_class_supported_count[klass] =
         intel_engines_supported_count(fd, devinfo, engine_info, klass);

   free(engine_info);
}
