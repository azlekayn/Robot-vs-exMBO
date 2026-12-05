#!/usr/bin/env bash
# Runs on the Deck. Installs exactly the files listed in the build's stage.sha256 over the
# install root, backing up every changed existing file first. It refuses a stage whose file set
# differs from the manifest (extra or missing files), and verifies every installed file.
# It never deletes game dumps, settings, saves, or unrelated files.
#
#   install-on-deck.sh install <stage> <root> <ts>
#   install-on-deck.sh --rollback <root> <ts>
#
# The manifest is read from <root>/.deck-backup-<ts>/stage.sha256, written by deploy.sh before
# this script is called. Rollback restores every file this installation changed and removes
# files it added.
set -euo pipefail

# Run the whole installer under a clean dynamic-loader environment. Direct file invocation
# re-execs; deploy.sh starts the streamed/remote form under env -i as well. No inherited
# LD_PRELOAD/LD_AUDIT/LD_* or EXMBO_NET_MODULE/PLUGINS_DIR reaches any child command.
clean_path=${EXMBO_CLEAN_PATH:-${SANCTUARY_CLEAN_PATH:-/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin}}
if [[ ${EXMBO_CLEAN_ENV:-${SANCTUARY_CLEAN_ENV:-0}} != 1 && -n ${BASH_SOURCE[0]:-} && -f ${BASH_SOURCE[0]} ]]; then
    exec env -i PATH="$clean_path" HOME="${HOME:-/tmp}" TMPDIR="${TMPDIR:-/tmp}" \
        EXMBO_CLEAN_ENV=1 bash "${BASH_SOURCE[0]}" "$@"
fi

stage=${1:-}
root=${2:-}
ts=${3:-}

# The stage ships the shared rename/migration helper; use it for the legacy copies. The Deck
# stage keeps the package under Robot-vs-exMBO/; an AppDir-style stage has usr/ at its root.
for helper in "$stage/Robot-vs-exMBO/usr/share/exmbo/scripts/env_compat.sh" \
              "$stage/usr/share/exmbo/scripts/env_compat.sh"; do
    if [[ -n $stage && -r $helper ]]; then
        # shellcheck source=usr/share/exmbo/scripts/env_compat.sh
        source "$helper"
        break
    fi
done

# An install made before the rename lives in a sibling SanctuaryPort folder. Copy it (never move
# it) so the new tree starts with the same settings and saves; --rollback restores changed files
# and leaves the copy, and the old folder, in place. Atomic and no-follow.
migrate_legacy_root() {
    local root=$1 legacy tmp
    [[ -e $root ]] && return 0
    legacy=$(dirname -- "$root")/SanctuaryPort
    [[ -d $legacy ]] || return 0
    if declare -F exmbo_migrate_dir >/dev/null; then
        exmbo_migrate_dir "$legacy" "$root" root
        return
    fi
    # Fallback for an older stage without the helper: refuse symlinks, copy beside and rename.
    [[ -L $legacy ]] && { echo "error: refusing symlinked legacy install $legacy" >&2; return 1; }
    tmp=$(mktemp -d "$(dirname -- "$root")/.$(basename -- "$root").migrate.XXXXXX") || return 1
    if ! cp -a -- "$legacy/." "$tmp/" || find "$tmp" -type l | grep -q .; then
        rm -rf -- "$tmp"
        echo "error: refusing to migrate legacy install $legacy (copy failed or contains a symlink)" >&2
        return 1
    fi
    mv -T -- "$tmp" "$root" || { rm -rf -- "$tmp"; return 1; }
    echo "Note: copied legacy install $legacy to $root; the old folder is kept."
}

# Plugins were installed under usr/share/sanctuary before the rename. The new tree looks in
# usr/share/exmbo; copy the old plugins once (never move them). A symlink anywhere in the old
# tree is refused: it must never become a code-loading path.
migrate_legacy_plugins() {
    local root=$1 old=$1/Robot-vs-exMBO/usr/share/sanctuary/plugins tmp
    local new=$1/Robot-vs-exMBO/usr/share/exmbo/plugins
    [[ -d $old && ! -e $new ]] || return 0
    if declare -F exmbo_migrate_dir >/dev/null; then
        exmbo_migrate_dir "$old" "$new" plugin
        return
    fi
    [[ -L $old ]] && { echo "error: refusing symlinked legacy plugin folder $old" >&2; return 1; }
    mkdir -p -- "$(dirname -- "$new")"
    tmp=$(mktemp -d "$(dirname -- "$new")/.plugins.migrate.XXXXXX") || return 1
    if ! cp -a -- "$old/." "$tmp/" || find "$tmp" -type l | grep -q .; then
        rm -rf -- "$tmp"
        echo "error: refusing to migrate legacy plugins $old (copy failed or contains a symlink)" >&2
        return 1
    fi
    mv -T -- "$tmp" "$new" || { rm -rf -- "$tmp"; return 1; }
    echo "Note: copied legacy plugins $old to $new; the old folder is kept."
}

# Refuse to follow a symlinked directory component on the install root (a writable target could
# redirect a package file outside the install).
no_symlink_components() {
    local base=$1 rel=$2 part path=
    local -a parts
    IFS=/ read -ra parts <<<"$rel"
    for part in "${parts[@]}"; do
        path=${path:+$path/}$part
        if [[ -L $base/$path ]]; then
            echo "refusing symlinked install path: $base/$path" >&2
            return 1
        fi
    done
}

safe_rel() {
    local rel=$1 part
    [[ -n $rel && $rel != /* && $rel != *$'\n'* ]] || return 1
    local -a parts
    IFS=/ read -ra parts <<<"$rel"
    for part in "${parts[@]}"; do
        [[ $part != . && $part != .. && -n $part ]] || return 1
    done
}

rollback_files() {
    local root=$1 backup=$2 changed=$3 rel tmp
    [[ -f $changed ]] || { echo "no changed-file list in $backup" >&2; return 1; }
    while IFS= read -r rel; do
        [[ -n $rel ]] || continue
        safe_rel "$rel" || { echo "refusing unsafe rollback path: $rel" >&2; return 1; }
        if [[ -e $backup/$rel || -L $backup/$rel ]]; then
            no_symlink_components "$root" "$rel" || return 1
            mkdir -p "$root/$(dirname -- "$rel")"
            tmp=$root/$rel.deck-rollback.$$
            cp -a -- "$backup/$rel" "$tmp"
            mv -f -- "$tmp" "$root/$rel"
        else
            rm -f -- "$root/$rel"
        fi
    done < "$changed"
}

restore_orphans() {
    # Put back the manifest-orphaned files moved by move_orphans. Old backups without an
    # orphans.txt restore nothing.
    local root=$1 backup=$2 list=$2/orphans.txt rel
    [[ -f $list ]] || return 0
    while IFS= read -r rel; do
        [[ -n $rel ]] || continue
        safe_rel "$rel" || { echo "refusing unsafe orphan rollback path: $rel" >&2; return 1; }
        [[ -e $backup/orphans/$rel || -L $backup/orphans/$rel ]] || {
            echo "missing orphan backup for $rel" >&2
            return 1
        }
        no_symlink_components "$root" "$rel" || return 1
        mkdir -p "$root/$(dirname -- "$rel")"
        cp -a -- "$backup/orphans/$rel" "$root/$rel"
    done < "$list"
}

move_orphans() {
    # The stage manifest is the complete new package set. Files in the loader-visible
    # directories that are not in it are from the previous build (for example the old dynamic
    # net module's libprotobuf/libminiupnpc). Move them into this install's backup so the new
    # build verifies clean and a rollback restores the old build. Only these package-owned
    # directories are touched; game dumps, settings and saves are never scanned.
    local root=$1 backup=$2 manifest_list=$3 dir rel entry
    local -a dirs=(
        "Robot-vs-exMBO/usr/lib"
        "Robot-vs-exMBO/usr/share/exmbo/bin"
    )
    local orphans=$backup/orphans.txt
    : > "$orphans"
    for dir in "${dirs[@]}"; do
        [[ -d $root/$dir ]] || continue
        while IFS= read -r -d '' entry; do
            rel=${entry#"$root"/}
            safe_rel "$rel" || { echo "refusing unsafe orphan path: $rel" >&2; return 1; }
            grep -Fxq -- "$rel" "$manifest_list" && continue
            mkdir -p "$backup/orphans/$(dirname -- "$rel")"
            mv -f -- "$entry" "$backup/orphans/$rel"
            printf '%s\n' "$rel" >> "$orphans"
            echo "orphan: moved $rel to $backup/orphans/$rel"
        done < <(find "$root/$dir" -mindepth 1 \( -type f -o -type l \) -print0)
    done
    echo "moved $(wc -l < "$orphans") manifest-orphaned entr$( [[ $(wc -l < "$orphans") == 1 ]] && echo y || echo ies) to $backup/orphans"
}

manifest_paths() {
    # Print the exact relative file list in a sha256sum-style manifest, one path per line.
    local manifest=$1 out=$2 line rel
    [[ -f $manifest ]] || { echo "missing stage manifest: $manifest" >&2; return 1; }
    : > "$out"
    while IFS= read -r line; do
        [[ -n $line ]] || continue
        if [[ $line =~ ^([0-9a-f]{64})\ \ (.*)$ ]]; then
            rel=${BASH_REMATCH[2]}
        elif [[ $line =~ ^([0-9a-f]{64})\ \*(.*)$ ]]; then
            rel=${BASH_REMATCH[2]}
        else
            echo "malformed stage manifest line: $line" >&2
            return 1
        fi
        rel=${rel#./}
        safe_rel "$rel" || { echo "refusing unsafe manifest path: $rel" >&2; return 1; }
        printf '%s\n' "$rel" >> "$out"
    done < "$manifest"
    if [[ -n $(LC_ALL=C sort "$out" | uniq -d) ]]; then
        echo "stage manifest contains duplicate paths" >&2
        return 1
    fi
    LC_ALL=C sort -o "$out" "$out"
}

if [[ ${1:-} == --rollback ]]; then
    (( $# == 3 )) || { echo 'usage: install-on-deck.sh --rollback <root> <ts>' >&2; exit 2; }
    root=$2 ts=$3
    backup=$root/.deck-backup-$ts
    rollback_files "$root" "$backup" "$backup/changed-files.txt"
    restore_orphans "$root" "$backup"
    echo "rolled back $ts from $backup"
    exit 0
fi

(( $# == 3 )) || { echo 'usage: install-on-deck.sh <stage> <root> <ts>' >&2; exit 2; }
migrate_legacy_root "$root"
migrate_legacy_plugins "$root"
backup=$root/.deck-backup-$ts
manifest=$backup/stage.sha256
changed=$backup/changed-files.txt
manifest_list=$backup/manifest-files.txt
stage_list=$backup/stage-files.txt
mkdir -p "$backup"

# The installer and the verifier must use the same set: exactly the manifest entries.
manifest_paths "$manifest" "$manifest_list"
(
    cd "$stage"
    find . ! -type d -printf '%P\n'
) | LC_ALL=C sort > "$stage_list"
if ! diff -u "$manifest_list" "$stage_list" > "$backup/stage-set.diff"; then
    echo 'stage file set differs from the manifest (extra or missing files); refusing install' >&2
    cat "$backup/stage-set.diff" >&2
    exit 1
fi

while IFS= read -r rel; do
    [[ -f $stage/$rel && ! -L $stage/$rel ]] || {
        echo "manifest entry is not a regular stage file: $rel" >&2
        exit 1
    }
done < "$manifest_list"

# Verify the stage bytes against the build's manifest before touching the install root.
if ! (cd "$stage" && sha256sum -c "$manifest" > "$backup/stage-verify.txt" 2>&1); then
    echo 'stage bytes do not match the manifest; refusing install' >&2
    cat "$backup/stage-verify.txt" >&2
    exit 1
fi

: > "$changed"
while IFS= read -r rel; do
    safe_rel "$rel" || { echo "refusing unsafe stage path: $rel" >&2; exit 1; }
    src=$stage/$rel
    dst=$root/$rel
    if [[ -f $dst ]] && cmp -s "$src" "$dst"; then
        continue
    fi
    if [[ -e $dst || -L $dst ]]; then
        mkdir -p "$backup/$(dirname -- "$rel")"
        if [[ ! -e $backup/$rel && ! -L $backup/$rel ]]; then
            cp -a -- "$dst" "$backup/$rel"
        fi
    fi
    printf '%s\n' "$rel" >> "$changed"
    no_symlink_components "$root" "$rel" || exit 1
    mkdir -p "$(dirname -- "$dst")"
    tmp=$dst.deck-new.$$
    cp -a -- "$src" "$tmp"
    mv -f -- "$tmp" "$dst"
done < "$manifest_list"

# Remove old-build-only files from the loader-visible directories before verification. They
# stay in this install's backup and are restored by --rollback.
move_orphans "$root" "$backup" "$manifest_list"

# Verify every installed file, including files that were already identical and skipped.
if ! (cd "$root" && sha256sum -c "$manifest" > "$backup/installed-verify.txt" 2>&1); then
    echo 'installed file verification failed' >&2
    cat "$backup/installed-verify.txt" >&2
    exit 1
fi

echo "installed $(wc -l < "$manifest_list") manifest files ($(wc -l < "$changed") changed); backups in $backup"
