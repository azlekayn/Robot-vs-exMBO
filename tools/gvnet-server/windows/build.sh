#!/usr/bin/env bash
# Native Windows build of the standalone gvnet-server. Run this from an
# MSYS2 CLANG64 shell, not from cmd.exe:
#
#   pacman -S --needed mingw-w64-clang-x86_64-{toolchain,cmake,ninja,protobuf,miniupnpc}
#   bash tools/gvnet-server/windows/build.sh
#   bash tools/gvnet-server/windows/package.sh
#
# Only the server is built: no GPU library, game, launcher or libexmbonet.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
build=${GVNET_WINDOWS_BUILD_DIR:-$here/build}

for tool in cmake ninja clang++ protoc; do
    command -v "$tool" >/dev/null || {
        echo "Need $tool from MSYS2 CLANG64 (protobuf provides protoc)." >&2
        exit 1
    }
done

cmake -S "$root/tools/gvnet-server" -B "$build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build "$build" --target gvnet-server gvnet-platform-test gvnet-server-predicate-test

echo "Built $build/gvnet-server.exe"
echo "Run $build/gvnet-platform-test.exe and $build/gvnet-server-predicate-test.exe on Windows."
echo "Package it with: bash tools/gvnet-server/windows/package.sh"
