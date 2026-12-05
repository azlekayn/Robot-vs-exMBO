#!/usr/bin/env bash
# Build SanctuaryPort in the local image (Containerfile.build), which matches the
# host's Fedora release and its libraries, so the binary runs here without host installs.
# Usage: bash build-container.sh [args for build.sh]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)

# Portable default: direct calls use the Deck image through build-portable.sh. The legacy
# Fedora/Containerfile.build path below is kept for EXMBO_HOST_TOOLCHAIN=1.
if [[ -z ${EXMBO_HOST_TOOLCHAIN:-} && -z ${EXMBO_NO_CONTAINER:-} &&
      ${EXMBO_PORTABLE:-1} != 0 &&
      ${1:-} != --test && -f "$here/Containerfile.deck" ]]; then
  command -v podman >/dev/null || {
    echo 'Portable build needs podman; set EXMBO_HOST_TOOLCHAIN=1 for the legacy host build.' >&2
    exit 1
  }
  exec bash "$here/build-portable.sh" "$@"
fi

# Legacy Containerfile.build path: deprecated. It uses a floating Fedora base and mutable
# dependency tags, so it must never produce release bytes. Require an explicit opt-in (except
# for the developer --test route, which is not a release).
if [[ ${1:-} != --test && ${EXMBO_LEGACY_BUILD:-0} != 1 ]]; then
  echo 'Legacy Containerfile.build build is deprecated; set EXMBO_LEGACY_BUILD=1 only for non-release debugging.' >&2
  echo 'The release path is build-portable.sh / Containerfile.deck.' >&2
  exit 1
fi

# One build at a time per checkout: a second start queues here instead of writing out/ in
# parallel with the first. The lock fd stays open for this script and the podman run it
# starts, and is released when they exit, however they exit.
if command -v flock >/dev/null 2>&1; then
  runtime=${XDG_RUNTIME_DIR:-/tmp}
  [[ -d $runtime && -w $runtime ]] || runtime=/tmp
  lock=$runtime/exmbo-build-$(printf %s "$here" | sha256sum | cut -c1-12).lock
  exec 9>"$lock"
  if ! flock -n 9; then
    echo "Build: another build for this checkout is running; waiting for it to finish ($lock)"
    flock 9
  fi
fi

fedora=$(. /etc/os-release 2>/dev/null; [[ ${ID:-} == fedora ]] && echo "$VERSION_ID")
fedora=${fedora:-44}
image=localhost/exmbo-build:$fedora
# Rebuild when the Containerfile changes, not only when the image is missing: the label records
# the exact file the current image was built from.
containerfile_sha=$(sha256sum "$here/Containerfile.build" | cut -d' ' -f1)
image_sha=$(podman image inspect --format '{{ index .Labels "org.exmbo.containerfile-sha" }}' "$image" 2>/dev/null || true)
if ! podman image exists "$image" || [[ $image_sha != "$containerfile_sha" ]]; then
  podman build --build-arg FEDORA="$fedora" \
    --label org.exmbo.containerfile-sha="$containerfile_sha" \
    -t "$image" -f "$here/Containerfile.build" "$here"
fi
# Dependencies that container-build-inner.sh installs into /usr/local (Zydis/Zycore and
# Vulkan-Headers) must outlive the --rm container, otherwise every start clones and rebuilds
# them and their fresh header mtimes force a full GPU rebuild. One named volume per image
# installs them once and reuses them; an image change (Containerfile or base) gets a new volume.
image_id=$(podman image inspect --format '{{.Id}}' "$image")
deps_volume=exmbo-deps-${image_id:0:12}
# Dependency checkouts run inside the container but belong on the persistent project mount,
# not the host's RAM-backed /tmp. The inner script mktemp's here and removes them on exit.
# .agent-work/ is gitignored, so this stays out of the source tree.
build_tmp=$here/.agent-work/tmp
mkdir -p "$build_tmp"
extra=""
if (( $# )); then extra=$(printf '%q ' "$@"); fi
memory=()
if [[ -n ${EXMBO_BUILD_MEMORY:-} ]]; then memory=(--memory "$EXMBO_BUILD_MEMORY"); fi
podman run --rm --security-opt label=disable "${memory[@]}" \
  -v "$here:$here" -w "$here" \
  -v "$deps_volume:/usr/local" \
  -e TMPDIR="$build_tmp" \
  -e EXMBO_BUILD_TMP="$build_tmp" \
  -e EXMBO_LTO="${EXMBO_LTO:-OFF}" \
  -e EXMBO_BUILD_JOBS="${EXMBO_BUILD_JOBS:-}" \
  -e EXMBO_LEGACY_BUILD=1 \
  -e CMAKE_INCLUDE_PATH="$here/third_party/vma/include" \
  "$image" bash "$here/container-build-inner.sh" $extra
