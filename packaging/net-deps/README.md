# Network dependency set (Linux + Windows)

One pinned, source-built, static dependency set for `libexmbonet.so`, `exmbonet.dll` and
`gvnet-server`. The same seven source pins (plus vendored wepoll) are built for both OSes; the OS
shims (epoll/wepoll, BSD sockets/Winsock, DACLs, firewall, loader) remain OS-specific.

- `manifest.json` — authoritative pins, URLs, SHA-256s, licences, provenance and build options.
- `build.sh` — Podman entry point (`linux` or `windows`).
- `build-inner.sh` — the actual source build (runs in the container).
- `Containerfile.linux` — digest-pinned Ubuntu 22.04 (glibc 2.35, GCC 11), apt snapshot
  `20261202T170000Z` with version-pinned packages; `jammy-backports` is removed from the sources
  because nothing needs it.
- `Containerfile.windows` — digest-pinned `exmbo-winclient:3`; no package manager runs. The Perl
  core modules OpenSSL's Configure needs but the image omits are vendored under `perl/`, and the
  XS `Time::Piece` comes from the pinned Fedora RPM in `rpms/`.
- `keys/` — vendored OpenPGP public keys (fingerprints asserted) for build-time signature checks.
- `SHA256SUMS` — hashes for the source archives, vendored keys/Perl/RPM, licence texts and wepoll
  files.
- The vendored Perl modules and the `Time::Piece` RPM are build tooling only: the full Perl
  `Artistic` and `Copying` (GPL-1.0) texts and the Time::Piece Powerdog BSD-2-Clause notice are
  tracked under `licenses/`, even though none of this is linked into or shipped with the module
  or server.
- `windows-toolchain.cmake` — MSYS2 CLANG64 sysroot + the pinned prefix.
- `licenses/`, `wepoll/` — tracked licence texts (including the Perl, Time::Piece and wepoll
  texts) and the vendored wepoll files.
- `verify-licenses.sh` — byte-compares the tracked licence texts with the upstream archives,
  including Perl's `Artistic`/`Copying` and the normalised Time::Piece BSD notice from the pinned
  `perl-5.44.0.tar.gz`.

## Build

```sh
packaging/net-deps/build.sh linux
packaging/net-deps/build.sh windows
```

Outputs default to `.agent-work/net-deps/{linux,windows}`. The production `out/` tree is never
written. The container builds with `NETDEPS_PREFIX=/opt/netdeps` and bind-mounts the host output
there, so static-archive debug info never records the workspace. Module builds also map the
prefix to `/opt/netdeps`; the asset gate rejects host-workspace path markers in the shipped
module. Then configure the port with `-DEXMBO_NET_DEPS_ROOT=<prefix>` (both
OSes; the CMake configure fails if the prefix is missing or incomplete).

Linux needs an older glibc base than the 2.38/GLIBCXX_3.4.32 ceiling. Both base images are pinned
by digest and the Linux packages come from the reviewed apt snapshot, so a rebuild does not pick
up a new compiler or headers. The Windows build uses the existing MSYS2 CLANG64 sysroot (a
separate reviewed input); populate it once from the approved mirror:

```sh
python3 -I packaging/windows/msys2_fetch.py --mirror .agent-work/windows-mirror \
    .agent-work/windows-mirror/clang64.db .agent-work/net-deps/windows-sysroot/cache \
    .agent-work/net-deps/windows-sysroot/root \
    crt-git headers-git winpthreads libc++ libunwind compiler-rt vulkan-headers
```

## Verification

- Every asset is re-hashed before extraction and the build fails closed on a mismatch. The Perl
  source tarball is fetched only as the licence/provenance reference for the vendored build-tool
  modules; it is not compiled here.
- Upstream signatures are verified during the source build: OpenSSL, zlib, miniupnpc and nlohmann
  (`json.hpp` and the `json.tar.xz` licence archive) through `gpgv` with per-component keyrings
  built from `keys/`; the key fingerprints are asserted first. protobuf/abseil are unsigned
  release tarballs and fmt's Sigstore attestation is not verified in-build (no cosign/Fulcio);
  both are recorded as review-time provenance limitations in `manifest.json`.
- `build-inner.sh` asserts the Linux `protoc --version` is 36.2, the static OpenSSL headers are
  4.1.1, `libcrypto.a` carries the `OPENSSL 4.1.1` version text, and all required static archives
  exist; Windows reuses the Linux protoc pair and does not build a Windows protoc. Both targets
  are checked.
- The module links `gpu/bbnet/net_deps_build_info.cpp` (header `static_assert` plus
  `OpenSSL_version()` kept by `--undefined`); `tests/net-deps-version-assert.sh` checks a built
  `.so`/`.dll` for the pinned string, and `build.sh` plus the Windows package smoke run it.
- OpenSSL is built `no-shared no-module no-apps`, so the default provider is compiled into
  `libcrypto.a` and there are no loadable provider DLLs.
- `verify-licenses.sh` checks the tracked licence texts against the archives, including the
  nlohmann MIT text from the `json-3.12.0.tar.xz` licence archive the build fetches.
- The module build asserts no `libprotobuf`/`libssl`/`libcrypto`/`libz`/`libminiupnpc`/`libfmt`
  `NEEDED` entries and no absolute/build-prefix RUNPATH (`tests/run-security-net-tests.sh` plus
  the portable caps gate).
- The host golden driver uses this prefix's 36.2 `protoc` and full `libprotobuf.a`; the shipping
  module/server use `libprotobuf-lite.a` from the same tree.

## OpenSSL static CVE response

The network maintainer watches OpenSSL advisories monthly and on every OpenSSL announcement. A new
pin means: update `manifest.json` (with `reviewed_at` and the CVE check), rebuild both targets,
re-run the semantic golden and the native Linux/Windows matrix, then ship the new
`libexmbonet.so` and `exmbonet.dll`. On Windows the DLL hash pin is regenerated from the
final bytes, so the exe is rebuilt and shipped as a matched pair. If a critical fix cannot wait for
the pinned rebuild, the documented fallback is to disable HTTPS or (Linux only) temporarily use the
OS OpenSSL; that is an explicit exception to the one-set rule.
