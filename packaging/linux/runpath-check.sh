#!/usr/bin/env bash
# Shared RUNPATH target validator for the Linux package.
#
# Usage: runpath_check <appdir> <allowed-root>... < ldd-output
# Returns 0 only when every AppDir path in the ldd output resolves (all symlinks and ".."
# canonicalised) inside one of the allowed roots, and no library that is bundled in an allowed
# root has resolved outside the AppDir. Host-provided libraries outside the AppDir are allowed.
#
# Allowed roots themselves must resolve inside the AppDir: a usr/lib symlink pointing outside
# fails. A missing/broken target, a target escaping the AppDir, or a bundled library resolving
# to an external absolute path fails. This does not disable or loosen any caller check.
runpath_check() {
    local appdir=$1; shift
    local appdir_real root root_real path real base fail=0
    local -a roots=("$@") roots_real=()

    appdir_real=$(readlink -e -- "$appdir" 2>/dev/null) || {
        echo "RUNPATH check: AppDir missing/broken: $appdir" >&2
        return 1
    }
    for root in "${roots[@]}"; do
        root_real=$(readlink -e -- "$root" 2>/dev/null) || {
            echo "RUNPATH check: allowed root missing/broken: $root" >&2
            return 1
        }
        case "$root_real" in
            "$appdir_real"/*) ;;
            *)
                echo "RUNPATH check: allowed root escapes AppDir: $root -> $root_real" >&2
                return 1
                ;;
        esac
        roots_real+=("$root_real")
    done

    while IFS= read -r line; do
        # ldd lines that resolved to an absolute path have "=> /path".
        path=$(sed -n 's/.*=> \(\/[^ ]*\).*/\1/p' <<<"$line")
        [ -n "$path" ] || continue

        case "$path" in
            "$appdir"/*|"$appdir_real"/*)
                real=$(readlink -e -- "$path" 2>/dev/null) || {
                    echo "RUNPATH check: missing/broken target: $path" >&2
                    fail=1
                    continue
                }
                case "$real" in
                    "$appdir_real"/*) ;;
                    *)
                        echo "RUNPATH check: target escapes AppDir: $path -> $real" >&2
                        fail=1
                        continue
                        ;;
                esac
                local inside=0
                for root_real in "${roots_real[@]}"; do
                    case "$real" in "$root_real"/*) inside=1; break;; esac
                done
                if (( ! inside )); then
                    echo "RUNPATH check: target outside allowed roots: $path -> $real" >&2
                    fail=1
                fi
                ;;
            /*)
                # An external path is only acceptable when that name is not bundled.
                base=${path##*/}
                for root in "${roots[@]}"; do
                    if [ -e "$root/$base" ] || [ -L "$root/$base" ]; then
                        echo "RUNPATH check: bundled library resolved outside AppDir: $path" >&2
                        fail=1
                        break
                    fi
                done
                ;;
            *)
                echo "RUNPATH check: non-absolute target: $path" >&2
                fail=1
                ;;
        esac
    done
    return "$fail"
}
