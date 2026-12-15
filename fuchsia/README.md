# How-to: Mesa Intel Vulkan (ANV/Magma) on Fuchsia
### Open-Source Contributor Guide

This guide walks through the end-to-end workflow for an open-source Mesa contributor:

1. Build Mesa's Intel Vulkan ICD (`vulkan_intel.far`) for Fuchsia.
2. Download a public Fuchsia Core SDK and `minimal.x64` system image.
3. Flash a NUC11 and boot Fuchsia.
4. Dynamically publish `vulkan_intel.far` to the running device.
5. Build and run a standalone `vkreadback` Vulkan test using only the Fuchsia SDK.

> [!NOTE]
> **Validated configuration (Dec 15, 2026):**
> - Mesa: `https://github.com/gurchetansingh/mesa` branch `magma-in-mesa` (`a4a3bb9295c`)
> - `rutabaga_gfx`: `https://github.com/magma-gpu/rutabaga_gfx` branch `main` (`3813a26`)
> - Fuchsia SDK & `minimal.x64` product bundle: [34.20261215.5.1](https://chrome-infra-packages.appspot.com/p/fuchsia/sdk/core/linux-amd64/+/version:34.20261215.5.1)
> - Hardware: Intel NUC11 (Tiger Lake GT2, `0x8086:0x9a49`)

---

## Prerequisites

- Linux x86_64 host with `git`, `curl`, `unzip`, `python3`, and `podman`
- An Intel NUC11 set up for Fuchsia (BIOS/EFI configured with Gigaboot/Fastboot installed) and connected to the host over Ethernet — see the official [Install Fuchsia on a NUC](https://fuchsia.dev/fuchsia-src/development/hardware/intel_nuc) guide on `fuchsia.dev` for initial hardware, BIOS, and USB setup. *(Note: Intel/ASUS has discontinued the NUC11 line, so units are typically sourced refurbished/used on secondary markets.)*
- Fuchsia SSH key configured (if you haven't run `ffx` before, `ffx target flash` will generate one automatically via `ssh.pub`, or you can pass `--authorized-keys <path>`)

---

## 1. Clone Mesa and `rutabaga_gfx`

```bash
mkdir -p ~/mesa-fuchsia && cd ~/mesa-fuchsia

# Latest magma-enabled Mesa branch
git clone --branch magma-in-mesa --depth 1 https://github.com/gurchetansingh/mesa.git

# Latest magma-gpu / magma-ffi sources
git clone --depth 1 https://github.com/magma-gpu/rutabaga_gfx.git
```

> [!IMPORTANT]
> **Current gap (`magma-ffi` not yet on crates.io):** `subprojects/magma-ffi-0.1-rs.wrap` points to `crates.io`, which currently returns HTTP 404 for `0.1.90`. Until `magma-gpu` and `magma-ffi` are published to crates.io, symlink both subprojects to your local `rutabaga_gfx` checkout:

```bash
ln -sfn "$PWD/rutabaga_gfx/magma-gpu" "$PWD/mesa/subprojects/magma-gpu-0.1.91"
ln -sfn "$PWD/rutabaga_gfx/magma-gpu/ffi/magma_ffi" "$PWD/mesa/subprojects/magma-ffi-0.1.90"
```

---

## 2. Build the Intel Vulkan ICD for Fuchsia

`build.sh fuchsia` builds the `localhost/mesa-builder:latest` Podman container (which pulls Fuchsia Clang, Rust, and the Fuchsia Core SDK from public CIPD), compiles host shader tools (`mesa_clc`, `vtn_bindgen2`), cross-compiles ANV (`-Dvulkan-drivers=intel -Dintel-kmds=magma`), and packages `build-fuchsia/vulkan_intel.far`:

```bash
cd ~/mesa-fuchsia/mesa
./build.sh fuchsia
```

Output: `~/mesa-fuchsia/mesa/build-fuchsia/vulkan_intel.far` (~19 MB).

---

## 3. Download a Public Fuchsia SDK and `minimal.x64` Image

Pick a public Fuchsia SDK release `>= 34.20261215.5.1`:

```bash
export FUCHSIA_VERSION="34.20261215.5.1"
export FUCHSIA_SDK="$HOME/mesa-fuchsia/fuchsia-sdk"
export FFX="$FUCHSIA_SDK/tools/x64/ffx"

mkdir -p "$FUCHSIA_SDK"
curl -fsSL "https://chrome-infra-packages.appspot.com/dl/fuchsia/sdk/core/linux-amd64/+/version:${FUCHSIA_VERSION}" \
  -o /tmp/fuchsia-sdk.zip
unzip -q -o /tmp/fuchsia-sdk.zip -d "$FUCHSIA_SDK"
rm /tmp/fuchsia-sdk.zip
```

List and download the public `minimal.x64` product bundle:

```bash
"$FFX" product list \
  --version "$FUCHSIA_VERSION" \
  --base-url "gs://fuchsia/development/${FUCHSIA_VERSION}"

"$FFX" product download \
  --base-url "gs://fuchsia/development/${FUCHSIA_VERSION}" \
  minimal.x64 "$HOME/mesa-fuchsia/pb-minimal-x64"
```

---

## 4. Flash NUC11 and Boot Fuchsia

If your NUC11 has not yet been provisioned for Fuchsia (BIOS/EFI settings and initial bootloader install), follow [Install Fuchsia on a NUC](https://fuchsia.dev/fuchsia-src/development/hardware/intel_nuc) on `fuchsia.dev` first. Once the NUC11 is running Fuchsia or Gigaboot Fastboot, verify it is visible to `ffx`:

```bash
"$FFX" target list
export TARGET="<your-nuc-target-name>"   # e.g. fuchsia-4821-0b31-e022
```

Flash the product bundle and wait for the device to boot:

```bash
"$FFX" -t "$TARGET" target flash -b "$HOME/mesa-fuchsia/pb-minimal-x64"
"$FFX" -t "$TARGET" target wait
"$FFX" -t "$TARGET" target show
```

Confirm `Version` matches `34.20261215.5.1`, `Product: "minimal"`, and `Board: "x64"`.

---

## 5. Publish `vulkan_intel.far` to the Device

Because `minimal.x64` is an `eng` build, `vulkan_loader` resolves ICDs via `full_resolver` — no system image rebuild or OTA is required:

```bash
export REPO="$HOME/mesa-fuchsia/repo"

# Create a local package repository and publish the Mesa ICD
"$FFX" repository create "$REPO"
"$FFX" repository publish \
  --package-archive "$HOME/mesa-fuchsia/mesa/build-fuchsia/vulkan_intel.far" \
  "$REPO"

# Start the package server and register it on the NUC11 as fuchsia.com
"$FFX" -t "$TARGET" repository server start --background \
  --address '[::]:8085' \
  --repo-path "$REPO" \
  --repository mesa-dev \
  --alias fuchsia.com

# Stop vulkan_loader so it re-resolves vulkan_intel on next client connect
"$FFX" -t "$TARGET" component stop /core/vulkan_loader || true
```

---

## 6. Build and Run the `vkreadback` Test

Build `build-fuchsia/vkreadback.far` using the standalone script under `fuchsia/tests/vkreadback/` (which uses the Fuchsia SDK and Clang already inside `localhost/mesa-builder:latest`):

```bash
cd ~/mesa-fuchsia/mesa
./fuchsia/tests/vkreadback/build.sh
```

Publish and run on the NUC11:

```bash
"$FFX" repository publish \
  --package-archive "$HOME/mesa-fuchsia/mesa/build-fuchsia/vkreadback.far" \
  "$REPO"

"$FFX" -t "$TARGET" test run \
  fuchsia-pkg://fuchsia.com/vkreadback#meta/vkreadback.cm
```

Expected output:

```text
Running test 'fuchsia-pkg://fuchsia.com/vkreadback#meta/vkreadback.cm'
[RUNNING]	main
[PASSED]	main
[stdout - main]
Vulkan device: Intel(R) Iris(R) Magma Graphics (TGL GT2) (vendorID=0x8086 deviceID=0x9a49 api=1.4.370)
PASS: verified 4096/4096 pixels (0xff8000ff) on Intel(R) Iris(R) Magma Graphics (TGL GT2) (validation: 0 errors)

1 out of 1 tests passed...
```

---

## 7. Fast Iteration Loop (After Editing Mesa)

After the initial flash, iterating on Mesa takes a few commands:

```bash
cd ~/mesa-fuchsia/mesa && ./build.sh fuchsia
"$FFX" repository publish --package-archive "$PWD/build-fuchsia/vulkan_intel.far" "$REPO"
"$FFX" -t "$TARGET" component stop /core/vulkan_loader
"$FFX" -t "$TARGET" test run fuchsia-pkg://fuchsia.com/vkreadback#meta/vkreadback.cm
```

> [!NOTE]
> This workflow covers iterating on the Mesa Vulkan ICD (`vulkan_intel.far`). Changes to the Magma system driver (`msd-intel-gen`) currently require building a new Fuchsia system image.

---

## Getting Help

For help, ask on the `#magma` channel on [Fuchsia Discord](https://fuchsia.dev/fuchsia-src/contribute/community/get-involved#join_our_discord_server).
