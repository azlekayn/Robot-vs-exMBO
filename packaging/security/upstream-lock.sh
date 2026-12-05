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
# Signed index hashes served by snapshot.ubuntu.com/ubuntu/$UBUNTU_SNAPSHOT. The InRelease files
# are the root of trust (they contain the Packages hashes); the Packages.xz values are recorded
# for independent verification. Both sets are checked against the live snapshot by
# `build-portable.sh --check`, so a clamped or drifted snapshot fails closed.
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

ubuntu_snapshot_verify() {
    # Network check used by build-portable.sh --check. Fails on a future ID, a clamped
    # archive, any InRelease drift, or a bad OpenPGP signature. Package hashes are verified
    # when EXMBO_VERIFY_SNAPSHOT_PACKAGES=1. gpgv is defense in depth: the hash pin is the
    # hard requirement; the signature check uses the archive keyring from the image that will
    # build the runtime (or EXMBO_UBUNTU_KEYRING).
    ubuntu_snapshot_validate || return 1
    command -v curl >/dev/null 2>&1 || { echo 'upstream lock: curl is required to verify the Ubuntu snapshot' >&2; return 1; }
    local base="https://snapshot.ubuntu.com/ubuntu/$UBUNTU_SNAPSHOT"
    local tmp suite key expected actual file comp
    local keyring=${EXMBO_UBUNTU_KEYRING:-} keyring_tmp= image
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/ubuntu-snapshot.XXXXXX") || return 1
    for suite in $UBUNTU_SNAPSHOT_SUITES; do
        file=$tmp/$suite.InRelease
        if ! curl --proto '=https' --proto-redir '=https' --tlsv1.2 --fail --silent --show-error \
                --location --retry 2 --max-time 60 -o "$file" "$base/dists/$suite/InRelease"; then
            echo "upstream lock: cannot fetch $suite/InRelease for snapshot $UBUNTU_SNAPSHOT" >&2
            rm -rf "$tmp"
            return 1
        fi
        key=$(ubuntu_snapshot_key INRELEASE "$suite")
        expected=${!key:-}
        actual=$(sha256sum "$file" | awk '{print $1}')
        if [[ $actual != "$expected" ]]; then
            echo "upstream lock: $suite/InRelease drift for $UBUNTU_SNAPSHOT (got $actual, want $expected)" >&2
            rm -rf "$tmp"
            return 1
        fi
    done

    if [[ -z $keyring ]]; then
        image=${DECK_IMAGE:-${IMAGE:-localhost/exmbo-deck:24.04}}
        if command -v podman >/dev/null 2>&1 && podman image exists "$image" 2>/dev/null; then
            keyring_tmp=$tmp/ubuntu-archive-keyring.gpg
            if podman run --rm "$image" cat /usr/share/keyrings/ubuntu-archive-keyring.gpg >"$keyring_tmp" 2>/dev/null; then
                keyring=$keyring_tmp
            else
                rm -f "$keyring_tmp"
            fi
        fi
    fi
    if [[ -z $keyring && -f /usr/share/keyrings/ubuntu-archive-keyring.gpg ]]; then
        keyring=/usr/share/keyrings/ubuntu-archive-keyring.gpg
    fi
    if [[ -n $keyring ]] && command -v gpgv >/dev/null 2>&1; then
        for suite in $UBUNTU_SNAPSHOT_SUITES; do
            if ! gpgv --keyring "$keyring" "$tmp/$suite.InRelease" >/dev/null 2>&1; then
                echo "upstream lock: $suite/InRelease OpenPGP signature failed for $UBUNTU_SNAPSHOT" >&2
                rm -rf "$tmp"
                return 1
            fi
        done
        echo "upstream lock: 4 InRelease signatures verified with the archive keyring"
    else
        echo 'upstream lock: gpgv or archive keyring unavailable; relying on the pinned InRelease hashes' >&2
    fi

    if [[ ${EXMBO_VERIFY_SNAPSHOT_PACKAGES:-0} == 1 ]]; then
        for suite in $UBUNTU_SNAPSHOT_SUITES; do
            for comp in $UBUNTU_SNAPSHOT_COMPONENTS; do
                key=$(ubuntu_snapshot_key PACKAGES "$suite" "$comp")
                expected=${!key:-}
                actual=$(ubuntu_snapshot_fetch_hash "$base/dists/$suite/$comp/binary-amd64/Packages.xz") || {
                    echo "upstream lock: cannot fetch $suite/$comp/Packages.xz for $UBUNTU_SNAPSHOT" >&2
                    rm -rf "$tmp"
                    return 1
                }
                if [[ $actual != "$expected" ]]; then
                    echo "upstream lock: $suite/$comp/Packages.xz drift for $UBUNTU_SNAPSHOT (got $actual, want $expected)" >&2
                    rm -rf "$tmp"
                    return 1
                fi
            done
        done
    fi
    rm -rf "$tmp"
    echo "upstream lock: Ubuntu snapshot $UBUNTU_SNAPSHOT verified (4 InRelease, index $(ubuntu_snapshot_inrelease_digest))"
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
