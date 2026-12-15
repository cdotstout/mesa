FROM docker.io/library/debian:trixie

ENV DEBIAN_FRONTEND=noninteractive

RUN dpkg --add-architecture i386 && \
    apt-get update && apt-get install -y --no-install-recommends \
    bison \
    bindgen \
    build-essential \
    ca-certificates \
    clang-19 \
    cmake \
    curl \
    flex \
    g++-multilib \
    gcc-multilib \
    git \
    glslang-tools \
    libclang-19-dev \
    libclang-common-19-dev \
    libclang-cpp19-dev \
    libclc-19 \
    libclc-19-dev \
    libdrm-dev \
    libdrm-dev:i386 \
    libelf-dev \
    libelf-dev:i386 \
    libexpat1-dev \
    libexpat1-dev:i386 \
    libllvmspirvlib-19-dev \
    libpciaccess-dev \
    libpciaccess-dev:i386 \
    libvulkan-dev \
    libvulkan-dev:i386 \
    libwayland-bin \
    libwayland-dev \
    libwayland-dev:i386 \
    libwayland-egl-backend-dev \
    libwayland-egl-backend-dev:i386 \
    libx11-dev \
    libx11-dev:i386 \
    libx11-xcb-dev \
    libx11-xcb-dev:i386 \
    libxcb-dri2-0-dev \
    libxcb-dri2-0-dev:i386 \
    libxcb-dri3-dev \
    libxcb-dri3-dev:i386 \
    libxcb-glx0-dev \
    libxcb-glx0-dev:i386 \
    libxcb-keysyms1-dev \
    libxcb-keysyms1-dev:i386 \
    libxcb-present-dev \
    libxcb-present-dev:i386 \
    libxcb-randr0-dev \
    libxcb-randr0-dev:i386 \
    libxcb-shm0-dev \
    libxcb-shm0-dev:i386 \
    libxcb-sync-dev \
    libxcb-sync-dev:i386 \
    libxcb-xfixes0-dev \
    libxcb-xfixes0-dev:i386 \
    libxcb1-dev \
    libxcb1-dev:i386 \
    libxext-dev \
    libxext-dev:i386 \
    libxrandr-dev \
    libxrandr-dev:i386 \
    libxrender-dev \
    libxrender-dev:i386 \
    libxshmfence-dev \
    libxshmfence-dev:i386 \
    libxxf86vm-dev \
    libxxf86vm-dev:i386 \
    libzstd-dev \
    libzstd-dev:i386 \
    llvm-19-dev \
    llvm-spirv-19 \
    meson \
    mingw-w64 \
    mingw-w64-tools \
    ninja-build \
    pkg-config \
    pkgconf \
    python3 \
    python3-mako \
    python3-packaging \
    python3-pip \
    python3-ply \
    python3-pycparser \
    python3-yaml \
    spirv-tools \
    wayland-protocols \
    wine \
    wine64 \
    x11proto-dri2-dev \
    x11proto-gl-dev \
    x11proto-randr-dev \
    xz-utils \
    zlib1g-dev \
    zlib1g-dev:i386 \
    zstd \
    && rm -rf /var/lib/apt/lists/*

ENV RUSTUP_HOME=/usr/local/rustup
ENV CARGO_HOME=/usr/local/cargo
ENV PATH="/mesa/build-linux/src/compiler/clc:/mesa/build-linux/src/compiler/spirv:/usr/local/cargo/bin:${PATH}"

RUN curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y \
        --default-toolchain 1.88.0 \
        --target x86_64-unknown-linux-gnu \
        --target i686-unknown-linux-gnu \
        --target x86_64-pc-windows-gnu && \
    chmod -R a+rX /usr/local/rustup /usr/local/cargo

RUN cat <<'EOF' > /cross_file_i386_linux_gnu.txt
[binaries]
c = ['gcc', '-m32']
cpp = ['g++', '-m32']
rust = ['rustc', '--target', 'i686-unknown-linux-gnu', '-C', 'linker=gcc', '-C', 'link-arg=-m32']
ar = 'gcc-ar'
strip = 'strip'
pkg-config = 'pkg-config'

[properties]
pkg_config_libdir = '/usr/lib/i386-linux-gnu/pkgconfig:/usr/share/pkgconfig'

[host_machine]
system = 'linux'
cpu_family = 'x86'
cpu = 'i686'
endian = 'little'
EOF

RUN cat <<'EOF' > /cross_file_x86_64_linux_mingw.txt
[binaries]
c = 'x86_64-w64-mingw32-gcc'
cpp = 'x86_64-w64-mingw32-g++'
ar = 'x86_64-w64-mingw32-ar'
nm = 'x86_64-w64-mingw32-nm'
strip = 'x86_64-w64-mingw32-strip'
windres = 'x86_64-w64-mingw32-windres'
pkg-config = 'x86_64-w64-mingw32-pkg-config'
rust = ['rustc', '--target', 'x86_64-pc-windows-gnu', '-C', 'linker=x86_64-w64-mingw32-gcc']

[host_machine]
system = 'windows'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
EOF

RUN dpkg --add-architecture arm64 && \
    apt-get update && apt-get install -y --no-install-recommends \
    binutils-aarch64-linux-gnu \
    libc6-dev:arm64 \
    libdrm-dev:arm64 \
    libelf-dev:arm64 \
    libexpat1-dev:arm64 \
    libstdc++-14-dev:arm64 \
    libvulkan-dev:arm64 \
    libwayland-dev:arm64 \
    libwayland-egl-backend-dev:arm64 \
    libx11-dev:arm64 \
    libx11-xcb-dev:arm64 \
    libxcb-dri2-0-dev:arm64 \
    libxcb-dri3-dev:arm64 \
    libxcb-glx0-dev:arm64 \
    libxcb-keysyms1-dev:arm64 \
    libxcb-present-dev:arm64 \
    libxcb-randr0-dev:arm64 \
    libxcb-shm0-dev:arm64 \
    libxcb-sync-dev:arm64 \
    libxcb-xfixes0-dev:arm64 \
    libxcb1-dev:arm64 \
    libxext-dev:arm64 \
    libxrandr-dev:arm64 \
    libxrender-dev:arm64 \
    libxshmfence-dev:arm64 \
    libxxf86vm-dev:arm64 \
    libzstd-dev:arm64 \
    lld-19 \
    zlib1g-dev:arm64 \
    && rm -rf /var/lib/apt/lists/*

RUN rustup target add aarch64-unknown-linux-gnu aarch64-pc-windows-gnullvm && \
    chmod -R a+rX /usr/local/rustup /usr/local/cargo

RUN curl -fsSL https://github.com/mstorsjo/llvm-mingw/releases/download/20261117/llvm-mingw-20261117-ucrt-ubuntu-22.04-x86_64.tar.xz \
    | tar -xJ -C /opt && \
    mv /opt/llvm-mingw-20261117-ucrt-ubuntu-22.04-x86_64 /opt/llvm-mingw

RUN cat <<'EOF' > /cross_file_aarch64_linux_gnu.txt
[binaries]
c = ['clang-19', '--target=aarch64-linux-gnu']
cpp = ['clang++-19', '--target=aarch64-linux-gnu']
c_ld = '/usr/bin/ld.lld-19'
cpp_ld = '/usr/bin/ld.lld-19'
rust = ['rustc', '--target', 'aarch64-unknown-linux-gnu', '-C', 'linker=clang-19', '-C', 'link-arg=--target=aarch64-linux-gnu', '-C', 'link-arg=-fuse-ld=lld-19']
ar = 'aarch64-linux-gnu-ar'
strip = 'aarch64-linux-gnu-strip'
pkg-config = 'pkg-config'

[properties]
pkg_config_libdir = '/usr/lib/aarch64-linux-gnu/pkgconfig:/usr/share/pkgconfig'

[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
EOF

RUN cat <<'EOF' > /cross_file_aarch64_windows_mingw.txt
[binaries]
c = '/opt/llvm-mingw/bin/aarch64-w64-mingw32-clang'
cpp = '/opt/llvm-mingw/bin/aarch64-w64-mingw32-clang++'
ar = '/opt/llvm-mingw/bin/aarch64-w64-mingw32-ar'
nm = '/opt/llvm-mingw/bin/aarch64-w64-mingw32-nm'
strip = '/opt/llvm-mingw/bin/aarch64-w64-mingw32-strip'
windres = '/opt/llvm-mingw/bin/aarch64-w64-mingw32-windres'
pkg-config = 'pkg-config'
rust = ['rustc', '--target', 'aarch64-pc-windows-gnullvm', '-C', 'linker=/opt/llvm-mingw/bin/aarch64-w64-mingw32-clang']

[properties]
pkg_config_libdir = '/opt/llvm-mingw/aarch64-w64-mingw32/lib/pkgconfig'
bindgen_clang_arguments = ['--target=aarch64-w64-mingw32', '-isystem', '/opt/llvm-mingw/lib/clang/23/include', '-isystem', '/opt/llvm-mingw/aarch64-w64-mingw32/include']

[host_machine]
system = 'windows'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
EOF

RUN apt-get update && apt-get install -y --no-install-recommends \
    unzip \
    && rm -rf /var/lib/apt/lists/*

ARG FUCHSIA_CLANG_REF=latest
RUN curl -fsSL "https://chrome-infra-packages.appspot.com/dl/fuchsia/third_party/clang/linux-amd64/+/${FUCHSIA_CLANG_REF}" \
        -o /tmp/fuchsia-clang.zip && \
    mkdir -p /opt/fuchsia-clang && \
    unzip -q /tmp/fuchsia-clang.zip -d /opt/fuchsia-clang && \
    rm /tmp/fuchsia-clang.zip && \
    chmod -R a+rX /opt/fuchsia-clang

ARG FUCHSIA_SDK_REF=version:34.20261215.5.1
RUN curl -fsSL "https://chrome-infra-packages.appspot.com/dl/fuchsia/sdk/core/linux-amd64/+/${FUCHSIA_SDK_REF}" \
        -o /tmp/fuchsia-sdk.zip && \
    mkdir -p /opt/fuchsia-sdk && \
    unzip -q /tmp/fuchsia-sdk.zip -d /opt/fuchsia-sdk && \
    rm /tmp/fuchsia-sdk.zip && \
    chmod -R a+rX /opt/fuchsia-sdk

ARG FUCHSIA_RUST_REF=latest
RUN mkdir -p /opt/fuchsia-rust && \
    for pkg in \
        fuchsia/third_party/rust/host/linux-amd64 \
        fuchsia/third_party/rust/target/fuchsia \
        fuchsia/third_party/rust/target/x86_64-unknown-linux-gnu; do \
        curl -fsSL "https://chrome-infra-packages.appspot.com/dl/${pkg}/+/${FUCHSIA_RUST_REF}" \
            -o /tmp/fuchsia-rust.zip && \
        unzip -qo /tmp/fuchsia-rust.zip -d /opt/fuchsia-rust && \
        rm /tmp/fuchsia-rust.zip; \
    done && \
    chmod -R a+rX /opt/fuchsia-rust

RUN pip3 install --break-system-packages 'meson>=1.8.0'

RUN cat <<'EOF' > /usr/local/bin/bindgen && chmod +x /usr/local/bin/bindgen
#!/usr/bin/env bash
args=()
prev=""
for arg in "$@"; do
    if [ "$prev" = "--rust-target" ]; then
        arg="${arg%%-*}"
    elif [[ "$arg" == --rust-target=* ]]; then
        arg="${arg%%-*}"
    fi
    args+=("$arg")
    prev="$arg"
done
exec /usr/bin/bindgen "${args[@]}"
EOF

RUN cat <<'EOF' > /native_file_fuchsia_rust.txt
[binaries]
rust = '/opt/fuchsia-rust/bin/rustc'
bindgen = '/usr/local/bin/bindgen'
EOF

RUN cat <<'EOF' > /cross_file_x86_64_fuchsia.txt
[constants]
clang_bin = '/opt/fuchsia-clang/bin'
rust_bin = '/opt/fuchsia-rust/bin'
sdk_arch = '/opt/fuchsia-sdk/arch/x64'
sysroot = sdk_arch / 'sysroot'
target = 'x86_64-unknown-fuchsia'

[binaries]
c = [clang_bin / 'clang', '--target=' + target, '--sysroot=' + sysroot]
cpp = [clang_bin / 'clang++', '--target=' + target, '--sysroot=' + sysroot]
ar = clang_bin / 'llvm-ar'
strip = clang_bin / 'llvm-strip'
nm = clang_bin / 'llvm-nm'
objcopy = clang_bin / 'llvm-objcopy'
c_ld = clang_bin / 'ld.lld'
cpp_ld = clang_bin / 'ld.lld'
rust = [rust_bin / 'rustc', '--target=' + target, '-C', 'panic=abort', '-C', 'link-arg=-L' + sdk_arch / 'lib']
bindgen = '/usr/local/bin/bindgen'

[properties]
bindgen_clang_arguments = ['--sysroot=' + sysroot]

[built-in options]
c_link_args = ['-L' + sdk_arch / 'lib']
cpp_link_args = ['-L' + sdk_arch / 'lib', '-stdlib=libc++', '-unwindlib=libunwind', '-static-libstdc++', '-static-libgcc', '-Wl,-Bstatic', '-lunwind', '-Wl,-Bdynamic']

[host_machine]
system = 'fuchsia'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
EOF

RUN cat <<'EOF' > /cross_file_aarch64_fuchsia.txt
[constants]
clang_bin = '/opt/fuchsia-clang/bin'
rust_bin = '/opt/fuchsia-rust/bin'
sdk_arch = '/opt/fuchsia-sdk/arch/arm64'
sysroot = sdk_arch / 'sysroot'
target = 'aarch64-unknown-fuchsia'

[binaries]
c = [clang_bin / 'clang', '--target=' + target, '--sysroot=' + sysroot]
cpp = [clang_bin / 'clang++', '--target=' + target, '--sysroot=' + sysroot]
ar = clang_bin / 'llvm-ar'
strip = clang_bin / 'llvm-strip'
nm = clang_bin / 'llvm-nm'
objcopy = clang_bin / 'llvm-objcopy'
c_ld = clang_bin / 'ld.lld'
cpp_ld = clang_bin / 'ld.lld'
rust = [rust_bin / 'rustc', '--target=' + target, '-Z', 'fixed-x18', '-C', 'panic=abort', '-C', 'link-arg=-L' + sdk_arch / 'lib']
bindgen = '/usr/local/bin/bindgen'

[properties]
bindgen_clang_arguments = ['--target=' + target, '--sysroot=' + sysroot]

[built-in options]
c_link_args = ['-L' + sdk_arch / 'lib']
cpp_link_args = ['-L' + sdk_arch / 'lib', '-stdlib=libc++', '-unwindlib=libunwind', '-static-libstdc++', '-static-libgcc', '-Wl,-Bstatic', '-lunwind', '-Wl,-Bdynamic']

[host_machine]
system = 'fuchsia'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
EOF

WORKDIR /mesa
