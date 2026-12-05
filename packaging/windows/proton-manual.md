# Proton 10.0 manual tier (T2)

This is the supervisor-facing short run from DESIGN §9.3. It uses the same portable ZIP as the
native rows, on a Linux desktop or Steam Deck, and proves **functionality only**. It is not
native W↔W evidence and it does not cover the native-only shortlist in §9.8.

## One-time setup on the Linux/Deck host

1. Extract the tester ZIP to its own folder, e.g. `~/Robot-vs-exMBO-windows`. Do not install it
   system-wide and do not point Proton at a shared prefix.
2. Steam → **Games → Add a Non-Steam Game… → Browse**, select
   `~/Robot-vs-exMBO-windows/exMBO-Launcher.exe`.
3. Right-click the new entry → **Properties**:
   - **Start In**: `~/Robot-vs-exMBO-windows` (the ZIP root, not `bin`).
   - **Compatibility**: force **Proton 10.0** (the current stable major). Record the exact
     build id from `proton --version` (for example `Proton 10.0-2`). Proton Experimental is an
     extra smoke row only, never the recorded version.
   - **Launch options**: `PROTON_LOG=1 %command%` (add `DXVK_HUD=1` only to confirm the Vulkan
     path; remove it for the recorded rows). Add `--play` after `%command%` to skip the
     launcher window and start the game directly; without it the launcher opens first.
4. No winetricks, no prefix edits, no DLL overrides. The packaged `bin/gpu/exmbonet.dll`
   must be the matched pair; the startup hash check must pass.

## Rows to run

Launch from Steam (the probe starts the game), then run these against the Linux peers on the LAN:

| Row | What to do | Record |
|---|---|---|
| A1 | Desktop Linux creates, Proton joins | both enter the room; match starts; P2P UDP 3658 both ways |
| A2 | Proton creates, desktop Linux joins | both directions of room ownership |
| B1 | Desktop + Proton against the Windows/Linux server | Windows server on a cabinet if available, otherwise the Linux server |
| B2 | Proton against the Linux `gvnet-server` | join by discovery and by room code |
| D1 | Capture UDP 3658 on both ends | vport header + payload; no TCP fallback |
| A5 | Linux ↔ Linux regression | stays green with the same ZIP present |
| E1 | 3+ player lobby if the mode allows | one Proton + Linux peers; member list, start, all peers |

Repeat A1/A2 on the Deck with the same Proton build if available.

## Evidence to send back

- Proton build id, DXVK and vkd3d versions (from the Proton log header), GPU and driver.
- `PROTON_LOG` file and the client log from the ZIP.
- pcap of UDP 3658 from the D1 capture.
- ZIP SHA-256 and the `SHA256SUMS` line for `bin/gpu/exmbonet.dll`.
- PASS/FAIL for each row, with a note for any row the mode does not allow.

Label the result **functional, Proton tier**; it is not security sign-off.

## Cleanup after the run

1. Steam → right-click the non-Steam entry → **Manage → Remove non-Steam game** (do not delete
   shared Steam files).
2. Delete the extracted folder (and any `PROTON_LOG` files / `steam-*.log` you copied out).
3. If you created a dedicated prefix for this test, remove that prefix directory too. Do not
   touch the player's normal Steam/Proton prefixes.
4. Leave no firewall rule, shortcut, or extracted tester folder behind.
