#!/usr/bin/env bash
# Non-building fixture tests for the real shared runpath_check function used by build.sh.
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd -P)
# shellcheck source=runpath-check.sh
source "$here/runpath-check.sh"

tmp=$(mktemp -d "${TMPDIR:-/tmp}/runpath-check.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
app=$tmp/app
app2=$tmp/app2
mkdir -p "$app/usr/lib" "$app/usr/share/exmbo/bin/gpu" \
         "$app/usr/share/exmbo/other" \
         "$app2/usr/share/exmbo/bin/gpu" "$tmp/outside" "$tmp/host"
touch "$app/usr/lib/libdemo.so" "$app/usr/share/exmbo/bin/gpu/libgpu.so" \
      "$app/usr/share/exmbo/other/libdemo.so" \
      "$tmp/outside/libdemo.so" "$tmp/host/libc.so.6"
ln -s "$tmp/outside/libdemo.so" "$app/usr/lib/libescape.so"
ln -s "$tmp/missing.so" "$app/usr/lib/libbroken.so"
ln -s "$tmp/outside" "$app2/usr/lib"

pass=0
fail=0
ok() { pass=$((pass+1)); printf 'PASS %s\n' "$1"; }
no() { fail=$((fail+1)); printf 'FAIL %s\n' "$1" >&2; }

check() {
    local name=$1 want=$2 appdir=$3 line=$4; shift 4
    local rc=0
    printf '%s\n' "$line" | runpath_check "$appdir" "$@" || rc=$?
    if [[ $want == ok && $rc == 0 ]]; then ok "$name"
    elif [[ $want == bad && $rc != 0 ]]; then ok "$name"
    else no "$name (rc=$rc, want $want)"; fi
}

libroot=$app/usr/lib
gpu=$app/usr/share/exmbo/bin/gpu
check 'inside usr/lib with ..' ok "$app" \
    "libdemo => $app/usr/share/exmbo/bin/../../../lib/libdemo.so" "$libroot" "$gpu"
check 'inside gpu dir' ok "$app" \
    "libgpu => $gpu/libgpu.so" "$libroot" "$gpu"
check 'external host library allowed' ok "$app" \
    "libc => $tmp/host/libc.so.6" "$libroot" "$gpu"
check 'not-found line ignored' ok "$app" \
    "libmissing => not found" "$libroot" "$gpu"
check 'target outside AppDir' bad "$app" \
    "libdemo => $app/usr/lib/../../../outside/libdemo.so" "$libroot" "$gpu"
check 'symlink escape outside' bad "$app" \
    "libescape => $app/usr/lib/libescape.so" "$libroot" "$gpu"
check 'broken symlink' bad "$app" \
    "libbroken => $app/usr/lib/libbroken.so" "$libroot" "$gpu"
check 'external bundled basename' bad "$app" \
    "libdemo => $tmp/outside/libdemo.so" "$libroot" "$gpu"
check 'allowed root symlink outside' bad "$app2" \
    "libdemo => $app2/usr/lib/libdemo.so" "$app2/usr/lib" "$app2/usr/share/exmbo/bin/gpu"
outside_roots=$app/usr/share/exmbo/other/libdemo.so
[ -f "$outside_roots" ] || { no 'outside-roots fixture exists'; exit 1; }
ok 'outside-roots fixture exists'
check 'target in AppDir but outside roots' bad "$app" \
    "libdemo => $outside_roots" "$libroot" "$gpu"

printf '\n%d passed, %d failed\n' "$pass" "$fail"
[ "$fail" = 0 ]
