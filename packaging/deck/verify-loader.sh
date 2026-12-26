#!/usr/bin/env bash
# Verify the installed Deck runtime by modelling the dynamic loader.
#
# The loader search path is derived from AppRun/play.sh LD_LIBRARY_PATH and the $ORIGIN
# RUNPATHs of the installed ELFs. Every name in those directories (regular file or symlink) is
# resolved and checked: it must stay inside the app, resolve to a manifest ELF, and that ELF
# must not contain an absolute/scratch RUNPATH. ldd is run on the main binaries and every
# resolved library must be inside the app (and in the manifest) or match the same system-library
# allowlist used by portable-gate.sh.
#
# ELFs elsewhere in the app are not loadable from this search path; they are reported as
# warnings with a suggestion to move them outside the app. Nothing is ever deleted.
set -euo pipefail

# Never run app binaries or ldd with an inherited dynamic-loader environment. Direct file
# invocation re-execs under env -i; deploy.sh starts the piped/remote form under env -i too.
clean_path=${EXMBO_CLEAN_PATH:-/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin}
if [[ ${EXMBO_CLEAN_ENV:-0} != 1 && -n ${BASH_SOURCE[0]:-} && -f ${BASH_SOURCE[0]} ]]; then
    exec env -i PATH="$clean_path" HOME="${HOME:-/tmp}" TMPDIR="${TMPDIR:-/tmp}" \
        EXMBO_CLEAN_ENV=1 bash "${BASH_SOURCE[0]}" "$@"
fi

root=${1:?usage: verify-loader.sh <root> [manifest]}
manifest=${2:-}
app=${3:-$root/Robot-vs-exMBO}
tmp=$(mktemp -d "${TMPDIR:-/tmp}/exmbo-loader.XXXXXX")
trap 'rm -rf "$tmp"' EXIT

app_real=$(realpath -e -- "$app" 2>/dev/null) || {
    echo "loader verifier: app directory missing: $app" >&2
    exit 1
}
manifest_real=$tmp/manifest-real
manifest_paths=$tmp/manifest-paths
search_dirs=$tmp/search-dirs
loadable_entries=$tmp/loadable-entries
loadable_real=$tmp/loadable-real
all_entries=$tmp/all-entries
scan_elfs=$tmp/scan-elfs
: >"$manifest_real"
: >"$manifest_paths"
: >"$search_dirs"
: >"$loadable_entries"
: >"$loadable_real"
: >"$all_entries"
: >"$scan_elfs"

# Keep this in sync with the system-library allowlist in portable-gate.sh.
system_re='^(ld-linux.*|libc\.so.*|libm\.so.*|libdl\.so.*|librt\.so.*|libpthread\.so.*|libresolv\.so.*|libutil\.so.*|libnsl\.so.*|libanl\.so.*|libvulkan\.so.*|libGL\.so.*|libGLX\.so.*|libGLdispatch\.so.*|libEGL\.so.*|libOpenGL\.so.*|libgbm\.so.*|libdrm\.so.*|libX11\.so.*|libX11-xcb\.so.*|libxcb.*|libXau\.so.*|libXdmcp\.so.*|libXext\.so.*|libXfixes\.so.*|libXrender\.so.*|libXi\.so.*|libXcursor\.so.*|libXrandr\.so.*|libwayland-.*|libasound\.so.*|libudev\.so.*|libpulse.*|libfontconfig\.so.*|libfreetype\.so.*|libexpat\.so.*|libOpenCL\.so.*|libva.*|libvdpau\.so.*|libvpl\.so.*|libnvidia-.*|libcuda\.so.*|libz\.so.*)$'

inside_app() {
    case $1 in
    "$app_real"/*) return 0 ;;
    *) return 1 ;;
    esac
}

is_manifest_real() {
    grep -Fxq -- "$1" "$manifest_real"
}

is_manifest_path() {
    grep -Fxq -- "$1" "$manifest_paths"
}

abs_runpath() {
    # Prints every non-$ORIGIN RUNPATH/RPATH component for one ELF.
    readelf -d "$1" 2>/dev/null |
        sed -n 's/.*R\(UN\)\{0,1\}PATH.*\[\(.*\)\].*/\2/p' |
        tr ':' '\n' | sed '/^$/d' | grep -v '^[$]ORIGIN' || true
}

runpath_components() {
    readelf -d "$1" 2>/dev/null |
        sed -n 's/.*R\(UN\)\{0,1\}PATH.*\[\(.*\)\].*/\2/p' |
        tr ':' '\n' | sed '/^$/d'
}

add_search_dir() {
    local dir=$1 real
    [[ -n $dir ]] || return 0
    real=$(realpath -m -- "$dir") || return 1
    if ! inside_app "$real"; then
        echo "loader verifier: loader search directory escapes the app: $dir -> $real" >&2
        return 1
    fi
    printf '%s\n' "$real" >>"$search_dirs"
}

add_elf_scan() {
    local file=$1 real
    [[ -f $file ]] || return 0
    file -b "$file" 2>/dev/null | grep -q '^ELF' || return 0
    real=$(realpath -e -- "$file")
    printf '%s\n' "$real" >>"$scan_elfs"
}

# Manifest entries are relative to <root>, as produced by the stage manifest.
if [[ -n $manifest && -f $manifest ]]; then
    while IFS= read -r line; do
        [[ -n $line ]] || continue
        line=${line#"${line%%[![:space:]]*}"}
        if [[ $line =~ ^[0-9a-f]{64}[[:space:]]+\*?(.*)$ ]]; then
            rel=${BASH_REMATCH[1]}
        else
            rel=$line
        fi
        rel=${rel#./}
        full=$root/$rel
        [[ -e $full || -L $full ]] || continue
        printf '%s\n' "$full" >>"$manifest_paths"
        real=$(realpath -e -- "$full" 2>/dev/null) || {
            echo "loader verifier: manifest path does not resolve: $full" >&2
            exit 1
        }
        printf '%s\n' "$real" >>"$manifest_real"
        add_elf_scan "$full"
    done <"$manifest"
fi
sort -u "$manifest_paths" -o "$manifest_paths"
sort -u "$manifest_real" -o "$manifest_real"

# Baseline search directory: AppRun and play.sh both put usr/lib first.
add_search_dir "$app/usr/lib" || exit 1

# Derive additional directories from the scripts' LD_LIBRARY_PATH assignments.
for script in "$app/AppRun" "$root/play.sh" "$root/launcher.sh"; do
    [[ -f $script ]] || continue
    line=$(grep -m1 -E '^[[:space:]]*(export[[:space:]]+)?LD_LIBRARY_PATH=' "$script" || true)
    [[ -n $line ]] || continue
    value=${line#*=}
    value=${value%\"}
    value=${value#\"}
    value=${value//\$\{LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH\}/}
    value=${value//\$LD_LIBRARY_PATH/}
    value=${value//\$here/$app}
    value=${value//\$app/$app}
    IFS=: read -r -a parts <<<"$value"
    for part in "${parts[@]:-}"; do
        part=${part%\"}
        part=${part#\"}
        [[ -n $part ]] || continue
        add_search_dir "$part" || exit 1
    done
done

# Add $ORIGIN RUNPATH directories from every manifest ELF and the main binaries. This also
# rejects a manifest ELF whose $ORIGIN path escapes the app.
while IFS= read -r file; do
    [[ -n $file ]] || continue
    while IFS= read -r comp; do
        [[ -n $comp ]] || continue
        case $comp in
        \$ORIGIN|'$ORIGIN'/*)
            dir=$(dirname -- "$file")/${comp#\$ORIGIN}
            dir=${dir%/}
            add_search_dir "$dir" || exit 1
            ;;
        *)
            # Absolute/other RUNPATH components are rejected below by abs_runpath.
            ;;
        esac
    done < <(runpath_components "$file")
done <"$scan_elfs"
sort -u "$search_dirs" -o "$search_dirs"

# Enumerate every name the loader could resolve from those directories.
while IFS= read -r dir; do
    [[ -n $dir && -d $dir ]] || continue
    while IFS= read -r -d '' entry; do
        [[ -d $entry && ! -L $entry ]] && continue
        resolved=$(realpath -e -- "$entry" 2>/dev/null) || {
            echo "loader verifier: loadable path is dangling: $entry" >&2
            exit 1
        }
        if ! inside_app "$resolved"; then
            echo "loader verifier: loadable path escapes the app: $entry -> $resolved" >&2
            exit 1
        fi
        if ! file -b "$resolved" 2>/dev/null | grep -q '^ELF'; then
            echo "WARN: non-ELF name on the loader path: $entry -> $resolved" >&2
            continue
        fi
        if ! is_manifest_real "$resolved"; then
            echo "loader verifier: loadable ELF is not in the manifest: $entry -> $resolved" >&2
            exit 1
        fi
        if [[ -n $(abs_runpath "$resolved") ]]; then
            echo "loader verifier: loadable ELF has an absolute RUNPATH: $resolved" >&2
            abs_runpath "$resolved" | sed 's/^/  /' >&2
            exit 1
        fi
        printf '%s\n' "$entry" >>"$loadable_entries"
        printf '%s\n' "$resolved" >>"$loadable_real"
    done < <(find "$dir" -mindepth 1 -maxdepth 1 -print0)
done <"$search_dirs"
sort -u "$loadable_entries" -o "$loadable_entries"
sort -u "$loadable_real" -o "$loadable_real"
cat "$loadable_real" >>"$scan_elfs"
sort -u "$scan_elfs" -o "$scan_elfs"

# ldd on the main binaries. App-local results must be manifest ELFs; direct NEEDED libraries
# resolved outside the app must match the system allowlist. Transitive system dependencies of
# those system libraries are the host's responsibility (same boundary as portable-gate.sh).
libpath=$(paste -sd: "$search_dirs")
main_bins=(
    "$app/usr/share/exmbo/bin/exmbo"
    "$app/usr/share/exmbo/bin/exmbo-gpu-capabilities"
    "$app/usr/share/exmbo/bin/exmbo-launcher"
    "$app/usr/share/exmbo/exmbo-launcher"
    "$app/usr/share/exmbo/bin/gvnet-server"
)
for bin in "${main_bins[@]}"; do
    [[ -f $bin ]] || continue
    needed=$tmp/needed
    readelf -d "$bin" 2>/dev/null |
        sed -n 's/.*NEEDED.*\[\(.*\)\].*/\1/p' >"$needed"
    ldd_out=$tmp/ldd.out
    if ! LD_LIBRARY_PATH="$libpath" LD_DEBUG=libs ldd "$bin" >"$ldd_out" 2>"$tmp/ldd.debug"; then
        echo "loader verifier: ldd failed for $bin" >&2
        sed -n '1,20p' "$tmp/ldd.debug" >&2
        exit 1
    fi
    if grep -q 'not found' "$ldd_out"; then
        echo "loader verifier: unresolved dependency for $bin" >&2
        grep 'not found' "$ldd_out" >&2
        exit 1
    fi
    # ldd prints "name => /path (0x...)"; the path may contain spaces (for example a Deck
    # install root with "SD Card"). Split on the first " => " and strip only the trailing
    # " (0x...)" marker, so the whole path survives.
    while IFS=$'\t' read -r name path; do
        [[ -n ${name:-} && -n ${path:-} && $path != 'not found' ]] || continue
        resolved=$(realpath -e -- "$path" 2>/dev/null || true)
        [[ -n $resolved ]] || {
            echo "loader verifier: ldd path does not resolve for $bin: $name => $path" >&2
            exit 1
        }
        if inside_app "$resolved"; then
            is_manifest_real "$resolved" || {
                echo "loader verifier: $bin resolves $name inside the app but not from the manifest: $resolved" >&2
                exit 1
            }
        elif grep -Fxq -- "$name" "$needed"; then
            [[ $name =~ $system_re ]] || {
                echo "loader verifier: $bin has a direct dependency outside the app that is not allowlisted: $name => $path" >&2
                exit 1
            }
        fi
    done < <(sed -n 's/^[[:space:]]*\([^ ]*\) => \(.*\) (0x[0-9a-fA-F]*)$/\1\t\2/p' "$ldd_out")
done

# Every ELF in the app tree, for the non-loadable warning only.
if [[ -d $app ]]; then
    while IFS= read -r -d '' entry; do
        [[ -d $entry && ! -L $entry ]] && continue
        resolved=$(realpath -e -- "$entry" 2>/dev/null || true)
        [[ -n $resolved ]] || continue
        file -b "$resolved" 2>/dev/null | grep -q '^ELF' || continue
        printf '%s\n' "$entry" >>"$all_entries"
    done < <(find "$app" \( -type f -o -type l \) -print0)
fi
stray=$tmp/stray
: >"$stray"
while IFS= read -r entry; do
    is_manifest_path "$entry" && continue
    grep -Fxq -- "$entry" "$loadable_entries" && continue
    printf '%s\n' "$entry" >>"$stray"
done <"$all_entries"
if [[ -s $stray ]]; then
    echo "WARN: non-loadable ELF files remain inside $app; they were not verified and will not be deleted:" >&2
    sed 's/^/  WARN: /' "$stray" >&2
    echo "WARN: move legacy/backup ELFs outside the app tree (for example $root/.legacy-backups) and rerun." >&2
fi

# Closure, GLIBC/GLIBCXX and RUNPATH checks over the manifest/loadable set only.
while IFS= read -r f; do
    [[ -n $f ]] || continue
    if LD_LIBRARY_PATH="$libpath" ldd "$f" 2>/dev/null | grep -q 'not found'; then
        echo "unresolved runtime dependency: $f" >&2
        LD_LIBRARY_PATH="$libpath" ldd "$f" 2>/dev/null | grep 'not found' >&2
        exit 1
    fi
done <"$scan_elfs"
need_glibc=$(while IFS= read -r f; do objdump -T "$f" 2>/dev/null; done <"$scan_elfs" |
    awk '$3 == "*UND*"' | grep -o 'GLIBC_2\.[0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -1 || true)
need_glibcxx=$(while IFS= read -r f; do objdump -T "$f" 2>/dev/null; done <"$scan_elfs" |
    awk '$3 == "*UND*"' | grep -o 'GLIBCXX_3\.4\.[0-9]*' | sed 's/GLIBCXX_//' | sort -uV | tail -1 || true)
echo "required glibc: ${need_glibc:-none} (max 2.38); GLIBCXX: ${need_glibcxx:-none} (max 3.4.32)"
[[ -z $need_glibc || $(printf '%s\n' "$need_glibc" 2.38 | sort -V | tail -1) == 2.38 ]]
[[ -z $need_glibcxx || $(printf '%s\n' "$need_glibcxx" 3.4.32 | sort -V | tail -1) == 3.4.32 ]]
while IFS= read -r f; do
    abs=$(abs_runpath "$f")
    if [[ -n $abs ]]; then
        echo "absolute/scratch RUNPATH in $f:" >&2
        printf '%s\n' "$abs" >&2
        exit 1
    fi
done <"$scan_elfs"

launcher_bin=$app/usr/share/exmbo/bin/exmbo-launcher
[[ -x $launcher_bin ]] || launcher_bin=$app/usr/share/exmbo/exmbo-launcher
if [[ -x $launcher_bin ]]; then
    echo "-- launcher --version"
    data_dir=$(mktemp -d "${TMPDIR:-/tmp}/exmbo-deck-verify.XXXXXX")
    EXMBO_DATA_DIR="$data_dir" timeout 20 "$launcher_bin" --version
    rm -rf "$data_dir"
fi
if [[ -x $app/usr/share/exmbo/bin/gvnet-server ]]; then
    echo "-- gvnet-server --help"
    timeout 10 "$app/usr/share/exmbo/bin/gvnet-server" --help >"$tmp/gvnet-help.txt" 2>&1
    head -3 "$tmp/gvnet-help.txt"
fi
if [[ -f $root/play.sh && -f $root/launcher.sh && -f $app/AppRun ]]; then
    echo "-- script syntax"
    bash -n "$root/play.sh" "$root/launcher.sh" "$app/AppRun"
fi
python_files=()
[[ -f $app/usr/share/exmbo/run.py ]] && python_files+=("$app/usr/share/exmbo/run.py")
if compgen -G "$app/usr/share/exmbo/scripts/*.py" >/dev/null; then
    python_files+=("$app/usr/share/exmbo/scripts/"*.py)
fi
if (( ${#python_files[@]} )); then
    python3 -c 'import ast,sys; [ast.parse(open(p, encoding="utf-8").read(), filename=p) for p in sys.argv[1:]]' \
        "${python_files[@]}"
fi
if [[ -f $app/usr/share/exmbo/scripts/isa_rewrite.py ]]; then
    echo "-- exact FP step"
    python3 -B -I -c 'import sys; sys.path.insert(0, sys.argv[1]); import isa_rewrite; sys.exit("iced_x86 is missing: exact FP would be off" if isa_rewrite.iced_x86 is None else 0)' \
        "$app/usr/share/exmbo/scripts"
fi
echo "loader/CLI verification ok"
