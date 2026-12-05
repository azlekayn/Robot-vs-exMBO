#!/usr/bin/env bash
# Builds the Windows executables from Linux: out/win/build/exmbo.exe,
# exmbo-gpu-capabilities.exe. The host clang compiles against an MSYS2
# CLANG64 sysroot that this script downloads once into out/win/root (packaging/windows/msys2_fetch.py),
# so nothing is installed on the system and the Linux build (out/, out/gpu) is not touched.
# Needs: clang, lld, llvm-windres, cmake, ninja, pkg-config, glslang, zstd, bsdtar, python3.
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
win=out/win
root=$win/root
packages=(crt-git headers-git winpthreads libc++ libunwind compiler-rt
          vulkan-headers vulkan-loader vulkan-memory-allocator glslang
          sdl3 fmt boost robin-map xxhash ffmpeg zydis spirv-tools spirv-headers spirv-cross)
for tool in clang lld llvm-windres cmake ninja pkg-config zstd bsdtar python3; do
    command -v "$tool" >/dev/null || { echo "Need $tool" >&2; exit 1; }
done
if [[ ! -f $root/clang64/include/windows.h ]]; then
    # The manifest gate must pass before anything is fetched or unpacked: with the
    # checked-in empty manifest this exits here, before mkdir/curl.
    python3 -I packaging/windows/msys2_fetch.py --check-manifest clang64.db || {
        echo "Windows sysroot downloads are not approved in packaging/windows/approved-downloads.json; not fetching clang64.db." >&2
        exit 1
    }
    # A populated local mirror (reviewed bytes, re-verified against the manifest) is
    # used instead of the live rolling database and package feed. A mirror named
    # through EXMBO_WINDOWS_MIRROR must exist; it is never a silent fallback.
    mirror=${EXMBO_WINDOWS_MIRROR:-$PWD/.agent-work/windows-mirror}
    if [[ -n ${EXMBO_WINDOWS_MIRROR:-} && ! -d $mirror ]]; then
        echo "EXMBO_WINDOWS_MIRROR=$mirror is not a directory; populate it with packaging/windows/windows_mirror.py populate." >&2
        exit 1
    fi
    if [[ -d $mirror ]]; then
        echo "Windows sysroot: mirror $mirror (verified against approved-downloads.json)"
        python3 -I packaging/windows/msys2_fetch.py --mirror "$mirror" \
            "$mirror/clang64.db" "$win/cache" "$root" "${packages[@]}"
    else
        mkdir -p "$win"
        curl -sSfL --proto '=https' --proto-redir '=https' \
            -o "$win/clang64.db" https://repo.msys2.org/mingw/clang64/clang64.db
        python3 -I packaging/windows/msys2_fetch.py "$win/clang64.db" "$win/cache" "$root" "${packages[@]}"
    fi
fi
if [[ ! -f gpu/third_party/fsr-vulkan/CMakeLists.txt || ! -f gpu/third_party/imgui/imgui.h ||
      ! -f gpu/third_party/xbyak/xbyak/xbyak.h ]]; then
    git submodule update --init --recursive
fi
for patch in gpu/patches/fsr-vulkan/*.patch; do
    if ! git -C gpu/third_party/fsr-vulkan apply --reverse --check "$PWD/$patch" 2>/dev/null; then
        git -C gpu/third_party/fsr-vulkan apply "$PWD/$patch"
    fi
done
net_args=()
net_targets=()
toolchain=packaging/windows/cross-toolchain.cmake
if [[ -n ${EXMBO_NET_DEPS_ROOT:-} ]]; then
    net_args=(-DEXMBO_NET_DEPS_ROOT="$EXMBO_NET_DEPS_ROOT")
    net_targets=(exmbonet gvnet-server)
    # The net-deps toolchain adds the pinned prefix to CMAKE_FIND_ROOT_PATH (the plain toolchain
    # restricts config packages to the MSYS2 sysroot) and defines O_NONBLOCK for abseil's cctz.
    toolchain=packaging/net-deps/windows-toolchain.cmake
fi
# Keep the repository path out of the shipped executables and module (__FILE__, debug info,
# assertion strings). The last matching -ffile-prefix-map wins, so map the whole tree once.
map_flags="-ffile-prefix-map=$PWD=/src -fdebug-prefix-map=$PWD=/src -fmacro-prefix-map=$PWD=/src"
map_flags+=" -ffile-prefix-map=$HOME=~ -fdebug-prefix-map=$HOME=~ -fmacro-prefix-map=$HOME=~"
# The sysroot lives under out/; give it its own neutral root (last matching map wins).
map_flags+=" -ffile-prefix-map=$PWD/out=/sysroot -fdebug-prefix-map=$PWD/out=/sysroot -fmacro-prefix-map=$PWD/out=/sysroot"
# The pinned net-deps prefix may live outside the repository; map it explicitly too.
if [[ -n ${EXMBO_NET_DEPS_ROOT:-} ]]; then
    map_flags+=" -ffile-prefix-map=$EXMBO_NET_DEPS_ROOT=/opt/netdeps -fdebug-prefix-map=$EXMBO_NET_DEPS_ROOT=/opt/netdeps -fmacro-prefix-map=$EXMBO_NET_DEPS_ROOT=/opt/netdeps"
fi
# -DCMAKE_CXX_FLAGS replaces the toolchain's INITHOME value, so keep libc++ and HOME remapping.
cxx_flags="-stdlib=libc++ $map_flags"
[[ -n ${EXMBO_NET_DEPS_ROOT:-} ]] && cxx_flags+=" -DO_NONBLOCK=0"
if [[ ! -f $win/build/build.ninja ]]; then
    cmake -S gpu -B "$win/build" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DEXMBO_PGO=off \
        -DEXMBO_LTO="${EXMBO_LTO:-OFF}" \
        -DEXMBO_WIN_ROOT="$PWD/$root" -DCMAKE_C_FLAGS="$map_flags" \
        -DCMAKE_CXX_FLAGS="$cxx_flags" -DCMAKE_TOOLCHAIN_FILE="$PWD/$toolchain" \
        "${net_args[@]}" >/dev/null
fi
if ! ninja -C "$win/build" exmbo exmbo-gpu-capabilities "${net_targets[@]}" > "$win/build.log" 2>&1; then
    grep -v '^\[' "$win/build.log" | tail -40 >&2
    echo "Windows build failed (full log: $win/build.log)" >&2
    exit 1
fi
echo "Built $PWD/$win/build/exmbo.exe"
