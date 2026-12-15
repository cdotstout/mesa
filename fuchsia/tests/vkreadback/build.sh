#!/usr/bin/env bash
# Copyright 2026 The Fuchsia Authors
# SPDX-License-Identifier: MIT

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MESA_DIR="$(cd "${SCRIPT_DIR}/../../.." && pwd)"
IMAGE_NAME="${IMAGE_NAME:-mesa-builder:latest}"
OUT_DIR="${OUT_DIR:-${MESA_DIR}/build-fuchsia}"

mkdir -p "${OUT_DIR}"

podman run --rm \
    --userns=keep-id \
    -w /tmp \
    -v "${SCRIPT_DIR}:/src:ro" \
    -v "${MESA_DIR}/include:/mesa_include:ro" \
    -v "${OUT_DIR}:/out:z" \
    "${IMAGE_NAME}" bash -euo pipefail -c '
        export HOME=/tmp
        export FUCHSIA_ANALYTICS_DISABLED=1
        SDK="/opt/fuchsia-sdk"
        CLANG="/opt/fuchsia-clang/bin/clang"
        SYSROOT="${SDK}/arch/x64/sysroot"
        API_LEVEL="$(python3 -c "import json; d=json.load(open(\"${SDK}/version_history.json\")); print(max(int(k) for k in d[\"data\"][\"api_levels\"] if k.isdigit()))")"

        PKG_DIR="/tmp/vkreadback_pkg"
        rm -rf "${PKG_DIR}"
        mkdir -p "${PKG_DIR}/bin" "${PKG_DIR}/meta" "${PKG_DIR}/out"

        "${CLANG}" --target=x86_64-unknown-fuchsia --sysroot="${SYSROOT}" \
            -I/mesa_include -L"${SDK}/arch/x64/lib" \
            /src/vkreadback.c -lvulkan -o "${PKG_DIR}/bin/vkreadback"

        "${SDK}/tools/x64/cmc" compile /src/vkreadback.cml \
            --includepath "${SDK}/pkg" \
            --output "${PKG_DIR}/meta/vkreadback.cm"

        printf "{\"name\":\"vkreadback\",\"version\":\"0\"}\n" > "${PKG_DIR}/meta/package"

        cat > "${PKG_DIR}/vkreadback.manifest" <<EOF
bin/vkreadback=${PKG_DIR}/bin/vkreadback
lib/ld.so.1=${SYSROOT}/dist/lib/ld.so.1
lib/libfdio.so=${SDK}/arch/x64/dist/libfdio.so
lib/libvulkan.so=${SDK}/arch/x64/dist/libvulkan.so
lib/VkLayer_khronos_validation.so=${SDK}/arch/x64/dist/VkLayer_khronos_validation.so
data/vulkan/explicit_layer.d/VkLayer_khronos_validation.json=${SDK}/pkg/vulkan_layers/data/vulkan/explicit_layer.d/VkLayer_khronos_validation.json
meta/package=${PKG_DIR}/meta/package
meta/vkreadback.cm=${PKG_DIR}/meta/vkreadback.cm
EOF

        "${SDK}/tools/x64/ffx_tools/ffx-package" package build \
            "${PKG_DIR}/vkreadback.manifest" \
            --api-level "${API_LEVEL}" \
            --out "${PKG_DIR}/out"

        "${SDK}/tools/x64/ffx_tools/ffx-package" package archive create \
            "${PKG_DIR}/out/package_manifest.json" \
            --out "/out/vkreadback.far"
    '

cat <<EOF

Built ${OUT_DIR}/vkreadback.far

To publish and run on a Fuchsia eng device:
  ffx repository publish --package-archive "${OUT_DIR}/vkreadback.far" <repo_dir>
  ffx test run fuchsia-pkg://fuchsia.com/vkreadback#meta/vkreadback.cm
EOF
