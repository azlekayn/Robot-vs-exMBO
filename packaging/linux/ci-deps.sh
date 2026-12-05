#!/usr/bin/env bash
# Legacy host dependency bootstrap for EXMBO_APPIMAGE_PORTABLE=0 debug builds.
# The release workflow no longer calls this: it builds the portable 2.38 runtime with
# build-portable.sh and packages that set with packaging/linux/build.sh. This file is kept
# only so a developer can reproduce the old host-toolchain AppImage on Ubuntu 24.04.
# What 24.04 lacks or ships too old is built into /usr/local: Vulkan-Headers, VMA, SDL3.
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/../.." && pwd)
# shellcheck source=../security/upstream-lock.sh
source "$root/packaging/security/upstream-lock.sh"
# shellcheck source=../security/fetch-verified.sh
source "$root/packaging/security/fetch-verified.sh"
sudo=$([[ $(id -u) == 0 ]] || echo sudo)
export DEBIAN_FRONTEND=noninteractive
# Force HTTPS for the Ubuntu archive. Authenticity still relies on the runner image's trusted
# archive keys and the signed apt indices; this only removes the downgradeable transport.
$sudo find /etc/apt -maxdepth 2 -type f \( -name '*.list' -o -name '*.sources' \) -exec \
    sed -i 's|http://archive.ubuntu.com|https://archive.ubuntu.com|g; s|http://security.ubuntu.com|https://security.ubuntu.com|g; s|http://ports.ubuntu.com|https://ports.ubuntu.com|g' {} +
$sudo apt-get update
$sudo apt-get install -y --no-install-recommends \
    build-essential g++-14 gcc-14 cmake ninja-build pkg-config git curl ca-certificates file patchelf binutils \
    libvulkan-dev glslang-tools libboost-dev libfmt-dev libxxhash-dev libzydis-dev robin-map-dev \
    libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev \
    libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxss-dev libxtst-dev libxfixes-dev \
    libxinerama-dev libxkbcommon-dev libxkbcommon-x11-dev libwayland-dev wayland-protocols libdecor-0-dev libdrm-dev libgbm-dev \
    libegl-dev libasound2-dev libpulse-dev libpipewire-0.3-dev libudev-dev libdbus-1-dev libibus-1.0-dev \
    python3
$sudo update-alternatives --install /usr/bin/gcc gcc /usr/bin/gcc-14 140 --slave /usr/bin/g++ g++ /usr/bin/g++-14
$sudo update-alternatives --install /usr/bin/cc cc /usr/bin/gcc-14 140
$sudo update-alternatives --install /usr/bin/c++ c++ /usr/bin/g++-14 140

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
# Vulkan-Headers (and Vulkan-Hpp): 24.04 has 1.3.275, the renderer needs 1.4 types.
git_fetch_commit "$VULKAN_HEADERS_URL" "$VULKAN_HEADERS_COMMIT" "$work/vulkan-headers"
cmake -S "$work/vulkan-headers" -B "$work/vulkan-headers/build" -G Ninja -DCMAKE_INSTALL_PREFIX=/usr/local >/dev/null
$sudo cmake --install "$work/vulkan-headers/build" >/dev/null
# Vulkan Memory Allocator: header only, not packaged in 24.04.
fetch_verified "$VMA_HEADER_URL" "$VMA_HEADER_SHA256" "$work/vk_mem_alloc.h" "VMA header"
$sudo install -Dm644 "$work/vk_mem_alloc.h" /usr/local/include/vk_mem_alloc.h
# SDL3: not packaged in 24.04.
git_fetch_commit "$SDL_URL" "$SDL_COMMIT" "$work/SDL"
cmake -S "$work/SDL" -B "$work/sdl" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local \
    -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF >/dev/null
ninja -C "$work/sdl" >/dev/null
$sudo ninja -C "$work/sdl" install >/dev/null
$sudo ldconfig

# The launcher (launcher-rust/) is built with the Rust version rust-toolchain.toml pins; rustup
# installs it on the first cargo call.
rustup_version=$(rustup --version 2>/dev/null | awk 'NR == 1 {print $2}')
if [[ $rustup_version != "$RUSTUP_VERSION" ]]; then
    fetch_verified "$RUSTUP_INIT_URL" "$RUSTUP_INIT_SHA256" "$work/rustup-init" "rustup-init"
    chmod 0755 "$work/rustup-init"
    "$work/rustup-init" -y --profile minimal --default-toolchain none --no-modify-path
fi
