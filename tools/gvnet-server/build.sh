#!/usr/bin/env bash
# build.sh [PROTOBUF_BUILD]: builds gvnet-server alone (gpu/bbnet/server), for a PC that only
# hosts MAXIBOOST ON's matching server (tools/gvnet-server/mbserver starts it): no GPU library, no
# game, no launcher. Needs g++ and protobuf: the system's protoc and pkg-config protobuf, or
# PROTOBUF_BUILD, a CMake build of protobuf with abseil fetched (such as shadnet-p2p's build
# directory: externals/protobuf/protoc-*, libprotobuf.a, _deps/absl-build), linked statically.
# Writes tools/gvnet-server/out/gvnet-server.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
out=$here/out
mkdir -p "$out/gen"
# The server's default-on mapper parses hostile LAN input, so miniupnpc must be 2.3.5
# (MINIUPNPC_API_VERSION 21) or newer. Prefer the pinned packaging/net-deps prefix; a system
# package is accepted only after the same build-time check. Never fall through to a runtime
# surprise with a distro 2.2.6 parser.
net_deps=${EXMBO_NET_DEPS_ROOT:-}
if [[ -n $net_deps ]]; then
    upnp_cflags="-I$net_deps/include/miniupnpc -I$net_deps/include"
    upnp_libs=$net_deps/lib/libminiupnpc.a
    upnp_inc=$net_deps/include/miniupnpc
    if [[ ! -f $upnp_libs ]]; then
        echo "miniupnpc: no $upnp_libs in EXMBO_NET_DEPS_ROOT" >&2
        exit 1
    fi
else
    # Debian/Ubuntu put miniupnpc.h under include/miniupnpc; pkg-config only reports the root.
    upnp_cflags=$(pkg-config --cflags miniupnpc)
    for d in /usr/include /usr/local/include; do
        [[ -f $d/miniupnpc/miniupnpc.h ]] && upnp_cflags+=" -I$d/miniupnpc"
    done
    upnp_libs=$(pkg-config --libs miniupnpc)
    upnp_inc=/usr/include/miniupnpc
    for d in /usr/include /usr/local/include; do
        [[ -f $d/miniupnpc/miniupnpc.h ]] && upnp_inc=$d/miniupnpc
    done
fi
check_src=$out/.miniupnpc-check.cpp
cat >"$check_src" <<'EOF'
#include <miniupnpc.h>
#if !defined(MINIUPNPC_API_VERSION) || MINIUPNPC_API_VERSION < 21
#error miniupnpc 2.3.5 or newer is required
#endif
int main() { return 0; }
EOF
if ! g++ -std=c++20 -fsyntax-only -I"$upnp_inc" "$check_src" >/dev/null 2>&1; then
    echo "miniupnpc at $upnp_inc is older than 2.3.5 (need MINIUPNPC_API_VERSION >= 21);" >&2
    echo "set EXMBO_NET_DEPS_ROOT to the packaging/net-deps prefix or install 2.3.5" >&2
    exit 1
fi
rm -f "$check_src"
proto=$root/gpu/bbnet/shadps4/shadnet
if [[ -n ${1:-} ]]; then
    build=$(cd "$1" && pwd)
    src=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$build/CMakeCache.txt")
    protoc=$(ls "$build"/externals/protobuf/protoc-* | head -1)
    abseil=$(find "$build/_deps/absl-build" -name 'libabsl*.a')
    utf8=$build/externals/protobuf/third_party/utf8_range
    "$protoc" --proto_path="$proto" --cpp_out="$out/gen" "$proto/shadnet.proto"
    # shellcheck disable=SC2086
    g++ -std=c++20 -O2 -o "$out/gvnet-server" "$root/gpu/bbnet/server/gvnet_server.cpp" \
        "$root/gpu/bbnet/server/platform.cpp" \
        "$root/gpu/bbnet/server/public_addr.cpp" "$root/gpu/bbnet/server/upnp_map.cpp" \
        "$root/gpu/bbnet/shadps4/core/libraries/network/net_upnp_bounds.cpp" \
        "$out/gen/shadnet.pb.cc" -I"$out/gen" -I"$root/gpu/bbnet/shadps4" -I"$root/gpu/shim" -I"$root/gpu/shadps4" -I"$src/externals/protobuf/src" \
        -I"$src/externals/protobuf/third_party/utf8_range" -I"$build/_deps/absl-src" \
        "$build/externals/protobuf/libprotobuf.a" -Wl,--start-group $abseil \
        "$utf8/libutf8_validity.a" "$utf8/libutf8_range.a" -Wl,--end-group -lpthread \
        $upnp_cflags $upnp_libs
else
    protoc --proto_path="$proto" --cpp_out="$out/gen" "$proto/shadnet.proto"
    # shellcheck disable=SC2046
    g++ -std=c++20 -O2 -o "$out/gvnet-server" "$root/gpu/bbnet/server/gvnet_server.cpp" \
        "$root/gpu/bbnet/server/platform.cpp" \
        "$root/gpu/bbnet/server/public_addr.cpp" "$root/gpu/bbnet/server/upnp_map.cpp" \
        "$root/gpu/bbnet/shadps4/core/libraries/network/net_upnp_bounds.cpp" \
        "$out/gen/shadnet.pb.cc" -I"$out/gen" -I"$root/gpu/bbnet/shadps4" -I"$root/gpu/shim" -I"$root/gpu/shadps4" $(pkg-config --cflags --libs protobuf) -lpthread \
        $upnp_cflags $upnp_libs
fi
echo "Built $out/gvnet-server"
