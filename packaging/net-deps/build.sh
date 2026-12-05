#!/usr/bin/env bash
# Host entry point for the pinned Linux+Windows network dependency set.
#
#   packaging/net-deps/build.sh linux     # build the static Linux prefix
#   packaging/net-deps/build.sh windows   # build the static CLANG64 prefix
#
# Podman only. Outputs default to .agent-work/net-deps/{linux,windows}; the production out/ tree
# is never touched. The same manifest (packaging/net-deps/manifest.json) drives both targets.
set -euo pipefail
repo=$(cd -- "$(dirname -- "$0")/../.." && pwd)
os=${1:?usage: build.sh linux|windows}
case "$os" in linux|windows) ;; *) echo "usage: build.sh linux|windows" >&2; exit 2 ;; esac

# Build inside the container at a neutral path so the static archives never record the host
# workspace (debug line tables and header paths would otherwise leak the host path).
host_prefix=${NETDEPS_PREFIX:-$repo/.agent-work/net-deps/$os}
prefix=/opt/netdeps
cache=${NETDEPS_CACHE:-$repo/.agent-work/net-deps/cache}
mkdir -p "$host_prefix" "$cache"

common_env=(-e NETDEPS_PREFIX="$prefix" -e NETDEPS_CACHE="$cache" -e NETDEPS_BUILD="$repo/.agent-work/net-deps/build/$os")

if [[ $os == linux ]]; then
    echo "net-deps: host output $host_prefix (container prefix $prefix)"
    image=localhost/sanctuary-netdeps:linux
    podman build -t "$image" -f "$repo/packaging/net-deps/Containerfile.linux" "$repo/packaging/net-deps"
    podman run --rm --security-opt label=disable \
        -v "$repo:$repo" -v "$host_prefix:$prefix" -w "$repo" "${common_env[@]}" \
        -e TMPDIR="$repo/.agent-work/tmp" "$image" bash packaging/net-deps/build-inner.sh linux
else
    sysroot=${EXMBO_WIN_ROOT:-$repo/.agent-work/net-deps/windows-sysroot/root}
    [[ -f $sysroot/clang64/include/windows.h ]] || {
        echo "missing Windows sysroot at $sysroot" >&2
        echo "populate it with packaging/windows/msys2_fetch.py --mirror (see packaging/net-deps/README.md)" >&2
        exit 1
    }
    # The Windows cross-build image supplies clang/lld/ninja; the sysroot supplies the MSYS2
    # CLANG64 headers and import libraries. No MSYS2 network packages are used.
    image=localhost/sanctuary-netdeps:windows
    podman build -t "$image" -f "$repo/packaging/net-deps/Containerfile.windows" "$repo/packaging/net-deps"
    podman run --rm --security-opt label=disable \
        -v "$repo:$repo" -v "$host_prefix:$prefix" -w "$repo" "${common_env[@]}" \
        -e EXMBO_WIN_ROOT="$sysroot" \
        "$image" bash packaging/net-deps/build-inner.sh windows
fi
