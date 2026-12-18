# Portable build policy (desktop + Deck)

This is the supported release path for the C/C++ runtime. It builds one artifact set in
`localhost/exmbo-deck:24.04` (Ubuntu 24.04, glibc 2.39 builder) and installs the same
bytes on the desktop and the Deck.

## Commands

```bash
# validation/default: build and stage under .agent-work; production out/ is untouched
bash build-portable.sh

# release build: fail if the portable launcher is not staged; still does not touch out/
bash build-portable.sh --require-launcher

# explicitly install the built runtime into production out/ (only after review)
EXMBO_INSTALL_OUT=1 bash build-portable.sh --require-launcher
# or: bash build-portable.sh --install-out --require-launcher

# package-only (do not touch the repo's out/ runtime)
bash build-portable.sh --no-runtime-out

# validation without building (fails on a stale/unlabelled image)
bash build-portable.sh --check

# legacy host/Fedora development build (tests, troubleshooting only)
EXMBO_HOST_TOOLCHAIN=1 bash build.sh
```

`bash build.sh` and `bash build-container.sh` route to `build-portable.sh` by default.
`build.sh --test` stays on the host toolchain and writes `out-test/`, so it cannot overwrite
the portable `out/` runtime. An explicit host/legacy build removes `out/portable.sha256` and
the stage pointer. `EXMBO_HOST_TOOLCHAIN=1` is the only supported way to get the legacy
host/`Containerfile.build` path.

## Outputs

- Portable source snapshot and build tree:
  `REPO/.agent-work/deck-deploy/build-cache/portable-<stamp>/`
- Staged release tree:
  `.../src/out/deck/stage/Robot-vs-exMBO/`
- Runtime copy used by `run.sh`: `REPO/out/` plus `REPO/out/usr/lib/`, **only** when
  `EXMBO_INSTALL_OUT=1`/`--install-out` is given. Validation, `--check` and AppImage
  packaging never write production `out/`; they read the stage under `.agent-work`.
  The binaries are byte-identical to the staged ones.
  The install is transactional: a complete private tree is closure-checked, swapped in with
  backups, verified, and rolled back on failure. `out/portable.sha256` is published last.
- Pointer file:
  `REPO/.agent-work/deck-deploy/portable-stage-current.txt`
- Stage manifest:
  `.../src/out/deck/stage.sha256`

## Compatibility ceilings

The same `packaging/deck/portable-gate.sh` is used by the builder, the AppImage packager,
the staging script and the deploy verifier.

- GLIBC: `2.38` maximum required symbol.
- GLIBCXX: `3.4.32` maximum **undefined** symbol.
- Bundled `libstdc++.so.6` is allowed to define newer symbols (Ubuntu 24.04 defines
  `GLIBCXX_3.4.33`); definitions are not requirements. Only undefined symbols are checked.
- Absolute `RPATH`/`RUNPATH` components are rejected. Portable binaries use `$ORIGIN`
  components only; the package runtime also sets `LD_LIBRARY_PATH` to `usr/lib`.
- The fast path verifies `out/portable.sha256` against the installed bytes and the staged
  `stage.sha256` against the stage, plus the manifest's runtime closure, before skipping.

## RUNPATH policy

The same binary works in the package layout (`bin/`, `bin/gpu/`, `usr/lib/`) and the
repo runtime layout (`out/`, `out/gpu/`, `out/usr/lib/`):

- probe: `$ORIGIN/gpu:$ORIGIN/usr/lib:$ORIGIN/../usr/lib`
- GPU/net/server: `$ORIGIN:$ORIGIN/../usr/lib:$ORIGIN/../../usr/lib`
- bundled `usr/lib` libraries: `$ORIGIN` (no absolute `/usr/local/lib` prefix)

No `/tmp`, `/mnt`, `/home`, `/src`, host checkout or `.agent-work` path may remain in a
staged ELF.

## Interfaces for other workers

- `build-portable.sh [--check] [--force] [--install-out] [--no-runtime-out]
  [--require-launcher] [--launcher PATH] [--source DIR] [--build-dir DIR]`
- `EXMBO_INSTALL_OUT=1` is the explicit production `out/` install opt-in; the default is
  stage-only under `.agent-work`.
- `EXMBO_PACKAGE_DIR` (default `.agent-work/package`) is AppDir/appimagetool scratch;
  packaging reads `EXMBO_PORTABLE_OUT` or the stage pointer, never production `out/`.
- `EXMBO_MAX_GLIBC` (default `2.38`)
- `EXMBO_MAX_GLIBCXX` (default `3.4.32`)
- `EXMBO_PORTABLE=0` keeps the legacy path in `build.sh`/`build-container.sh`
- `EXMBO_HOST_TOOLCHAIN=1` selects the legacy host/Fedora build
- `EXMBO_NO_CONTAINER=1` keeps the old force-host-build behavior
- `EXMBO_REBUILD_IMAGE=1` forces a `Containerfile.deck` image rebuild
- `EXMBO_BUILD_NETWORK=1` allows the build container network (fallback clones only; the
  default is `--network=none`)
- `packaging/deck/portable-gate.sh` exports:
  `portable_version_gt`, `portable_check_caps`, `portable_check_runpaths`,
  `portable_check_closure`, `portable_check_manifest_closure`, `verify_manifest`,
  `stage_manifest_ok`
- The image is trusted only when its `org.exmbo.containerfile-sha`,
  `org.exmbo.upstream-lock-sha` and `org.exmbo.base-image-digest` labels match
  the current files; rebuild with `EXMBO_REBUILD_IMAGE=1`.
- The build context is filtered by `.containerignore`; the build container gets only its own
  scratch directory, `--cap-drop=ALL`, `no-new-privileges`, and `--network=none` by default.
- Linux AppImage: run `packaging/deck/launcher.sh`, then
  `build-portable.sh --release --require-launcher` (a release build; `--release` or a set
  `EXMBO_RELEASE_TAG` keeps the Ubuntu snapshot check online-only), then
  `packaging/linux/build.sh` with `EXMBO_APPIMAGE_PORTABLE=1` (the CI default). It packages the
  same 2.38 set.

## Legacy artifacts not retrofitted

The already-deployed stages and backups are left unchanged:

- Deck r3 net `9b243ed8…` (its RUNPATH still contains an old `/tmp` path)
- Deck probe `02d15a85…`, GPU `3160e734…`, launcher `862d4f3c…`
- `.agent-work/deck-deploy/r3-net-stage-20261201-213310`
- `.agent-work/deck-deploy/runtime-stage-20261201-190212`
- `.agent-work/deck-deploy/launcher-stage-20261201-200528`
- `.agent-work/deck-deploy/build-cache/r3-deck-net-20261201-212624`

They are reference/compatibility evidence, not rebuilt by this change. The new gate flags
their legacy absolute RUNPATH if used as a release input; that is intentional.

## Supply chain and closure

- `packaging/security/upstream-lock.sh` pins base-image digests, Rust bootstrap, appimagetool,
  LLVM key/digest/fingerprint, full git commits and GitHub Action commits.
- `packaging/security/fetch-verified.sh` refuses missing/invalid digests before fetching and
  removes a mismatched partial download. There is no skip/fallback.
- `portable_check_closure` requires every non-system NEEDED library to be bundled and every
  packaged ELF to resolve with only the package paths.
- `tools/gvnet-start.sh` and `tools/gvnet-server/mbserver` create server logs owner-only
  (0600); this changes no bind/auth/LAN default.

## Scope

The matched test and review remain **one user / one device**. Do not claim full online,
multiuser or zero-race support from this build policy.
