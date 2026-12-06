#!/usr/bin/env bash
# Build and run the network-security regression set inside the portable builder image.
#
#   podman run --rm --security-opt label=disable -v "$PWD:$PWD" -w "$PWD" \
#       -e TMPDIR="$PWD/.build/tmp" localhost/exmbo-deck:24.04 \
#       tests/run-security-net-tests.sh
#
# Covers S3 (source classification incl. the mixed-interface netns repro, internet room-code
# gate/startup registration, exposure limits), S4 (hostile
# ServerInfo length/truncation),
# S5 (bounded P2P queues and aggregate), S6 (user-info/room byte budgets and reply preflight),
# S10 (local test credentials) and S11 (constant-time digest compare), plus the F-4 check that
# build.sh --test stays out of the production out/ tree.
# No sockets outside loopback, no plugins, no user files. Build output stays under
# $SECURITY_TEST_WORK (default: .build/security-net-tests).
set -euo pipefail

repo=$(cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
work=${SECURITY_TEST_WORK:-$repo/.build/security-net-tests}
case "$work" in
    "$repo"/*) ;;
    *) echo "SECURITY_TEST_WORK must be under $repo" >&2; exit 1 ;;
esac
rm -rf "$work"
mkdir -p "$work/obj" "$work/gen" "$work/bin"
export TMPDIR=${TMPDIR:-$repo/.build/tmp}
case "$TMPDIR" in
    "$repo"/*) ;;
    *) echo "TMPDIR must be under $repo (project-local scratch)" >&2; exit 1 ;;
esac
mkdir -p "$TMPDIR"

dep_root=${EXMBO_NET_DEPS_ROOT:-$repo/.build/net-deps/linux}
[[ -x $dep_root/bin/protoc && -f $dep_root/lib/libprotobuf-lite.a ]] || {
    echo "pinned network dependencies missing at $dep_root (run packaging/net-deps/build.sh linux)" >&2
    exit 1
}
absl=("$dep_root"/lib/libabsl_*.a "$dep_root/lib/libutf8_validity.a")

echo "== S8: bounded UPnP/IGD parsing =="
g++ -std=c++20 -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-unused-function \
    -I gpu/bbnet -I gpu/bbnet/shadps4 -I gpu/shim -I gpu/shadps4 \
    tests/test_upnp_bounds.cpp gpu/bbnet/shadps4/core/libraries/network/net_upnp_bounds.cpp \
    -pthread -o "$work/bin/test_upnp_bounds"
"$work/bin/test_upnp_bounds"

echo "== S5: bounded P2P queues =="
g++ -std=c++20 -O2 -g -Wall -Wextra -Werror tests/test_p2p_queue.cpp \
    -o "$work/bin/test_p2p_queue"
"$work/bin/test_p2p_queue"

echo "== protobuf generation =="
"$dep_root/bin/protoc" -I gpu/bbnet/shadps4/shadnet \
    --cpp_out="$work/gen" gpu/bbnet/shadps4/shadnet/shadnet.proto

echo "== S4: ShadNet hostile ServerInfo =="
inc="-I gpu/bbnet/include -I gpu/bbnet/shadps4 -I gpu/bbnet -I gpu/shim \
     -I gpu/shadps4 -I gpu/third_party/imgui -I gpu/third_party/httplib -I $work/gen \
     -I $dep_root/include"
cflags="-std=c++20 -O2 -g $inc -DFMT_HEADER_ONLY=1"
sources=(
    gpu/bbnet/shadps4/shadnet/client.cpp
    gpu/shim/sanctuary_net_diag.cpp
    gpu/shim/common/logging/log.cpp
    gpu/shadps4/common/thread.cpp
    gpu/shadps4/common/error.cpp
    gpu/shim/common/assert.cpp
    "$work/gen/shadnet.pb.cc"
    tests/shadnet_elfinfo_init.cpp
)
objects=()
for src in "${sources[@]}"; do
    base=$(basename "$src")
    base=${base%.cpp}
    base=${base%.cc}
    obj="$work/obj/$base.o"
    echo "  compile ${src#$repo/}"
    g++ $cflags -DNDEBUG -c "$src" -o "$obj"
    objects+=("$obj")
done
g++ -std=c++20 -O2 -g -Wall -Wextra -Werror $inc -DFMT_HEADER_ONLY=1 \
    tests/test_shadnet_lifecycle.cpp "${objects[@]}" \
    -Wl,--start-group "$dep_root/lib/libprotobuf-lite.a" "${absl[@]}" -Wl,--end-group \
    -pthread -ldl -o "$work/bin/test_shadnet_lifecycle"
"$work/bin/test_shadnet_lifecycle" > "$work/lifecycle.log" 2>&1
tail -2 "$work/lifecycle.log"

echo "== S6 + S11: gvnet-server predicate tests =="
cmake -S tools/gvnet-server -B "$work/gvnet-build" -G Ninja \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_PREFIX_PATH="$dep_root" -DProtobuf_DIR="$dep_root/lib/cmake/protobuf" \
    > "$work/gvnet-configure.log" 2>&1
cmake --build "$work/gvnet-build" --target gvnet-server-predicate-test \
    --parallel 2 > "$work/gvnet-build.log" 2>&1
"$work/gvnet-build/gvnet-server-predicate-test" > "$work/gvnet-predicate.log" 2>&1
tail -2 "$work/gvnet-predicate.log"

echo "== S12: P2P self-check and peer rewrite policy =="
cmake --build "$work/gvnet-build" --target gvnet-p2p-policy-test \
    --parallel 2 >> "$work/gvnet-build.log" 2>&1
"$work/gvnet-build/gvnet-p2p-policy-test" > "$work/gvnet-p2p-policy.log" 2>&1
tail -2 "$work/gvnet-p2p-policy.log"

echo "== S13: P2P bind address literal (EXMBO_P2P_BIND) =="
cmake --build "$work/gvnet-build" --target gvnet-p2p-bind-test \
    --parallel 2 >> "$work/gvnet-build.log" 2>&1
"$work/gvnet-build/gvnet-p2p-bind-test" > "$work/gvnet-p2p-bind.log" 2>&1
tail -2 "$work/gvnet-p2p-bind.log"

echo "== S3: mixed-interface route trust (real netns) =="
ROUTE_NETNS_WORK="$work/route-netns" bash tests/route-netns-test.sh

echo "== S3: server exposure limits =="
bash tests/run-server-exposure-test.sh

echo "== S3: discovery replies are unicast-only =="
GVNET_SERVER="${EXPOSURE_TEST_WORK:-$repo/.build/server-exposure}/build/gvnet-server" \
    DISCOVERY_SOURCE_WORK="$work/discovery-source" bash tests/discovery-source-test.sh

echo "== S10: local test credentials are owner-only =="
bad_creds=0
while IFS= read -r cred; do
    [ -n "$cred" ] || continue
    mode=$(stat -c '%a' "$cred")
    if [ "$mode" != 600 ]; then
        echo "FAIL $cred is mode $mode (want 600)" >&2
        bad_creds=$((bad_creds + 1))
    fi
done < <(find "$repo/.build" "$TMPDIR" -type f \( -name password.txt -o -name token.txt \) 2>/dev/null)
[ "$bad_creds" -eq 0 ]
echo "ok: credential files present are mode 0600"

echo "== F-4: build.sh --test does not write production out/ =="
# The --test route builds into out-test/. Every test binary and the diagnostics runner must use
# $OUT; a hardcoded out/ would overwrite the portable runtime (or its manifest).
if grep -nE '(^|[^$A-Za-z0-9_])out/(services-test|np-auth-test|matching2-pending-test|net-diag-test)|\btests/run-net-diag-test\.sh out/' \
    build.sh; then
    echo "FAIL build.sh --test has a hardcoded out/ path" >&2
    exit 1
fi
grep -q 'tests/run-net-diag-test.sh $OUT/net-diag-test' build.sh
# The services/profiles tests also create files; build.sh points them at $OUT.
grep -q 'EXMBO_TEST_OUT=$OUT $OUT/services-test' build.sh
grep -q 'EXMBO_TEST_OUT=$OUT $OUT/profiles-test' build.sh
if grep -nE '"out/|"out/[A-Za-z]' tests/test_services.c tests/test_profiles.c; then
    echo "FAIL a --test source still writes to production out/" >&2
    exit 1
fi
echo "ok: build.sh --test paths are under \$OUT"

echo "security-net-tests: PASS"
