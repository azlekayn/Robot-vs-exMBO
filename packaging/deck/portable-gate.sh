#!/usr/bin/env bash
# Shared portable admission gate for the Deck-compatible runtime.
#
# The required symbol versions are the *undefined* (imported) versions. Definitions in a
# bundled library are not requirements: Ubuntu 24.04's libstdc++.so.6 defines
# GLIBCXX_3.4.33, while the binaries only require GLIBCXX_3.4.32. A scan of all symbols would
# wrongly reject that bundle.
#
# This file is sourced by the portable builder, packaging/deck/build.sh, the legacy staging
# script and the deploy verifier. It has no side effects when sourced.

portable_version_gt() {
    # true when $1 is a newer version than $2 (empty values are not newer)
    [[ -n ${1:-} && -n ${2:-} && $1 != "$2" ]] || return 1
    [[ $(printf '%s\n' "$1" "$2" | sort -V | tail -1) == "$1" ]]
}

portable_max_undefined() {
    # portable_max_undefined <dir> <grep-regex> <sed-expression>
    local dir=$1 regex=$2 strip=$3
    [[ -d $dir ]] || return 0
    find "$dir" -type f \( -name '*.so*' -o -perm -u+x \) \
        -exec objdump -T {} + 2>/dev/null |
        awk '$3 == "*UND*"' |
        grep -o "$regex" 2>/dev/null |
        sed -e "$strip" |
        sort -uV |
        tail -1 || true
}

portable_check_caps() {
    # portable_check_caps <dir> [max-glibc] [max-glibcxx] [label]
    local dir=$1
    local max_glibc=${2:-${EXMBO_MAX_GLIBC:-2.38}}
    local max_glibcxx=${3:-${EXMBO_MAX_GLIBCXX:-3.4.32}}
    local label=${4:-$dir}
    local need_glibc need_cxx failed=0

    need_glibc=$(portable_max_undefined "$dir" 'GLIBC_2\.[0-9.]*' 's/GLIBC_//')
    need_cxx=$(portable_max_undefined "$dir" 'GLIBCXX_3\.4\.[0-9]*' 's/GLIBCXX_//')

    if portable_version_gt "${need_glibc:-}" "$max_glibc"; then
        echo "portable gate: $label needs GLIBC $need_glibc > $max_glibc" >&2
        failed=1
    fi
    if portable_version_gt "${need_cxx:-}" "$max_glibcxx"; then
        echo "portable gate: $label needs GLIBCXX $need_cxx > $max_glibcxx" >&2
        failed=1
    fi
    if (( failed )); then
        echo "portable gate: $label FAILED glibc ${need_glibc:-none} / max $max_glibc, GLIBCXX ${need_cxx:-none} / max $max_glibcxx" >&2
        return 1
    fi
    echo "portable gate: $label glibc ${need_glibc:-none} <= $max_glibc, GLIBCXX ${need_cxx:-none} <= $max_glibcxx"
    return 0
}

portable_runpaths() {
    # print every non-empty RPATH/RUNPATH component, one per line
    local dir=$1
    [[ -d $dir ]] || return 0
    find "$dir" -type f \( -name '*.so*' -o -perm -u+x \) \
        -exec readelf -d {} + 2>/dev/null |
        sed -n 's/.*R\(UN\)\{0,1\}PATH.*\[\(.*\)\].*/\2/p' |
        tr ':' '\n' |
        sed '/^$/d' |
        sort -u
}

portable_check_runpaths() {
    # portable_check_runpaths <dir> [label]
    # Reject every absolute component and every known scratch/build prefix. The portable
    # policy is $ORIGIN-relative only.
    local dir=$1 label=${2:-$dir}
    local comp failed=0
    while IFS= read -r comp; do
        [[ $comp == '$ORIGIN' || $comp == '$ORIGIN/'* ]] || {
            echo "portable gate: $label has absolute RUNPATH component: $comp" >&2
            failed=1
        }
        case $comp in
        */tmp/*|*/tmp|*/mnt/*|*/mnt|*/home/*|*/home|*/src/*|*/src|*/.agent-work/*|*/.agent-work)
            echo "portable gate: $label has scratch/build RUNPATH component: $comp" >&2
            failed=1
            ;;
        esac
    done < <(portable_runpaths "$dir")
    if (( failed )); then
        echo "portable gate: $label RUNPATH must be \$ORIGIN-relative only" >&2
        return 1
    fi
    echo "portable gate: $label RUNPATH is \$ORIGIN-relative"
}

portable_check_native_flags() {
    # Reject host tuning in build/packaging scripts. This is a source policy check, not a
    # binary check.
    local failed=0 file
    for file in "$@"; do
        [[ -f $file ]] || continue
        if grep -nE -- '-march[= ]native|-mtune[= ]native|-march=x86-64-v[234]' "$file"; then
            echo "portable gate: native/host tuning in $file" >&2
            failed=1
        fi
    done
    return "$failed"
}

portable_check_closure() {
    # portable_check_closure <root> <usr-lib> <gpu-dir> [label]
    # Every NEEDED library that is not an explicitly host-provided library must exist in the
    # package, and ldd with only the package paths must not report "not found". This catches a
    # binary that was linked against a build-only prefix or a missing bundled dependency.
    local root=$1 usr_lib=$2 gpu_dir=$3 label=${4:-$root}
    local failed=0 elf needed candidate found
    local system_re='^(ld-linux.*|libc\.so.*|libm\.so.*|libdl\.so.*|librt\.so.*|libpthread\.so.*|libresolv\.so.*|libutil\.so.*|libnsl\.so.*|libanl\.so.*|libvulkan\.so.*|libGL\.so.*|libGLX\.so.*|libGLdispatch\.so.*|libEGL\.so.*|libOpenGL\.so.*|libgbm\.so.*|libdrm\.so.*|libX11\.so.*|libX11-xcb\.so.*|libxcb.*|libXau\.so.*|libXdmcp\.so.*|libXext\.so.*|libXfixes\.so.*|libXrender\.so.*|libXi\.so.*|libXcursor\.so.*|libXrandr\.so.*|libwayland-.*|libasound\.so.*|libudev\.so.*|libpulse.*|libfontconfig\.so.*|libfreetype\.so.*|libexpat\.so.*|libOpenCL\.so.*|libva.*|libvdpau\.so.*|libvpl\.so.*|libnvidia-.*|libcuda\.so.*|libz\.so.*)$'
    [[ -d $root ]] || { echo "portable gate: closure root missing: $root" >&2; return 1; }
    [[ -n $usr_lib && -d $usr_lib ]] || { echo "portable gate: closure usr/lib missing: $usr_lib" >&2; return 1; }
    [[ -n $gpu_dir && -d $gpu_dir ]] || { echo "portable gate: closure gpu dir missing: $gpu_dir" >&2; return 1; }

    while IFS= read -r elf; do
        file -b "$elf" | grep -q '^ELF' || continue
        while IFS= read -r needed; do
            [[ -n $needed ]] || continue
            [[ $needed =~ $system_re ]] && continue
            found=0
            for candidate in "$usr_lib/$needed" "$gpu_dir/$needed" "$(dirname -- "$elf")/$needed"; do
                [[ -f $candidate ]] && { found=1; break; }
            done
            if (( ! found )); then
                echo "portable gate: $label: $elf needs $needed but it is not bundled" >&2
                failed=1
            fi
        done < <(objdump -p "$elf" 2>/dev/null | awk '/NEEDED/{print $2}')
        if LD_LIBRARY_PATH="$usr_lib:$gpu_dir" ldd "$elf" 2>/dev/null | grep -q 'not found'; then
            echo "portable gate: $label: unresolved dependency: $elf" >&2
            LD_LIBRARY_PATH="$usr_lib:$gpu_dir" ldd "$elf" 2>/dev/null | grep 'not found' >&2
            failed=1
        fi
    done < <(find "$root" -type f \( -name '*.so*' -o -perm -u+x \) -print)

    if (( failed )); then
        echo "portable gate: $label dependency closure failed" >&2
        return 1
    fi
    echo "portable gate: $label dependency closure complete"
}


verify_manifest() {
    # verify_manifest <root> <manifest> [label]
    # Every entry in a sha256sum-style manifest must exist under <root> with the recorded bytes.
    local root=$1 manifest=$2 label=${3:-$root}
    local out m
    [[ -f $manifest ]] || { echo "portable gate: missing $label manifest: $manifest" >&2; return 1; }
    if [[ $manifest == /* ]]; then m=$manifest; else m=$PWD/$manifest; fi
    if ! out=$(cd -- "$root" && sha256sum --check "$m" 2>&1); then
        echo "portable gate: $label manifest verification failed" >&2
        printf '%s\n' "$out" >&2
        return 1
    fi
}

stage_manifest_ok() {
    # The stage pointer is only trusted when its own sha256 manifest matches the staged bytes.
    local stage=$1
    [[ -n $stage && -d $stage/Robot-vs-exMBO ]] || return 1
    local manifest=$stage/../stage.sha256
    [[ -f $manifest ]] || return 1
    verify_manifest "$stage" "$manifest" "stage"
}

portable_check_manifest_closure() {
    # portable_check_manifest_closure <root> <manifest> <usr-lib> <gpu-dir> [label]
    # Check closure only for the ELF files recorded in a sha256 manifest. This keeps a runtime
    # directory that also holds unrelated host build output from producing false failures.
    local root=$1 manifest=$2 usr_lib=$3 gpu_dir=$4 label=${5:-$root}
    local view line file rc
    [[ -f $manifest ]] || { echo "portable gate: missing $label manifest: $manifest" >&2; return 1; }
    view=$(mktemp -d "${TMPDIR:-/tmp}/portable-view.XXXXXX")
    while IFS= read -r line; do
        [[ -n $line ]] || continue
        file=${line#* }
        file=${file# }
        [[ -n $file && -f $root/$file ]] || continue
        mkdir -p "$view/$(dirname -- "$file")"
        ln -- "$root/$file" "$view/$file" 2>/dev/null || cp -a -- "$root/$file" "$view/$file"
    done < "$manifest"
    portable_check_closure "$view" "$usr_lib" "$gpu_dir" "$label"
    rc=$?
    rm -rf -- "$view"
    return "$rc"
}
