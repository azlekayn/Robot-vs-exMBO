# Windows server (`gvnet-server.exe`)

This page is for the **server-only** Windows self-hosting path. It is separate
from the Linux/Deck instructions in [online-server.md](online-server.md) and
[network-module.md](network-module.md): those describe the existing Linux
server and launcher. The Windows package here contains only the matching server;
it does not contain the game, the launcher, WSL, Docker, or `libexmbonet`.

## What is supported

The server is a native console executable:

- TCP 31333: game matching.
- UDP 31334: signalling/STUN.
- TCP 31336: optional status/invite HTTP, loopback by default.
- UDP 31337: optional LAN discovery, only with `--announce` on a trusted LAN.

The protocol, room/lobby logic, limits and security checks are the same C++
implementation used on Linux. `gpu/bbnet/server/platform.cpp` is the only file
with native OS calls; `gvnet_server.cpp` contains the portable server logic.

Windows **game-client** support is a separate, unverified subject. This page
only claims a Windows **server** path, and only after the native Windows host +
Linux-client test below.

## Build (native Windows, MSYS2 CLANG64)

You only need this section to rebuild from source. The release zip already
contains a statically linked `gvnet-server.exe`, so the Windows test machine does
not need MSYS2 or a compiler. Only the server is built; no GPU, game or
launcher build is needed.

```bash
pacman -S --needed mingw-w64-clang-x86_64-{toolchain,cmake,ninja,protobuf}
bash tools/gvnet-server/windows/build.sh
bash tools/gvnet-server/windows/package.sh
```

The build output is `tools/gvnet-server/windows/build/gvnet-server.exe`.
`package.sh` writes `dist/gvnet-server-windows/` and
`dist/gvnet-server-windows.zip` with the server, the platform test, the start
scripts, the README, `LICENSE`, `LICENSES/`, `THIRD-PARTY-NOTICES.txt`,
`BUILD-INFO.txt`, `IMPORTS.txt` and `SHA256SUMS.txt`. It never copies game files
and never ships the predicate test.

The packager fails if either shipped executable imports a DLL that is not a
Windows system DLL; this build is a static closure and does not bundle a runtime.
It reads the licence texts from the pinned protobuf/abseil source trees when
`GVNET_PROTOBUF_SRC`/`GVNET_ABSL_SRC` are set, otherwise from the checked-in
fallbacks in `tools/gvnet-server/windows/licenses/`. `BUILD-INFO.txt` records the
git HEAD/dirty state, compiler/toolchain and dependency versions; `IMPORTS.txt`
comes from `llvm-readobj`/`objdump`; `SHA256SUMS.txt` covers every package file.
For a side-by-side reproduction without touching `dist/`, set
`GVNET_DIST_DIR` and `GVNET_STAGE_ROOT` to fresh directories.

The standalone CMake project is `tools/gvnet-server/CMakeLists.txt`. It is
independent of the GPU project's `EXMBO_NET AND NOT WIN32` guard and only
needs protobuf plus the platform adapter. `gpu/bbnet/CMakeLists.txt` still
builds the Linux server; `platform.cpp` was added there so the normal Linux
build keeps working.

## Start

Safe default (no LAN announcement):

```bat
start-gvnet-server.cmd
```

Trusted LAN (announces on UDP 31337):

```bat
start-gvnet-server-lan.cmd
```

Both bind `0.0.0.0:31333`, keep status on `127.0.0.1:31336`, and pass extra
arguments through. The server does **not** add firewall rules and does not
request administrator rights. The Windows firewall prompt, if it appears, must
be allowed on **Private** networks only. Do not expose TCP 31336 or UDP 31337 to
the internet.

For an internet-facing host, use the safe default (no `--announce`) and set
`GVNET_PASSWORD` in the environment. Host mode opens the configured matching port (TCP and its
UDP+1) and UDP 3658 with UPnP by default (the launcher's toggle); forward them by hand when the
router has no UPnP. A joining player needs no inbound port: its outbound game
traffic creates the NAT binding, and hole punching may still fail on a strict
carrier NAT.

## Build status and testing

The portable layer is verified on Linux:

- Linux server builds and runs in an isolated build directory.
- `gvnet-platform-test` passes (TCP/UDP/poll/atomic file/mode 0600 on POSIX, including the
  `--password-file`/`--status-token-file` error naming `chmod 600`; the Windows build
  additionally checks the owner-only status-file DACL (owner and ACE may be the token user or
  `BUILTIN\Administrators` as default owner; any other default owner is rejected; Wine's
  synthetic DACL is accepted only under Wine, with the real Unix mode set/read back through
  `fchmod`/`statx` on the same handle; group/other write and world access are refused, and raw
  Unix symlinks are rejected by an `st_dev`/`st_ino` check), the `AclBytesInUse`/ACE/SID
  bounds, its
  replacement path, open-target fail-closed behavior with the old body intact,
  temp cleanup, the stop flag and checked handler install/uninstall).
- `gvnet-server-predicate-test` passes (security/one-room-list/regional GameKey rules,
  including a room created under one code being listed, joined and signalled to other codes and to
  no code at all, duplicate sign-in across EU/US/JP SKUs, room cleanup once, raw-title spoof
  rejection, title isolation and the STUN binding-move predicates).
  The native Windows `build.sh` now builds this target too, so the Windows-only
  high-bit HTTP queue test compiles and can be run on Windows; it is not copied
  into the release ZIP.
- A loopback protocol run passes: password rejection, login/context/search,
  partial frame reads/writes, oversized-frame drop, room create, UDP STUN echo,
  token-protected status, status file, search/join, SIGTERM cleanup.

A full Windows executable has also been produced by a pinned cross-link
bridge, without adding it to the repository build:

- protobuf 6.33.5 (v33.5), matching the generated code's `PROTOBUF_VERSION`
  6033005, built with `optimize_for = LITE_RUNTIME` and abseil-cpp 20250512.1
  (the version pinned by that protobuf release).
- clang-cl 23.1.6 + lld-link against the MSVC CRT and Windows SDK, Release,
  static libprotobuf-lite and static C++ runtime (`/MT`).
- Result: `gvnet-server.exe` (1013248 bytes) and `gvnet-platform-test.exe`
  (257024 bytes), PE32+ console executables. The Windows predicate target
  (`gvnet-server-predicate-test.exe`, 935424 bytes) is also built but not
  shipped. Imports are only Windows system DLLs (KERNEL32, WS2_32, ADVAPI32,
  IPHLPAPI, SHELL32, dbghelp), so there is no DLL bundle. The status-file path
  imports `MoveFileExW` only; `ReplaceFileW` and `SetFileSecurityW` are gone.
- The round-26 review fixes are included: the bounded owner-only DACL verifier
  validates the SD header, owner SID, `AclSize`/`AclBytesInUse`, `AceSize`,
  ACE type/flags/mask and every SID length against the supplied buffer before
  calling `IsValidSid`/`GetLengthSid`; the status writer creates a fully
  protected owner-only `CREATE_NEW` temp before writing, verifies it, and
  publishes only with `MoveFileExW` (no `ReplaceFile` repair fallback), failing
  closed with the old body intact when the target is open/locked and reporting
  temp-cleanup failures; the termination callback is `std::atomic` with a
  lock-free assertion on the POSIX path, a `sig_atomic_t` installed flag and a
  checked uninstall. Round 25 remains: pointer-sized SOCKET through the HTTP
  helpers, one-time raw-title canonicalization for duplicate sign-in, checked
  critical non-blocking options, discovery close/disable on setup failure, and
  UTF-16→UTF-8 command-line paths.
- The redistributable ZIP also contains `THIRD-PARTY-NOTICES.txt`,
  `BUILD-INFO.txt`, `IMPORTS.txt`, `SHA256SUMS.txt` and `LICENSES/` with the
  actual protobuf, abseil, utf8_range, LLVM and Microsoft runtime notices.

The cross-linked executables have **not** been run on Windows here. That is the
next gate: run `gvnet-platform-test.exe` on the Windows box (expect
`OK: platform wrapper tests`), `gvnet-server-predicate-test.exe` if built
locally (expect the predicate OK line), then the room/search/join/signalling/1v1
test. A cross-build is not proof that Windows works. The MSYS2 build above
remains the reproducible alternative.

## Acceptance test (Windows host + Linux clients)

1. Build and start the Windows server on the Windows box.
2. From Linux, build `tools/shadnet-ping.c` (`cc -O2 -o /tmp/shadnet-ping
   tools/shadnet-ping.c`, or the `shadnet-ping` CMake target in
   `tools/gvnet-server/CMakeLists.txt`) and run it against `<WINDOWS-IP>:31333`:
   login, context, create, search, join.
3. Use Linux desktop/Deck game clients in Join mode:
   sign-in, room search/create/join/leave, room data, user info, signalling,
   then 1v1.
4. Test discovery with the Linux launcher and `start-gvnet-server-lan.cmd` on
   the same LAN.
5. Test console stop, restart, port conflict, firewall Private profile, and the
   unsigned-exe SmartScreen prompt.

Do not call Windows self-hosting supported until step 3 passes. Cross-compile,
Wine, and GitHub Windows CI can catch build/localhost problems but cannot prove
real LAN broadcast, firewall prompts, SmartScreen, UI, or performance.

## Troubleshooting

- `address already in use`: another process owns 31333/31334/31336/31337.
- `access denied`: firewall/security software or an address the account cannot
  bind.
- Clients connect but cannot see rooms: check that they report the same game title group
  (CUSA15000/CUSA18683/CUSA18758/CUSA15006). The room code does not matter — one server has one room list
  (rc13+) — so different codes, or a LAN client with none, still see the same rooms.
- No LAN discovery: use the LAN script, keep the network profile Private, and
  allow UDP 31337 on the LAN only.
- Players behind one public NAT share a public source IP. UDP/STUN binding
  authentication uses that source IP plus the signed-in NPID, not the public
  UDP port, so a same-IP packet can move that IP's binding; the server still
  requires the STUN NPID to match a signed-in TCP owner. This is a known
  limitation for players sharing one public IP, not a new protocol mode.
- Forced stop: `taskkill /F` leaves the status file; the next start replaces it.
  A normal Ctrl+C removes it.

## Files

- `gpu/bbnet/server/platform.h`, `platform.cpp`: portable socket/interface/
  lifecycle/atomic-file adapter.
- `gpu/bbnet/server/platform_test.cpp`: focused adapter tests.
- `gpu/bbnet/server/gvnet_server.cpp`: server logic, now platform-neutral.
- `tools/gvnet-server/CMakeLists.txt`: standalone server build.
- `tools/gvnet-server/windows/`: native build/package scripts, start scripts,
  and the package README.
- `tools/gvnet-server/windows/licenses/`: checked-in licence/notice texts used
  by `package.sh` when the protobuf/abseil source trees are not supplied.
