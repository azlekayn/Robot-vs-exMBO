#!/usr/bin/env bash
# Tests packaging/release/stage-plugins.sh: the OS's pinned library is copied, the other OS's is
# ignored, a mismatch or an unlisted library refuses, and an empty folder is not an error.
set -euo pipefail
here=$(dirname -- "$(readlink -f -- "$0")")
# shellcheck source=stage-plugins.sh
source "$here/stage-plugins.sh"
work=$(mktemp -d "${TMPDIR:-/tmp}/stage-plugins-test-XXXXXX")
trap 'rm -rf -- "$work"' EXIT

fail() { echo "FAIL: $*" >&2; exit 1; }

# Nothing to stage: no folder, or a folder with only digests.
stage_plugins "$work/missing" "$work/out-missing" linux || fail "a missing plugins/ failed"
[[ ! -e $work/out-missing ]] || fail "a missing plugins/ staged something"
mkdir -p "$work/empty"
printf 'x\n' >"$work/empty/SHA256SUMS"
stage_plugins "$work/empty" "$work/out-empty" linux || fail "a plugins/ without a library failed"
[[ ! -e $work/out-empty ]] || fail "a plugins/ without a library staged something"

# The real case: the Linux library with its digest, plus the other OS's entry that is not here.
mkdir -p "$work/plugins"
printf 'plugin bytes\n' >"$work/plugins/saveserv.so"
(cd "$work/plugins" && sha256sum saveserv.so >SHA256SUMS)
printf '0000000000000000000000000000000000000000000000000000000000000000  saveserv.dll\n' \
    >>"$work/plugins/SHA256SUMS"
stage_plugins "$work/plugins" "$work/out" linux || fail "a pinned plugin was refused"
cmp -s "$work/plugins/saveserv.so" "$work/out/saveserv.so" || fail "the plugin was not copied"
[[ ! -e $work/out/SHA256SUMS ]] || fail "the digest file was shipped as a plugin"

# A Windows package stages the .dll and never the .so.
printf 'windows bytes\n' >"$work/plugins/saveserv.dll"
(cd "$work/plugins" && sha256sum saveserv.so saveserv.dll >SHA256SUMS)
stage_plugins "$work/plugins" "$work/out-win" windows || fail "a pinned Windows plugin was refused"
[[ -f $work/out-win/saveserv.dll ]] || fail "the Windows plugin was not copied"
[[ ! -e $work/out-win/saveserv.so ]] || fail "the Linux library was staged into a Windows package"
stage_plugins "$work/plugins" "$work/out-linux" linux || fail "a pinned Linux plugin was refused"
[[ ! -e $work/out-linux/saveserv.dll ]] || fail "the Windows library was staged into a Linux package"
rm -f "$work/plugins/saveserv.dll"
(cd "$work/plugins" && sha256sum saveserv.so >SHA256SUMS)
printf '0000000000000000000000000000000000000000000000000000000000000000  saveserv.dll\n' \
    >>"$work/plugins/SHA256SUMS"

# A library the digest list does not name is refused: the port loads every plugins/*.so at boot,
# so an unlisted one must never be shipped.
printf 'not listed\n' >"$work/plugins/extra.so"
if stage_plugins "$work/plugins" "$work/out-unlisted" linux 2>/dev/null; then
    fail "an unlisted plugin was staged"
fi
[[ ! -e $work/out-unlisted ]] || fail "an unlisted plugin left files behind"
rm -f "$work/plugins/extra.so"

# A digest entry with a path is not a plugin name and must not stage anything outside plugins/.
printf 'x\n' >"$work/outside.so"
(cd "$work/plugins" && sha256sum saveserv.so >SHA256SUMS)
printf '%s  ../outside.so\n' "$(sha256sum "$work/outside.so" | awk '{print $1}')" >>"$work/plugins/SHA256SUMS"
stage_plugins "$work/plugins" "$work/out-path" linux || fail "a path entry broke the stage"
[[ ! -e $work/out-path/outside.so ]] || fail "a path entry staged a file from outside plugins/"
(cd "$work/plugins" && sha256sum saveserv.so >SHA256SUMS)
printf '0000000000000000000000000000000000000000000000000000000000000000  saveserv.dll\n' \
    >>"$work/plugins/SHA256SUMS"

# A stale library must stop the package.
printf 'edited\n' >"$work/plugins/saveserv.so"
if stage_plugins "$work/plugins" "$work/out-bad" linux 2>/dev/null; then
    fail "a plugin that does not match SHA256SUMS was staged"
fi
[[ ! -e $work/out-bad ]] || fail "a rejected plugin left files behind"

# No digests at all must stop the package too.
rm -f "$work/plugins/SHA256SUMS"
if stage_plugins "$work/plugins" "$work/out-nodigest" linux 2>/dev/null; then
    fail "a plugin without SHA256SUMS was staged"
fi

echo "PASS: stage-plugins pins, filters and refuses correctly"
