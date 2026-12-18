#!/usr/bin/env bash
# Local transport store for the exact .deb set a successful Containerfile.deck build downloaded.
#
# Security model:
#  - The manifest is derived from the snapshot's Packages indices, which are pinned by SHA-256
#    in upstream-lock.sh and OpenPGP-checked through InRelease. It is never derived from a
#    .deb's own headers.
#  - A .deb is usable only when its SHA-256 is listed in the verified indices; the manifest's
#    name/version/architecture must equal the index stanza.
#  - The store is a transport cache, not a trust anchor: build-portable re-verifies the cached
#    indices on every use, checks the exact file set, every SHA-256, the modes and the absence
#    of symlinks, and refuses on any mismatch. The image then installs with dpkg (no apt
#    network access), so a missing/extra/swapped file cannot silently change the build.
#  - Release builds never use the store (see deb_store_allowed): published bytes always come
#    from the live pinned snapshot.
#
# Layout under $XDG_CACHE_HOME/exmbo/debs/$UBUNTU_SNAPSHOT/:
#   manifest.tsv   0600  sha256 \t package \t version \t arch \t suite \t component \t file
#   pool/*.deb     0600
# The directory is 0700, created atomically (capture in a temp dir, then rename).

DEB_STORE_INDEX_SCRIPT=${DEB_STORE_INDEX_SCRIPT:-$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)/deb-store-index.py}
# The CA stack is installed first from the signed live archive (the digest-pinned base has no CA
# bundle). If the live archive has moved past the snapshot pin, those bytes are not in the
# snapshot indices by design; capture excludes them instead of failing forever.
DEB_STORE_BOOTSTRAP_PACKAGES="ca-certificates openssl libssl3t64"

deb_store_base() {
    local base
    if [[ -n ${EXMBO_DEB_STORE_DIR:-} ]]; then
        base=$EXMBO_DEB_STORE_DIR
    elif [[ -n ${XDG_CACHE_HOME:-} ]]; then
        base=$XDG_CACHE_HOME/exmbo/debs
    elif [[ -n ${HOME:-} ]]; then
        base=$HOME/.cache/exmbo/debs
    else
        return 1
    fi
    exmbo_cache_path_valid "$base" || return 1
    # The store is passed to `podman build --volume src:dst:ro,z`; a comma or colon in the
    # source would be parsed as volume syntax, so refuse those instead of mounting the wrong
    # directory.
    [[ $base != *:* && $base != *,* ]] || return 1
    printf '%s\n' "$base"
}

deb_store_dir() {
    local base
    base=$(deb_store_base) || return 1
    printf '%s/%s\n' "$base" "$UBUNTU_SNAPSHOT"
}

deb_store_allowed() {
    # Release builds (and an explicit online-only snapshot mode) never install from the store:
    # published images must come from the live pinned snapshot, not a local mirror.
    [[ ${EXMBO_DEB_STORE_DISABLE:-0} != 1 ]] || return 1
    [[ ${EXMBO_RELEASE_TAG:-} == '' ]] || return 1
    [[ ${EXMBO_SNAPSHOT_VERIFY:-} != online ]] || return 1
    return 0
}

deb_store_validate() {
    # deb_store_validate <store> <verified-indices-dir> [<Containerfile>]
    local store=$1 indices=$2 required=${3:-} top files mfiles check
    if [[ ! -d $store || -L $store ]]; then
        echo 'deb store: store directory is missing or a symlink' >&2
        return 1
    fi
    if ubuntu_snapshot_path_symlinked "$store"; then
        echo 'deb store: refusing a symlinked store path' >&2
        return 1
    fi
    if [[ $(stat -c %a -- "$store" 2>/dev/null) != 700 ]]; then
        echo 'deb store: store directory is not 0700' >&2
        return 1
    fi
    if [[ -L $store/manifest.tsv || ! -f $store/manifest.tsv ||
          $(stat -c %a -- "$store/manifest.tsv" 2>/dev/null) != 600 ]]; then
        echo 'deb store: manifest.tsv is missing, not regular, or not 0600' >&2
        return 1
    fi
    if [[ -L $store/pool || ! -d $store/pool ||
          $(stat -c %a -- "$store/pool" 2>/dev/null) != 700 ]]; then
        echo 'deb store: pool/ is missing, not a directory, or not 0700' >&2
        return 1
    fi
    mapfile -t top < <(find "$store" -mindepth 1 -maxdepth 1 -printf '%f\n' | LC_ALL=C sort)
    if [[ ${top[*]} != 'manifest.tsv pool' ]]; then
        echo "deb store: unexpected entries at the store root: ${top[*]}" >&2
        return 1
    fi
    mapfile -t files < <(find "$store/pool" -mindepth 1 -maxdepth 1 -printf '%f\n' | LC_ALL=C sort)
    local file
    for file in "${files[@]}"; do
        if [[ -L $store/pool/$file || ! -f $store/pool/$file ||
              $(stat -c %a -- "$store/pool/$file" 2>/dev/null) != 600 ]]; then
            echo "deb store: $file is not a regular 0600 file" >&2
            return 1
        fi
    done
    mapfile -t mfiles < <(awk -F'\t' 'NF == 7 { print $7 }' "$store/manifest.tsv" | LC_ALL=C sort)
    if [[ ${mfiles[*]} != "${files[*]}" ]]; then
        echo 'deb store: pool files and manifest do not match exactly' >&2
        return 1
    fi
    check=$(mktemp "${TMPDIR:-/tmp}/deb-store-check.XXXXXX") || return 1
    awk -F'\t' 'NF == 7 { print $1 "  " $7 }' "$store/manifest.tsv" >"$check"
    if ! ( cd "$store/pool" && sha256sum -c --quiet "$check" ) >/dev/null 2>&1; then
        rm -f "$check"
        echo 'deb store: a .deb does not match the manifest SHA-256' >&2
        return 1
    fi
    rm -f "$check"
    if ! python3 -I "$DEB_STORE_INDEX_SCRIPT" validate --indices "$indices" \
            --suites "$UBUNTU_SNAPSHOT_SUITES" --components "$UBUNTU_SNAPSHOT_COMPONENTS" \
            --manifest "$store/manifest.tsv" ${required:+--required "$required"}; then
        echo 'deb store: the manifest does not match the verified Packages indices' >&2
        return 1
    fi
    return 0
}

deb_store_ready() {
    # Succeeds only when a store exists and fully matches the signature-verified cached indices.
    local dir indices required=
    deb_store_allowed || return 1
    dir=$(deb_store_dir) || return 1
    [[ -d $dir ]] || return 1
    if ! EXMBO_VERIFY_SNAPSHOT_PACKAGES=1 ubuntu_snapshot_cache_verify >/dev/null 2>&1; then
        return 1
    fi
    indices=$(ubuntu_snapshot_cache_dir) || return 1
    [[ -n ${SOURCE:-} && -f $SOURCE/Containerfile.deck ]] && required=$SOURCE/Containerfile.deck
    deb_store_validate "$dir" "$indices" "$required" || return 1
    DEB_STORE_DIR=$dir
    DEB_STORE_MANIFEST_SHA256=$(sha256sum -- "$dir/manifest.tsv" | awk '{print $1}') || return 1
    return 0
}

deb_store_capture() {
    # deb_store_capture <image>: capture /var/cache/apt/archives from a successfully built image.
    # Best effort for callers after a build; returns non-zero on a malformed/incomplete set.
    local image=$1 base dir tmp cid file sha
    base=$(deb_store_base) || { echo 'deb store: unsafe cache path' >&2; return 1; }
    command -v podman >/dev/null 2>&1 || return 1
    if ! podman image exists "$image" 2>/dev/null; then
        echo "deb store: image $image is not present; build it online first" >&2
        return 1
    fi
    if [[ ! -d $base ]]; then
        mkdir -p -- "$base" 2>/dev/null || return 1
    fi
    if ubuntu_snapshot_path_symlinked "$base" || [[ -L $base ]]; then
        echo 'deb store: refusing a symlinked cache path' >&2
        return 1
    fi
    if ! EXMBO_VERIFY_SNAPSHOT_PACKAGES=1 ubuntu_snapshot_cache_verify >/dev/null 2>&1; then
        echo 'deb store: verified Packages indices are not cached; run an online verification first' >&2
        return 1
    fi
    tmp=$(mktemp -d "$base/.capture.XXXXXX") || return 1
    mkdir -p "$tmp/archives" "$tmp/store/pool"
    cid=$(podman create "$image" 2>/dev/null) || {
        rm -rf "$tmp"
        return 1
    }
    if ! podman cp "$cid:/var/cache/apt/archives/." "$tmp/archives/" >/dev/null 2>&1; then
        podman rm -f "$cid" >/dev/null 2>&1 || true
        rm -rf "$tmp"
        echo "deb store: cannot read /var/cache/apt/archives from $image" >&2
        return 1
    fi
    podman rm -f "$cid" >/dev/null 2>&1 || true
    if ! python3 -I "$DEB_STORE_INDEX_SCRIPT" capture \
            --indices "$(ubuntu_snapshot_cache_dir)" \
            --suites "$UBUNTU_SNAPSHOT_SUITES" --components "$UBUNTU_SNAPSHOT_COMPONENTS" \
            --bootstrap "$DEB_STORE_BOOTSTRAP_PACKAGES" \
            --debs "$tmp/archives" --out "$tmp/store/manifest.tsv"; then
        rm -rf "$tmp"
        return 1
    fi
    while IFS=$'\t' read -r sha _ _ _ _ _ file; do
        [[ -n $file ]] || continue
        if ! mv -f -- "$tmp/archives/$file" "$tmp/store/pool/$file" 2>/dev/null; then
            echo "deb store: cannot move $file into the store" >&2
            rm -rf "$tmp"
            return 1
        fi
    done < "$tmp/store/manifest.tsv"
    # Anything left in archives was not accepted by the manifest. The documented live-bootstrap
    # CA packages are allowed to differ (they are installed from the signed live archive before
    # the snapshot switch); any other .deb the indices do not explain refuses the capture.
    local leftover base_name pkg
    for leftover in "$tmp/archives"/*.deb; do
        [[ -e $leftover ]] || continue
        base_name=${leftover##*/}
        pkg=${base_name%%_*}
        if [[ " $DEB_STORE_BOOTSTRAP_PACKAGES " == *" $pkg "* ]]; then
            echo "deb store: excluded live-bootstrap $base_name (not in the snapshot indices)" >&2
            continue
        fi
        echo "deb store: downloaded .deb set contains files the indices do not explain: $base_name" >&2
        rm -rf "$tmp"
        return 1
    done
    chmod 700 "$tmp/store" "$tmp/store/pool" || { rm -rf "$tmp"; return 1; }
    chmod 600 "$tmp/store/manifest.tsv" || { rm -rf "$tmp"; return 1; }
    chmod 600 "$tmp/store/pool"/*.deb 2>/dev/null || true
    dir=$(deb_store_dir) || { rm -rf "$tmp"; return 1; }
    if ! deb_store_validate "$tmp/store" "$(ubuntu_snapshot_cache_dir)" ""; then
        rm -rf "$tmp"
        return 1
    fi
    rm -rf -- "$dir"
    if ! mv -- "$tmp/store" "$dir" 2>/dev/null; then
        rm -rf "$tmp"
        return 1
    fi
    rm -rf -- "$tmp"
    echo "deb store: captured $(wc -l < "$dir/manifest.tsv") verified packages in $dir"
    return 0
}

# Ordinary Ubuntu mirrors tried before the snapshot host. A mirror is only a transport: bytes
# are accepted only when SHA-256 and Size match the verified Packages stanza, so a mirror cannot
# change package identity or content. No redirects are followed (`--max-redirs 0`): the request
# stays on the reviewed host, and a redirect just moves to the next mirror (snapshot last).
DEB_STORE_MIRRORS="https://archive.ubuntu.com/ubuntu https://security.ubuntu.com/ubuntu"

deb_store_seed_fetch() {
    # deb_store_seed_fetch <plan.tsv> <verified-indices-dir> <store-dir>
    # Plan rows: sha256 pkg ver arch suite comp filename poolpath size (tab separated).
    local plan=$1 indices=$2 dest=$3
    local parent tmp sha pkg ver arch suite comp file poolpath size
    local mirror url status rc got actual_sha actual_size reasons
    local -a missing=()
    if [[ ! -f $plan ]]; then
        echo "deb store: seed plan $plan is missing" >&2
        return 1
    fi
    parent=$(dirname -- "$dest")
    if ! mkdir -p -- "$parent" 2>/dev/null || ubuntu_snapshot_path_symlinked "$parent"; then
        echo 'deb store: unsafe seed destination' >&2
        return 1
    fi
    tmp=$(mktemp -d "$parent/.seed.XXXXXX") || return 1
    mkdir -p "$tmp/pool"
    while IFS=$'\t' read -r sha pkg ver arch suite comp file poolpath size; do
        [[ -n $sha ]] || continue
        if [[ ! $sha =~ ^[0-9a-f]{64}$ || ! $file =~ ^[A-Za-z0-9][A-Za-z0-9.+:~%_-]*\.deb$ ||
              ! $size =~ ^[1-9][0-9]*$ ]]; then
            echo "deb store: malformed seed plan row for ${pkg:-?}" >&2
            rm -rf "$tmp"
            return 1
        fi
        got=0
        reasons=
        for mirror in $DEB_STORE_MIRRORS "https://snapshot.ubuntu.com/ubuntu/$UBUNTU_SNAPSHOT"; do
            url=$mirror/$poolpath
            status=$(curl --proto '=https' --tlsv1.2 --max-redirs 0 --max-filesize "$size" \
                --silent --show-error --retry 1 --max-time 120 --write-out '%{http_code}' \
                -o "$tmp/download" "$url")
            rc=$?
            if (( rc == 63 )); then
                reasons+=" $mirror: exceeds the $size-byte index size;"
                continue
            fi
            if (( rc == 47 )); then
                reasons+=" $mirror: redirect refused;"
                continue
            fi
            if (( rc != 0 )); then
                reasons+=" $mirror: curl exit $rc;"
                continue
            fi
            case $status in
            2??) ;;
            3??)
                reasons+=" $mirror: HTTP $status redirect refused;"
                continue
                ;;
            *)
                reasons+=" $mirror: HTTP $status;"
                continue
                ;;
            esac
            actual_size=$(stat -c %s -- "$tmp/download" 2>/dev/null || echo 0)
            if [[ $actual_size != "$size" ]]; then
                reasons+=" $mirror: size $actual_size != $size;"
                continue
            fi
            actual_sha=$(sha256sum -- "$tmp/download" | awk '{print $1}')
            if [[ $actual_sha != "$sha" ]]; then
                echo "deb store: $mirror served $file with a wrong SHA-256; discarded" >&2
                reasons+=" $mirror: SHA-256 mismatch;"
                continue
            fi
            if ! mv -f -- "$tmp/download" "$tmp/pool/$file" 2>/dev/null ||
                ! chmod 600 "$tmp/pool/$file" 2>/dev/null; then
                echo "deb store: cannot store $file" >&2
                rm -rf "$tmp"
                return 1
            fi
            got=1
            break
        done
        if (( ! got )); then
            missing+=("$pkg=$ver ($poolpath):$reasons")
        fi
    done <"$plan"
    rm -f "$tmp/download"
    if (( ${#missing[@]} )); then
        echo 'deb store: no mirror could supply these verified packages:' >&2
        printf '  %s\n' "${missing[@]}" >&2
        rm -rf "$tmp"
        return 1
    fi
    awk -F'\t' 'BEGIN { OFS="\t" } { print $1, $2, $3, $4, $5, $6, $7 }' "$plan" |
        LC_ALL=C sort >"$tmp/manifest.tsv"
    if ! chmod 700 "$tmp" "$tmp/pool" 2>/dev/null || ! chmod 600 "$tmp/manifest.tsv" 2>/dev/null ||
        ! chmod 600 "$tmp/pool"/*.deb 2>/dev/null; then
        echo 'deb store: cannot set seed store modes' >&2
        rm -rf "$tmp"
        return 1
    fi
    local required=
    [[ -n ${SOURCE:-} && -f $SOURCE/Containerfile.deck ]] && required=$SOURCE/Containerfile.deck
    if ! deb_store_validate "$tmp" "$indices" "$required"; then
        echo 'deb store: seeded store failed verification' >&2
        rm -rf "$tmp"
        return 1
    fi
    rm -rf -- "$dest"
    if ! mv -- "$tmp" "$dest" 2>/dev/null; then
        rm -rf "$tmp"
        return 1
    fi
    printf 'deb store: seeded %s packages (%s bytes) in %s\n' \
        "$(wc -l <"$dest/manifest.tsv")" \
        "$(du -sb -- "$dest/pool" | awk '{print $1}')" "$dest"
    return 0
}

deb_store_seed() {
    # Resolve the Containerfile pin closure from the verified cached indices with apt in a
    # throwaway base-image container (no network), then fetch/verify the .debs from mirrors.
    local base dir tmp indices base_image plan_dir
    if [[ ${EXMBO_DEB_STORE_DISABLE:-0} == 1 ]]; then
        echo 'deb store: EXMBO_DEB_STORE_DISABLE=1; not seeding' >&2
        return 1
    fi
    base=$(deb_store_base) || { echo 'deb store: unsafe cache path' >&2; return 1; }
    command -v podman >/dev/null 2>&1 || { echo 'deb store: podman is required to seed' >&2; return 1; }
    command -v xz >/dev/null 2>&1 || { echo 'deb store: xz is required to seed' >&2; return 1; }
    base_image="docker.io/library/ubuntu:24.04@$UBUNTU_24_04_DIGEST"
    if ! podman image exists "$base_image" 2>/dev/null; then
        echo "deb store: pinned base image $base_image is not local" >&2
        return 1
    fi
    if ! EXMBO_VERIFY_SNAPSHOT_PACKAGES=1 ubuntu_snapshot_cache_verify; then
        echo 'deb store: the verified cached indices are required to seed' >&2
        return 1
    fi
    indices=$(ubuntu_snapshot_cache_dir) || return 1
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/deb-seed.XXXXXX") || return 1
    mkdir -p "$tmp/repo"
    local suite comp
    for suite in $UBUNTU_SNAPSHOT_SUITES; do
        for comp in $UBUNTU_SNAPSHOT_COMPONENTS; do
            if ! xz -dc "$indices/$suite.$comp.Packages.xz" >>"$tmp/repo/Packages"; then
                echo "deb store: cannot read verified index $suite/$comp" >&2
                rm -rf "$tmp"
                return 1
            fi
            printf '\n\n' >>"$tmp/repo/Packages"
        done
    done
    if ! python3 -I "$DEB_STORE_INDEX_SCRIPT" specs --required "$SOURCE/Containerfile.deck" \
            >"$tmp/specs"; then
        rm -rf "$tmp"
        return 1
    fi
    # The scratch mount is read-only: the resolver only reads the local repo and the pin list
    # and writes URIs to stdout. The host writes the plan separately with O_EXCL|O_NOFOLLOW.
    if ! podman run --rm --network=none --cap-drop=ALL --security-opt no-new-privileges \
            --security-opt label=disable -v "$tmp:/work:ro" \
            "$base_image" bash -c '
set -e
rm -rf /var/lib/apt/lists/* 2>/dev/null || true
rm -f /etc/apt/apt.conf.d/docker-clean
rm -f /etc/apt/sources.list /etc/apt/sources.list.d/* 2>/dev/null || true
printf "deb [trusted=yes] file:///work/repo ./\n" > /etc/apt/sources.list.d/seed.list
apt-get update -qq -o APT::Sandbox::User=root -o Acquire::AllowInsecureRepositories=true >&2
mapfile -t specs < /work/specs
apt-get install -qq -o APT::Sandbox::User=root --print-uris --no-install-recommends -y --reinstall "${specs[@]}"
' >"$tmp/uris"; then
        echo 'deb store: offline package resolution failed' >&2
        rm -rf "$tmp"
        return 1
    fi
    plan_dir=$(mktemp -d "$tmp/plan.XXXXXX") || {
        rm -rf "$tmp"
        return 1
    }
    if ! python3 -I "$DEB_STORE_INDEX_SCRIPT" plan --indices "$indices" \
            --suites "$UBUNTU_SNAPSHOT_SUITES" --components "$UBUNTU_SNAPSHOT_COMPONENTS" \
            --uris "$tmp/uris" --out "$plan_dir/plan"; then
        rm -rf "$tmp"
        return 1
    fi
    dir=$(deb_store_dir) || { rm -rf "$tmp"; return 1; }
    if ! deb_store_seed_fetch "$plan_dir/plan" "$indices" "$dir"; then
        rm -rf "$tmp"
        return 1
    fi
    rm -rf "$tmp"
    return 0
}
