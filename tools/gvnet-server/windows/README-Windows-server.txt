gvnet-server for Windows
=======================

This is the standalone matching server for Robot vs exMBO (MOBILE SUIT GUNDAM
EXTREME VS. MAXI BOOST ON). It is a native Windows console program: it does not
need WSL, Docker, a Linux server, the game, or the launcher.

The package contains gvnet-server.exe, the optional gvnet-platform-test.exe,
the start scripts, this README, LICENSE, THIRD-PARTY-NOTICES.txt,
BUILD-INFO.txt, IMPORTS.txt, SHA256SUMS.txt and the LICENSES/ directory. The
server links protobuf-lite and the C++ runtime statically, so it needs no MSYS2
installation and no extra DLLs beyond the Windows system DLLs. It contains no
game files.

Start
-----
1. Extract the whole zip, for example C:\Games\gvnet-server-windows.
2. Run "start-gvnet-server.cmd" for the safe default (no LAN announcement), or
   "start-gvnet-server-lan.cmd" on a trusted LAN.
3. If Windows Defender Firewall asks, allow Private networks only. Do not allow
   Public networks. The server does not create firewall rules and never needs
   administrator rights for the normal LAN case.
4. Press Ctrl+C to stop. The server removes its status file and closes its
   sockets on a normal stop. A forced stop (taskkill /F) may leave the status
   file until the next start.

The two scripts use the same game bind and differ only in discovery:

  start-gvnet-server.cmd      --bind 0.0.0.0 --port 31333, no --announce,
                              status on 127.0.0.1:31336
  start-gvnet-server-lan.cmd  the same, plus --discovery-port 31337 --announce,
                              status on 127.0.0.1:31336

Use the first for internet play. Use the LAN script only on a trusted LAN; its
UDP 31337 announcement is opt-in. Both scripts cd to their own folder and run
gvnet-server.exe from the extracted zip.

Verify the download
-------------------
SHA256SUMS.txt lists the hash of every file in this package. On Windows:

    certutil -hashfile gvnet-server.exe SHA256
    certutil -hashfile gvnet-platform-test.exe SHA256

or use PowerShell Get-FileHash. IMPORTS.txt contains the full DLL/function
import audit for both executables; every imported DLL is a Windows system DLL
(KERNEL32, WS2_32, ADVAPI32, IPHLPAPI, SHELL32 on the server, and dbghelp).

Ports
-----
TCP 31333  game matching (clients connect here)
UDP 31334  signalling/STUN (TCP port + 1)
TCP 31336  HTTP /healthz, /status, /join (loopback only by default)
UDP 31337  optional LAN discovery (LAN script only; trusted LAN only)

Do not expose TCP 31336 or UDP 31337 to the internet. For internet play, forward
TCP 31333 and UDP 31334 to the Windows machine; each player still needs UDP 3658
reachable for the peer-to-peer game traffic.

Players behind one public NAT share a public source IP. UDP/STUN binding
authentication uses that source IP plus the signed-in NPID, not the public UDP
port, so a same-IP packet can move that IP's binding; the server still requires
the STUN NPID to match a signed-in TCP owner. This is a known limitation for
players sharing one public IP, not a new protocol mode.

Linux players
-------------
In the launcher choose Online play = Join and use:

    <WINDOWS-IP>:31333

The Linux launcher can also find a host announced by start-gvnet-server-lan.cmd
on the same LAN. The server only matches; gameplay is peer-to-peer.

Password
--------
The default is an open server. For a password, set GVNET_PASSWORD in the
environment before starting, for example:

    set GVNET_PASSWORD=choose-something-long
    start-gvnet-server.cmd

Use the same password in the Linux launcher's join settings. Do not put the
password in a shortcut or a command line.

Status
------
On the Windows machine:

    curl http://127.0.0.1:31336/healthz
    curl http://127.0.0.1:31336/status

If a status token is set (GVNET_STATUS_TOKEN), send
"Authorization: Bearer <token>". Player names/room detail are protected; lobby
codes and player IP addresses are never in /status.

Firewall / SmartScreen
----------------------
Windows may show "Windows protected your PC" because the executable is not
digitally signed. Choose More info -> Run anyway. The firewall prompt is normal
for a program that listens on a port. If there is no prompt on a headless
machine, an administrator can add an inbound rule for this program and Private
profile; that is optional and is not done automatically.

If the server cannot bind:
- "address already in use": another server is on 31333/31334/31336/31337.
- "access denied": firewall/security software or an address the account cannot
  bind.
- Nothing connects: check the network profile is Private and the firewall rule
  covers this program, TCP 31333 and UDP 31334.

Status of this build
--------------------
This is the server-only portability path. The protocol, queues, lobby grouping,
limits and security checks are shared with the Linux server.

This package was produced by the pinned cross-link bridge: upstream protobuf
6.33.5 built with LITE_RUNTIME (the schema option), abseil-cpp 20250512.1,
clang-cl/lld with the MSVC CRT and Windows SDK, and the static C++ runtime
(/MT). The server imports only Windows system DLLs (KERNEL32, WS2_32, ADVAPI32,
IPHLPAPI, SHELL32, dbghelp). It has been cross-linked here, not yet run on
Windows. This ZIP is provisional and makes no Windows-verified claim.

Please smoke-test it on the Windows machine:

    gvnet-platform-test.exe
    (expect: OK: platform wrapper tests; on a console it also reports the
     console stop handler and checks the status file DACL, crafted malformed
     descriptors, replacement and open-target fail-closed cleanup)

    start-gvnet-server.cmd
    (then, from another machine, test healthz and a real room search/join)

The round-26 review fixes are in this build: HTTP helpers take the native
pointer-sized SOCKET; duplicate sign-in compares the raw title only once; the
Windows status file is created with a protected owner-only DACL before writing,
verified with a bounded descriptor verifier, and published only with
MoveFileExW (no ReplaceFile repair fallback, so an open/locked target leaves the
old body and ACL and fails closed); the termination callback is atomic with a
checked install/uninstall. Round 25 also checked critical socket options,
closes/disables discovery on setup failure, and converts the Windows command
line to UTF-8.

The MSYS2 build steps in docs/windows-server.md remain the reproducible
alternative. A native Windows run still needs the real room/search/join/
signalling/1v1 test with Linux clients; a cross-build alone is not proof.
Report the exact Windows version, network profile and the output of the start
script with any problem.

Licence and third-party notices
-------------------------------
gvnet-server is GPL-2.0-or-later; see LICENSE. The executables also contain
protobuf 6.33.5 (BSD-3-Clause), abseil-cpp 20250512.1 (Apache-2.0) and
utf8_range (MIT), and statically link the Microsoft Visual C++ runtime under
Microsoft's terms. Full texts are in LICENSES/. See THIRD-PARTY-NOTICES.txt
for component versions and source SHA256 values, and BUILD-INFO.txt for the
exact build provenance. The source is in gpu/bbnet/server and
tools/gvnet-server.
