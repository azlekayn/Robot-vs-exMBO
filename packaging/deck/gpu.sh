#!/usr/bin/env bash
# Rebuilds only the GPU library (libexmbogpu.so) for the Steam Deck (glibc <= 2.39) in the
# exmbo-deck image (Containerfile.deck), into out/deck/gpu-build/. Zydis and Vulkan-Headers are
# installed into the throwaway container first, as container-build-inner.sh does for the host build.
#   bash packaging/deck/gpu.sh
# then copy out/deck/gpu-build/libexmbogpu.so into the bundle's bin/gpu/ (and rebuild the probe
# with packaging/deck/probe.sh if the runtime changed too). EXMBO_LTO=OFF builds faster.
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")/../.." && pwd)
image=${DECK_IMAGE:-localhost/exmbo-deck:24.04}
TMPDIR=${TMPDIR:-$here/.agent-work/tmp}
mkdir -p "$TMPDIR" "$here/out/deck"
podman image exists "$image" || podman build -t "$image" -f "$here/Containerfile.deck" "$here"
podman run --rm --security-opt label=disable -v "$here:$here" -w "$here" \
    -v "$TMPDIR:$TMPDIR" -e TMPDIR="$TMPDIR" -e REPO="$here" \
    -e EXMBO_LTO="${EXMBO_LTO:-ON}" -e CMAKE_INCLUDE_PATH="$here/third_party/vma/include" \
    "$image" bash -euo pipefail -c '
. "$REPO/packaging/security/upstream-lock.sh"
deps=${TMPDIR:-/tmp}/portable-deps
mkdir -p "$deps"
if [[ ! -f /usr/local/include/vulkan/vulkan.hpp ]]; then
    git_fetch_commit "$VULKAN_HEADERS_URL" "$VULKAN_HEADERS_COMMIT" "$deps/vh"
    cmake -S "$deps/vh" -B "$deps/vh/build" -G Ninja -DCMAKE_INSTALL_PREFIX=/usr/local >/dev/null
    cmake --install "$deps/vh/build" >/dev/null
fi
if [[ ! -f /usr/local/include/Zydis/Zydis.h ]]; then
    git_fetch_commit "$ZYDIS_URL" "$ZYDIS_COMMIT" "$deps/zydis"
    git -C "$deps/zydis" submodule update --init --recursive --depth 1
    ! git -C "$deps/zydis" submodule status | grep -qE '^[-+]' || { echo 'gpu: Zydis submodule not pinned' >&2; exit 1; }
    cmake -S "$deps/zydis" -B "$deps/zydis/build" -G Ninja -DZYDIS_BUILD_TOOLS=OFF -DZYDIS_BUILD_EXAMPLES=OFF \
        -DZYDIS_BUILD_DOXYGEN=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DCMAKE_INSTALL_PREFIX=/usr/local >/dev/null
    cmake --build "$deps/zydis/build" >/dev/null && cmake --install "$deps/zydis/build" >/dev/null
    cmake -S "$deps/zydis/dependencies/zycore" -B "$deps/zydis/zycore-build" -G Ninja -DZYAN_BUILD_SHARED_LIB=ON \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DCMAKE_INSTALL_PREFIX=/usr/local >/dev/null
    cmake --build "$deps/zydis/zycore-build" >/dev/null && cmake --install "$deps/zydis/zycore-build" >/dev/null
fi
cmake -S gpu -B out/deck/gpu-build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DEXMBO_PGO=off \
    -DEXMBO_LTO="$EXMBO_LTO" >/dev/null
ninja -C out/deck/gpu-build exmbogpu > out/deck/gpu-build.log 2>&1 || { grep -v "^\[" out/deck/gpu-build.log | tail -40 >&2; exit 1; }
'
lib=$here/out/deck/gpu-build/libexmbogpu.so
need=$(objdump -T "$lib" | grep -o 'GLIBC_2\.[0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -1)
echo "Built out/deck/gpu-build/libexmbogpu.so (needs glibc $need)"
