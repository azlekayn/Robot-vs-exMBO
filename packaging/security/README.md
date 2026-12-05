# Supply-chain lock and residual trust

This directory pins the mutable inputs used by the Linux/Deck portable build and release CI.
The lock is reviewed data, not a signature scheme by itself.

## Files

- `upstream-lock.sh`: base-image digests, Rust bootstrap URL/digest, appimagetool
  version/URL/digest, LLVM key URL/digest/fingerprint, full git commit SHAs, VMA header
  digest, and GitHub Actions commit SHAs.
- `fetch-verified.sh`: HTTPS-only downloader that refuses a missing/invalid SHA-256 and
  removes the partial file on mismatch. There is no skip/fallback path.
- `test-supply-chain.sh`: offline regression tests for missing/mismatched digests, URL
  policy, lock shape, action pinning, apt transport, and malicious RUNPATH closure.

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
- Linux AppImage: `build-portable.sh --require-launcher` then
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
