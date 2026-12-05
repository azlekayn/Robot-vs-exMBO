#!/usr/bin/env bash
# Runs inside the build container: install Zydis 4.x (with the Zycore it pins;
# Fedora ships no CMake package for it), then build SanctuaryPort. Args go to build.sh.
set -euo pipefail
# DEPRECATED legacy path: floating Fedora base + mutable dependency tags. It must never be
# used for a release artifact; build-portable.sh / Containerfile.deck is the release path.
[[ ${EXMBO_LEGACY_BUILD:-0} == 1 ]] || {
    echo 'container-build-inner.sh is the deprecated legacy path; set EXMBO_LEGACY_BUILD=1 only for non-release debugging.' >&2
    exit 1
}

# Dependency sources are cloned and built inside the container. build-container.sh passes a
# directory on the persistent project mount (REPO/.agent-work/tmp) so heavy checkouts do not
# land on a RAM-backed /tmp; direct runs fall back to TMPDIR.
build_tmp=${EXMBO_BUILD_TMP:-${TMPDIR:-/tmp}}
if ! mkdir -p "$build_tmp" 2>/dev/null; then
  build_tmp=${TMPDIR:-/tmp}
  mkdir -p "$build_tmp"
fi

# mktemp per install: a failed or killed run leaves no fixed path for the next one to collide
# with, and this trap removes whatever was created, however the script exits.
deps_tmp_vulkan=
deps_tmp_zydis=
ninja_shim=
cleanup_build_tmp() {
  [[ -n $deps_tmp_vulkan ]] && rm -rf "$deps_tmp_vulkan"
  [[ -n $deps_tmp_zydis ]] && rm -rf "$deps_tmp_zydis"
  [[ -n $ninja_shim ]] && rm -rf "$ninja_shim"
  return 0
}
trap cleanup_build_tmp EXIT

# Optional concurrency cap for the build.sh ninja calls (build.sh does not pass -j). A shared
# host can otherwise start one compile per core; EXMBO_BUILD_JOBS keeps it modest.
if [[ -n ${EXMBO_BUILD_JOBS:-} ]]; then
  real_ninja=$(command -v ninja)
  ninja_shim=$build_tmp/sanctuary-ninja
  mkdir -p "$ninja_shim"
  {
    echo '#!/bin/sh'
    echo 'for a in "$@"; do case $a in -t|-t*) exec '"$real_ninja"' "$@";; esac; done'
    echo 'exec '"$real_ninja"' -j'"$EXMBO_BUILD_JOBS"' "$@"'
  } > "$ninja_shim/ninja"
  chmod +x "$ninja_shim/ninja"
  PATH=$ninja_shim:$PATH
  export PATH
  echo "Build: ninja limited to -j$EXMBO_BUILD_JOBS"
fi

# Vulkan-Headers 1.4.357: Fedora's 1.4.341 lacks the 1.4 extensions the renderer
# references (shader mixed float dot product VALVE, shader clock, ...).
if [[ ! -f /usr/local/include/vulkan/vulkan.hpp ]]; then
  echo "Build deps: installing Vulkan-Headers 1.4.357"
  deps_tmp_vulkan=$(mktemp -d "$build_tmp/vulkan-headers.XXXXXX")
  git clone -q --depth 1 -b vulkan-sdk-1.4.357.0 https://github.com/KhronosGroup/Vulkan-Headers "$deps_tmp_vulkan"
  cmake -S "$deps_tmp_vulkan" -B "$deps_tmp_vulkan/build" -G Ninja \
    -DCMAKE_INSTALL_PREFIX=/usr/local >/dev/null
  cmake --install "$deps_tmp_vulkan/build" >/dev/null
  rm -rf "$deps_tmp_vulkan"
  deps_tmp_vulkan=
else
  echo "Build deps: Vulkan-Headers present"
fi

# lib64 on Fedora, lib on Debian/Ubuntu; the package config may be *-config.cmake or
# *Config.cmake. Checking both directories and both spellings is required: a single
# string from "lib{,64}" makes compgen look for one impossible path and reinstalls the
# dependency (and its headers) on every fresh container, forcing a full GPU rebuild.
have_cmake_package() {
  local dir
  for dir in /usr/local/lib/cmake/"$1" /usr/local/lib64/cmake/"$1"; do
    compgen -G "$dir/*-config.cmake" >/dev/null && return 0
    compgen -G "$dir/*Config.cmake" >/dev/null && return 0
  done
  return 1
}
if [[ ! -f /usr/local/include/Zydis/Zydis.h ]] || ! have_cmake_package zydis \
      || ! have_cmake_package zycore; then
  echo "Build deps: installing Zydis 4.1.1 (+ pinned Zycore)"
  # Zydis locates its own Zycore: from the submodule (pinned commit) when present, else a
  # system package. Fedora's Zycore is a different major, so the submodule is the only match.
  rm -rf /usr/local/lib{,64}/cmake/zydis /usr/local/include/Zydis /usr/local/lib{,64}/libZydis* \
         /usr/local/lib{,64}/cmake/zycore /usr/local/include/Zycore /usr/local/lib{,64}/libZycore*
  deps_tmp_zydis=$(mktemp -d "$build_tmp/zydis.XXXXXX")
  git clone -q --recursive --depth 1 -b v4.1.1 https://github.com/zyantific/zydis "$deps_tmp_zydis"
  cmake -S "$deps_tmp_zydis" -B "$deps_tmp_zydis/build" -G Ninja \
    -DZYDIS_BUILD_TOOLS=OFF -DZYDIS_BUILD_EXAMPLES=OFF -DZYDIS_BUILD_DOXYGEN=OFF \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DCMAKE_INSTALL_PREFIX=/usr/local >/dev/null
  cmake --build "$deps_tmp_zydis/build" >/dev/null
  cmake --install "$deps_tmp_zydis/build" >/dev/null
  # EXCLUDE_FROM_ALL keeps Zycore out of Zydis' install; install the same pinned copy.
  cmake -S "$deps_tmp_zydis/dependencies/zycore" -B "$deps_tmp_zydis/zycore-build" -G Ninja \
    -DZYAN_BUILD_SHARED_LIB=ON -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DCMAKE_INSTALL_PREFIX=/usr/local >/dev/null
  cmake --build "$deps_tmp_zydis/zycore-build" >/dev/null
  cmake --install "$deps_tmp_zydis/zycore-build" >/dev/null
  rm -rf "$deps_tmp_zydis"
  deps_tmp_zydis=
else
  echo "Build deps: Zydis/Zycore present"
fi

bash build.sh "$@"

# The online module (libexmbonet.so) and its matching server (gvnet-server) need protobuf,
# nlohmann_json, OpenSSL, zlib and miniupnpc from this image. build.sh builds them non-fatally and
# prints why when they are skipped or fail; their output directory (out/gpu) is the host's, so no
# copy is needed.
missing=()
for artifact in out/gpu/libexmbonet.so out/gpu/gvnet-server; do
  if [[ -e $artifact ]]; then echo "Built $PWD/$artifact"; else missing+=("$artifact"); fi
done
# Only reached when build.sh's own report was not shown (e.g. an older build.sh): one clear line.
if (( ${#missing[@]} )); then
  echo "Online module not built: ${missing[*]} missing; online play unavailable" >&2
fi
