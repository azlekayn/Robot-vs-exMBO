#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build the gate tools used by tests/win-net-wine.sh (DESIGN §9.2 T1).
#
# Windows side: harness, UPnP driver, the lite golden driver, the cross-thread fiber test, and
# the product DLL/server, all with the pinned cross prefix. Linux side: the native peer
# harness/server used for interop.
# Everything lands under the work root; production out/ is not touched.
set -euo pipefail

repo=$(cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
win_image=${WIN_NET_WINDOWS_IMAGE:-localhost/sanctuary-netdeps:windows}
linux_image=${WIN_NET_LINUX_IMAGE:-localhost/exmbo-deck:24.04}
# Public defaults live under the repo-relative .build/ tree; a local env file can point the
# work, sysroot and pinned dependency prefixes at another scratch location.
work_root=${WIN_NET_WORK_ROOT:-$repo/.build}
sysroot=${WIN_NET_SYSROOT:-$work_root/windows-sysroot/root}
netdeps=${WIN_NET_NETDEPS:-$work_root/net-deps/windows}
linux_netdeps=${WIN_NET_LINUX_NETDEPS:-$work_root/net-deps/linux}
build_dir=${WIN_NET_BUILD_DIR:-$work_root/build-windows}
linux_out=${WIN_NET_LINUX_OUT:-$work_root/linux}
golden_dir=${WIN_NET_GOLDEN_DIR:-$work_root/proto-golden}
tmp_root="$work_root/tmp"

mkdir -p "$tmp_root"

echo "== Windows targets =="
podman run --rm --security-opt label=disable -v "$repo:$repo" -w "$repo" \
    -e TMPDIR="$tmp_root" "$win_image" bash -lc "
        cmake -S gpu -B '$build_dir' -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
          -DEXMBO_PGO=off -DEXMBO_LTO=OFF \
          -DCMAKE_TOOLCHAIN_FILE='$repo/packaging/net-deps/windows-toolchain.cmake' \
          -DEXMBO_WIN_ROOT='$sysroot' \
          -DEXMBO_NET=ON -DEXMBO_NET_DEPS_ROOT='$netdeps' \
          >/dev/null
        ninja -C '$build_dir' win-net-harness win-net-upnp win-net-upnp-map exmbonet gvnet-server fiber-cross-thread-test
    "

echo "== Windows lite golden driver =="
podman run --rm --security-opt label=disable -v "$repo:$repo" -w "$repo" \
    -e TMPDIR="$tmp_root" "$win_image" bash -lc "
        set -e
        root='$netdeps'
        sys='$sysroot/clang64'
        res=\$(ls -d \"\$sys\"/lib/clang/* | head -1)
        w='$build_dir/gpu'
        python3 tests/gen_proto_lite_registry.py gpu/bbnet/shadps4/shadnet/shadnet.proto > \"\$w/registry.inc\"
        cc=\"clang++ --target=x86_64-w64-windows-gnu --sysroot=\$sys -stdlib=libc++\"
        \$cc -std=c++20 -O2 -I \"\$w\" -I gpu/bbnet/generated -I \"\$root/include\" \
            -c tests/proto_lite_roundtrip.cpp -o \"\$w/proto-lite-roundtrip.o\"
        \$cc -std=c++20 -O2 -I \"\$w\" -I gpu/bbnet/generated -I \"\$root/include\" \
            -c gpu/bbnet/generated/shadnet.pb.cc -o \"\$w/shadnet-lite.o\"
        clang++ --target=x86_64-w64-windows-gnu --sysroot=\"\$sys\" -stdlib=libc++ \
            -fuse-ld=lld -rtlib=compiler-rt -unwindlib=libunwind -resource-dir=\"\$res\" \
            \"\$w/proto-lite-roundtrip.o\" \"\$w/shadnet-lite.o\" \
            -Wl,--start-group \"\$root/lib/libprotobuf-lite.a\" \"\$root\"/lib/libabsl_*.a \
              \"\$root/lib/libutf8_validity.a\" -Wl,--end-group \
            -ldbghelp -lwinpthread -o \"\$w/proto-lite-roundtrip.exe\"
        cp -f \"\$sys\"/bin/libc++.dll \"\$sys\"/bin/libwinpthread-1.dll \"\$sys\"/bin/libunwind.dll \"\$w\"/
    "

echo "== Linux native peer =="
podman run --rm --security-opt label=disable -v "$repo:$repo" -w "$repo" \
    -e TMPDIR="$tmp_root" "$linux_image" bash -lc "
        set -e
        root='$linux_netdeps'
        w='$linux_out'
        rm -rf \"\$w\"; mkdir -p \"\$w/gen\"
        \"\$root/bin/protoc\" -I gpu/bbnet/shadps4/shadnet --cpp_out=\"\$w/gen\" gpu/bbnet/shadps4/shadnet/shadnet.proto
        inc=\"-I gpu/bbnet/include -I gpu/bbnet/shadps4 -I gpu/bbnet/shadps4/shadnet -I gpu/bbnet -I gpu/shim -I gpu/shadps4 -I gpu/third_party/imgui -I gpu/third_party/httplib -I \$w/gen -I \$root/include\"
        absl=(\"\$root\"/lib/libabsl_*.a \"\$root/lib/libutf8_validity.a\")
        g++ -std=c++20 -O2 -g \$inc -DFMT_HEADER_ONLY=1 tests/win_net_harness.cpp \
          gpu/bbnet/shadps4/shadnet/client.cpp gpu/shim/sanctuary_net_diag.cpp \
          gpu/shim/common/logging/log.cpp gpu/shadps4/common/thread.cpp gpu/shadps4/common/error.cpp \
          gpu/shim/common/assert.cpp \"\$w/gen/shadnet.pb.cc\" tests/shadnet_elfinfo_init.cpp \
          -Wl,--start-group \"\$root/lib/libprotobuf-lite.a\" \"\${absl[@]}\" -Wl,--end-group \
          -pthread -ldl -o \"\$w/win-net-harness\"
        cmake -S tools/gvnet-server -B \"\$w/gvnet\" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
          -DCMAKE_PREFIX_PATH=\"\$root\" -DProtobuf_DIR=\"\$root/lib/cmake/protobuf\" >/dev/null
        cmake --build \"\$w/gvnet\" --target gvnet-server --parallel 4 >/dev/null
    "

echo "== Linux golden corpus =="
podman run --rm --security-opt label=disable -v "$repo:$repo" -w "$repo" \
    -e TMPDIR="$tmp_root" -e EXMBO_NET_DEPS_ROOT="$linux_netdeps" \
    -e PROTO_GOLDEN_WORK="$golden_dir" "$linux_image" tests/run-proto-golden.sh

echo "tools: $build_dir/gpu/{win-net-harness.exe,win-net-upnp.exe,proto-lite-roundtrip.exe,fiber-cross-thread-test.exe,exmbonet.dll,gvnet-server.exe}"
echo "linux: $linux_out/{win-net-harness,gvnet/gvnet-server}"
