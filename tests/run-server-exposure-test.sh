#!/usr/bin/env bash
# Build the real gvnet-server and run the S3 exposure regressions on loopback. All artifacts
# stay under the project scratch directory; no game, plugins or user files are touched.
#
#   podman run --rm --security-opt label=disable -v "$PWD:$PWD" -w "$PWD" \
#       -e TMPDIR="$PWD/.build/tmp" localhost/exmbo-deck:24.04 \
#       tests/run-server-exposure-test.sh
set -euo pipefail

repo=$(cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
work=${EXPOSURE_TEST_WORK:-$repo/.build/server-exposure}
case "$work" in
    "$repo"/*) ;;
    *) echo "EXPOSURE_TEST_WORK must be under $repo" >&2; exit 1 ;;
esac
rm -rf "$work"
mkdir -p "$work"

export TMPDIR=${TMPDIR:-$repo/.build/tmp}
case "$TMPDIR" in
    "$repo"/*) ;;
    *) echo "TMPDIR must be under $repo (project-local scratch)" >&2; exit 1 ;;
esac
mkdir -p "$TMPDIR"
dep_root=${EXMBO_NET_DEPS_ROOT:-$repo/.build/net-deps/linux}

cmake -S tools/gvnet-server -B "$work/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_PREFIX_PATH="$dep_root" -DProtobuf_DIR="$dep_root/lib/cmake/protobuf" \
    -DGVNET_TEST_ALLOW_HOST_OVERRIDE=ON > "$work/configure.log" 2>&1
cmake --build "$work/build" --target gvnet-server --parallel 4 > "$work/build.log" 2>&1
python3 tests/server_exposure_test.py "$work/build/gvnet-server"
