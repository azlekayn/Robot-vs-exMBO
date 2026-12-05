# Pinned Wine 10.0 gate image

`packaging/wine/Containerfile` builds the headless Wine used by `tests/win-net-wine.sh`
(DESIGN §9.2 T1). Wine is built from the upstream release tarball, not a distribution package:

- source: `https://dl.winehq.org/wine/source/10.0/wine-10.0.tar.xz`
- SHA-256: `c5e0b3f5f7efafb30e9cd4d9c624b85c583171d33549d933cd3402f341ac3601`
- signature: `wine-10.0.tar.xz.sign`, verified with `gpgv` against
  `keys/winehq.asc` (Alexandre Julliard, `DA23579A74D4AD9AF9D3F945CEFAC8EAAF17519D`)
- licence: LGPL-2.1-or-later (`COPYING.LIB`, `LICENSE`)

`manifest.json` records the URL, both hashes, the signer, the apt snapshot pins, the configure
flags and the final image digest. The build is console-only (`--enable-win64`, no X11/OpenGL/
Vulkan/audio/gnutls); the gate runs Windows console executables.

## Build

```sh
podman build --no-cache -t localhost/sanctuary-wine:10.0 \
    -f packaging/wine/Containerfile packaging/wine
podman image inspect --format '{{.Digest}}' localhost/sanctuary-wine:10.0
```

Put the digest into `manifest.json` under `image.digest`.

## Run the gate

```sh
# Build the Windows harness/golden and the Linux peer once, then run all cases.
tests/win-net-wine-build.sh
tests/win-net-wine.sh

# The shipped bytes: extract a tester ZIP and run W1–W6 against the packaged DLL/server.
tests/win-net-wine.sh --package /path/to/Robot-vs-exMBO-windows.zip
```

Ports start at 32333 (`--port-base`), so the production `31333/31334/31337` ports are never
bound. Evidence lands in `.agent-work/online/win-net/evidence/wine/<run>/`: `result.json`, the
per-case logs, `metadata.txt`, the W2/W3 P2P captures and the W5 fake-IGD recording.

## What this proves and what it does not

W1–W6 show the Windows binaries load, sign in, create/join matching2 rooms, exchange P2P UDP with
native Linux peers in both room-ownership directions, round-trip the protocol golden, skip SSDP
when UPnP is off and map through a recording fake IGD when it is on, and survive malformed frames.

Wine implements `ws2_32` over Linux sockets and stubs the Windows security APIs. A green run is
**functional/interop evidence only**; it is never security sign-off. The native shortlist in
DESIGN §9.8 (DACL, handle inheritance, `SO_EXCLUSIVEADDRUSE`, Windows Firewall, loader/DLL
planting, `WSAStartup`, Iris Xe Vulkan) still has to run on the Windows cabinets.
