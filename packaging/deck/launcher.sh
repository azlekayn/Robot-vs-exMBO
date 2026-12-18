#!/usr/bin/env bash
# Builds the launcher for the Deck package (.agent-work/launcher-deck/release/... by default) in
# Debian bookworm's Rust image: glibc 2.35 symbols, so it runs on SteamOS and older desktops alike.
# packaging/deck/build.sh puts it in the AppDir when it is there.
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
# The private build reads its release source from an untrusted local file. Parse it as
# allow-listed KEY=VALUE data; never execute it.
# shellcheck source=../release/private-release-env.sh
source packaging/release/private-release-env.sh
private_config=${EXMBO_PRIVATE_RELEASE_CONFIG:-$PWD/.agent-work/private-release.env}
read_private_release_config "$private_config" || exit 1
# shellcheck source=../security/upstream-lock.sh
source packaging/security/upstream-lock.sh
TMPDIR=${TMPDIR:-$PWD/.agent-work/tmp}
# Never write the production out/ tree from a launcher build.
LAUNCHER_OUT=${EXMBO_LAUNCHER_OUT:-$PWD/.agent-work/launcher-deck}
cargo_home=$TMPDIR/launcher-cargo-home
mkdir -p "$cargo_home" "$LAUNCHER_OUT"
# Build with neutral paths inside the container: source, cargo home and target are mounted at
# /src, /cargo and /target. Remap the host paths too, so diagnostics, debug info and panic
# messages never carry the workspace or the .agent-work cargo cache.
rustflags="${RUSTFLAGS:-} --remap-path-prefix=$PWD=/src --remap-path-prefix=$cargo_home=/cargo --remap-path-prefix=$LAUNCHER_OUT=/target"
# The release the launcher reports (`--version` and the log header) is the tag compiled in with
# `option_env!("EXMBO_RELEASE_TAG")`, else the packaged version.txt. Forward the tag when the
# release build sets it; an unset tag keeps the version.txt fallback.
tag_env=()
[[ -n ${EXMBO_RELEASE_TAG:-} ]] && tag_env=(-e "EXMBO_RELEASE_TAG=$EXMBO_RELEASE_TAG")
# Same rule for the release feed override: an unset variable must stay unset so the launcher
# compiles in its public GitHub default. Passing `-e VAR=` makes `option_env!` return
# Some("") and the update check and crash-report link become empty URLs.
[[ -n ${EXMBO_RELEASES_PAGE:-} ]] && tag_env+=(-e "EXMBO_RELEASES_PAGE=$EXMBO_RELEASES_PAGE")
[[ -n ${EXMBO_RELEASES_API:-} ]] && tag_env+=(-e "EXMBO_RELEASES_API=$EXMBO_RELEASES_API")
: "${EXMBO_CARGO_REGISTRY:?EXMBO_CARGO_REGISTRY is required for the offline launcher build}"
podman run --rm --security-opt label=disable --security-opt no-new-privileges --network=none \
    --userns=keep-id --user "$(id -u):$(id -g)" --cap-drop=ALL \
    --cpus="${EXMBO_BUILD_CPUS:-2}" \
    --memory="${EXMBO_BUILD_MEMORY:-8g}" --memory-swap="${EXMBO_BUILD_MEMORY:-8g}" \
    --ulimit core=0 \
    -v "$PWD:/src:ro" -w /src/launcher-rust \
    -v "$cargo_home:/cargo" -v "$LAUNCHER_OUT:/target" -v "$TMPDIR:/tmp" \
    -v "$EXMBO_CARGO_REGISTRY:/cargo/registry:ro" \
    -e CARGO_HOME=/cargo -e CARGO_TARGET_DIR=/target -e TMPDIR=/tmp \
    -e CARGO_NET_OFFLINE=true -e RUSTUP_TOOLCHAIN=1.100.1 \
    -e RUSTFLAGS="$rustflags" \
    "${tag_env[@]}" \
    "${EXMBO_LAUNCHER_IMAGE:-localhost/exmbo-rust-udev:1}" \
    sh -c 'exec cargo build --release --locked --offline --bin exmbo-launcher'
launcher=$LAUNCHER_OUT/release/exmbo-launcher
# Fail closed on any host path, case-insensitively. The helper rejects a missing, unreadable or
# empty binary and treats a scan error as a failure.
python3 -I "$PWD/packaging/deck/launcher-path-check.py" \
    "$launcher" "$PWD" "$cargo_home" "$LAUNCHER_OUT" "${HOME:-}"
echo "Built $launcher"
