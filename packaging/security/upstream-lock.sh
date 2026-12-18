# Reviewed upstream lock for the Linux/Deck portable build and release CI.
#
# Update rules:
#  - Change a value only after verifying it against an authenticated upstream reference
#    (registry digest, signed tag/commit, or GitHub release metadata) and recording the
#    verification in the review notes.
#  - A `.sha256` served from the same origin as an artifact is not proof of authenticity.
#    It is only a transport/corruption check unless a separate signed channel is used.
#  - Never add a blank/placeholder digest. Callers fail closed when a digest is absent.
#
# Verified 2026-12-02 from upstream HTTPS:
#  - Docker Hub manifest digests for ubuntu:24.04 and rust:1-bookworm.
#  - GitHub git tags/commits via `git ls-remote` for SDL, robin-map, Vulkan-Headers,
#    Zydis, miniupnpc, VMA and the GitHub Actions releases.
#  - GitHub release API metadata for appimagetool 1.9.1 and a local download/SHA-256 check.
#  - static.rust-lang.org archive rustup-init 1.29.3 and its published SHA-256.
#  - apt.llvm.org signing key SHA-256 and OpenPGP fingerprint.

# Base images (immutable manifest digests, not floating tags).
UBUNTU_24_04_DIGEST="sha256:562111b88caa79c71391c0c4d3c2114a7d5c35915c20561fd893cb1e07929e6b"
# Ubuntu apt snapshot. MUST be a past snapshot ID: snapshot.ubuntu.com silently clamps a
# future/unknown ID to the latest archive, which is not reproducible. 20261202T231506Z is the
# earliest second of a verified past archive state that carries the noble-security libssl3
# 3.0.13-0ubuntu3.18 security revision (CVE-2026-107493/-107496/-121482/-84786). The previous
# 20261202T170000Z pin carried 3.0.13-0ubuntu3.17 and is kept in the review notes, not here.
UBUNTU_SNAPSHOT="20261202T231506Z"
UBUNTU_SNAPSHOT_SUITES="noble noble-updates noble-backports noble-security"
UBUNTU_SNAPSHOT_COMPONENTS="main universe restricted multiverse"
# Hard transfer caps: an InRelease is a few hundred KB, a compressed Packages index tens of MB.
# Anything larger is refused (no cache fallback), so a hostile/compromised host cannot fill TMPDIR.
UBUNTU_SNAPSHOT_MAX_INRELEASE_BYTES=$((16 * 1024 * 1024))
UBUNTU_SNAPSHOT_MAX_PACKAGES_BYTES=$((512 * 1024 * 1024))
# Signed index hashes served by snapshot.ubuntu.com/ubuntu/$UBUNTU_SNAPSHOT. The InRelease files
# are the root of trust (they contain the Packages hashes); the Packages.xz values are recorded
# for independent verification. Both sets are checked against the live snapshot by
# `build-portable.sh --check`, so a clamped or drifted snapshot fails closed. The verified cache
# is consulted only after a DNS/connect/timeout or HTTP 429/5xx failure, and only when the build
# image is already local and current; it never accepts drift or a bad signature, and it does not
# cover the container's own apt fetch (see `ubuntu_snapshot_verify` below).
UBUNTU_SNAPSHOT_INRELEASE_NOBLE_SHA256="cdb2f31d809f589719a53c6ad15f255b27569c4059542ada282aaa21b8e164b0"
UBUNTU_SNAPSHOT_INRELEASE_NOBLE_UPDATES_SHA256="4aa2de1b3e7d0a78aa11c325374bc6b8c9451ec195c13be2dfa2704f7cddc680"
UBUNTU_SNAPSHOT_INRELEASE_NOBLE_BACKPORTS_SHA256="4a44c43aa031a08be981c559c5f5754c17a027383e0efd4b14125553240ab19b"
UBUNTU_SNAPSHOT_INRELEASE_NOBLE_SECURITY_SHA256="616e20f7c309fb789c42d0fbd3c54bb981092415912b0b9cf03a58eb94af0deb"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_MAIN_SHA256="2a6a199e1031a5c279cb346646d594993f35b1c03dd4a82aaa0323980dd92451"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_UNIVERSE_SHA256="ba9057fa1b91438cc8a1d26808d00c85389fe101d0c1496254df97236405599a"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_RESTRICTED_SHA256="aa3f9520f4e46cdcd610c7f0ce9450cda430f20085b028845e95122e9d61680c"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_MULTIVERSE_SHA256="8080460fe0864ab72bfc2a6d52e76d8c82d55f2cc2188a12f83d6fbe3e1750ea"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_UPDATES_MAIN_SHA256="461f6f837e98aeea35967a62bc5128f0cb02e642d197bf2e3e79cd7e55f88c9b"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_UPDATES_UNIVERSE_SHA256="153ef0431e56e1ab668c9c67aca40a43e8f961737d87a1a15d513df70de353f7"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_UPDATES_RESTRICTED_SHA256="ca344fb68fe35b59b8cf0003e8502832a06fa9d6b108e5d054d12d89758394aa"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_UPDATES_MULTIVERSE_SHA256="8d6d80a4000d4697a079107005daed8f682f17bf44d14ca6ea10a806ac889420"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_BACKPORTS_MAIN_SHA256="b962c8d83acab25c27b3367cf94b8566d0da28bdf696eb324c263836d9e41a94"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_BACKPORTS_UNIVERSE_SHA256="920ee60cc7fe0ffd9e29ae6421f16a7748cf984d7015b320ecb42556757875c5"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_BACKPORTS_RESTRICTED_SHA256="0040f94d11d0039505328a90b2ff48968db873e9e7967307631bf40ef5679275"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_BACKPORTS_MULTIVERSE_SHA256="e224a0da236577f82600151bef134d7ddb3eebd0fed8f4574f65dc7e88e0bf2d"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_SECURITY_MAIN_SHA256="db3c4da2964f92fb627f231e1b7b208c790a7488e3f6563a36d179e0d7383f48"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_SECURITY_UNIVERSE_SHA256="c965537a670aea170ba74ed0f9bed32bfa2d19b927b27c1e6a4dca53149cd645"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_SECURITY_RESTRICTED_SHA256="36e7970d1e021c0eef1661f9c8b249c22f0aa5abb3a5f435869679a837329352"
UBUNTU_SNAPSHOT_PACKAGES_NOBLE_SECURITY_MULTIVERSE_SHA256="4d5890c6031dc12c53750ddb242faecec15043671407ca089a238efa6d0c9ff7"
RUST_BOOKWORM_DIGEST="sha256:49b7b30d7c9511319995d1d5f6ad7a1859588064d6d8cb67dac487c548d71d86"

# Rust bootstrap. Toolchain selection remains rust-toolchain.toml (1.99.1); rustup fetches
# the toolchain manifest from static.rust-lang.org over HTTPS (residual trust documented).
RUSTUP_VERSION="1.29.3"
RUSTUP_INIT_URL="https://static.rust-lang.org/rustup/archive/${RUSTUP_VERSION}/x86_64-unknown-linux-gnu/rustup-init"
RUSTUP_INIT_SHA256="b1c8cb14e30889e7e2999e6b69e62d9e9b9ffc0f4df8180564d306d9680e6c55"

# AppImage tooling. Do not use the mutable "continuous" release.
APPIMAGETOOL_VERSION="1.9.1"
APPIMAGETOOL_URL="https://github.com/AppImage/appimagetool/releases/download/${APPIMAGETOOL_VERSION}/appimagetool-x86_64.AppImage"
APPIMAGETOOL_SHA256="ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0"

# Type-2 AppImage runtime embedded by appimagetool. appimagetool would otherwise download the
# mutable "continuous" runtime from type2-runtime; always pass this verified file with
# --runtime-file. Verified 2026-12-02 from the stable 20251108 GitHub release.
TYPE2_RUNTIME_VERSION="20251108"
TYPE2_RUNTIME_URL="https://github.com/AppImage/type2-runtime/releases/download/${TYPE2_RUNTIME_VERSION}/runtime-x86_64"
TYPE2_RUNTIME_SHA256="2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d"

# LLVM apt repository signing key. The repository must be served over HTTPS; the key is
# imported only after both the SHA-256 and the fingerprint match.
LLVM_KEY_URL="https://apt.llvm.org/llvm-snapshot.gpg.key"
LLVM_KEY_SHA256="8b2a587ffd672c4687e7581dad4b2f6c1bb2ad6b480cd9771ba2ff48e0b8c75d"
LLVM_KEY_FINGERPRINT="6084F3CF814B57C1CF12EFD515CF4D18AF4F7421"

# Full commit SHAs (not tags/branches). Tags are recorded only for review.
SDL_TAG="release-3.4.20"
SDL_COMMIT="f00dc919ca35b9756316e86c4777392de442f9b2"
SDL_URL="https://github.com/libsdl-org/SDL"

ROBIN_MAP_TAG="v1.4.0"
ROBIN_MAP_COMMIT="4ec1bf19c6a96125ea22062f38c2cf5b958e448e"
ROBIN_MAP_URL="https://github.com/Tessil/robin-map"

VULKAN_HEADERS_TAG="vulkan-sdk-1.4.357.0"
VULKAN_HEADERS_COMMIT="e3b1eec08173d6b825cd3ac88c885a63b621504a"
VULKAN_HEADERS_URL="https://github.com/KhronosGroup/Vulkan-Headers"

ZYDIS_TAG="v4.1.1"
ZYDIS_COMMIT="a2278f1d254e492f6a6b39f6cb5d1f5d515659dc"
ZYDIS_URL="https://github.com/zyantific/zydis"

MINIUPNPC_TAG="miniupnpc_2_3_5"
MINIUPNPC_COMMIT="e1db7c47295d38b2b416c892779dae9afa434016"
MINIUPNPC_URL="https://github.com/miniupnp/miniupnp"

VMA_TAG="v3.1.0"
VMA_COMMIT="009ecd192c1289c7529bff248a16cfe896254816"
VMA_HEADER_URL="https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/${VMA_COMMIT}/include/vk_mem_alloc.h"
VMA_HEADER_SHA256="f063056705f2cd0ddd8d9da034f673b09814ca96aa45a958e9e687bf9f3fed15"

# GitHub Actions, pinned to full commits (the floating v4 refs are not used).
ACTION_CHECKOUT_COMMIT="11bd71901bbe5b1630ceea73d27597364c9af683" # v4.2.2
ACTION_UPLOAD_ARTIFACT_COMMIT="ea165f8d65b6e75b540449e92b4886f43607fa02" # v4.6.2
ACTION_DOWNLOAD_ARTIFACT_COMMIT="d3f86a106a0bac45b974a628896c90dbdf5c8093" # v4

ubuntu_snapshot_key() {
    # ubuntu_snapshot_key <INRELEASE|PACKAGES> <suite> [component]
    local kind=$1 suite=$2 comp=${3:-}
    local key="UBUNTU_SNAPSHOT_${kind}_$(printf '%s' "$suite" | tr 'a-z-' 'A-Z_')"
    [[ -n $comp ]] && key+="_$(printf '%s' "$comp" | tr 'a-z-' 'A-Z_')"
    printf '%s_SHA256' "$key"
}

ubuntu_snapshot_index_lines() {
    # Deterministic "suite kind name sha256" lines for labels and diagnostics.
    local kind=$1 suite comp key
    for suite in $UBUNTU_SNAPSHOT_SUITES; do
        if [[ $kind == INRELEASE ]]; then
            key=$(ubuntu_snapshot_key INRELEASE "$suite")
            printf '%s INRELEASE InRelease %s\n' "$suite" "${!key:-missing}"
        else
            for comp in $UBUNTU_SNAPSHOT_COMPONENTS; do
                key=$(ubuntu_snapshot_key PACKAGES "$suite" "$comp")
                printf '%s PACKAGES %s %s\n' "$suite" "$comp" "${!key:-missing}"
            done
        fi
    done
}

ubuntu_snapshot_inrelease_digest() {
    ubuntu_snapshot_index_lines INRELEASE | sha256sum | awk '{print $1}'
}

ubuntu_snapshot_packages_digest() {
    ubuntu_snapshot_index_lines PACKAGES | sha256sum | awk '{print $1}'
}

ubuntu_snapshot_validate() {
    # Offline checks: format, not in the future, and every recorded hash present/well-formed.
    local ts=${UBUNTU_SNAPSHOT:-} epoch now kind suite comp key value
    if [[ ! $ts =~ ^([0-9]{4})([0-9]{2})([0-9]{2})T([0-9]{2})([0-9]{2})([0-9]{2})Z$ ]]; then
        echo "upstream lock: invalid Ubuntu snapshot ID: ${ts:-<empty>}" >&2
        return 1
    fi
    epoch=$(date -u -d "${BASH_REMATCH[1]}-${BASH_REMATCH[2]}-${BASH_REMATCH[3]} ${BASH_REMATCH[4]}:${BASH_REMATCH[5]}:${BASH_REMATCH[6]}" +%s) || {
        echo "upstream lock: unparsable Ubuntu snapshot ID: $ts" >&2
        return 1
    }
    now=$(date -u +%s)
    if (( epoch > now )); then
        echo "upstream lock: refusing future Ubuntu snapshot $ts (snapshot.ubuntu.com clamps it to the latest archive)" >&2
        return 1
    fi
    for kind in INRELEASE PACKAGES; do
        while IFS=' ' read -r suite _ comp value; do
            [[ $value =~ ^[0-9a-f]{64}$ ]] || {
                echo "upstream lock: missing/invalid $kind hash for $suite ${comp:-InRelease}" >&2
                return 1
            }
        done < <(ubuntu_snapshot_index_lines "$kind")
    done
    return 0
}

ubuntu_snapshot_fetch_hash() {
    # ubuntu_snapshot_fetch_hash <url>
    curl --proto '=https' --proto-redir '=https' --tlsv1.2 --fail --silent --show-error \
        --location --retry 2 --max-time 60 "$1" | sha256sum | awk '{print $1}'
}

# The verified-index cache is a FALLBACK for a snapshot.ubuntu.com transport outage, not a
# replacement for the live check. Every normal run downloads and verifies the four InRelease
# files first. Only a DNS/connect/timeout failure or an HTTP 429/5xx reply may fall back; a
# downloaded file with a hash mismatch or a bad signature, or any other HTTP status, refuses
# immediately and never consults the cache.
#
# The fallback is additionally gated on the build image already being local and current
# (build-portable.sh exports EXMBO_SNAPSHOT_IMAGE_ID after its own image_is_current check; the
# lock re-inspects that image and re-checks the full label set): a (re)build would apt-fetch
# from the same snapshot host, so accepting a preflight pass would only hide the outage. The
# cache holds the four InRelease files (plus Packages.xz when EXMBO_VERIFY_SNAPSHOT_PACKAGES=1);
# it never holds apt packages and does not feed the build. Redirects are refused and every
# download has a hard size cap; neither is treated as a transport outage.
#
# Cache bytes are re-verified exactly like downloaded ones (pinned SHA-256 per suite plus gpgv
# with the archive keyring when available), so a tampered cache cannot prove anything. The
# cache base must be absolute with no `..`/newline component and no symlink below it; the
# snapshot directory must be 0700 on read and every cached file 0600 on read.
#
# The local image label `org.exmbo.ubuntu-index-sha256` is deliberately NOT accepted as proof:
# build-portable.sh sets it from ubuntu_snapshot_inrelease_digest, a pure function of these
# pinned values, so it shows nothing about a verified fetch.
UBUNTU_SNAPSHOT_FETCH_REASON=

exmbo_cache_path_valid() {
    # exmbo_cache_path_valid <path>: absolute, no newline/CR, no `..` component. Used for
    # every user-cache location so a bad XDG_CACHE_HOME/EXMBO_*_DIR cannot redirect writes
    # inside a tree the build later packages.
    local base=$1 rest comp
    [[ $base == /* && $base != *$'\n'* && $base != *$'\r'* ]] || return 1
    rest=${base#/}
    while [[ -n $rest ]]; do
        comp=${rest%%/*}
        if [[ $rest == */* ]]; then rest=${rest#*/}; else rest=; fi
        [[ -n $comp ]] || continue
        [[ $comp != .. ]] || return 1
    done
    return 0
}

ubuntu_snapshot_cache_base() {
    # Prints the validated cache base or fails.
    local base
    if [[ -n ${EXMBO_SNAPSHOT_CACHE_DIR:-} ]]; then
        base=$EXMBO_SNAPSHOT_CACHE_DIR
    elif [[ -n ${XDG_CACHE_HOME:-} ]]; then
        base=$XDG_CACHE_HOME/exmbo/ubuntu-snapshot
    elif [[ -n ${HOME:-} ]]; then
        base=$HOME/.cache/exmbo/ubuntu-snapshot
    else
        return 1
    fi
    exmbo_cache_path_valid "$base" || return 1
    printf '%s\n' "$base"
}

ubuntu_snapshot_path_symlinked() {
    # ubuntu_snapshot_path_symlinked <absolute-path>: true when any existing component,
    # starting at the root, is a symlink.
    local rest=${1#/} cur= comp
    [[ $1 == /* ]] || return 0
    while [[ -n $rest ]]; do
        comp=${rest%%/*}
        if [[ $rest == */* ]]; then rest=${rest#*/}; else rest=; fi
        [[ -n $comp ]] || continue
        cur+=/$comp
        if [[ -L $cur ]]; then
            return 0
        fi
    done
    return 1
}

ubuntu_snapshot_cache_dir() {
    local base
    base=$(ubuntu_snapshot_cache_base) || return 1
    printf '%s/%s\n' "$base" "$UBUNTU_SNAPSHOT"
}

ubuntu_snapshot_cache_put() {
    # ubuntu_snapshot_cache_put <source> <destination>: atomic, owner-only, symlink-free.
    local src=$1 dst=$2 dir tmp
    dir=$(dirname -- "$dst")
    if [[ -L $dst ]] || ubuntu_snapshot_path_symlinked "$dir"; then
        echo 'upstream lock: refusing a symlink in the snapshot cache' >&2
        return 1
    fi
    tmp=$(mktemp "$dir/.snapshot.XXXXXX") || return 1
    if ! cat -- "$src" >"$tmp" 2>/dev/null; then
        rm -f -- "$tmp"
        return 1
    fi
    if ! chmod 600 "$tmp" 2>/dev/null || ! mv -f -- "$tmp" "$dst" 2>/dev/null; then
        rm -f -- "$tmp"
        return 1
    fi
    return 0
}

ubuntu_snapshot_cache_store() {
    # ubuntu_snapshot_cache_store <verified-directory>: best effort; the online path already
    # succeeded. Never store anything that was not verified.
    local src=$1 base dir suite comp
    base=$(ubuntu_snapshot_cache_base) || {
        echo 'upstream lock: refusing an unsafe snapshot cache path; continuing without it' >&2
        return 0
    }
    dir=$base/$UBUNTU_SNAPSHOT
    if ubuntu_snapshot_path_symlinked "$base"; then
        echo 'upstream lock: refusing a symlinked snapshot cache path; continuing without it' >&2
        return 0
    fi
    if ! mkdir -p -- "$dir" 2>/dev/null || ubuntu_snapshot_path_symlinked "$dir"; then
        echo 'upstream lock: cannot create the snapshot cache directory; continuing without it' >&2
        return 0
    fi
    if ! chmod 700 "$dir" 2>/dev/null; then
        echo 'upstream lock: cannot restrict the snapshot cache directory; continuing without it' >&2
        return 0
    fi
    for suite in $UBUNTU_SNAPSHOT_SUITES; do
        if ! ubuntu_snapshot_cache_put "$src/$suite.InRelease" "$dir/$suite.InRelease"; then
            echo 'upstream lock: cannot write the snapshot cache; continuing without it' >&2
            return 0
        fi
    done
    if [[ ${EXMBO_VERIFY_SNAPSHOT_PACKAGES:-0} == 1 ]]; then
        for suite in $UBUNTU_SNAPSHOT_SUITES; do
            for comp in $UBUNTU_SNAPSHOT_COMPONENTS; do
                if ! ubuntu_snapshot_cache_put "$src/$suite.$comp.Packages.xz" \
                        "$dir/$suite.$comp.Packages.xz"; then
                    echo 'upstream lock: cannot write the snapshot cache; continuing without it' >&2
                    return 0
                fi
            done
        done
    fi
    echo 'upstream lock: stored the verified snapshot indices in the user cache'
    return 0
}

ubuntu_snapshot_check_signatures() {
    # Pinned hashes are the hard requirement; this adds the archive OpenPGP check when a
    # keyring is available (explicit EXMBO_UBUNTU_KEYRING, the build image, or the host).
    local dir=$1 suite keyring=${EXMBO_UBUNTU_KEYRING:-} keyring_tmp= image
    if [[ -z $keyring ]]; then
        image=${DECK_IMAGE:-${IMAGE:-localhost/exmbo-deck:24.04}}
        if command -v podman >/dev/null 2>&1 && podman image exists "$image" 2>/dev/null; then
            keyring_tmp=$(mktemp "${TMPDIR:-/tmp}/ubuntu-keyring.XXXXXX") || return 1
            if podman run --rm "$image" cat /usr/share/keyrings/ubuntu-archive-keyring.gpg >"$keyring_tmp" 2>/dev/null; then
                keyring=$keyring_tmp
            else
                rm -f "$keyring_tmp"
                keyring_tmp=
            fi
        fi
    fi
    if [[ -z $keyring && -f /usr/share/keyrings/ubuntu-archive-keyring.gpg ]]; then
        keyring=/usr/share/keyrings/ubuntu-archive-keyring.gpg
    fi
    if [[ -n $keyring ]] && command -v gpgv >/dev/null 2>&1; then
        for suite in $UBUNTU_SNAPSHOT_SUITES; do
            if ! gpgv --keyring "$keyring" "$dir/$suite.InRelease" >/dev/null 2>&1; then
                echo "upstream lock: $suite/InRelease OpenPGP signature failed for $UBUNTU_SNAPSHOT" >&2
                [[ -n $keyring_tmp ]] && rm -f "$keyring_tmp"
                return 1
            fi
        done
        echo "upstream lock: 4 InRelease signatures verified with the archive keyring"
    else
        echo 'upstream lock: gpgv or archive keyring unavailable; relying on the pinned InRelease hashes' >&2
    fi
    [[ -n $keyring_tmp ]] && rm -f "$keyring_tmp"
    return 0
}

ubuntu_snapshot_check_files() {
    # ubuntu_snapshot_check_files <directory>: the pinned-hash (and signature) check shared by
    # the online download and the cache. No mode checks here: they are cache-specific.
    local dir=$1 suite comp key expected actual file
    for suite in $UBUNTU_SNAPSHOT_SUITES; do
        file=$dir/$suite.InRelease
        if [[ -L $file || ! -f $file ]]; then
            echo "upstream lock: $suite/InRelease missing or not a regular file for $UBUNTU_SNAPSHOT" >&2
            return 1
        fi
        key=$(ubuntu_snapshot_key INRELEASE "$suite")
        expected=${!key:-}
        actual=$(sha256sum -- "$file" | awk '{print $1}') || return 1
        if [[ $actual != "$expected" ]]; then
            echo "upstream lock: $suite/InRelease drift for $UBUNTU_SNAPSHOT (got $actual, want $expected)" >&2
            return 1
        fi
    done
    ubuntu_snapshot_check_signatures "$dir" || return 1
    if [[ ${EXMBO_VERIFY_SNAPSHOT_PACKAGES:-0} == 1 ]]; then
        for suite in $UBUNTU_SNAPSHOT_SUITES; do
            for comp in $UBUNTU_SNAPSHOT_COMPONENTS; do
                file=$dir/$suite.$comp.Packages.xz
                if [[ -L $file || ! -f $file ]]; then
                    echo "upstream lock: $suite/$comp/Packages.xz missing or not a regular file for $UBUNTU_SNAPSHOT" >&2
                    return 1
                fi
                key=$(ubuntu_snapshot_key PACKAGES "$suite" "$comp")
                expected=${!key:-}
                actual=$(sha256sum -- "$file" | awk '{print $1}') || return 1
                if [[ $actual != "$expected" ]]; then
                    echo "upstream lock: $suite/$comp/Packages.xz drift for $UBUNTU_SNAPSHOT (got $actual, want $expected)" >&2
                    return 1
                fi
            done
        done
    fi
    return 0
}

ubuntu_snapshot_curl_get() {
    # ubuntu_snapshot_curl_get <url> <output> <max-bytes>:
    #   0 success (HTTP 2xx)
    #   2 transport outage (DNS/connect/timeout, HTTP 429 or 5xx): cache fallback may apply
    #   1 anything else (4xx, any redirect, size cap, TLS/recv errors): hard failure, no fallback
    local url=$1 out=$2 max=$3 status rc
    # No redirects: a 3xx must fail, because "verified online" then still means the pinned host.
    status=$(curl --proto '=https' --tlsv1.2 --max-redirs 0 --max-filesize "$max" \
        --silent --show-error --retry 2 --max-time 60 --write-out '%{http_code}' \
        -o "$out" "$url")
    rc=$?
    if (( rc != 0 )); then
        case $rc in
        5|6|7|28)
            UBUNTU_SNAPSHOT_FETCH_REASON="curl exit $rc, DNS/connect/timeout"
            return 2
            ;;
        63)
            UBUNTU_SNAPSHOT_FETCH_REASON="size cap exceeded (${max} bytes)"
            return 1
            ;;
        47)
            UBUNTU_SNAPSHOT_FETCH_REASON="HTTP redirect refused"
            return 1
            ;;
        esac
        UBUNTU_SNAPSHOT_FETCH_REASON="curl exit $rc (no cache fallback)"
        return 1
    fi
    case $status in
    2??) return 0 ;;
    429|5??)
        UBUNTU_SNAPSHOT_FETCH_REASON="HTTP $status"
        return 2
        ;;
    3??)
        UBUNTU_SNAPSHOT_FETCH_REASON="HTTP $status redirect refused"
        return 1
        ;;
    *)
        UBUNTU_SNAPSHOT_FETCH_REASON="HTTP ${status:-unknown}"
        return 1
        ;;
    esac
}

ubuntu_snapshot_fetch() {
    # ubuntu_snapshot_fetch <directory>: download the pinned indices for the online path.
    # Returns 0 (verified inputs available), 2 (transport outage) or 1 (hard failure).
    local dir=$1 base="https://snapshot.ubuntu.com/ubuntu/$UBUNTU_SNAPSHOT" suite comp rc
    for suite in $UBUNTU_SNAPSHOT_SUITES; do
        ubuntu_snapshot_curl_get "$base/dists/$suite/InRelease" "$dir/$suite.InRelease" \
            "$UBUNTU_SNAPSHOT_MAX_INRELEASE_BYTES"
        rc=$?
        if (( rc != 0 )); then
            if (( rc == 2 )); then
                echo "upstream lock: snapshot.ubuntu.com unavailable ($UBUNTU_SNAPSHOT_FETCH_REASON) fetching $suite/InRelease" >&2
            else
                echo "upstream lock: cannot fetch $suite/InRelease for snapshot $UBUNTU_SNAPSHOT ($UBUNTU_SNAPSHOT_FETCH_REASON)" >&2
            fi
            return "$rc"
        fi
    done
    if [[ ${EXMBO_VERIFY_SNAPSHOT_PACKAGES:-0} == 1 ]]; then
        for suite in $UBUNTU_SNAPSHOT_SUITES; do
            for comp in $UBUNTU_SNAPSHOT_COMPONENTS; do
                ubuntu_snapshot_curl_get "$base/dists/$suite/$comp/binary-amd64/Packages.xz" \
                    "$dir/$suite.$comp.Packages.xz" "$UBUNTU_SNAPSHOT_MAX_PACKAGES_BYTES"
                rc=$?
                if (( rc != 0 )); then
                    if (( rc == 2 )); then
                        echo "upstream lock: snapshot.ubuntu.com unavailable ($UBUNTU_SNAPSHOT_FETCH_REASON) fetching $suite/$comp/Packages.xz" >&2
                    else
                        echo "upstream lock: cannot fetch $suite/$comp/Packages.xz for snapshot $UBUNTU_SNAPSHOT ($UBUNTU_SNAPSHOT_FETCH_REASON)" >&2
                    fi
                    return "$rc"
                fi
            done
        done
    fi
    return 0
}

ubuntu_snapshot_cache_file_ok() {
    # Read-side hardening: a cached file must be a regular 0600 file, not a symlink.
    local file=$1
    if [[ -L $file || ! -f $file ]]; then
        echo 'upstream lock: refusing a missing or non-regular snapshot cache file' >&2
        return 1
    fi
    if [[ $(stat -c %a -- "$file" 2>/dev/null) != 600 ]]; then
        echo 'upstream lock: refusing a snapshot cache file that is not 0600' >&2
        return 1
    fi
    return 0
}

ubuntu_snapshot_cache_verify() {
    # Returns 0 only when the cached files verify exactly as downloaded ones would.
    local dir base suite comp
    base=$(ubuntu_snapshot_cache_base) || {
        echo 'upstream lock: refusing an unsafe snapshot cache path' >&2
        return 1
    }
    dir=$base/$UBUNTU_SNAPSHOT
    if [[ ! -d $dir || -L $dir ]]; then
        return 1
    fi
    if ubuntu_snapshot_path_symlinked "$dir"; then
        echo 'upstream lock: refusing a symlinked snapshot cache path' >&2
        return 1
    fi
    if [[ $(stat -c %a -- "$dir" 2>/dev/null) != 700 ]]; then
        echo 'upstream lock: refusing a snapshot cache directory that is not 0700' >&2
        return 1
    fi
    for suite in $UBUNTU_SNAPSHOT_SUITES; do
        ubuntu_snapshot_cache_file_ok "$dir/$suite.InRelease" || return 1
    done
    if [[ ${EXMBO_VERIFY_SNAPSHOT_PACKAGES:-0} == 1 ]]; then
        local name expected=
        for suite in $UBUNTU_SNAPSHOT_SUITES; do
            for comp in $UBUNTU_SNAPSHOT_COMPONENTS; do
                ubuntu_snapshot_cache_file_ok "$dir/$suite.$comp.Packages.xz" || return 1
                expected+=" $suite.$comp.Packages.xz"
            done
        done
        # An unpinned `*.Packages*` file in the cache must not be parsed as trusted metadata.
        while IFS= read -r name; do
            [[ $name == *.Packages* ]] || continue
            if [[ " $expected " != *" $name "* ]]; then
                echo "upstream lock: refusing unexpected cached index file $name" >&2
                return 1
            fi
        done < <(find "$dir" -mindepth 1 -maxdepth 1 -printf '%f\n')
    fi
    if ! ubuntu_snapshot_check_files "$dir"; then
        echo 'upstream lock: the cached snapshot indices did not verify' >&2
        return 1
    fi
    return 0
}

ubuntu_snapshot_expected_image_labels() {
    # The full label set build-portable.sh's image_is_current compares, derived from this source
    # tree. Fails when SOURCE is not a usable checkout.
    local root=${SOURCE:-}
    [[ -n $root && -f $root/Containerfile.deck && -f $root/.containerignore &&
       -f $root/packaging/deck/protobuf-config.cmake ]] || return 1
    printf '%s|%s|%s|%s|%s|%s|%s\n' \
        "$(sha256sum -- "$root/Containerfile.deck" | awk '{print $1}')" \
        "$(sha256sum -- "$root/packaging/security/upstream-lock.sh" | awk '{print $1}')" \
        "$UBUNTU_24_04_DIGEST" \
        "$(sha256sum -- "$root/.containerignore" | awk '{print $1}')" \
        "$(sha256sum -- "$root/packaging/deck/protobuf-config.cmake" | awk '{print $1}')" \
        "$UBUNTU_SNAPSHOT" \
        "$(ubuntu_snapshot_inrelease_digest)"
}

ubuntu_snapshot_image_reusable() {
    # Exact fallback gate: build-portable.sh exports EXMBO_SNAPSHOT_IMAGE_ID with the image it
    # decided to reuse (after its own image_is_current check). This re-inspects that same image
    # and requires its ID plus every image_is_current label to still match this source tree and
    # lock, so a user-set value alone cannot vouch for a stale image. A (re)build would apt-fetch
    # from the same host, so it must not take the fallback.
    local image=${IMAGE:-${DECK_IMAGE:-localhost/exmbo-deck:24.04}} image_id=${EXMBO_SNAPSHOT_IMAGE_ID:-}
    local expected row id cf lock base ci pb snap index
    [[ ${EXMBO_REBUILD_IMAGE:-0} != 1 ]] || return 1
    [[ $image_id =~ ^(sha256:)?[0-9a-f]{12,64}$ ]] || return 1
    command -v podman >/dev/null 2>&1 || return 1
    podman image exists "$image" 2>/dev/null || return 1
    expected=$(ubuntu_snapshot_expected_image_labels) || return 1
    row=$(podman image inspect --format '{{.Id}}|{{ index .Labels "org.exmbo.containerfile-sha" }}|{{ index .Labels "org.exmbo.upstream-lock-sha" }}|{{ index .Labels "org.exmbo.base-image-digest" }}|{{ index .Labels "org.exmbo.containerignore-sha" }}|{{ index .Labels "org.exmbo.protobuf-config-sha" }}|{{ index .Labels "org.exmbo.ubuntu-snapshot" }}|{{ index .Labels "org.exmbo.ubuntu-index-sha256" }}' "$image" 2>/dev/null) || return 1
    IFS='|' read -r id cf lock base ci pb snap index <<<"$row"
    id=${id#sha256:}
    image_id=${image_id#sha256:}
    [[ $id == "$image_id" ]] || return 1
    [[ "$cf|$lock|$base|$ci|$pb|$snap|$index" == "$expected" ]]
}

ubuntu_snapshot_verify() {
    # Online first. A transport outage (2) may fall back to the verified cache only when the
    # build image is already local/current and EXMBO_SNAPSHOT_VERIFY=online is not set. Hash or
    # signature mismatches (1) always refuse and never consult the cache.
    ubuntu_snapshot_validate || return 1
    local mode=${EXMBO_SNAPSHOT_VERIFY:-} tmp rc reason
    case $mode in
    ''|online) ;;
    *)
        echo "upstream lock: invalid EXMBO_SNAPSHOT_VERIFY '$mode' (use online to disable the cache fallback)" >&2
        return 1
        ;;
    esac
    command -v curl >/dev/null 2>&1 || { echo 'upstream lock: curl is required to verify the Ubuntu snapshot' >&2; return 1; }
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/ubuntu-snapshot.XXXXXX") || return 1
    if ubuntu_snapshot_fetch "$tmp"; then
        if ! ubuntu_snapshot_check_files "$tmp"; then
            # The live snapshot answered but the bytes do not match the pins (or the signature
            # is bad). This is drift/compromise, not an outage: refuse, never use the cache.
            rm -rf "$tmp"
            echo 'upstream lock: the live snapshot did not match the pinned indices; refusing (no cache fallback)' >&2
            return 1
        fi
        ubuntu_snapshot_cache_store "$tmp"
        rm -rf "$tmp"
        echo "upstream lock: Ubuntu snapshot $UBUNTU_SNAPSHOT verified online (4 InRelease, index $(ubuntu_snapshot_inrelease_digest))"
        return 0
    else
        rc=$?
    fi
    reason=$UBUNTU_SNAPSHOT_FETCH_REASON
    rm -rf "$tmp"
    if (( rc != 2 )); then
        return 1
    fi
    if [[ $mode == online ]]; then
        echo "upstream lock: snapshot.ubuntu.com unavailable ($reason); EXMBO_SNAPSHOT_VERIFY=online forbids the cache fallback, refusing" >&2
        return 1
    fi
    if ! ubuntu_snapshot_image_reusable; then
        echo "upstream lock: snapshot.ubuntu.com unavailable ($reason) and the build image is not cached and current locally; refusing (a rebuild would fetch from the same host)" >&2
        return 1
    fi
    if ! ubuntu_snapshot_cache_verify; then
        echo "upstream lock: snapshot.ubuntu.com unavailable ($reason) and the verified cache did not verify; refusing" >&2
        return 1
    fi
    echo "upstream lock: snapshot.ubuntu.com unavailable ($reason); verified from cache (4 InRelease, index $(ubuntu_snapshot_inrelease_digest))"
    return 0
}

git_fetch_commit() {
    # git_fetch_commit <https-url> <40-hex-commit> <directory>
    # Fetches exactly one commit without checkout-by-tag and verifies the resulting HEAD.
    local url=$1 commit=$2 dir=$3
    [[ $url == https://* ]] || { echo "upstream lock: refusing non-HTTPS git URL: $url" >&2; return 2; }
    [[ $commit =~ ^[0-9a-f]{40}$ ]] || { echo "upstream lock: missing/invalid commit for $url" >&2; return 2; }
    [[ -n $dir && $dir != / && $dir != "$HOME" && $dir != *..* ]] || {
        echo "upstream lock: refusing unsafe fetch directory: ${dir:-<empty>}" >&2
        return 2
    }
    rm -rf -- "$dir"
    mkdir -p -- "$dir"
    git -C "$dir" init -q
    git -C "$dir" remote add origin "$url"
    git -C "$dir" -c http.lowSpeedLimit=1000 -c http.lowSpeedTime=120 \
        fetch -q --no-tags --depth 1 origin "$commit" || return 1
    git -C "$dir" checkout -q --detach FETCH_HEAD || return 1
    [[ $(git -C "$dir" rev-parse HEAD) == "$commit" ]] || {
        echo "upstream lock: fetched commit mismatch for $url (wanted $commit)" >&2
        return 1
    }
}
