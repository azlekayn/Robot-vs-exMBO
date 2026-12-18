# Supply-chain lock and residual trust

This directory pins the mutable inputs used by the Linux/Deck portable build and release CI.
The lock is reviewed data, not a signature scheme by itself.

## Files

- `upstream-lock.sh`: base-image digests, Rust bootstrap URL/digest, appimagetool
  version/URL/digest, LLVM key URL/digest/fingerprint, full git commit SHAs, VMA header
  digest, and GitHub Actions commit SHAs.
- `fetch-verified.sh`: HTTPS-only downloader that refuses a missing/invalid SHA-256 and
  removes the partial file on mismatch. There is no skip/fallback path.
- `deb-store.sh` / `deb-store-index.py`: capture, mirror seeding and validation of the local
  .deb transport store for image rebuilds (manifest from the pinned Packages indices, exact
  file-set and SHA-256 checks, dpkg-only offline install).
- `test-supply-chain.sh`: offline regression tests for missing/mismatched digests, URL
  policy, lock shape, action pinning, apt transport, malicious RUNPATH closure, the verified
  .deb package store, and the verified snapshot-index cache (transport-only fallback, image
  gate, tamper, modes, symlinks, forced online).

## How to update the lock

1. Fetch the upstream reference over authenticated HTTPS:
   - registry manifest digest for an image;
   - `git ls-remote` peeled commit for a tag, then fetch that full commit;
   - GitHub release metadata and a local SHA-256 of the asset;
   - publisher `.sha256` only as a transport check, not as proof of authenticity.
2. Record the source URL/tag and the date in the review notes.
3. Change the value in `upstream-lock.sh` and run `test-supply-chain.sh`.
4. Never add a blank/placeholder digest. A blank digest must fail before any fetch.

## What is pinned now

- Ubuntu 24.04 and Rust bookworm base images by registry manifest digest.
- Rust bootstrap `rustup-init` 1.29.3 by URL + SHA-256; the toolchain version remains
  `rust-toolchain.toml` (1.99.1).
- appimagetool 1.9.1 by URL + SHA-256 (not the mutable `continuous` tag).
- Type-2 AppImage runtime `20251108` by URL + SHA-256. appimagetool is always given
  `--runtime-file` so it never downloads its mutable `continuous` runtime.
- LLVM apt key by HTTPS URL + SHA-256 + OpenPGP fingerprint; the repository is HTTPS.
- SDL, robin-map, Vulkan-Headers, Zydis, miniupnpc by full commits; VMA header by commit
  URL + SHA-256.
- GitHub Actions checkout/upload/download by full commit SHAs.
- `.containerignore` and `packaging/deck/protobuf-config.cmake` by image labels, so a change
  to either invalidates the cached build image.
- Ubuntu apt packages are pinned to the exact versions in the reviewed image
  (`dpkg -l`) and installed from snapshot.ubuntu.com `20261202T231506Z`, a **past** snapshot.
  The lock records the signed `InRelease` and `Packages.xz` hashes for all suites/components
  used, and `build-portable.sh --check` re-fetches the InRelease files and fails on a future
  ID, a clamped archive or any drift. A future ID is not a pin: snapshot.ubuntu.com silently
  clamps it to the latest archive. The base image has no CA bundle, so one bootstrap update
  uses the default HTTP archive for the pinned ca-certificates/openssl/libssl3t64 stack
  (signed indices); everything else uses the HTTPS snapshot. Immediately after the switch,
  those three packages are reinstalled from the snapshot with `--reinstall`, and the build
  asserts their installed versions equal the pinned ARGs. The live archive is a bootstrap
  trust input only; the final runtime bytes come from the snapshot. See `Containerfile.deck`
  and `PACKAGES.txt` in the deployment freeze.

### Verified snapshot-index cache (transport-outage fallback)

snapshot.ubuntu.com can return 5xx or time out for a pinned past snapshot, which made
`build-portable.sh --check` fail even when the same indices had been verified before. A small
per-snapshot cache now holds those four `InRelease` files under
`$XDG_CACHE_HOME/exmbo/ubuntu-snapshot/<snapshot>/` (`$HOME/.cache/...` when `XDG_CACHE_HOME`
is unset). It is a **fallback**, never the default path:

- the live fetch runs first. Only a DNS/connect/timeout failure or an HTTP 429/5xx reply may
  use the cache. A downloaded file with a hash mismatch, a bad OpenPGP signature, any 3xx
  redirect (curl runs with `--max-redirs 0`), a response over the size cap (16 MiB for
  `InRelease`, 512 MiB for `Packages.xz`), or any other HTTP status (e.g. 403/404) refuses the
  build immediately and never consults the cache;
- the fallback is gated on the build image already being in local podman storage and current
  (`image_is_current`). `build-portable.sh` exports `EXMBO_SNAPSHOT_IMAGE_ID` with the exact
  image it decided to reuse; the lock re-inspects that image and requires the full label set
  (`containerfile-sha`, `upstream-lock-sha`, `base-image-digest`, `containerignore-sha`,
  `protobuf-config-sha`, `ubuntu-snapshot`, `ubuntu-index-sha256`) to match this source tree.
  If the image must be built or rebuilt, there is no fallback: the container would `apt-get`
  from the same unavailable host, so the preflight refuses with a message saying the snapshot
  host is down and the image is not cached. **The cache does not cover the container's apt fetch** - it only avoids the
  preflight re-download of the four `InRelease` files (and the optional `Packages.xz`);
- every cache read re-checks the pinned SHA-256 of each `InRelease` (and each `Packages.xz`
  when `EXMBO_VERIFY_SNAPSHOT_PACKAGES=1`) and runs the same `gpgv` archive-keyring check as
  the online path (when a keyring and `gpgv` are available), so a tampered, truncated or
  foreign cache cannot prove anything and the build refuses if the cache does not verify;
- cache bytes are never consumed by the build; the container still fetches apt metadata and
  packages from the snapshot with apt's own OpenPGP trust;
- the cache base must be absolute with no `..` or newline component, and no symlink may exist
  in any component from the cache base down. The snapshot directory must be `0700` on read
  and every cached file `0600` on read; writes use `mktemp` in the final directory plus rename
  and the directory is chmodded `0700`;
- `EXMBO_SNAPSHOT_VERIFY=online` disables the fallback entirely (any other non-empty value is
  an error). Release builds set it through `build-portable.sh --release` or a non-empty
  `EXMBO_RELEASE_TAG`, and the release workflow sets it job-wide; releases therefore always
  require the live snapshot. `--require-launcher` is **not** a release marker (dev/battle-test
  builds pass it too). Local/Deck builds keep the fallback for repeated `--check` runs or a
  host outage.

The log distinguishes `verified online` from
`snapshot.ubuntu.com unavailable (HTTP 503); verified from cache`, both with the same
4-InRelease index digest. The `org.exmbo.ubuntu-index-sha256` image label is **not** accepted
as proof of verification: `build-portable.sh` derives it from the same pinned constants, so it
would also be present on an image built from a poisoned lock, and it cannot distinguish a
verified fetch from a cached one.

### Seeding the .deb store without snapshot.ubuntu.com

The store's trust anchor is the pinned, signature-verified `Packages` index, not the host that
serves the bytes. `build-portable.sh --seed-packages` therefore builds a store from ordinary
Ubuntu mirrors when the snapshot host is down:

1. It verifies the cached indices with the pinned SHA-256 values and `gpgv`, concatenates the
   verified `Packages` metadata into a local `file://` apt repository, and resolves the exact
   closure of the current `Containerfile.deck` pins (including transitive dependencies) with
   `apt-get install --print-uris --reinstall` inside a throwaway container from the **pinned
   base digest**, with `--network=none`. `--reinstall` makes every pinned package appear even if
   the base already has it, so the result satisfies the same Containerfile-pin validation the
   store uses.
2. For every resolved `Filename` it fetches `https://{archive,security}.ubuntu.com/ubuntu/<path>`
   and finally `https://snapshot.ubuntu.com/ubuntu/<snapshot>/<path>`, with `--max-redirs 0`
   (a redirect is refused and the next mirror is tried; bytes are hash-pinned anyway, so no
   cross-host Location is followed) and `--max-filesize` set to the index `Size`. A response is
   accepted only when its size equals the index size and its SHA-256 equals the verified index
   value; identity always comes from the index. Superseded versions may no longer be on the
   mirrors; those packages are reported by name/path and the seed fails without installing a
   partial store. `--max-filesize` is advisory for chunked responses that omit a length; the
   exact `Size` and SHA-256 checks after the download are the hard gate, so an untrusted mirror
   can at worst waste up to `--max-time` of transfer (integrity is unaffected). The resolver
   container mounts the scratch tree read-only and runs with `--cap-drop=ALL` and
   `no-new-privileges`; the host writes the plan with `O_EXCL|O_NOFOLLOW` in a fresh temp dir.
3. The result is written with the same layout, modes and atomic rename as capture, and is
   validated against the indices, the file set and the current Containerfile pins before it
   replaces the store. `deb_store_ready` accepts it unchanged.
   `--seed-packages` refuses release builds (`--release`/`EXMBO_RELEASE_TAG`) and honours
   `EXMBO_DEB_STORE_DISABLE=1`. Resolution starts from the pinned base image; the online path
   can keep a newer live-bootstrap dependency, while a seeded store installs the verified
   snapshot closure (the three CA packages are still version-asserted in both paths).

### Verified .deb store (image rebuilds)

`Containerfile.deck` installs its apt packages from snapshot.ubuntu.com, so a snapshot outage
blocked any image rebuild even with the verified index cache (that cache covers only the
preflight). A successful online image build now captures the exact `/var/cache/apt/archives` set
apt downloaded into `$XDG_CACHE_HOME/exmbo/debs/<snapshot>/` (`$HOME/.cache/...` fallback;
`EXMBO_DEB_STORE_DIR` overrides the base). `build-portable.sh --fetch-packages` captures from
an existing image without rebuilding.

- `manifest.tsv` (0600) records SHA-256, package, version, architecture, suite/component and
  file name, derived from the snapshot's `Packages` indices (pinned in the lock and
  signature-verified), never from the `.deb` headers. Only the exact
  `$suite.$component.Packages.xz` set for the pinned suites/components is trusted: any extra or
  unknown `*.Packages*` file in the indices directory refuses the store, so an unpinned index
  can never authorize a `.deb` (`ubuntu_snapshot_cache_verify` also rejects unexpected cached
  index files when it verifies `Packages`). `pool/*.deb` are 0600, directories are 0700, capture writes a
  temp directory and renames it into place, and no symlink is allowed below the cache base,
  which must be absolute with no `..`/newline component.
- The store is a transport cache, not a trust anchor. Before use, `build-portable.sh`
  re-verifies the cached `Packages` indices against their pinned SHA-256 values and `gpgv`,
  then checks the exact file set (no missing or extra files), every SHA-256, the
  manifest-to-index identity, and that the manifest satisfies the current Containerfile's
  pinned package list. Any mismatch refuses the store; the build then uses the online snapshot
  (or refuses when the host is down).
- When the store verifies, the image build mounts it read-only at `/opt/exmbo-debs` and passes
  `EXMBO_OFFLINE_DEBS=1` plus the SHA-256 of the validated manifest. The offline RUN copies only
  manifest-listed files into a container-private directory, checks the copied manifest against
  that build arg, and re-hashes every copied `.deb` against it. It then installs those exact
  files with `apt-get install` (no sources, empty lists, `--no-remove`, `--no-install-recommends`,
  `--allow-downgrades`, dead proxies) so apt orders Pre-Depends/Depends as an online build
  would; a plain `dpkg --unpack` in manifest order breaks Pre-Depends. This removes the host
  validate-then-mount window: a file swapped or added on the host after validation is either
  rejected by the manifest hash/in-RUN re-hash or simply not referenced. It reads no apt sources
  and makes no network requests. The rest of the image build still needs GitHub for the pinned
  source checkouts; the store replaces only the snapshot apt fetch.
- Release builds (`--release` or a non-empty `EXMBO_RELEASE_TAG`) and
  `EXMBO_SNAPSHOT_VERIFY=online` never use the store, and `EXMBO_DEB_STORE_DISABLE=1` disables
  it explicitly (including `--fetch-packages`, which then refuses to capture). Release images
  therefore always install packages from the live pinned snapshot and still fail closed during
  an outage. Rationale: the store is a per-machine apt archive; keeping the published path
  fully live keeps it auditable and avoids publishing from a local mirror, while both paths
  verify the same pinned hashes.
- Capture runs after a successful build and is best effort: it never changes the build result,
  and an incomplete/unexplained `.deb` set leaves the previous store untouched. The build
  image keeps `/var/cache/apt/archives` (its `docker-clean` hook is disabled for that RUN) so
  capture can read the exact set afterwards; this grows the local build image only, never the
  portable runtime or the AppImage. The CA stack is bootstrapped from the signed live archive
  by design; if it has moved past the snapshot pin, those explicitly listed
  `ca-certificates`/`openssl`/`libssl3t64` `.deb` bytes are not index-listed and are excluded
  from capture (any other unexplained `.deb` still refuses capture).
- Scope: `Containerfile.deck` only. `packaging/net-deps/Containerfile.linux` (jammy snapshot)
  and `packaging/wine/Containerfile` use the same snapshot pattern and can adopt the same
  mechanism with their own snapshot key and package pins. The untracked AppImage scratch
  Containerfile (`.agent-work/rc11/Containerfile.appimage`) apt-installs from the deck image's
  snapshot sources and would need the same mount/offline step. `Containerfile.shadnet` uses
  the live archive, and `Containerfile.build`, `Containerfile.server` and
  `packaging/net-deps/Containerfile.windows` are Fedora/Windows images; none are wired to the
  store.

## Residual trust (not claimed as fully solved)

- **OS package indices**: Ubuntu/LLVM apt metadata is still trusted through the keys in the
  digest-pinned base image or GitHub runner image. Transport is HTTPS, but the index
  signatures/keys and the runner image are trusted. Individual `.deb` versions are not all
  pinned. The digest-pinned Ubuntu base ships no CA bundle, so the image build performs one
  bootstrap `apt-get update` over the default HTTP sources to install `ca-certificates`;
  that index is still OpenPGP-verified by the base image's Ubuntu archive keyring, and every
  later update is forced to HTTPS. The CA stack (`ca-certificates`, `openssl`, `libssl3t64`)
  is then reinstalled from the snapshot and version-asserted, so the live archive remains
  only a bootstrap trust input; a version mismatch fails the build.
- **Registry/GitHub availability**: Docker Hub, GitHub Releases and `static.rust-lang.org`
  can serve different bytes if compromised, even over HTTPS. The lock detects a changed
  artifact, but a malicious lock update is a code-review problem.
- **Rust toolchain**: rustup fetches the 1.99.1 toolchain/channel manifest from
  `static.rust-lang.org`. The bootstrap is pinned; the per-toolchain artifact hashes are
  inside Rust's signed channel metadata.
- **Launcher crates**: `packaging/deck/launcher.sh` builds in the digest-pinned Rust
  bookworm image with Cargo networking to crates.io. `Cargo.lock` pins versions and crate
  checksums, but crates.io/registry availability and the lock update are still trust inputs.
- **LLVM apt index**: the key and transport are pinned, but the LLVM repository's index and
  packages remain upstream trust.
- **GitHub Actions runtime**: actions are commit-pinned, but the GitHub-hosted runner image
  (`ubuntu-24.04`) and its preinstalled tools are not digest-pinned.
- **Windows packaging**: `packaging/windows/{fetch_python,msys2_fetch}.py`,
  `cross-build.sh` and the launcher updater are owned by another worker (A) and are not
  changed here.
- **Legacy containers**: `Containerfile.server`, `Containerfile.build` and
  `Containerfile.shadnet` still use floating base images and unpinned packages. They are
  server/host-development paths, not the portable Deck release path; pin them in a
  separate change.
- **Legacy `container-build-inner.sh`**: the host/Fedora development path still uses tag
  clones and a floating Fedora base. It is explicitly deprecated and requires
  `EXMBO_LEGACY_BUILD=1` (except the developer `--test` route); it cannot be used by the
  release workflow.
- **Build container privileges**: the portable run is root inside a rootless Podman
  namespace (mapped to the invoking user) and keeps `--security-opt label=disable` because
  the workspace mount carries the host SELinux label. It drops all capabilities, blocks
  privilege escalation and has no network; the image build necessarily runs as root and
  needs network for the pinned apt/git inputs.
- **Escape-hatch naming**: `EXMBO_NO_CONTAINER=1` means "host" in `build.sh` but keeps
  the legacy Fedora container path in `build-container.sh`. Both are explicit opt-outs, not
  release defaults. `EXMBO_HOST_TOOLCHAIN=1` is the clearest legacy-host selector.
- **Deployed artifacts**: the existing Deck net/probe/GPU/launcher are legacy artifacts with
  their original absolute RUNPATH. They are not rebuilt or redeployed by this change. A new
  deploy requires a pinned `DECK_KNOWN_HOSTS` (no `StrictHostKeyChecking=no`), a hash check of
  the transferred stage before installation, and automatic rollback on a failed install or
  verification.

## Related hardening in this change

- S8: `portable_check_closure` enforces the complete non-system NEEDED closure and the
  `$ORIGIN`-only RUNPATH gate runs in the portable stage, AppImage packagers and deploy
  verification. Legacy deployed artifacts are still legacy and must not be reused as a
  release input.
- S9: shell-started gvnet logs are created/kept mode 0600. Bind/auth/LAN defaults are
  unchanged.

## Release-build policy

- Portable C/C++ artifacts: `build-portable.sh` only. It uses the digest-pinned
  `Containerfile.deck`, commit-pinned dependencies, `$ORIGIN`-only RUNPATH, undefined-only
  GLIBC/GLIBCXX caps, and complete dependency closure.
- Build container: `.containerignore` keeps `.agent-work`, `out`, user data and secrets out
  of the image context. The build run gets only its own `$SNAP/tmp`, `--cap-drop=ALL`,
  `--security-opt no-new-privileges`, and `--network=none` by default. Network is used only
  by `podman build` to fetch the pinned base/apt/git inputs and by the separately pinned
  launcher image to fetch Cargo.lock crates; the portable compile itself is offline.
- Linux AppImage: `build-portable.sh --release --require-launcher` then
  `packaging/linux/build.sh` with `EXMBO_APPIMAGE_PORTABLE=1` (the CI default). It packages
  the same 2.38 / GLIBCXX 3.4.32 runtime and portable launcher as the Deck artifact; there is
  no host 2.39 release route. `packaging/linux/ci-deps.sh` remains only for a legacy host
  debug build with `EXMBO_APPIMAGE_PORTABLE=0`.
- `build.sh --test` writes to `out-test/`, so it cannot overwrite the portable `out/` runtime.
  Explicit host/legacy builds remove `out/portable.sha256` and the stage pointer.
- Validation, `--check` and AppImage packaging never write production `out/`: they stage under
  `.agent-work` and package under `.agent-work/package`. Writing `out/` requires the explicit
  `EXMBO_INSTALL_OUT=1`/`--install-out` opt-in. Successful install backups are kept under
  `.agent-work/out-backups/`, not deleted with the temporary swap directory.
- The portable fast path verifies the staged `stage.sha256` bytes and compares a content
  hash of every build input (source, `third_party/`, scripts, tools, assets, launcher, packaging,
  root build scripts and Containerfiles) with the stamp recorded at the last build. It never
  inspects production `out/`, and any input change invalidates "up to date".
- `deploy.sh` requires the stage pointer to resolve under `.agent-work`, verifies the build's
  own `stage.sha256` instead of re-manifesting the directory, and transfers that same manifest.
- Runtime install is transactional: the complete runtime is assembled and closure-checked in
  `out/.portable-new.*`, swapped into place with backups, verified, and rolled back on any
  failure. `portable.sha256` is removed before the swap and published last.
- A missing or mismatched digest stops the build before execution/extraction. There is no
  "skip verification" switch. Downloads are streamed through a hard byte cap
  (`FETCH_MAX_BYTES`, default 1 GiB) in addition to curl's size hint.
- The release workflow runs both policy suites (`test-supply-chain.sh`,
  `test-portable-defaults.sh`) before the sudo build and again in **strict release mode**
  (`EXMBO_RELEASE=1`) after the stage exists. The suites print `N skipped`; release mode
  turns any skipped fixture check into a failure.
- GitHub release publishing is a separate job with `contents: write`; build jobs have
  `contents: read`.
