# SPDX-License-Identifier: GPL-2.0-or-later
# Shell side of the SANCTUARY_* -> EXMBO_* rename, shared by every entry point.
#
# Source this file, then call `exmbo_env_compat` before the first EXMBO_* read. The rules are
# the same as scripts/env_compat.py, port-core/src/env.rs, launcher-rust/src/core/env_compat.rs
# and src/env_compat.c (see docs/env-compat.md):
#   * an empty EXMBO_* value is unset, so a non-empty legacy value still applies;
#   * LAN is off when either spelling says 0; UPnP is on unless either spelling says 0;
#   * a security path (secret folder, room code, mods/plugins folder) must come from one
#     spelling only: two different non-empty values are refused.
# It also carries the atomic, no-follow folder migration used by AppRun/play.sh/run.sh.


exmbo_env_compat() {
    local legacy suffix new newval oldval noted=0
    local lan_new lan_old up_new up_old
    local -a legacy_names=()
    # Snapshot first: never iterate a live environment view while exporting into it.
    for legacy in ${!SANCTUARY_*}; do legacy_names+=("$legacy"); done
    for legacy in "${legacy_names[@]}"; do
        suffix=${legacy#SANCTUARY_}
        new=EXMBO_$suffix
        newval=${!new-}
        oldval=${!legacy-}
        # An empty new value counts as unset.
        [[ -n $newval ]] || newval=
        [[ -n $oldval ]] || oldval=
        case $suffix in
            SECRET_DIR | ROOM_CODE | ROOM_CODES_FILE | MODS_DIR | PLUGINS_DIR)
                if [[ -n $newval && -n $oldval && $newval != "$oldval" ]]; then
                    printf 'error: %s and %s are both set to different values; refusing to choose one. Unset one of them.\n' \
                        "$new" "$legacy" >&2
                    return 2
                fi
                ;;
        esac
        [[ -n $oldval ]] && noted=1
        if [[ -z $newval ]]; then
            if [[ -n $oldval ]]; then
                export "$new=$oldval"
            else
                unset "$new"
            fi
        fi
    done
    # An empty EXMBO_* is unset everywhere, not only where a legacy name existed.
    for new in ${!EXMBO_*}; do
        [[ -n ${!new} ]] || unset "$new"
    done
    # LAN play is on by default; a 0 under either spelling is the restrictive, winning value.
    lan_new=${EXMBO_LAN-}
    lan_old=${SANCTUARY_LAN-}
    lan_new=${lan_new//[[:space:]]/}
    lan_old=${lan_old//[[:space:]]/}
    if [[ $lan_new == 0 || $lan_old == 0 ]]; then
        export EXMBO_LAN=0
    elif [[ -n $lan_new ]]; then
        export EXMBO_LAN=$lan_new
    elif [[ -n $lan_old ]]; then
        export EXMBO_LAN=$lan_old
    else
        unset EXMBO_LAN
    fi
    # UPnP is on unless a spelling says 0; an unset pair leaves the caller's default.
    up_new=${EXMBO_UPNP-}
    up_old=${SANCTUARY_UPNP-}
    up_new=${up_new//[[:space:]]/}
    up_old=${up_old//[[:space:]]/}
    if [[ $up_new == 0 || $up_old == 0 ]]; then
        export EXMBO_UPNP=0
    elif [[ -n $up_new || -n $up_old ]]; then
        export EXMBO_UPNP=1
    else
        unset EXMBO_UPNP
    fi
    if ((noted)); then
        echo 'Note: SANCTUARY_* environment variables are deprecated; use EXMBO_* (old names still work).' >&2
    fi
    return 0
}

_exmbo_marker() {
    local dir=$1 marker=$1/.exmbo-migration-complete
    [[ -e $marker || -L $marker ]] && return 0
    (set -C; : >"$marker") 2>/dev/null || true
}

_exmbo_mode() {
    stat -c '%a' -- "$1" 2>/dev/null || stat -f '%Lp' -- "$1" 2>/dev/null
}

# Returns 0 when copied, 2 when a group/world-writable secret is skipped, 1 on an error.
_exmbo_secure_file() {
    local src=$1 dst=$2 rel=$3 mode
    case $rel in
        gvnet/room-codes | */gvnet/room-codes)
            mode=$(_exmbo_mode "$src") || return 1
            if (((8#$mode & 8#007) || (8#$mode & 8#020))); then
                echo "Note: not migrating $src: group/world-readable room code (mode $mode)." >&2
                return 2
            fi
            chmod 600 -- "$dst" || return 1
            ;;
        *settings.json)
            mode=$(_exmbo_mode "$src") || return 1
            # A 0640 settings file may hold server commands another account could have
            # written. Without a JSON rewrite here, only an owner-only source is safe.
            if ((8#$mode & 8#077)); then
                echo "Note: not migrating $src: settings is not owner-only (mode $mode); left behind. Rotate the room code if it was shared." >&2
                return 2
            fi
            chmod 600 -- "$dst" || return 1
            ;;
    esac
    return 0
}

# The room-code folder is owner-only like the room-code file, whichever copy path ran.
_exmbo_tighten_gvnet() {
    local root=$1 dir
    while IFS= read -r -d '' dir; do
        chmod 700 -- "$dir" || return 1
    done < <(find "$root" -type d -name gvnet -print0)
    return 0
}

# The portable per-entry copy: also the fallback when GNU cp/diff or a symlink-free tree is
# not available. It creates each directory and compares each file as it goes.
_exmbo_copy_tree_loop() {
    local src=$1 dst=$2 kind=$3 entry rel status
    while IFS= read -r -d '' entry; do
        rel=${entry#"$src"/}
        if [[ -L $entry ]]; then
            if [[ $kind == plugin || $kind == root ]]; then
                echo "error: refusing symlinked $kind entry $entry" >&2
                return 1
            fi
            echo "Note: skipping symlinked $entry (not followed)." >&2
            continue
        fi
        if [[ -d $entry ]]; then
            mkdir -p -- "$dst/$rel" || return 1
        elif [[ -f $entry ]]; then
            mkdir -p -- "$(dirname -- "$dst/$rel")" || return 1
            cp -p -- "$entry" "$dst/$rel" || return 1
            cmp -s -- "$entry" "$dst/$rel" || {
                echo "error: copied bytes do not match $entry" >&2
                return 1
            }
            _exmbo_secure_file "$entry" "$dst/$rel" "$rel"
            status=$?
            if ((status == 2)); then
                rm -f -- "$dst/$rel"
                continue
            fi
            ((status == 0)) || return 1
        fi
    done < <(find "$src" -mindepth 1 -print0)
    return 0
}

# One bulk pass for the common tree: GNU cp copies everything, one diff verifies it, and the
# owner-only rules run once over the result. The caller removes tmp if this returns 1.
_exmbo_copy_tree_bulk() {
    local src=$1 dst=$2 entry rel status
    cp -a --no-dereference -- "$src/." "$dst/" || return 1
    if ! diff -r --no-dereference -- "$src" "$dst" >/dev/null; then
        echo "error: copied tree does not match $src" >&2
        return 1
    fi
    # cp -a copies the source directory's mode onto dst; the old loop kept mktemp's 700.
    chmod 700 -- "$dst" || return 1
    while IFS= read -r -d '' entry; do
        rel=${entry#"$dst"/}
        _exmbo_secure_file "$src/$rel" "$entry" "$rel"
        status=$?
        if ((status == 2)); then
            rm -f -- "$entry"
            continue
        fi
        ((status == 0)) || return 1
    done < <(find "$dst" -type f -print0)
    return 0
}

# Use the one-pass copy when GNU cp/diff support it and the tree has only directories and
# regular files. Symlinks keep the old per-entry skip/refuse rules; a special file (FIFO,
# socket, device) also takes the loop, which skips it, so one stray socket cannot fail the
# migration.
_exmbo_copy_tree() {
    local src=$1 dst=$2 kind=$3 entry found=0
    while IFS= read -r -d '' entry; do
        if [[ -L $entry && ( $kind == plugin || $kind == root ) ]]; then
            echo "error: refusing symlinked $kind entry $entry" >&2
            return 1
        fi
        found=1
    done < <(find "$src" -mindepth 1 \( -type l -o ! -type f ! -type d \) -print0)
    if ((found)); then
        _exmbo_copy_tree_loop "$src" "$dst" "$kind"
        return
    fi
    if cp --help 2>/dev/null | grep -q -- '--no-dereference' &&
        diff --help 2>/dev/null | grep -q -- '--no-dereference'; then
        _exmbo_copy_tree_bulk "$src" "$dst" || return 1
        return 0
    fi
    _exmbo_copy_tree_loop "$src" "$dst" "$kind"
}

_exmbo_merge_missing() {
    local src=$1 dst=$2 kind=$3 entry rel status
    while IFS= read -r -d '' entry; do
        rel=${entry#"$src"/}
        if [[ -L $entry ]]; then
            if [[ $kind == plugin || $kind == root ]]; then
                echo "error: refusing symlinked $kind entry $entry" >&2
                return 1
            fi
            continue
        fi
        if [[ -d $entry ]]; then
            mkdir -p -- "$dst/$rel" || return 1
        elif [[ -f $entry ]]; then
            [[ -e $dst/$rel || -L $dst/$rel ]] && continue
            mkdir -p -- "$(dirname -- "$dst/$rel")" || return 1
            cp -p -- "$entry" "$dst/$rel" || return 1
            cmp -s -- "$entry" "$dst/$rel" || {
                echo "error: copied bytes do not match $entry" >&2
                return 1
            }
            _exmbo_secure_file "$entry" "$dst/$rel" "$rel"
            status=$?
            if ((status == 2)); then
                rm -f -- "$dst/$rel"
                continue
            fi
            ((status == 0)) || return 1
        fi
    done < <(find "$src" -mindepth 1 -print0)
    return 0
}

# exmbo_migrate_dir OLD NEW [data|plugin|root]
# Atomic (temp + rename), no-follow, idempotent and never destructive.
exmbo_migrate_dir() {
    local old=$1 new=$2 kind=${3:-data} parent tmp
    [[ -e $old || -L $old ]] || return 0
    if [[ -L $old ]]; then
        echo "error: refusing to migrate symlinked legacy $kind folder $old" >&2
        return 1
    fi
    [[ -d $old ]] || return 0
    if [[ -L $new ]]; then
        echo "error: refusing a symlinked destination $new" >&2
        return 1
    fi
    if [[ -e $new ]]; then
        [[ -d $new ]] || {
            echo "error: $new is not a folder" >&2
            return 1
        }
        if [[ $kind == data ]]; then
            _exmbo_merge_missing "$old" "$new" "$kind" || return 1
            _exmbo_marker "$new"
        fi
        return 0
    fi
    parent=$(dirname -- "$new")
    mkdir -p -- "$parent" || return 1
    # A relaunch leaves a partial temp behind; they are ours and the source is untouched.
    # Ten minutes untouched keeps a concurrent launch's live temp out of this cleanup.
    find "$parent" -mindepth 1 -maxdepth 1 -type d \
        -name ".$(basename -- "$new").migrate.*" -mmin +10 \
        -exec rm -rf -- {} + 2>/dev/null || true
    tmp=$(mktemp -d "$parent/.$(basename -- "$new").migrate.XXXXXX") || return 1
    echo "Moving your data to the new folder (one time, may take a minute)…" >&2
    if ! _exmbo_copy_tree "$old" "$tmp" "$kind"; then
        rm -rf -- "$tmp"
        return 1
    fi
    if ! _exmbo_tighten_gvnet "$tmp"; then
        rm -rf -- "$tmp"
        return 1
    fi
    _exmbo_marker "$tmp"
    sync -f "$tmp" 2>/dev/null || sync 2>/dev/null || true
    if ! mv -T -- "$tmp" "$new" 2>/dev/null; then
        if [[ -e $new ]]; then
            rm -rf -- "$tmp"
            return 1
        fi
        mv -- "$tmp" "$new" || {
            rm -rf -- "$tmp"
            return 1
        }
    fi
    echo "Note: copied $old to $new; the old folder is kept." >&2
    return 0
}
