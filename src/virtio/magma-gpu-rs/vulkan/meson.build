# Copyright 2026 The Magma GPU Project
# SPDX-License-Identifier: MIT

libvk_magma_sync = static_library(
  'vk_magma_sync',
  files('vk_magma_format.c', 'vk_magma_sync.c'),
  include_directories : [inc_include, inc_src],
  dependencies : [
    idep_magma_ffi,
    idep_mesautil,
    idep_vulkan_lite_runtime_headers,
    idep_vulkan_util,
  ],
  c_args : [c_msvc_compat_args],
  gnu_symbol_visibility : 'hidden',
  build_by_default : false,
)

idep_vk_magma_sync = declare_dependency(
  include_directories : include_directories('.'),
  link_with : libvk_magma_sync,
  dependencies : [idep_magma_ffi],
)
