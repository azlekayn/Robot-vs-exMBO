#!/usr/bin/env bash
# Runs inside localhost/exmbo-deck:24.04 with the portable source snapshot at /src.
# Builds the C/C++ runtime once, normalizes RUNPATH to the portable $ORIGIN policy, then
# invokes stage-portable-inner.sh. It does not deploy and does not touch user state.
set -euo pipefail

SRC=${SRC:-/src}
cd "$SRC"
. "$SRC/packaging/security/upstream-lock.sh"
deps=${TMPDIR:-/tmp}/portable-deps
net_deps=${EXMBO_NET_DEPS_ROOT:-$TMPDIR/net-deps/linux}
mkdir -p "$deps" out/deck
[[ -x $net_deps/bin/protoc ]] || { echo "portable: net-deps prefix missing at $net_deps" >&2; exit 1; }

# The image normally provides these (Containerfile.deck). The fallback keeps a pre-label
# image usable and still puts all clones under the project TMPDIR.
if [[ ! -f /usr/local/include/vulkan/vulkan.hpp ]]; then
    rm -rf "$deps/vulkan-headers"
    git_fetch_commit "$VULKAN_HEADERS_URL" "$VULKAN_HEADERS_COMMIT" "$deps/vulkan-headers"
    cmake -S "$deps/vulkan-headers" -B "$deps/vulkan-headers/build" -G Ninja \
        -DCMAKE_INSTALL_PREFIX=/usr/local >/dev/null
    cmake --install "$deps/vulkan-headers/build" >/dev/null
fi
if [[ ! -f /usr/local/include/Zydis/Zydis.h ]]; then
    rm -rf "$deps/zydis"
    git_fetch_commit "$ZYDIS_URL" "$ZYDIS_COMMIT" "$deps/zydis"
    git -C "$deps/zydis" submodule update --init --recursive --depth 1
    ! git -C "$deps/zydis" submodule status | grep -qE '^[-+]' || {
        echo 'portable: Zydis submodule is not at the pinned commit' >&2; exit 1;
    }
    cmake -S "$deps/zydis" -B "$deps/zydis/build" -G Ninja \
        -DZYDIS_BUILD_TOOLS=OFF -DZYDIS_BUILD_EXAMPLES=OFF -DZYDIS_BUILD_DOXYGEN=OFF \
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DCMAKE_INSTALL_PREFIX=/usr/local >/dev/null
    cmake --build "$deps/zydis/build" --parallel 2 >/dev/null
    cmake --install "$deps/zydis/build" >/dev/null
    cmake -S "$deps/zydis/dependencies/zycore" -B "$deps/zydis/zycore-build" -G Ninja \
        -DZYAN_BUILD_SHARED_LIB=ON -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
        -DCMAKE_INSTALL_PREFIX=/usr/local >/dev/null
    cmake --build "$deps/zydis/zycore-build" --parallel 2 >/dev/null
    cmake --install "$deps/zydis/zycore-build" >/dev/null
fi
[[ -f "$net_deps/include/miniupnpc/miniupnpc.h" ]] || {
    echo "portable: net-deps miniupnpc missing in $net_deps" >&2; exit 1;
}

# Keep host source and dependency prefixes out of the module's debug info and __FILE__ strings.
# The net-deps mapping comes last so a prefix under $SRC still gets its own neutral root.
map_flags="-ffile-prefix-map=$SRC=/build -fdebug-prefix-map=$SRC=/build -fmacro-prefix-map=$SRC=/build"
map_flags+=" -ffile-prefix-map=$net_deps=/opt/netdeps -fdebug-prefix-map=$net_deps=/opt/netdeps -fmacro-prefix-map=$net_deps=/opt/netdeps"
map_flags+=" -ffile-prefix-map=${HOME:-/root}=~ -fdebug-prefix-map=${HOME:-/root}=~ -fmacro-prefix-map=${HOME:-/root}=~"

cmake -S gpu -B out/deck/gpu-build -G Ninja \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DEXMBO_PGO=off -DEXMBO_LTO=ON \
    -DEXMBO_NET=ON -DEXMBO_NET_DEPS_ROOT="$net_deps" \
    -DCMAKE_C_FLAGS="$map_flags" -DCMAKE_CXX_FLAGS="$map_flags" \
    -DCMAKE_PREFIX_PATH="$net_deps" \
    -DCMAKE_INCLUDE_PATH="$SRC/third_party/vma/include" \
    -DMINIUPNPC_INCLUDE="$net_deps/include/miniupnpc" \
    -DMINIUPNPC_LIBRARY="$net_deps/lib/libminiupnpc.a" \
    -DProtobuf_DIR="$net_deps/lib/cmake/protobuf" \
    -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc" > out/deck/configure.log 2>&1
grep -m1 'Online module:' out/deck/configure.log

ninja -C out/deck/gpu-build -j2 exmbogpu exmbonet gvnet-server \
    > out/deck/gpu-build.log 2>&1

# gvnet-server from the same CMake build: static protobuf-lite and static libstdc++/libgcc,
# so the drop-in needs only libc/ld.
o=out/deck
server_bin=$(find "$o/gpu-build" -type f -name gvnet-server -perm -u+x | head -1)
[[ -n $server_bin ]] || { echo 'portable: gvnet-server was not built' >&2; exit 1; }
cp "$server_bin" "$o/gvnet-server-static"
strip --strip-unneeded "$o/gvnet-server-static"

mkdir -p "$o/gpu" "$o/ngs2" "$o/atrac9"
cp "$o/gpu-build/libexmbogpu.so" "$o/gpu/"

for s in third_party/LibAtrac9/C/src/*.c; do
    "$CC" -std=c99 -O2 -g -w -c "$s" -o "$o/atrac9/$(basename "${s%.c}").o"
done
rm -f "$o/libatrac9.a"
ar rcs "$o/libatrac9.a" "$o"/atrac9/*.o

for s in src/ngs2/*.cpp; do
    "$CXX" -std=c++20 -O2 -g -Ithird_party/LibAtrac9/C/src \
        -c "$s" -o "$o/ngs2/$(basename "${s%.cpp}").o"
done

"$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror \
    -c src/crash_handler_cpp.cpp -o "$o/ngs2/crash_handler_cpp.o"

"$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -mgeneral-regs-only \
    -c src/isa_emulate.c -o "$o/isa_emulate.o"

libs="vulkan sdl3 libavcodec libavutil libswscale"
"$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -no-pie \
    $(pkg-config --cflags $libs) -I. -Isrc \
    src/probe.c src/crash_handler.c src/runtime*.c src/cpu_check.c src/env_compat.c src/vulkan_smoke.c \
    "$o/isa_emulate.o" src/isa_rewrite.c "$o"/ngs2/*.o "$o/libatrac9.a" \
    -lstdc++ -lm -L"$o/gpu" -lexmbogpu \
    -Wl,-rpath,'$ORIGIN/gpu' -rdynamic \
    $(pkg-config --libs $libs) -o "$o/exmbo"

"$CC" -std=c11 -O2 -Wall -Wextra -Werror -Igpu/shadps4 -Isrc \
    tools/gpu_capabilities.c src/env_compat.c $(pkg-config --libs $libs) \
    -o "$o/exmbo-gpu-capabilities"

# One portable RUNPATH policy that works in both layouts:
#   package:  bin/, bin/gpu/, usr/lib/
#   runtime:  out/, out/gpu/, out/usr/lib/
# Only $ORIGIN components are allowed; the gate rejects absolute paths.
probe_rpath='$ORIGIN/gpu:$ORIGIN/usr/lib:$ORIGIN/../usr/lib'
lib_rpath='$ORIGIN:$ORIGIN/../usr/lib:$ORIGIN/../../usr/lib'
patchelf --set-rpath "$probe_rpath" "$o/exmbo" "$o/exmbo-gpu-capabilities"
patchelf --set-rpath "$lib_rpath" \
    "$o/gpu-build/libexmbogpu.so" \
    "$o/gpu-build/libexmbonet.so"

ls -l "$o/gpu-build/libexmbogpu.so" "$o/gpu-build/libexmbonet.so" \
      "$o/gvnet-server-static" "$o/exmbo"

bash "$SRC/packaging/deck/stage-portable-inner.sh"
