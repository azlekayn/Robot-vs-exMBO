#!/usr/bin/env bash
# Non-building regression: play.sh must open the launcher from the Deck layout
# (usr/share/exmbo/bin/exmbo-launcher) and from the Linux AppImage/tar layout
# (usr/share/exmbo/exmbo-launcher). Fake launchers only write a marker; no game runs.
set -euo pipefail

REPO=$(cd -- "$(dirname -- "$0")/../.." && pwd)
PLAY=$REPO/packaging/deck/play.sh
ENV_COMPAT=$REPO/scripts/env_compat.sh
TMP=$REPO/.agent-work/tmp/play-launcher-path.$$
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT

pass=0
fail=0
ok() { echo "ok: $*"; pass=$((pass + 1)); }
bad() { echo "FAIL: $*" >&2; fail=$((fail + 1)); }

new_layout() {
    local dir=$1
    rm -rf "$dir"
    mkdir -p "$dir/Robot-vs-exMBO/usr/share/exmbo/scripts" \
        "$dir/Robot-vs-exMBO/usr/share/exmbo/bin" "$dir/CUSA18683"
    cp "$PLAY" "$dir/play.sh"
    chmod +x "$dir/play.sh"
    cp "$ENV_COMPAT" "$dir/Robot-vs-exMBO/usr/share/exmbo/scripts/env_compat.sh"
    : >"$dir/CUSA18683/eboot.bin"
    cat >"$dir/Robot-vs-exMBO/AppRun" <<'STUB'
#!/bin/sh
printf 'direct\n' >>"${EXMBO_TEST_LOG:?}"
STUB
    chmod +x "$dir/Robot-vs-exMBO/AppRun"
}

launcher_stub() {
    local path=$1 tag=$2
    cat >"$path" <<STUB
#!/bin/sh
printf 'launcher $tag active=%s\n' "\${EXMBO_LAUNCHER_ACTIVE:-}" >>"\${EXMBO_TEST_LOG:?}"
STUB
    chmod +x "$path"
}

run_play() {
    local dir=$1 log=$2 err=$3
    env -u EXMBO_NO_LAUNCHER -u EXMBO_OPEN_LAUNCHER EXMBO_LAN=0 \
        EXMBO_DATA_DIR="$dir/data" EXMBO_TEST_LOG="$log" \
        bash "$dir/play.sh" >/dev/null 2>"$err"
}

expect_log() {
    local desc=$1 want=$2 file=$3
    if grep -Fxq -- "$want" "$file"; then ok "$desc"; else
        bad "$desc (want '$want', got: $(tr '\n' '|' <"$file"))"
    fi
}

layout=$TMP/bin-only
new_layout "$layout"
launcher_stub "$layout/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo-launcher" bin
run_play "$layout" "$TMP/bin.log" "$TMP/bin.err"
expect_log 'Deck layout uses bin/exmbo-launcher' 'launcher bin active=1' "$TMP/bin.log"
[[ ! -s $TMP/bin.err ]] && ok 'Deck layout has no launcher warning' || bad 'Deck layout warning'

layout=$TMP/root-only
new_layout "$layout"
launcher_stub "$layout/Robot-vs-exMBO/usr/share/exmbo/exmbo-launcher" root
run_play "$layout" "$TMP/root.log" "$TMP/root.err"
expect_log 'AppImage/tar layout falls back to share-root launcher' 'launcher root active=1' "$TMP/root.log"
[[ ! -s $TMP/root.err ]] && ok 'share-root layout has no launcher warning' || bad 'share-root layout warning'

layout=$TMP/both
new_layout "$layout"
launcher_stub "$layout/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo-launcher" bin
launcher_stub "$layout/Robot-vs-exMBO/usr/share/exmbo/exmbo-launcher" root
run_play "$layout" "$TMP/both.log" "$TMP/both.err"
expect_log 'bin/ is preferred when both layouts exist' 'launcher bin active=1' "$TMP/both.log"
grep -Fxq 'launcher root active=1' "$TMP/both.log" &&
    bad 'share-root launcher also ran' || ok 'share-root launcher did not also run'

layout=$TMP/bin-not-exec
new_layout "$layout"
launcher_stub "$layout/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo-launcher" bin
chmod 0644 "$layout/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo-launcher"
launcher_stub "$layout/Robot-vs-exMBO/usr/share/exmbo/exmbo-launcher" root
run_play "$layout" "$TMP/noexec.log" "$TMP/noexec.err"
expect_log 'non-executable bin/ falls back to share-root' 'launcher root active=1' "$TMP/noexec.log"

layout=$TMP/none
new_layout "$layout"
run_play "$layout" "$TMP/none.log" "$TMP/none.err"
expect_log 'no launcher starts the game directly' 'direct' "$TMP/none.log"
[[ ! -s $TMP/none.err ]] && ok 'default no-launcher start is silent' ||
    bad 'default no-launcher printed a warning'

layout=$TMP/none-explicit
new_layout "$layout"
env -u EXMBO_NO_LAUNCHER EXMBO_OPEN_LAUNCHER=1 EXMBO_LAN=0 \
    EXMBO_DATA_DIR="$layout/data" EXMBO_TEST_LOG="$TMP/explicit.log" \
    bash "$layout/play.sh" >/dev/null 2>"$TMP/explicit.err"
expect_log 'explicit launcher request falls back to the game' 'direct' "$TMP/explicit.log"
grep -Fq 'Launcher not available; starting the game directly.' "$TMP/explicit.err" &&
    ok 'explicit missing launcher prints the warning' || bad 'explicit launcher warning missing'

echo "play.sh launcher layout tests: $pass passed, $fail failed"
((fail == 0))
