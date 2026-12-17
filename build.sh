# Copyright 2026 The Magma GPU Project
# SPDX-License-Identifier: MIT

set -e

IMAGE_NAME="mesa-builder:latest"
TTY_FLAGS=""
if [ -t 0 ]; then
    TTY_FLAGS="-it"
fi

run_in_container() {
    local extra_mounts=()
    for link in subprojects/magma-gpu-* subprojects/magma-ffi-* subprojects/fuchsia-sysmem*; do
        if [ -L "${link}" ]; then
            local target
            target="$(readlink -f "${link}")"
            if [ -d "${target}" ]; then
                extra_mounts+=(-v "${target}:${target}:ro")
            fi
        fi
    done
    podman run --rm ${TTY_FLAGS} \
        --userns=keep-id \
        -v "$(pwd)":/mesa:z \
        "${extra_mounts[@]}" \
        "${IMAGE_NAME}" \
        "$@"
}

build_image() {
    if ! podman image exists "${IMAGE_NAME}"; then
        podman build -t "${IMAGE_NAME}" - < Containerfile
    fi
}

build_linux() {
    build_image
    if [ ! -f build-linux/build.ninja ]; then
        run_in_container meson setup build-linux /mesa \
            -Dvulkan-drivers=intel \
            -Dintel-kmds=i915,xe,magma \
            -Dgallium-drivers= \
            -Dopengl=false \
            -Drust_std=2021 \
            -Dbuild-tests=true \
            -Dmesa-clc=enabled
    fi
    run_in_container ninja -C build-linux
}

build_i386() {
    build_image
    if [ ! -f build-i386/build.ninja ]; then
        run_in_container meson setup build-i386 /mesa \
            --cross-file /cross_file_i386_linux_gnu.txt \
            -Dvulkan-drivers=intel \
            -Dintel-kmds=i915,xe,magma \
            -Dgallium-drivers= \
            -Dopengl=false \
            -Drust_std=2021 \
            -Dbuild-tests=false \
            -Dmesa-clc=system
    fi
    run_in_container ninja -C build-i386
}

build_windows() {
    build_image
    if [ ! -f build-windows/build.ninja ]; then
        run_in_container meson setup build-windows /mesa \
            --cross-file /cross_file_x86_64_linux_mingw.txt \
            -Dplatforms=windows \
            -Dvulkan-drivers=intel \
            -Dintel-kmds=magma \
            -Dgallium-drivers= \
            -Dopengl=false \
            -Degl=disabled \
            -Drust_std=2021 \
            -Dbuild-tests=false \
            -Dmesa-clc=system
    fi
    run_in_container ninja -C build-windows
}

build_turnip_arm64() {
    build_image
    if [ ! -f build-turnip-arm64/build.ninja ]; then
        run_in_container meson setup build-turnip-arm64 /mesa \
            --cross-file /cross_file_aarch64_linux_gnu.txt \
            -Dvulkan-drivers=freedreno \
            -Dfreedreno-kmds=msm,kgsl,virtio,magma \
            -Dgallium-drivers= \
            -Dopengl=false \
            -Drust_std=2021 \
            -Dbuild-tests=false
    fi
    run_in_container ninja -C build-turnip-arm64
}

build_turnip_win_arm64() {
    build_image
    if [ ! -f build-turnip-win-arm64/build.ninja ]; then
        run_in_container meson setup build-turnip-win-arm64 /mesa \
            --cross-file /cross_file_aarch64_windows_mingw.txt \
            -Dplatforms=windows \
            -Dvulkan-drivers=freedreno \
            -Dfreedreno-kmds=magma \
            -Dgallium-drivers= \
            -Dopengl=false \
            -Degl=disabled \
            -Drust_std=2021 \
            -Dbuild-tests=false \
            -Dmesa-clc=system
    fi
    run_in_container ninja -C build-turnip-win-arm64
}

ensure_fuchsia_prereqs() {
    if [ ! -x build-linux/src/compiler/clc/mesa_clc ] || [ ! -x build-linux/src/compiler/spirv/vtn_bindgen2 ]; then
        build_linux
    fi
    if [ ! -f subprojects/fuchsia-sdk/meson.build ]; then
        run_in_container bash -euo pipefail -c '
            mkdir -p /mesa/subprojects/fuchsia-sdk
            for entry in /opt/fuchsia-sdk/*; do
                ln -sf "${entry}" "/mesa/subprojects/fuchsia-sdk/$(basename "${entry}")"
            done
            cp /mesa/subprojects/packagefiles/fuchsia-sdk/meson.build /mesa/subprojects/fuchsia-sdk/meson.build
        '
    fi
}

package_fuchsia_icd() {
    local build_dir="$1"
    local pkg_name="$2"
    local icd_so_relpath="$3"
    run_in_container bash -euo pipefail -c '
        export HOME=/tmp
        export FUCHSIA_ANALYTICS_DISABLED=1
        BUILD_DIR="$1"
        PKG_NAME="$2"
        ICD_SO_RELPATH="$3"
        SDK_DIR="/opt/fuchsia-sdk"
        CLANG_BIN="/opt/fuchsia-clang/bin"
        ICD_SO_NAME="$(basename "${ICD_SO_RELPATH}")"
        UNSTRIPPED_SO="/mesa/${BUILD_DIR}/${ICD_SO_RELPATH}"
        PKG_WORK_DIR="/mesa/${BUILD_DIR}/${PKG_NAME}_pkg"
        API_LEVEL="$(python3 -c "import json; d = json.load(open(\"${SDK_DIR}/version_history.json\")); print(max(int(k) for k in d[\"data\"][\"api_levels\"] if k.isdigit()))")"

        rm -rf "${PKG_WORK_DIR}"
        mkdir -p "${PKG_WORK_DIR}/lib" "${PKG_WORK_DIR}/meta/icd.d" "${PKG_WORK_DIR}/meta/metadata" "${PKG_WORK_DIR}/out"

        "${CLANG_BIN}/llvm-strip" --strip-all "${UNSTRIPPED_SO}" -o "${PKG_WORK_DIR}/lib/${ICD_SO_NAME}"

        BUILD_ID="$("${CLANG_BIN}/llvm-readelf" -n "${UNSTRIPPED_SO}" | awk "/Build ID:/ { print \$3; exit }")"
        if [ -n "${BUILD_ID}" ]; then
            SYM_DIR="${PKG_WORK_DIR}/symbols/.build-id/${BUILD_ID:0:2}"
            mkdir -p "${SYM_DIR}"
            cp -f "${UNSTRIPPED_SO}" "${SYM_DIR}/${BUILD_ID:2}.debug"
            tar -C "${PKG_WORK_DIR}/symbols" -cf "/mesa/${BUILD_DIR}/${PKG_NAME}_symbols.tar" .
        fi

        printf "{\"name\":\"%s\",\"version\":\"0\"}\n" "${PKG_NAME}" > "${PKG_WORK_DIR}/meta/package"

        cat > "${PKG_WORK_DIR}/meta/icd.d/${ICD_SO_NAME}.json" <<EOF
{
  "file_format_version": "1.0.0",
  "ICD": {
    "library_path": "${ICD_SO_NAME}",
    "api_version": "1.1.0"
  }
}
EOF

        cat > "${PKG_WORK_DIR}/meta/metadata/metadata.json" <<EOF
{
  "file_path": "lib/${ICD_SO_NAME}",
  "library_path": "${ICD_SO_NAME}",
  "version": 1,
  "manifest_path": "meta/icd.d/${ICD_SO_NAME}.json"
}
EOF

        "${SDK_DIR}/tools/x64/cmc" compile /mesa/fuchsia/meta/vulkan.cml \
            --includepath "${SDK_DIR}/pkg" \
            --output "${PKG_WORK_DIR}/meta/${PKG_NAME}.cm"

        cat > "${PKG_WORK_DIR}/${PKG_NAME}.manifest" <<EOF
lib/${ICD_SO_NAME}=${PKG_WORK_DIR}/lib/${ICD_SO_NAME}
meta/package=${PKG_WORK_DIR}/meta/package
meta/${PKG_NAME}.cm=${PKG_WORK_DIR}/meta/${PKG_NAME}.cm
meta/icd.d/${ICD_SO_NAME}.json=${PKG_WORK_DIR}/meta/icd.d/${ICD_SO_NAME}.json
meta/metadata/metadata.json=${PKG_WORK_DIR}/meta/metadata/metadata.json
EOF

        "${SDK_DIR}/tools/x64/ffx_tools/ffx-package" package build \
            "${PKG_WORK_DIR}/${PKG_NAME}.manifest" \
            --api-level "${API_LEVEL}" \
            --out "${PKG_WORK_DIR}/out"

        "${SDK_DIR}/tools/x64/ffx_tools/ffx-package" package archive create \
            "${PKG_WORK_DIR}/out/package_manifest.json" \
            --out "/mesa/${BUILD_DIR}/${PKG_NAME}.far"
    ' _ "${build_dir}" "${pkg_name}" "${icd_so_relpath}"
}

build_fuchsia() {
    build_image
    ensure_fuchsia_prereqs
    if [ ! -f build-fuchsia/build.ninja ]; then
        run_in_container meson setup build-fuchsia /mesa \
            --native-file /native_file_fuchsia_rust.txt \
            --cross-file /cross_file_x86_64_fuchsia.txt \
            -Dvulkan-drivers=intel \
            -Dintel-kmds=magma \
            -Dgallium-drivers= \
            -Dplatforms= \
            -Dopengl=false \
            -Degl=disabled \
            -Dglx=disabled \
            -Dshader-cache=disabled \
            -Dzlib=disabled \
            -Dzstd=disabled \
            -Dxmlconfig=disabled \
            -Dexpat=disabled \
            -Dllvm=disabled \
            -Dlibunwind=disabled \
            -Dmesa-clc=system \
            -Drust_std=2021 \
            -Dbuild-tests=false
    fi
    run_in_container ninja -C build-fuchsia
    package_fuchsia_icd build-fuchsia vulkan_intel src/intel/vulkan/libvulkan_intel.so
}

build_turnip_fuchsia_arm64() {
    build_image
    ensure_fuchsia_prereqs
    if [ ! -f build-turnip-fuchsia-arm64/build.ninja ]; then
        run_in_container meson setup build-turnip-fuchsia-arm64 /mesa \
            --native-file /native_file_fuchsia_rust.txt \
            --cross-file /cross_file_aarch64_fuchsia.txt \
            -Dvulkan-drivers=freedreno \
            -Dfreedreno-kmds=magma \
            -Dgallium-drivers= \
            -Dplatforms= \
            -Dopengl=false \
            -Degl=disabled \
            -Dglx=disabled \
            -Dshader-cache=disabled \
            -Dzlib=enabled \
            -Dzlib:default_library=static \
            -Dzstd=disabled \
            -Dxmlconfig=disabled \
            -Dexpat=disabled \
            -Dllvm=disabled \
            -Dlibunwind=disabled \
            -Dmesa-clc=system \
            -Drust_std=2021 \
            -Dbuild-tests=false
    fi
    run_in_container ninja -C build-turnip-fuchsia-arm64
    package_fuchsia_icd build-turnip-fuchsia-arm64 vulkan_freedreno src/freedreno/vulkan/libvulkan_freedreno.so
}

case "${1:-all}" in
    image)
        podman build -t "${IMAGE_NAME}" - < Containerfile
        ;;
    linux)
        build_linux
        ;;
    i386)
        build_i386
        ;;
    windows)
        build_windows
        ;;
    turnip-arm64)
        build_turnip_arm64
        ;;
    turnip-win-arm64)
        build_turnip_win_arm64
        ;;
    fuchsia)
        build_fuchsia
        ;;
    turnip-fuchsia-arm64)
        build_turnip_fuchsia_arm64
        ;;
    all)
        build_linux
        build_i386
        build_windows
        build_turnip_arm64
        build_turnip_win_arm64
        build_fuchsia
        build_turnip_fuchsia_arm64
        ;;
    *)
        echo "Usage: $0 [all|image|linux|i386|windows|turnip-arm64|turnip-win-arm64|fuchsia|turnip-fuchsia-arm64]" >&2
        exit 1
        ;;
esac
