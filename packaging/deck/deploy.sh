#!/usr/bin/env bash
# Deploys the staged Deck package over SSH with per-file backups and no deletions.
# The Deck host key must be pinned in DECK_KNOWN_HOSTS; StrictHostKeyChecking=yes is mandatory.
# The remote stage is hash-verified before installation, and any install/verify failure triggers
# an automatic rollback from the per-file backup.
set -euo pipefail
HERE=$(cd -- "$(dirname -- "$0")" && pwd -P)
repo=$(cd -- "$HERE/../.." && pwd -P)
SCRATCH=${SCRATCH:-$repo/.agent-work/deck-deploy}
mkdir -p "$SCRATCH"
# shellcheck source=portable-gate.sh
source "$HERE/portable-gate.sh"
installer=$HERE/install-on-deck.sh
if [[ -z ${STAGE:-} && -f $SCRATCH/portable-stage-current.txt ]]; then
    STAGE=$(cat "$SCRATCH/portable-stage-current.txt")
fi
STAGE=${STAGE:-$SCRATCH/src/out/deck/stage}
MODE=ssh
if [[ -n ${DECK_LOCAL_ROOT:-} ]]; then
    MODE=local
    ROOT=$DECK_LOCAL_ROOT
    DECK=local
else
    ROOT=${ROOT:-/run/media/deck/SD Card/Games/Robot-vs-exMBO}
    : "${DECK:?set DECK to user@host for the Deck (or DECK_LOCAL_ROOT for a local install)}"
fi
KNOWN_HOSTS=${DECK_KNOWN_HOSTS:-$SCRATCH/known_hosts}
TS=${TS:-$(date +%Y%m%d-%H%M%S)}
remote_stage="$ROOT/.deck-stage-$TS"
remote_manifest="$ROOT/.deck-stage-$TS.sha256"
backup="$ROOT/.deck-backup-$TS"
log=$SCRATCH/logs/deploy-$TS.log
manifest=$SCRATCH/manifest/stage-$TS.sha256
mkdir -p "$SCRATCH/logs" "$SCRATCH/manifest"
q() { printf '%q' "$1"; }

# Verification/install commands run with a clean dynamic-loader environment. Only PATH, HOME,
# TMPDIR and explicit EXMBO_* values are passed; inherited LD_* and EXMBO_NET_MODULE/
# PLUGINS_DIR never reach ldd, the app binaries or the installer.
clean_path=${EXMBO_CLEAN_PATH:-${SANCTUARY_CLEAN_PATH:-/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin}}
clean_env() { env -i PATH="$clean_path" HOME="${HOME:-/tmp}" TMPDIR="${TMPDIR:-/tmp}" "$@"; }
# Local scratch stays under the caller's TMPDIR (normally .agent-work/tmp); the remote side
# gets its own writable directory, never a desktop path.
REMOTE_TMPDIR=${REMOTE_TMPDIR:-/tmp}
remote_env="env -i PATH=$(q "$clean_path") HOME=$(q "${HOME:-/tmp}") TMPDIR=$(q "$REMOTE_TMPDIR")"

SSH_OPTS=()
if [[ $MODE == ssh ]]; then
    if [[ ! -f $KNOWN_HOSTS ]]; then
        echo "missing pinned Deck host key file: $KNOWN_HOSTS" >&2
        echo 'Create it after verifying the Deck fingerprint out of band, then set DECK_KNOWN_HOSTS.' >&2
        echo 'Do not disable host-key checking or trust a keyscan result you have not verified.' >&2
        exit 1
    fi
    SSH_OPTS=(-o BatchMode=yes -o StrictHostKeyChecking=yes
              -o UserKnownHostsFile="$KNOWN_HOSTS" -o GlobalKnownHostsFile=/dev/null
              -o ConnectTimeout=15 -o LogLevel=ERROR)
fi

remote_rollback() {
    echo "== rollback $TS =="
    if [[ $MODE == local ]]; then
        clean_env bash "$installer" --rollback "$ROOT" "$TS" || echo 'rollback reported an error' >&2
    else
        ssh "${SSH_OPTS[@]}" "$DECK" "$remote_env EXMBO_CLEAN_ENV=1 bash -s -- --rollback $(q "$ROOT") $(q "$TS")" \
            < "$installer" || echo 'rollback reported an error' >&2
    fi
}

exec > >(tee -a "$log") 2>&1
echo "== deck deploy $TS =="
echo "stage: $STAGE"
echo "root:  $ROOT"
echo "deck:  $DECK"
if [[ $MODE == local ]]; then
    echo "mode:  local dry-run (no SSH)"
else
    echo "known_hosts: $KNOWN_HOSTS"
fi

[[ -d $STAGE ]] || { echo "missing stage $STAGE" >&2; exit 1; }
STAGE=$(cd -- "$STAGE" && pwd -P)
case $STAGE in
${repo}/.agent-work/*) ;;
*)
    echo "stage must resolve under $repo/.agent-work (got $STAGE)" >&2
    exit 1
    ;;
esac
# Verify the build's own stage manifest; do not trust a re-manifested directory.
stage_manifest_ok "$STAGE" || {
    echo "stage manifest verification failed for $STAGE (expected $STAGE/../stage.sha256)" >&2
    exit 1
}

echo "== running processes =="
if [[ $MODE == local ]]; then
    echo 'local dry-run: process check skipped'
else
    ssh "${SSH_OPTS[@]}" "$DECK" 'pgrep -af "[e]xmbo|[s]anctuary-probe|[e]xmbo-launcher|[s]anctuaryport-launcher|[g]vnet-server" || true'
    if ssh "${SSH_OPTS[@]}" "$DECK" 'pgrep -f "[e]xmbo|[s]anctuary-probe|[e]xmbo-launcher|[s]anctuaryport-launcher" >/dev/null'; then
        echo "a launcher/probe is running; not replacing files" >&2
        exit 1
    fi
fi

# Transfer the build's own manifest, not a fresh manifest of whatever is on disk.
cp -f "$STAGE/../stage.sha256" "$manifest"
echo "staged files: $(wc -l < "$manifest")"

echo "== transfer =="
if [[ $MODE == local ]]; then
    rm -rf "$remote_stage" "$remote_manifest"
    mkdir -p "$remote_stage"
    tar -C "$STAGE" -cf - . | tar -C "$remote_stage" -xf -
    cp -f "$manifest" "$remote_manifest"
else
    ssh "${SSH_OPTS[@]}" "$DECK" "mkdir -p $(q "$remote_stage")"
    tar -C "$STAGE" -cf - . | ssh "${SSH_OPTS[@]}" "$DECK" "tar -C $(q "$remote_stage") -xf -"
    ssh "${SSH_OPTS[@]}" "$DECK" "cat > $(q "$remote_manifest")" < "$manifest"
fi
echo "transferred"

echo "== verify remote stage before install =="
if [[ $MODE == local ]]; then
    stage_verify() { (cd "$remote_stage" && clean_env sha256sum -c "$remote_manifest"); }
else
    stage_verify() { ssh "${SSH_OPTS[@]}" "$DECK" "$remote_env bash -c $(q "cd $(q "$remote_stage") && sha256sum -c $(q "$remote_manifest")")"; }
fi
if ! stage_verify | tee "$SCRATCH/logs/verify-stage-$TS.log"; then
    echo 'remote stage verification failed; nothing was installed' >&2
    if [[ $MODE == local ]]; then
        rm -rf "$remote_stage" "$remote_manifest"
    else
        ssh "${SSH_OPTS[@]}" "$DECK" "rm -rf $(q "$remote_stage") $(q "$remote_manifest")" || true
    fi
    exit 1
fi

echo "== install with backups =="
if [[ $MODE == local ]]; then
    mkdir -p "$backup"
    cp -f "$manifest" "$backup/stage.sha256"
    install_ok=1
    clean_env EXMBO_CLEAN_ENV=1 bash "$installer" "$remote_stage" "$ROOT" "$TS" || install_ok=0
else
    ssh "${SSH_OPTS[@]}" "$DECK" "mkdir -p $(q "$backup") && cat > $(q "$backup/stage.sha256")" < "$manifest"
    cmd="$remote_env EXMBO_CLEAN_ENV=1 bash -s -- $(q "$remote_stage") $(q "$ROOT") $(q "$TS")"
    install_ok=1
    ssh "${SSH_OPTS[@]}" "$DECK" "$cmd" < "$installer" || install_ok=0
fi
if (( ! install_ok )); then
    echo 'installation failed; rolling back' >&2
    remote_rollback
    exit 1
fi

echo "== installed file hashes =="
if [[ $MODE == local ]]; then
    installed_verify() { (cd "$ROOT" && clean_env sha256sum -c "$backup/stage.sha256"); }
else
    installed_verify() { ssh "${SSH_OPTS[@]}" "$DECK" "$remote_env bash -c $(q "cd $(q "$ROOT") && sha256sum -c $(q "$backup/stage.sha256")")"; }
fi
forced_verify_fail=0
if [[ ${DECK_FORCE_VERIFY_FAIL:-0} == 1 ]]; then
    echo 'forced verification failure for dry-run' >&2
    forced_verify_fail=1
fi
if (( forced_verify_fail )) || ! installed_verify | tee "$SCRATCH/logs/verify-hashes-$TS.log"; then
    echo 'installed hash verification failed; rolling back' >&2
    remote_rollback
    exit 1
fi

echo "== loader dependencies (Deck) =="
verify_script=$HERE/verify-loader.sh
if [[ $MODE == local ]]; then
    loader_verify() { clean_env EXMBO_CLEAN_ENV=1 bash "$verify_script" "$ROOT" "$backup/stage.sha256"; }
else
    loader_verify() { ssh "${SSH_OPTS[@]}" "$DECK" "$remote_env EXMBO_CLEAN_ENV=1 bash -s -- $(q "$ROOT") $(q "$backup/stage.sha256")" < "$verify_script"; }
fi
if ! loader_verify | tee "$SCRATCH/logs/verify-deck-$TS.log"; then
    echo 'loader/CLI verification failed; rolling back' >&2
    remote_rollback
    exit 1
fi

echo "== cleanup staging =="
if [[ $MODE == local ]]; then
    rm -rf "$remote_stage" "$remote_manifest"
else
    ssh "${SSH_OPTS[@]}" "$DECK" "rm -rf $(q "$remote_stage") $(q "$remote_manifest")"
fi
echo "backup: $backup"
echo "manifest: $backup/stage.sha256"
echo "== done =="
