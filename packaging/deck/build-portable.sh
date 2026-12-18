#!/usr/bin/env bash
# Portable release builder for desktop + Deck. One Deck-image build, one staged tree, and the
# same bytes installed into out/ for run.sh. No deployment, no host packages, no host compiler.
set -euo pipefail

here=$(cd -- "$(dirname -- "$0")/.." && pwd -P)
REPO=$(cd -- "$here/.." && pwd -P)
# The CA bundle is a vendored dependency with a recorded digest.
(cd "$REPO/packaging/certs" && sha256sum -c SHA256SUMS >/dev/null) || {
    echo "CA bundle digest mismatch (packaging/certs/SHA256SUMS); refusing to build." >&2
    exit 1
}
WORK=$REPO/.agent-work/deck-deploy
TMPDIR=${EXMBO_GATE_TMPDIR:-$REPO/.agent-work/tmp}
IMAGE=${DECK_IMAGE:-localhost/exmbo-deck:24.04}
MAX_GLIBC=${EXMBO_MAX_GLIBC:-2.38}
MAX_GLIBCXX=${EXMBO_MAX_GLIBCXX:-3.4.32}
STAMP=$(date +%Y%m%d-%H%M%S)
SNAP=${EXMBO_BUILD_DIR:-$WORK/build-cache/portable-$STAMP}
SOURCE=$REPO
LAUNCHER=${EXMBO_LAUNCHER:-$REPO/.agent-work/launcher-deck/release/exmbo-launcher}
if [[ ! -x $LAUNCHER && -x $REPO/out/launcher-deck/release/exmbo-launcher ]]; then
    # Read-only compatibility with an existing production out/ build; never write it here.
    LAUNCHER=$REPO/out/launcher-deck/release/exmbo-launcher
fi
RUNTIME_OUT=0
if [[ ${EXMBO_INSTALL_OUT:-0} == 1 ]]; then RUNTIME_OUT=1; fi
CHECK=0
FORCE=0
REQUIRE_LAUNCHER=0
RELEASE=0
FETCH_PACKAGES=0
SEED_PACKAGES=0
OFFLINE_DEBS=0
image_built=0
DEB_STORE_DIR=
DEB_STORE_MANIFEST_SHA256=

usage() {
    cat <<'EOF'
Usage: build-portable.sh [options]

  --check             validate the portable configuration without building
  --install-out       install the built runtime into the production out/ directory
                      (default: leave out/ untouched; set EXMBO_INSTALL_OUT=1 instead)
  --no-runtime-out    explicit alias for the default (do not touch out/)
  --force             rebuild even when the staged runtime looks up to date
  --require-launcher  fail if no portable launcher is staged (also used by dev builds;
                      NOT a release marker)
  --release           release build: verify the live Ubuntu snapshot, never the cache
  --fetch-packages    capture the current image's downloaded .debs into the local store
                      (needs a verified snapshot cache; does not build anything)
  --seed-packages     resolve the Containerfile package closure from the verified cached
                      indices and fetch/verify each .deb from Ubuntu mirrors (no snapshot
                      host needed); does not build anything
  --launcher PATH     portable launcher to stage (default: out/launcher-deck/release/...)
  --source DIR        source tree to snapshot (default: this repository)
  --build-dir DIR     snapshot/build directory (default: .agent-work/.../portable-<stamp>)

Environment:
  EXMBO_MAX_GLIBC=2.38        maximum required GLIBC symbol
  EXMBO_MAX_GLIBCXX=3.4.32    maximum required (undefined) GLIBCXX symbol
  EXMBO_INSTALL_OUT=1          allow writing the production out/ runtime
  EXMBO_REBUILD_IMAGE=1       rebuild Containerfile.deck even if an image exists
  EXMBO_SNAPSHOT_VERIFY=online  verify the Ubuntu snapshot only over the network; never
                                fall back to the local verified-index cache
  EXMBO_RELEASE_TAG=...       set by public release builds; same online-only snapshot mode
                                as --release (a non-empty tag, not --require-launcher)
  EXMBO_BUILD_NETWORK=1       allow the build container network (fallback clones only)
  EXMBO_HOST_TOOLCHAIN=1      legacy host/Fedora build (handled by build.sh)
EOF
}

while (( $# )); do
    case $1 in
    --check) CHECK=1 ;;
    --install-out) RUNTIME_OUT=1 ;;
    --no-runtime-out) RUNTIME_OUT=0 ;;
    --force) FORCE=1 ;;
    --require-launcher) REQUIRE_LAUNCHER=1 ;;
    --release) RELEASE=1 ;;
    --fetch-packages) FETCH_PACKAGES=1 ;;
    --seed-packages) SEED_PACKAGES=1 ;;
    --launcher) [[ $# -ge 2 ]] || { echo '--launcher needs a path' >&2; exit 2; }; LAUNCHER=$2; shift ;;
    --source) [[ $# -ge 2 ]] || { echo '--source needs a path' >&2; exit 2; }; SOURCE=$2; shift ;;
    --build-dir) [[ $# -ge 2 ]] || { echo '--build-dir needs a path' >&2; exit 2; }; SNAP=$2; shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
    shift
done

# Release builds always verify the live Ubuntu snapshot and never take the cache fallback.
# --require-launcher only means "a launcher binary must be bundled" (dev/battle-test builds use
# it too), so the release signal is the explicit --release flag or a non-empty
# EXMBO_RELEASE_TAG from the release environment. The release workflow also sets
# EXMBO_SNAPSHOT_VERIFY=online job-wide.
if (( RELEASE )) || [[ -n ${EXMBO_RELEASE_TAG:-} ]]; then
    export EXMBO_SNAPSHOT_VERIFY=${EXMBO_SNAPSHOT_VERIFY:-online}
fi

# These store-only modes refuse early, before the build lock, so a disabled/release invocation
# cannot queue behind a running build just to say no.
if (( SEED_PACKAGES || FETCH_PACKAGES )); then
    if [[ ${EXMBO_DEB_STORE_DISABLE:-0} == 1 ]]; then
        if (( SEED_PACKAGES )); then
            echo 'portable: EXMBO_DEB_STORE_DISABLE=1; not seeding packages' >&2
        else
            echo 'portable: EXMBO_DEB_STORE_DISABLE=1; not capturing packages' >&2
        fi
        exit 1
    fi
    if (( SEED_PACKAGES )) && { (( RELEASE )) || [[ -n ${EXMBO_RELEASE_TAG:-} ]]; }; then
        echo 'portable: --seed-packages is not used by release builds' >&2
        exit 1
    fi
fi

mkdir -p "$TMPDIR" "$WORK/build-cache"
export TMPDIR
# One portable build at a time per checkout; the lock lives on the project temp disk.
if command -v flock >/dev/null 2>&1; then
    exec 9>"$TMPDIR/portable-build.lock"
    if ! flock -n 9; then
        echo 'portable: another build is running; waiting' >&2
        flock 9
    fi
fi
SOURCE=$(cd -- "$SOURCE" && pwd -P)
case $SOURCE in
"$REPO"|"$REPO"/*) ;;
*)
    echo "portable: source must stay under $REPO (got $SOURCE)" >&2
    exit 2
    ;;
esac
# shellcheck source=portable-gate.sh
source "$SOURCE/packaging/deck/portable-gate.sh"
# shellcheck source=../security/upstream-lock.sh
source "$SOURCE/packaging/security/upstream-lock.sh"
# shellcheck source=../security/deb-store.sh
source "$SOURCE/packaging/security/deb-store.sh"
# The local .deb store needs the Packages indices verified (pinned SHA-256 plus gpgv), so an
# image build fetches and verifies them too; a --check stays light and verifies only InRelease.
# The store is only ever populated from a fully verified build and used after re-verification.
if (( CHECK )); then
    export EXMBO_VERIFY_SNAPSHOT_PACKAGES=${EXMBO_VERIFY_SNAPSHOT_PACKAGES:-0}
else
    export EXMBO_VERIFY_SNAPSHOT_PACKAGES=${EXMBO_VERIFY_SNAPSHOT_PACKAGES:-1}
fi
containerfile_sha=$(sha256sum "$SOURCE/Containerfile.deck" | cut -d' ' -f1)
lock_sha=$(sha256sum "$SOURCE/packaging/security/upstream-lock.sh" | cut -d' ' -f1)
containerignore_sha=$(sha256sum "$SOURCE/.containerignore" | cut -d' ' -f1)
protobuf_config_sha=$(sha256sum "$SOURCE/packaging/deck/protobuf-config.cmake" | cut -d' ' -f1)

admission_check() {
    local failed=0 pkg apt_block
    apt_block=$(tr '\n' ' ' < "$SOURCE/Containerfile.deck")
    for pkg in protobuf-compiler libprotobuf-dev nlohmann-json3-dev libssl-dev zlib1g-dev libminiupnpc-dev; do
        if ! grep -q -- "$pkg" <<<"$apt_block"; then
            echo "portable check: Containerfile.deck is missing $pkg" >&2
            failed=1
        fi
    done
    if ! grep -q "FROM docker.io/library/ubuntu:24.04@${UBUNTU_24_04_DIGEST}" "$SOURCE/Containerfile.deck"; then
        echo 'portable check: Containerfile.deck base image is not the locked digest' >&2
        failed=1
    fi
    if ! grep -q 'https://snapshot.ubuntu.com' "$SOURCE/Containerfile.deck"; then
        echo 'portable check: Containerfile.deck does not use the HTTPS snapshot mirror' >&2
        failed=1
    fi
    if ! grep -qx "ARG UBUNTU_SNAPSHOT=${UBUNTU_SNAPSHOT}" "$SOURCE/Containerfile.deck"; then
        echo "portable check: Containerfile.deck is not pinned to snapshot $UBUNTU_SNAPSHOT" >&2
        failed=1
    fi
    if ! ubuntu_snapshot_validate; then
        failed=1
    fi
    if ubuntu_snapshot_verify; then
        if deb_store_ready; then
            OFFLINE_DEBS=1
        fi
    elif deb_store_ready; then
        # The snapshot host is down but the verified indices and the exact .deb set are
        # already local. The image apt step will install with dpkg from the store, so no
        # network is needed for packages and the earlier "image must be current" gate does
        # not apply: this run is a rebuild, not a container that will apt-fetch.
        OFFLINE_DEBS=1
        echo "portable check: snapshot unavailable; image will install packages from the verified store"
    else
        echo 'portable check: Ubuntu snapshot verification failed; refusing to build' >&2
        failed=1
    fi
    if grep -nE 'git clone .* -b |sh.rustup.rs|releases/download/continuous' "$SOURCE/Containerfile.deck"; then
        echo 'portable check: mutable upstream reference in Containerfile.deck' >&2
        failed=1
    fi
    if ! grep -q 'upstream-lock.sh' "$SOURCE/Containerfile.deck"; then
        echo 'portable check: Containerfile.deck does not source the reviewed lock' >&2
        failed=1
    fi
    for var in VULKAN_HEADERS_COMMIT ZYDIS_COMMIT MINIUPNPC_COMMIT SDL_COMMIT; do
        if [[ ! ${!var:-} =~ ^[0-9a-f]{40}$ ]]; then
            echo "portable check: lock $var is missing or not a full commit" >&2
            failed=1
        fi
    done
    if grep -nE -- '-march[= ]native|-mtune[= ]native|-march=x86-64-v[234]' \
        "$SOURCE/Containerfile.deck" "$SOURCE/packaging/deck"/*.sh \
        "$SOURCE/build.sh" "$SOURCE/build-container.sh" 2>/dev/null; then
        echo 'portable check: native/host tuning is not allowed' >&2
        failed=1
    fi
    for script in \
        "$SOURCE/build-portable.sh" \
        "$SOURCE/packaging/deck/build-portable.sh" \
        "$SOURCE/packaging/deck/build-portable-inner.sh" \
        "$SOURCE/packaging/deck/stage-portable-inner.sh" \
        "$SOURCE/packaging/deck/portable-gate.sh" \
        "$SOURCE/packaging/deck/build.sh" \
        "$SOURCE/build.sh" \
        "$SOURCE/build-container.sh"; do
        [[ -f $script ]] || continue
        bash -n "$script" || failed=1
    done
    return "$failed"
}

image_provenance() {
    podman image inspect --format '{{.Id}}|{{ index .Labels "org.exmbo.containerfile-sha" }}|{{ index .Labels "org.exmbo.upstream-lock-sha" }}|{{ index .Labels "org.exmbo.base-image-digest" }}|{{ index .Labels "org.exmbo.containerignore-sha" }}|{{ index .Labels "org.exmbo.protobuf-config-sha" }}|{{ index .Labels "org.exmbo.ubuntu-snapshot" }}|{{ index .Labels "org.exmbo.ubuntu-index-sha256" }}' "$IMAGE" 2>/dev/null || true
}
image_is_current() {
    local row cf lock base ci pb snap index
    row=$(image_provenance)
    [[ -n $row ]] || return 1
    IFS='|' read -r _ cf lock base ci pb snap index <<<"$row"
    [[ $cf == "$containerfile_sha" && $lock == "$lock_sha" && $base == "$UBUNTU_24_04_DIGEST" &&
       $ci == "$containerignore_sha" && $pb == "$protobuf_config_sha" &&
       $snap == "$UBUNTU_SNAPSHOT" && $index == "$(ubuntu_snapshot_inrelease_digest)" ]]
}
# ubuntu_snapshot_verify may fall back to the verified snapshot cache on a transport outage,
# but only when this run will reuse an existing, current image; a (re)build would apt-fetch
# from the same unavailable host, so it must fail closed instead. The exported ID binds the
# decision to one image; the lock re-inspects it and re-checks every image_is_current label.
if [[ ${EXMBO_REBUILD_IMAGE:-0} != 1 ]] && command -v podman >/dev/null 2>&1 &&
    podman image exists "$IMAGE" 2>/dev/null && image_is_current; then
    snapshot_image_id=$(podman image inspect --format '{{.Id}}' "$IMAGE" 2>/dev/null) || snapshot_image_id=
    if [[ -n $snapshot_image_id ]]; then
        export EXMBO_SNAPSHOT_IMAGE_ID=$snapshot_image_id
    fi
fi

portable_inputs_hash() {
    # Hash every non-directory entry the build consumes, including symlink targets and modes.
    # Paths are anchored so a tracked file called settings.json/exmbo.ini/*.log at some
    # other depth is still an input. This is deliberately broader than the old mtime find().
    local src=${1:-$SOURCE}
    (
        cd -- "$src" || return 1
        find . ! -type d \
            ! -path './.git/*' ! -path './out/*' ! -path './out-test/*' \
            ! -path './.agent-work/*' ! -path './dist/*' ! -path './.deck-cmake/*' \
            ! -path './launcher-rust/target/*' ! -path '*/__pycache__/*' \
            ! -path './user/*' ! -path './plugin-data/*' ! -path './.pkg_extracted/*' \
            ! -path './settings.json' ! -path './exmbo.ini' \
            -print0 | LC_ALL=C sort -z |
        while IFS= read -r -d '' path; do
            mode=$(stat -c '%a' -- "$path") || exit 1
            if [[ -L $path ]]; then
                target=$(readlink -- "$path") || exit 1
                printf 'L\0%s\0%s\0%s\0' "$mode" "$path" "$target"
            elif [[ -f $path ]]; then
                sum=$(sha256sum -- "$path") || exit 1
                printf 'F\0%s\0%s\0%s\0' "$mode" "$path" "${sum%% *}"
            else
                printf 'O\0%s\0%s\0' "$mode" "$path"
            fi
        done | sha256sum | awk '{print $1}'
    )
}

portable_inputs_stamp() {
    # Content stamp plus the exact launcher input. No mtimes, no dependency on out/.
    local src=${1:-$SOURCE}
    local h l
    h=$(portable_inputs_hash "$src") || return 1
    if [[ -x $LAUNCHER ]]; then
        l=$(sha256sum -- "$LAUNCHER" | awk '{print $1}')
    else
        l=none
    fi
    printf '%s launcher=%s\n' "$h" "$l"
}

asset_gate() {
    # asset_gate <stage>: fail closed on game-derived paths/blobs and development paths.
    # The gate and its manifest travel with the source tree; a missing gate is not a skip.
    local stage=$1 gate=$SOURCE/packaging/release/asset-gate.py
    local manifest=$SOURCE/packaging/release/game-asset-manifest.json
    if [[ ! -f $gate || ! -f $manifest ]]; then
        echo "portable: game-asset gate or manifest missing under $SOURCE/packaging/release; refusing to package" >&2
        return 1
    fi
    python3 -I "$gate" --mode release --manifest "$manifest" "$stage" || {
        echo 'portable: game-asset gate failed; refusing to package' >&2
        return 1
    }
}

install_runtime() {
    # install_runtime <snapshot-out> <stage>
    # Builds the complete runtime in a private tree, verifies its bytes and closure, then swaps
    # each runtime path into place with a rollback copy. The portable manifest is removed before
    # the swap and re-added only after the installed bytes verify.
    local src_out=$1 stage=$2
    local new=$REPO/out/.portable-new.$$
    # Keep successful-install backups outside out/ so a later recovery never depends on a
    # deleted out/.portable-backup directory.
    local backup=$REPO/.agent-work/out-backups/${STAMP}-$$
    local rel rc=0
    local rels=(usr/lib gpu/libexmbogpu.so gpu/libexmbonet.so gpu/gvnet-server
                exmbo exmbo-gpu-capabilities
                launcher-deck/release/exmbo-launcher)
    local -a processed=()

    verify_manifest "$src_out" "$src_out/portable.sha256" "snapshot runtime" || return 1
    rm -rf "$new" "$backup"
    mkdir -p "$new/usr/lib" "$new/gpu" "$new/launcher-deck/release"
    rsync -rlpt --delete "$src_out/usr/lib/" "$new/usr/lib/"
    install -Dm755 "$src_out/exmbo" "$new/exmbo"
    install -Dm755 "$src_out/exmbo-gpu-capabilities" "$new/exmbo-gpu-capabilities"
    install -Dm755 "$src_out/gpu/libexmbogpu.so" "$new/gpu/libexmbogpu.so"
    install -Dm755 "$src_out/gpu/libexmbonet.so" "$new/gpu/libexmbonet.so"
    install -Dm644 "$REPO/packaging/certs/ca-bundle.crt" "$new/gpu/ssl/cert.pem"
    install -Dm755 "$src_out/gpu/gvnet-server" "$new/gpu/gvnet-server"
    if [[ -x $stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo-launcher ]]; then
        install -Dm755 "$stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo-launcher" \
            "$new/launcher-deck/release/exmbo-launcher"
    elif (( REQUIRE_LAUNCHER )); then
        echo 'portable: --require-launcher but the stage has no exmbo-launcher' >&2
        rm -rf "$new"
        return 1
    fi

    # The new runtime must resolve entirely from its own package paths before it can replace
    # the live tree.
    if ! portable_check_closure "$new" "$new/usr/lib" "$new/gpu" "new runtime"; then
        rm -rf "$new"
        return 1
    fi

    # From here on, no manifest means "not a complete portable runtime".
    rm -f "$REPO/out/portable.sha256"
    mkdir -p "$backup"
    for rel in "${rels[@]}"; do
        if [[ -e $REPO/out/$rel || -L $REPO/out/$rel ]]; then
            mkdir -p "$backup/$(dirname -- "$rel")"
            mv -- "$REPO/out/$rel" "$backup/$rel" || { rc=1; break; }
        fi
        processed+=("$rel")
        if [[ -e $new/$rel || -L $new/$rel ]]; then
            mkdir -p "$REPO/out/$(dirname -- "$rel")"
            mv -- "$new/$rel" "$REPO/out/$rel" || { rc=1; break; }
        fi
    done

    if (( ! rc )); then
        verify_manifest "$REPO/out" "$src_out/portable.sha256" "installed runtime" || rc=1
    fi
    if (( rc )); then
        for rel in "${processed[@]}"; do
            rm -rf -- "$REPO/out/$rel"
        done
        for rel in "${processed[@]}"; do
            if [[ -e $backup/$rel || -L $backup/$rel ]]; then
                mkdir -p "$REPO/out/$(dirname -- "$rel")"
                mv -- "$backup/$rel" "$REPO/out/$rel" || true
            fi
        done
        rm -rf "$new" "$backup" "$REPO/out/portable.sha256.new"
        echo 'portable: runtime install failed; previous runtime restored' >&2
        return 1
    fi

    install -m644 "$src_out/portable.sha256" "$REPO/out/portable.sha256.new"
    mv -f -- "$REPO/out/portable.sha256.new" "$REPO/out/portable.sha256"
    rm -rf "$new"
    echo "portable: runtime installed transactionally ($REPO/out); backup kept at $backup"
}

if (( SEED_PACKAGES )); then
    if ! deb_store_seed; then
        echo 'portable: package seeding failed' >&2
        exit 1
    fi
    exit 0
fi

if (( FETCH_PACKAGES )); then
    command -v podman >/dev/null || { echo 'podman is required' >&2; exit 1; }
    if ! podman image exists "$IMAGE" 2>/dev/null; then
        echo "portable: image $IMAGE is missing; run an online build once before --fetch-packages" >&2
        exit 1
    fi
    if ! ubuntu_snapshot_verify; then
        echo 'portable: cannot verify the snapshot indices; not touching the package store' >&2
        exit 1
    fi
    if ! deb_store_capture "$IMAGE"; then
        echo 'portable: package capture failed' >&2
        exit 1
    fi
    exit 0
fi

if (( CHECK )); then
    admission_check || exit 1
    if ! command -v podman >/dev/null 2>&1; then
        echo 'portable check: podman missing' >&2
        exit 1
    fi
    if ! podman image exists "$IMAGE" 2>/dev/null; then
        echo "portable check: image $IMAGE missing; run with EXMBO_REBUILD_IMAGE=1 to build it" >&2
        exit 1
    fi
    row=$(image_provenance)
    IFS='|' read -r id cf lock base ci pb snap index <<<"$row"
    expected_index=$(ubuntu_snapshot_inrelease_digest)
    if [[ $cf != "$containerfile_sha" || $lock != "$lock_sha" || $base != "$UBUNTU_24_04_DIGEST" ||
          $ci != "$containerignore_sha" || $pb != "$protobuf_config_sha" ||
          $snap != "$UBUNTU_SNAPSHOT" || $index != "$expected_index" ]]; then
        echo "portable check: image $IMAGE is stale or unlabelled" >&2
        echo "  id=$id cf=${cf:-unset} lock=${lock:-unset} base=${base:-unset} ci=${ci:-unset} pb=${pb:-unset} snapshot=${snap:-unset} index=${index:-unset}" >&2
        echo "  want cf=$containerfile_sha lock=$lock_sha base=$UBUNTU_24_04_DIGEST ci=$containerignore_sha pb=$protobuf_config_sha snapshot=$UBUNTU_SNAPSHOT index=$expected_index" >&2
        echo '  run with EXMBO_REBUILD_IMAGE=1 to rebuild from the pinned Containerfile' >&2
        exit 1
    fi
    printf 'portable check: image %s current (id=%s)\n' "$IMAGE" "$id"
    printf 'portable check: caps glibc %s, GLIBCXX %s; TMPDIR %s\n' "$MAX_GLIBC" "$MAX_GLIBCXX" "$TMPDIR"
    echo 'portable check: ok'
    exit 0
fi

command -v podman >/dev/null || { echo 'podman is required' >&2; exit 1; }
admission_check || { echo 'portable check failed; not building' >&2; exit 1; }
SNAP=$(mkdir -p "$SNAP" && cd -- "$SNAP" && pwd -P)
case $SNAP in
${REPO}/.agent-work/*) ;;
*)
    echo "portable: build dir must stay under $REPO/.agent-work (got $SNAP)" >&2
    exit 2
    ;;
esac

build_image() {
    local -a store_args=()
    if (( OFFLINE_DEBS )); then
        if [[ ! $DEB_STORE_MANIFEST_SHA256 =~ ^[0-9a-f]{64}$ ]]; then
            echo 'portable: internal error: no validated deb-store manifest hash' >&2
            return 1
        fi
        store_args+=(--build-arg EXMBO_OFFLINE_DEBS=1
            --build-arg "EXMBO_DEB_MANIFEST_SHA256=$DEB_STORE_MANIFEST_SHA256"
            --volume "$DEB_STORE_DIR:/opt/exmbo-debs:ro,z")
        echo "portable: installing packages from the verified store at $DEB_STORE_DIR"
    fi
    podman build \
        "${store_args[@]}" \
        --label "org.exmbo.containerfile-sha=$containerfile_sha" \
        --label "org.exmbo.upstream-lock-sha=$lock_sha" \
        --label "org.exmbo.base-image-digest=$UBUNTU_24_04_DIGEST" \
        --label "org.exmbo.containerignore-sha=$containerignore_sha" \
        --label "org.exmbo.protobuf-config-sha=$protobuf_config_sha" \
        --label "org.exmbo.ubuntu-snapshot=$UBUNTU_SNAPSHOT" \
        --label "org.exmbo.ubuntu-index-sha256=$(ubuntu_snapshot_inrelease_digest)" \
        -t "$IMAGE" -f "$SOURCE/Containerfile.deck" "$SOURCE"
}
if [[ ${EXMBO_GATE_NO_IMAGE_BUILD:-0} == 1 ]]; then
    # Gated packaging never builds an image: podman build has no memory/CPU cap. The image must
    # exist AND be current here; there is no fallback into the build path (even if the image is
    # removed after the gate preflight, this branch must refuse).
    podman image exists "$IMAGE" 2>/dev/null || {
        echo 'portable: image missing and EXMBO_GATE_NO_IMAGE_BUILD=1; refusing to build' >&2
        exit 1
    }
    [[ ${EXMBO_REBUILD_IMAGE:-0} == 1 ]] && {
        echo 'portable: EXMBO_GATE_NO_IMAGE_BUILD=1 forbids a rebuild' >&2
        exit 1
    } || true
    if ! image_is_current; then
        echo "portable: image $IMAGE is stale or unlabelled; refusing to build" >&2
        exit 1
    fi
elif ! podman image exists "$IMAGE" 2>/dev/null; then
    echo "portable: building $IMAGE from Containerfile.deck"
    build_image
    image_built=1
elif [[ ${EXMBO_REBUILD_IMAGE:-0} == 1 ]]; then
    echo "portable: rebuilding $IMAGE (EXMBO_REBUILD_IMAGE=1)"
    build_image
    image_built=1
elif ! image_is_current; then
    echo "portable: image $IMAGE is stale or unlabelled; refusing to build" >&2
    echo '  run with EXMBO_REBUILD_IMAGE=1 after reviewing Containerfile.deck/upstream-lock.sh' >&2
    exit 1
fi

# Capture the exact .deb set apt downloaded so a later rebuild survives a snapshot outage.
# Best effort: a verification/capture failure never fails an otherwise successful build.
if (( image_built && ! OFFLINE_DEBS )); then
    deb_store_capture "$IMAGE" ||
        echo 'portable: could not update the local .deb store (continuing)'
fi

# Up-to-date shortcut: content-hash every input and bind the stamp to the exact stage. The
# staged tree under .agent-work is the source of truth; production out/ is never inspected
# for validation.
stage_ptr=$(cat "$WORK/portable-stage-current.txt" 2>/dev/null || true)
case $stage_ptr in
${REPO}/.agent-work/*) ;;
*) stage_ptr= ;;
esac
stamp_file=$WORK/portable-inputs.sha256
if (( ! FORCE )) && [[ -n $stage_ptr && -f $stamp_file ]]; then
    staged_probe=$stage_ptr/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo
    saved_stage=$(sed -n '2p' "$stamp_file" 2>/dev/null || true)
    saved_stamp=$(sed -n '1p' "$stamp_file" 2>/dev/null || true)
    current_stamp=$(portable_inputs_stamp "$SOURCE" 2>/dev/null || true)
    if [[ -x $staged_probe && $saved_stage == "$stage_ptr" && -n $current_stamp &&
          $saved_stamp == "$current_stamp" ]] && stage_manifest_ok "$stage_ptr"; then
        asset_gate "$stage_ptr" || exit 1
        if (( RUNTIME_OUT )); then
            echo 'portable: stage and inputs up to date; installing into out/ (explicit opt-in)'
            portable_src=$(cd -- "$stage_ptr/../.." && pwd)
            install_runtime "$portable_src" "$stage_ptr" || exit 1
            echo "portable: stage $stage_ptr"
            exit 0
        fi
        echo "portable: stage and inputs up to date ($staged_probe)"
        exit 0
    else
        echo 'portable: stage/input stamp is missing or stale; rebuilding' >&2
    fi
fi

if (( REQUIRE_LAUNCHER )) && ! [[ -n ${LAUNCHER:-} && -x $LAUNCHER ]]; then
    echo "portable: --require-launcher but no executable launcher at ${LAUNCHER:-<unset>}" >&2
    exit 1
fi
echo "portable: snapshot $SNAP/src"
mkdir -p "$SNAP/src"
rsync -a --delete \
    --exclude '/.git/' --exclude '/out/' --exclude '/out-test/' --exclude '.agent-work/' \
    --exclude '/launcher-rust/target/' --exclude '__pycache__/' \
    --exclude '/settings.json' --exclude '/exmbo.ini' \
    --exclude '/user/' --exclude '/plugin-data/' --exclude '/dist/' \
    --exclude '/.pkg_extracted/' --exclude '/.deck-cmake/' \
    "$SOURCE/" "$SNAP/src/"

# Stamp the snapshot that will actually be built, before the build mutates it. Generated
# .deck-cmake and the staged launcher are derived/bound separately, not part of this hash.
build_stamp=$(portable_inputs_stamp "$SNAP/src") || {
    echo 'portable: failed to hash the build snapshot' >&2
    exit 1
}
mkdir -p "$SNAP/src/.deck-cmake"
cp "$SOURCE/packaging/deck/protobuf-config.cmake" "$SNAP/src/.deck-cmake/"
if [[ -n ${LAUNCHER:-} && -x $LAUNCHER ]]; then
    need_launcher_glibc=$(objdump -T "$LAUNCHER" 2>/dev/null | awk '$3 == "*UND*"' |
        grep -o 'GLIBC_2\.[0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -1 || true)
    need_launcher_cxx=$(objdump -T "$LAUNCHER" 2>/dev/null | awk '$3 == "*UND*"' |
        grep -o 'GLIBCXX_3\.4\.[0-9]*' | sed 's/GLIBCXX_//' | sort -uV | tail -1 || true)
    if portable_version_gt "${need_launcher_glibc:-}" 2.35 ||
       portable_version_gt "${need_launcher_cxx:-}" 3.4.32; then
        echo "portable: launcher $LAUNCHER needs GLIBC ${need_launcher_glibc:-none} / GLIBCXX ${need_launcher_cxx:-none}; portable launcher must be <= 2.35 / 3.4.32" >&2
        exit 1
    fi
    mkdir -p "$SNAP/src/out/launcher-deck/release"
    install -m755 "$LAUNCHER" "$SNAP/src/out/launcher-deck/release/exmbo-launcher"
fi

# The build container gets only its own scratch directory, no capabilities, no privilege
# escalation and (by default) no network. The labelled image bakes every pinned dependency;
# EXMBO_BUILD_NETWORK=1 is only for diagnosing a deliberately rebuilt image.
BUILD_TMP=$SNAP/tmp
mkdir -p "$BUILD_TMP"
network_args=(--network=none)
if [[ ${EXMBO_BUILD_NETWORK:-0} == 1 ]]; then
    network_args=(--network=bridge)
fi
echo "portable: build in $IMAGE (glibc <= $MAX_GLIBC, GLIBCXX <= $MAX_GLIBCXX)"
podman run --rm --security-opt label=disable --security-opt no-new-privileges \
    --userns=keep-id --user "$(id -u):$(id -g)" --ulimit core=0 \
    --cap-drop=ALL --cpus="${EXMBO_BUILD_CPUS:-2}" \
    --memory="${EXMBO_BUILD_MEMORY:-4g}" --memory-swap="${EXMBO_BUILD_MEMORY:-4g}" "${network_args[@]}" \
    -v "$SNAP/src:/src" -w /src \
    -v "$BUILD_TMP:/tmp" -e TMPDIR=/tmp \
    -e SRC=/src \
    -e EXMBO_MAX_GLIBC="$MAX_GLIBC" \
    -e EXMBO_MAX_GLIBCXX="$MAX_GLIBCXX" \
    "$IMAGE" bash /src/packaging/deck/build-portable-inner.sh

stage=$SNAP/src/out/deck/stage
[[ -x $stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo ]] || {
    echo "portable: missing staged probe at $stage" >&2; exit 1
}

if (( REQUIRE_LAUNCHER )) && ! [[ -x $stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo-launcher ]]; then
    echo 'portable: --require-launcher but the stage has no exmbo-launcher' >&2
    exit 1
fi
asset_gate "$stage" || exit 1
if (( RUNTIME_OUT )); then
    install_runtime "$SNAP/src/out" "$stage" || exit 1
else
    echo 'portable: production out/ unchanged (set EXMBO_INSTALL_OUT=1 to install it)'
fi

printf '%s\n' "$stage" > "$WORK/portable-stage-current.txt"
{
    printf '%s\n' "$build_stamp"
    printf '%s\n' "$stage"
} > "$stamp_file"
echo "portable: stage $stage"
echo "portable: input stamp $stamp_file"
echo "portable: pointer $WORK/portable-stage-current.txt"
sha256sum \
    "$stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo" \
    "$stage/Robot-vs-exMBO/usr/share/exmbo/bin/gpu/libexmbogpu.so" \
    "$stage/Robot-vs-exMBO/usr/share/exmbo/bin/gpu/libexmbonet.so" \
    "$stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo-launcher" 2>/dev/null || true
echo 'portable: done (no deployment)'
