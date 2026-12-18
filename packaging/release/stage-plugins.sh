#!/usr/bin/env bash
# Stages the optional recomp plugins (SaveServ) into a package, pinned by the plugin's own
# published digests.
#
# The plugin is built in the sibling saveserv-plugin checkout, whose build writes
# dist/saveserv.so|.dll and dist/SHA256SUMS. Copy that dist folder to plugins/ in this checkout
# and every package ships it (plugins/ next to run.py is where the menu looks). A package that
# was built beside a plugins/ folder must not silently lose it (rc12's AppImage and tar had no
# plugins/ at all), a stale or hand-edited library must stop the package, and a library the
# digest list does not name must not be staged: the port loads every plugins/*.so at boot, so
# SHA256SUMS is also the allow list (R2 2026-12-14).
#
# The digests come from the same plugin build output, so this catches staleness and edits, not a
# malicious plugin build (the release worker reviews that repo).
#
# Usage: source packaging/release/stage-plugins.sh
#        stage_plugins plugins "$dest/plugins" linux|windows
# Only that OS's library is staged (a Linux package never carries saveserv.dll and vice versa).
# Returns 0 with nothing to do when the folder has no plugin for this OS.
stage_plugins() {
    local source=$1 destination=$2 os=$3 entry name ok
    local suffix
    case $os in
    linux) suffix=.so ;;
    windows) suffix=.dll ;;
    *)
        echo "stage_plugins: unknown OS '$os' (linux|windows)" >&2
        return 1
        ;;
    esac
    local -a found=() listed=()
    [[ -d $source ]] || return 0
    source=$(cd -- "$source" && pwd) || return 1
    for entry in "$source"/*"$suffix"; do
        [[ -f $entry ]] && found+=("$(basename -- "$entry")")
    done
    ((${#found[@]})) || return 0
    if [[ ! -f $source/SHA256SUMS ]]; then
        echo "plugins/ holds a plugin but no SHA256SUMS: cannot pin its digest; refusing to package." >&2
        return 1
    fi
    while read -r _hash name; do
        name=${name#\*}
        # A plain file name only: an entry with a path must not make the copy read outside plugins/.
        [[ $name == */* ]] && continue
        case $name in
        *"$suffix") listed+=("$name") ;;
        esac
    done <"$source/SHA256SUMS"
    # Every library of this OS that is present must be named; an unlisted one is never staged.
    for entry in "${found[@]}"; do
        ok=0
        for name in "${listed[@]}"; do
            [[ $name == "$entry" ]] && ok=1
        done
        if ((ok == 0)); then
            echo "plugins/$entry is not named in SHA256SUMS; refusing to package an unlisted plugin." >&2
            return 1
        fi
    done
    if ((${#listed[@]} == 0)); then
        echo "plugins/SHA256SUMS names no $suffix library; refusing to package an unpinned plugin." >&2
        return 1
    fi
    # --ignore-missing: the same SHA256SUMS lists the Linux and the Windows library; only the one
    # this package stages is present here.
    if ! (cd -- "$source" && sha256sum -c --ignore-missing --strict SHA256SUMS >/dev/null); then
        echo "plugins/ does not match its published SHA256SUMS (stale or edited plugin); refusing to package." >&2
        return 1
    fi
    mkdir -p -- "$destination" || return 1
    local -a staged=()
    for name in "${listed[@]}"; do
        [[ -f $source/$name ]] || continue
        cp -a -- "$source/$name" "$destination/" || return 1
        staged+=("$name")
    done
    echo "plugins: staged ${staged[*]}"
}
