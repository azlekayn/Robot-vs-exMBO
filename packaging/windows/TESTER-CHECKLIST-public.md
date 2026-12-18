# Online play on Windows: tester checklist

This is the native Windows checklist for LAN Battle and the launcher's 16-character room-code
lobbies. It covers the Windows client and server only.

## Before you start

1. Verify the ZIP SHA-256 from the release page or the `SHA256SUMS` file. Extract to a normal
   user folder (portable run); do not run from inside the ZIP.
2. Start `exMBO-Launcher.exe`. If SmartScreen appears, choose More info -> Run anyway. The build
   is not code-signed.
3. Allow **Private networks only** if Windows asks, or run an Administrator PowerShell in the
   package root:
   ```powershell
   .\firewall.ps1 -Action Add
   .\firewall.ps1 -Action Status
   ```
   The rules cover client UDP 3658, server TCP 31333, UDP 31334 and UDP 31337 on
   Private + LocalSubnet. Public and Domain stay blocked. UPnP maps the router; it does not
   replace the local rule.
4. Keep the package and its data on NTFS. The host room code needs a protected owner-only DACL;
   a FAT32/exFAT stick cannot store it and the launcher refuses rather than weakening it.

## Test rows

- **LAN, Windows to Windows:** one player hosts, the other joins on the same LAN; repeat with
  the roles swapped.
- **Internet room code, Windows to Linux host:** join with the 16-character code. LAN discovery
  is not expected over the internet.
- **Three players:** add a third player if the mode allows.
- **Host code:** create a room, copy the code and invite link, join from the second PC, and
  confirm the room appears under the same code.

Record the result for each row: pass/fail, the mode, the Windows version, the GPU/driver, and
whether the firewall prompt appeared.

## Sending logs

Use **Advanced -> Troubleshooting -> Collect logs**. It writes one ZIP to the Desktop (or
Downloads) and opens the folder. The ZIP contains the net-diag sessions, `last_run.log`,
`last_crash.log` and `BUILD-INFO`; the run/crash logs are redacted (home path, NPID/account,
tokens, passwords, room codes and IPs; an IP keeps only its network class).

Net diagnostics are on by default. The **Network -> Connection diagnostics** toggle turns them
off. Review the ZIP before sharing it. Never add `settings.json`, saves, a room code, a password
or a bearer token.

## If something fails

- Module hash check fails, the firewall rule is on Public, or the diag file is not owner-only:
  stop and report; do not work around it.
- The game does not open: open Advanced -> Log, then collect logs and send the ZIP.
- Cleanup: run `.\firewall.ps1 -Action Remove` as Administrator, delete the extracted folder,
  then confirm `.\firewall.ps1 -Action Status` reports no rules.
