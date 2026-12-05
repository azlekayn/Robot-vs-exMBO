#!/usr/bin/env bash
# Regression tests for packaging/deck/launcher-path-check.py.
set -euo pipefail

REPO=$(cd -- "$(dirname -- "$0")/../.." && pwd)
CHECK=$REPO/packaging/deck/launcher-path-check.py
TMP=$(mktemp -d "${TMPDIR:-/tmp}/launcher-path-check.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

pass=0
fail=0
ok() { echo "ok: $*"; pass=$((pass + 1)); }
bad() { echo "FAIL: $*" >&2; fail=$((fail + 1)); }

expect() {
    local want=$1 desc=$2
    shift 2
    local got=0
    python3 -I "$CHECK" "$@" >"$TMP/out" 2>&1 || got=$?
    if [[ $got == "$want" ]]; then
        ok "$desc (exit $got)"
    else
        bad "$desc (want $want, got $got)"
        cat "$TMP/out" >&2
    fi
}

root=$TMP/HostRoot
mkdir -p "$root"

printf 'clean\n' >"$TMP/clean"
expect 0 'clean launcher' "$TMP/clean" "$root"

printf '/MNT/secret\n' >"$TMP/upper-mnt"
expect 1 'uppercase /MNT/' "$TMP/upper-mnt" "$root"

printf '/Home/secret\n' >"$TMP/mixed-home"
expect 1 'mixed-case /Home/' "$TMP/mixed-home" "$root"

printf '.Agent-Work/secret\n' >"$TMP/mixed-work"
expect 1 'mixed-case .Agent-Work' "$TMP/mixed-work" "$root"

printf '%s\n' "$root" | tr '[:lower:]' '[:upper:]' >"$TMP/upper-root"
expect 1 'actual host root in different case' "$TMP/upper-root" "$root"

python3 - "$TMP/utf16" <<'PY'
import sys
open(sys.argv[1], "wb").write("/MNT/secret\n".encode("utf-16-le"))
PY
expect 1 'UTF-16LE /MNT/' "$TMP/utf16" "$root"

: >"$TMP/empty"
expect 2 'missing launcher' "$TMP/missing" "$root"
expect 2 'directory is not a launcher' "$TMP" "$root"
expect 2 'empty launcher' "$TMP/empty" "$root"

echo "launcher path check tests: $pass passed, $fail failed"
((fail == 0))
