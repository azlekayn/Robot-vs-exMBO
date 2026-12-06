# Windows online play: install, trust and tester checklist

This is the user-facing guide for the Windows online test build: LAN play plus 16-character room
codes. It covers the Windows client and server only; Linux/Deck keep their existing instructions.
The design details are in `docs/network-module.md` and `docs/windows-server.md`.

## Install/trust model

- **One launcher:** `exMBO-Launcher.exe` at the package root opens the launcher; pass `--play`
  (for example from a Steam launch option or a desktop shortcut) to start the game directly.
  `bin\exmbo.exe` is the game runtime and stays where it is.
- **Portable ZIP:** a **user-trusted install**. The embedded module SHA-256 catches a corrupted or
  mismatched `exmbonet.dll`/`exmbo.exe` pair; it is **not** an integrity boundary,
  because the install directory (and the exe) are writable by the user. Do not claim otherwise.
- **Per-machine installer:** the sign-off configuration. It installs under
  `%ProgramFiles%\Robot-vs-exMBO`, where the install-directory ACL is admin-only and the hash pin is
  a real second layer.
- The DLL and exe are a matched pair. A DLL-only replacement is rejected and online play falls back
  to offline play.

## Firewall

The game and the server never add rules, never elevate and never disable the firewall. If Windows
prompts on the first online run, allow **Private networks only**. To add the rules yourself:

```powershell
# Administrator PowerShell, from the extracted package root
.\firewall.ps1 -Action Add
.\firewall.ps1 -Action Status
.\firewall.ps1 -Action Remove
```

The rules cover client UDP 3658, server TCP 31333, UDP 31334 and UDP 31337, all on Private +
LocalSubnet. Public/Domain stay blocked. UPnP maps the router; it does not replace the local rule.

## UPnP (opening the ports automatically)

Host mode has **Open ports automatically (UPnP)** on by default on the Network page. While the
host server runs, it asks the router for the configured matching port (TCP and its UDP+1) and
UDP 3658 only, to this PC's LAN address, with a one-hour lease renewed every thirty minutes. A
normal Stop or launcher exit deletes them: the launcher asks the bundled server to stop through its
loopback status port and waits briefly before any force-kill, which would leave a mapping until
the lease ends. Joiners map nothing. The
launcher shows whether the router accepted the mapping. If it says the server is not running,
press **Host** again; if it says no router, that the router refused, or that you are behind
carrier-grade NAT, see **If you cannot host** below. Unchecking the toggle, or setting
`EXMBO_UPNP=0` (or the legacy `SANCTUARY_UPNP=0`), disables it. This switch is the host server's
only; the game module's own UPnP client is disabled by design and `run.py` forces it off on every
launch path, so `gvnet-server`'s mapper is the only one. The Windows firewall rule is still
required: UPnP only changes the router, not the local firewall.

A mapping makes the ports reachable from the internet while it exists. Every internet peer still
has to present the host's registered 16-character room code; the server never publishes the code
or the host's address. Remove the mapping by stopping the server normally, and check the router
after a crash.

### If you cannot host

1. Press **Host** again with **Open ports automatically (UPnP)** on; the launcher retries the map.
2. No UPnP, or the router refused: forward the matching port (TCP, default 31333), the next port
   (UDP, default 31334) and UDP 3658 to this PC, then host again.
3. Carrier-grade NAT (the launcher says the router's WAN address is private): forwarding cannot
   work. Let another player host, or use a VPN such as Tailscale.
4. Only one player needs to host. In a 2v2 the relay covers a pair that still cannot connect
   directly, so do not spend the session on router settings — note the message and move on.

## Cleanup

When you are done testing, remove everything the package added:

1. As Administrator, from the extracted package root, run `.\firewall.ps1 -Action Remove`.
2. If you allowed a Windows firewall prompt instead, delete that rule by hand (Windows Firewall ->
   Advanced settings -> Inbound Rules) for `exmbo.exe` and `gvnet-server.exe`; the script
   only removes the rules it created.
3. Delete the extracted `Robot-vs-exMBO-windows` folder. That removes the game files you installed,
   saves, settings, caches and `user\net-diag\*.jsonl`. Keep `user\` first only if you want to
   report a problem.
4. Run `.\firewall.ps1 -Action Status` (before deleting the folder) to confirm the rules are gone.
   Nothing is installed elsewhere: no services, no registry keys, no scheduled tasks.

## Host room-code storage

The launcher keeps the Host code in `%LOCALAPPDATA%\Robot-vs-exMBO\gvnet\room-codes`, not in
the portable port folder. On native Windows the guarantee is the file's DACL: it is created with
the token user's protected owner-only DACL, and the launcher accepts the token user, or
`BUILTIN\Administrators` when that is the token's default owner, as "this user". An elevated
administrator token (whose default owner is often `BUILTIN\Administrators`) therefore agrees with
the creator; any other default-owner SID is rejected. Native Windows has no Unix mode bits, so
`0600`/`0700` are not the native rule.

Under Wine/Proton the Windows DACL is synthetic and the Unix inode is the real boundary. On a
Linux/Proton x86-64 host the launcher asks Wine for the Unix descriptor behind the exact file
handle, then sets and reads back `0600` (file) or `0700` (folder) with the host `fchmod`/`statx`
calls. The host is identified with `wine_get_host_version`, not a `Z:` drive or a prefix file; a
non-Linux host, an i386/WoW64 build or a mode that does not stick fails closed. `statx` needs
Linux 4.11+; a sandbox that blocks it fails closed too.

Reads trust exactly `0600`/`0700`. Any group or other **write** bit (`0660`, `0770`, `0620`,
`0602`, ...) is refused outright and the file is not modified: another account may already have
changed it. World read/execute is refused too. Only the patch-11 group-**read**-only shapes
(`0640`, and `0750` for the files and folders patch 11 wrote) are tightened in place. A `0640` `settings.json` keeps its room code,
passwords and tokens, but its `server_start_command`/`server_stop_command` are dropped and the
file is rewritten `0600`, so a later run cannot execute them; save the settings and re-enter the
commands to use them again, and **rotate the room code** if the file was exposed.

A new secret is created host-side with `O_CREAT|O_EXCL|O_NOFOLLOW` before Wine sees the name,
so a dangling Unix symlink cannot create its target; the owner-only DACL is then applied to that
exact empty file. An explicit `EXMBO_SECRET_DIR` is created component by component with
`openat(O_DIRECTORY|O_NOFOLLOW)`/`mkdirat`, so a missing component cannot be swapped for a link
between the check and the create. A verbatim `\\?\UNC\server\share` path is normalised to
`\\server\share` before Wine maps it. Native Windows does not have the Unix component walk: the
override there uses `validate_no_reparse` plus `create_dir_all`, and the file's owner-only
DACL/mode is the guarantee for a missing-component race under a writable ancestor. The default `%LOCALAPPDATA%` ancestors may be symlinked
(profile known folders, Steam libraries); they are owned by the user, and the trust boundary is
the final `gvnet` folder (opened no-follow, `0700`) and each secret's own handle/mode check.

Raw Unix symlinks are refused under Wine. `FILE_FLAG_OPEN_REPARSE_POINT` only covers Windows
reparse points, so the launcher converts the path with `wine_get_unix_file_name`, checks the final
component with `statx(AT_SYMLINK_NOFOLLOW)`, and requires its `st_dev`/`st_ino` to match the
opened descriptor. This applies to `room-codes`, `settings.json`, the legacy file, the `gvnet`
folder and every component of an explicit `EXMBO_SECRET_DIR`; a normal `ln -s` is rejected.

The W8 gate checks the modes with `stat`; a native Windows run cannot show them. On a FAT32/exFAT volume the launcher fails a secret write
with a clear message instead of writing a secret the volume cannot protect. Keep secret-bearing files on NTFS (native) or a
Unix filesystem with modes (Proton).

A code at the old `<port>\gvnet\room-codes` is read once, copied to the per-user path and then
removed. The legacy read is relaxed only on a FAT32/exFAT volume that cannot persist an owner or
DACL at all, because the one-time move must not strand an existing code; that is a documented
local/physical-access risk on the old stick; rotate the code if the stick was shared. Wine on
ext4/NTFS still uses the normal rule: a group-readable `0750` legacy file is tightened, a
group-writable or world-readable one is refused, and a tightened legacy read is logged with the
same rotate advice. The new copy is always written with the owner-only rule. If the old file cannot be read, the error names the recovery: move it into
`%LOCALAPPDATA%\Robot-vs-exMBO\gvnet`, fix its owner/mode, or delete it and let the launcher
generate a new code. Startup is not blocked without that documented path.

A loose `room-codes` or `settings.json` on native Windows can be fixed in one line (replace the
path if yours differs):

```powershell
icacls "%LOCALAPPDATA%\Robot-vs-exMBO\gvnet\room-codes" /inheritance:r /grant:r "%USERNAME%":F
```

`settings.json` with a room code, password or token is read only after the same owner check. If it
is loose, the launcher warns, drops those secret fields and keeps the ordinary settings instead of
refusing to start; the next Save/PLAY rewrites it with the owner-only rule.

## Tester checklist (external Windows testers)

Do not use a build until the reviewer clears it and the user OKs sending it.

1. Verify the ZIP SHA-256 from the message. Extract to a normal user folder (portable run).
2. Allow Private networks if prompted, or run the firewall command above as Administrator. Record
   `-Action Status`.
3. Run the assigned row:
   - W↔W: one tester hosts, the other joins on the same LAN; repeat with roles swapped.
   - Internet room-code join against a Linux host: choose **Network > Online play > Join**, enter
     the host's address, and enter the 16-character code in the pop-up; no LAN discovery is
     expected.
   - Add players up to four for a 2v2.
4. For diagnostics, use **Advanced → Collect logs**: once while the game is running if something
   is stuck, and once after closing the game. The zip includes the client log, the launcher log
   and, on the host, the server log; player names are hidden, and the account name is removed from
   file paths; an invite-code fingerprint is included instead of the code. It also records whether
   it was collected while the game was running. Review it before sharing; do not add a room code,
   token or password.
5. Send back: ZIP SHA-256, per-row result, `.\firewall.ps1 -Action Status`, and the Collect logs
   zips from every player (the host's too). **Look the zips over before posting** and never add a
   room code or token to the report.
6. If the module hash check fails, the rule is on Public, or **Collect logs** cannot produce a
   zip, stop and report; do not work around it.

A Wine run is a smoke test only; it is not native evidence, and its `accept` inheritance differs
from Windows (the handle-inheritance test can false-fail under Wine).
