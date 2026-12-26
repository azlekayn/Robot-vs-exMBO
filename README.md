<p align="center">
  <img src="launcher-rust/assets/robot-vs-exmbo-logo.png" alt="Robot vs exMBO" width="560">
</p>

<p align="center">
  <b>A native Linux x86-64 port of MOBILE SUIT GUNDAM EXTREME VS. MAXIBOOST ON (PS4)</b><br>
  CUSA18683 (EU) · CUSA18758 (US) · CUSA15006 (Asia) · base 1.00 + update 1.15
</p>

---

Robot vs exMBO runs the PlayStation 4 version of **MOBILE SUIT GUNDAM EXTREME VS. MAXIBOOST ON**
natively on a Linux PC. The game's original x86-64 code runs directly on your processor, a runtime
replaces the PS4 system libraries, and the PS4 GPU commands are translated to Vulkan by a video
core derived from [shadPS4](https://github.com/shadps4-emu/shadPS4). There is no CPU emulator.

The repository is a fork of [SanctuaryPort](https://github.com/CaduGimenes/SanctuaryPort), which
was built for Diablo III and is itself derived from the native PS4 runtime of
[knack_pc / wipeout_pc](https://github.com/AbdelmoumenDeghbouche/knack_pc). The MBON-specific work
lives in the game profile, `src/runtime_exvs.c`, the audio and save-data runtimes, the menu pointer,
`patches/MBON.xml` (clean address/hash anchors), the clean-room button glyphs, runtime trophy
extraction from the user's dump, and the launcher's MBON branding.

> [!IMPORTANT]
> **This is the port only — the game is not included and is not distributed here.** The source and
> the packages contain the runtime, the GPU translation layer and the launcher. No Gundam game
> files (executables, data, PKGs, keys or artwork) are part of this repository, and none will be
> provided. To play, you need your own copy of the game, dumped from a PS4 you own. Game-derived
> data the port needs (patch anchors, trophy names/icons and button prompts) is generated locally
> from that dump at first run; nothing of the game is included in the source or the packages.
>
> This project is not affiliated with or endorsed by Bandai Namco Entertainment or Sony Interactive
> Entertainment. Gundam and Mobile Suit Gundam are trademarks of their respective owners.

## How to install

You need your own copy of the game; the port does not include it. See
[Your game files](#your-game-files) below.

### Windows

1. Download `Robot-vs-exMBO-windows.zip` from
   [Releases](https://github.com/azlekayn/Robot-vs-exMBO/releases), unzip it anywhere (for example
   `C:\Games\Robot-vs-exMBO`) and run `exMBO-Launcher.exe`. Do not run it from inside the ZIP.
2. If Windows shows "Windows protected your PC", choose **More info** → **Run anyway**. The build
   is not code-signed.
3. On the **Game** tab, choose the **Game folder** (the folder with `eboot.bin`, `sce_module` and
   `sce_sys`) and, if your update is in a separate folder, the **Update folder (optional)**. Or use
   **Install from PKG…** with your own PKG files.
4. Press **PLAY**. The first start takes a little longer while the game image is prepared.

You need Windows 10 (1903 or newer) or Windows 11, 64-bit, and a graphics driver with Vulkan 1.3.

### Linux

1. Download `Robot-vs-exMBO-x86_64.AppImage` from
   [Releases](https://github.com/azlekayn/Robot-vs-exMBO/releases), make it executable
   (`chmod +x Robot-vs-exMBO-x86_64.AppImage`) and run it. (Older releases call the same file
   `Robot-vs-exMBO-linux-x86_64.AppImage`; the launcher's updater accepts either name.)
2. Or download `Robot-vs-exMBO-linux-x86_64.tar.gz`, extract it and run `./Robot-vs-exMBO`
   (or `./AppRun`) from the extracted folder. Both open the launcher.
3. On the **Game** tab, choose your **Game folder** and **Update folder (optional)**, or use
   **Install from PKG…**, then press **PLAY**.

You need Linux x86-64, Vulkan 1.3 and Python 3.10+ on `PATH` (the AppImage does not bundle Python).
The AppImage uses your system's Vulkan driver and `libudev`, plus the kernel's FUSE support and the
`fusermount`/`fusermount3` helper, which desktop distros and SteamOS provide.

If it reports that FUSE is unavailable, use the `.tar.gz` download instead (it needs no FUSE), or
unpack the AppImage once with
`./Robot-vs-exMBO-x86_64.AppImage --appimage-extract`. That creates a `squashfs-root` folder;
start `squashfs-root/AppRun` from then on. Saves in that copy live in `squashfs-root/exmbo-data`:
copy that folder out before re-extracting or deleting `squashfs-root`, or they are lost.

### Steam Deck

1. In **Desktop Mode**, download the AppImage, make it executable and run it; then point the
   launcher at your game folder and press **PLAY**.
2. To start it from **Game Mode**, add the AppImage to Steam as a non-Steam game.

### Your game files

You need your own legally dumped copy of **MOBILE SUIT GUNDAM EXTREME VS. MAXIBOOST ON**:
**CUSA18683** (EU), **CUSA18758** (US) or **CUSA15006** (Asia), base **1.00**, plus update **1.15**. The launcher reads
the update over the base and never changes either folder.

The launcher expects a folder with `eboot.bin` and its `-UPDATE` folder beside it:

```text
~/Games/PS4/CUSA18683/          # base 1.00: eboot.bin, sce_module, sce_sys, ...
~/Games/PS4/CUSA18683-UPDATE/   # update 1.15
# or the same with CUSA18758 / CUSA18758-UPDATE for the US release
```

Point **Game folder** at the first one and **Update folder** at the second, or install your PKG
files with **Game → Install from PKG…**. Full instructions, including the PKG command line:
[Getting your game ready](#getting-your-game-ready). This project does not provide the game or
help obtaining it.

#### Add-ons (DLC)

Extra units and costumes are add-ons: the game asks the system which add-ons are installed and
unlocks those. Each one is a folder, not a running download, so the PKG has to be installed (a
downloaded `.pkg` that was never installed does nothing).

**Windows:** use **Game → Install from PKG…** for the add-on PKG too, with the base game, its
update and its add-ons in the same games folder — the launcher puts each add-on in
`addcont\<TITLE_ID>\<label>`:

```text
%USERPROFILE%\Games\PS4\
  CUSA18758\                     base 1.00
  CUSA18758-UPDATE\              update 1.15
  addcont\CUSA18758\<label>\     each add-on
```

**Linux (this repository):** the game is in `extracted\CUSA18758`, so the `addcont` folder goes
beside it — `extracted\addcont\CUSA18758\<label>\` — next to `extracted\CUSA18683-UPDATE` /
`CUSA18758-UPDATE`.

A folder copied by hand works too when it holds the add-on's `sce_sys\param.sfo`: the label in
that file is what the game sees, so the folder name does not have to match. Add-ons installed for
the EU title id also load with the US release (the same content), and vice versa.

The start log says what was found: `Add-ons: <folder>` for each add-on folder, then
`Runtime: AppContent add-on <label>`; with none installed, `Add-ons: none installed (expected
...)` names the folder it looked in.

### Verifying a download (optional)

`SHA256SUMS` is on the release page. Compare the file you downloaded (`sha256sum -c SHA256SUMS`
on Linux, `Get-FileHash` in PowerShell), or verify the minisign signature with the release public
key:

```text
RWQlT8FXa+Vht0QsoimTeQzzWPPdWhlgEiJTAQiVVMmP95Sd+9N4U1yX
```

```sh
minisign -Vm <file> -P RWQlT8FXa+Vht0QsoimTeQzzWPPdWhlgEiJTAQiVVMmP95Sd+9N4U1yX
```

The checksum catches a damaged download; the signature is the authenticity check. The key id is
`B761E56B57C14F25`.

### Updating

The launcher checks for releases. When a newer build is available, the version button in the
top-right corner says so; click it and the launcher downloads, verifies and installs the update,
keeping your saves and settings.

To update by hand, replace the program files and keep your data:

- **Windows:** keep `user\` and `exmbo.ini` next to `exMBO-Launcher.exe`.
- **AppImage:** replace the AppImage file; your data stays outside it.
- **Tarball or Deck:** keep the `exmbo-data` folder (copy it out before replacing the extracted
  folder).
- **Extracted AppImage:** copy `squashfs-root/exmbo-data` out before re-extracting or replacing
  `squashfs-root`, then copy it back.

### Uninstalling and saves

- **Windows:** saves, logs and the shader cache are in `user\`; settings are in `exmbo.ini`. Delete
  the extracted folder. If you added firewall rules for online play, run
  `.\firewall.ps1 -Action Remove` first.
- **Linux:** the AppImage keeps saves and settings in `~/.local/share/exmbo`, or in `exmbo-data`
  beside it; delete the AppImage and that folder. The tarball keeps everything in its extracted
  folder. An extracted AppImage keeps saves in `squashfs-root/exmbo-data`: copy it out before
  deleting `squashfs-root`.
- **Steam Deck:** same folders as Linux for the AppImage (`~/.local/share/exmbo`, or `exmbo-data`
  beside it); an extracted copy keeps saves in `squashfs-root/exmbo-data`, so copy it out before
  deleting `squashfs-root`.

## Testing online

Windows testers: one player chooses **Host** and shares the invite code; the others choose
**Join**, enter the code with **Enter invite code**, and play a few matches. For 2v2, fill all
four slots and play a rematch as well.

If hosting does not work, the launcher says why:

- **The server is not running** — choose **Host** again; the launcher starts the matching server
  with it.
- **UPnP is unavailable** or **the router refused to open the port** — turn **Open ports
  automatically (UPnP)** on and try again (the launcher retries), or forward TCP 31333, UDP 31334
  and UDP 3658 to the host PC.
- **Carrier-grade NAT** — your provider shares one public address with other customers, so
  forwarding cannot work. Ask another player to host, or use a VPN such as Tailscale.
- **Ports opened but no public IPv4** — set your public IP on the Network page or check the
  router's WAN status.

You do not all need to be able to host: one working host is enough, and the 2v2 relay carries a
pair that cannot connect directly through another player. Relayed traffic passes through that
player and is not encrypted yet, so only play with people you trust. Then **each player** opens
**Advanced → Collect logs** and attaches the zip to an **Online match report** issue (all four
zips for a 2v2 if you can). The logs carry netcode timing and rollback counters/timings — never
button presses — and that data is what we need to build rollback netcode. Native Windows build.

### Adaptive input delay (on by default)

Online play runs the game's own delay lockstep. The port sets the match's input delay once, at its
start, from the connection's own measurements, so a mid-match hitch does not have to buy lookahead
frame by frame (the port only ever raises the delay, never lowers it). It is **on by default** and
changes no delay on a LAN, or any match whose probe has no measurement: with no class nothing is
stored (the first frames only check the binding). There is **no launcher switch** in rc13: the
launcher always passes `auto`. For diagnostics, start the run with `EXMBO_SMART_DELAY=off` in the
environment. `docs/smart-delay.md` has the full behaviour and what to report if a match feels worse
with it on.

## Status

**Early, but a match runs.** The port boots to the title screen, through the menus and into a
match at 1080p, with a locked 60 FPS on the development machine (RTX 2000 Ada) and on the Steam
Deck after the GPU-write download work. The tested targets are the European **CUSA18683** and the
US **CUSA18758** releases, each with update **1.15** laid over the **1.00** base. Both share the
1.15 executable's code at every patched site and menu-hook offset.

| Works | Notes |
| --- | --- |
| ✅ Boot, title screen, menus, a match | 60 FPS at 1080p; audio through `libSceAjm` (AT9/MP3) and `sceAudioOut` |
| ✅ Save data | MBON's `sceSaveData*Memory2` calls (SDK 4.5+) are implemented, so progress persists |
| ✅ Save sync (SaveServ) | Optional `plugins/saveserv.dll` on Windows, `plugins/saveserv.so` on Linux/Deck: a SaveServ tab, uploads after each save, receives at start, conflicts settled in the menu |
| ✅ In-game port menu | F1, Insert, or Select+Start; tabs Game, Image, Sound, Controls, Performance, Overlay, plus a tab per loaded plugin |
| ✅ Performance overlay | F10 cycles off / FPS / full |
| ✅ Resolution patches | 720p, 900p, 1440p and 1800p, applied to the whole picture (3D scene, menus and HUD) |
| ✅ Mouse on the menus | Hovering the main menu or a dialog selects the item through the game's own code; a click presses the game's enter button (Cross, or Circle with *Menu confirmation* set to circle), right-click goes back, the wheel moves sliders |
| ✅ Online play | The launcher adds invite-code lobbies to LAN Battle: one player hosts and shares the 20-character invite code, the other joins over the internet or the LAN, Windows or Linux. If two players cannot connect directly, that pair's traffic goes through another player in the room — the one with the best link to both, falling back to the host — so a 2v2 is not blocked by one unreachable pair. The Sony/publisher services (matchmaking, shops, rankings) stay offline |
| 🧪 LAN Battle | The game's own LAN mode replaces PS4 Tournaments in ONLINE BATTLE (`patches/MBON.xml`). The launcher's LAN play switch (on by default) supplies a local PSN identity and answers the title service with the shipped `data/maxiboost_env.json` (`EXMBO_NP=lan`, `EXMBO_HTTP=local`), and the LAN TSS slot uses the same encoded blob. The game shows its offline "Server communication failed." notice once (MaxiboostPort reports the same); OK retries to the main menu. Verified this far: ONLINE BATTLE > LAN Battle opens and a room is created (1/16, Free teams). A full two-machine match is not verified |
| ✅ Xbox button glyphs | Optional overlay for the game's 512×192 button atlas (Controls → Button icons) on the EU and US dumps. `CUSA15006` (Asia) is on the same title list, expected but not yet seen on a real Asia install; the overlay draws only when the atlas matches its known size, format and CRC, so a different Asia atlas leaves the game's own icons in place. The game's files are not changed |
| ✅ Trophies | The game's 36 trophies, with on-screen notices and a Trophies page in the launcher |
| ✅ Steam Deck package | `packaging/deck/build.sh` builds `dist/Robot-vs-exMBO.AppImage`; the launcher goes in when `packaging/deck/launcher.sh` has built it |

Online play in one line: one player chooses **Host**, starts hosting and shares **Your invite code**
(the 20-character `RVX …` code, also copied from the launcher); the other chooses **Join**, enters
that code with **Enter invite code**, and plays. LAN discovery needs no code. For a private lobby,
use the game's own private-room/password setting; the launcher does not add a second password
layer.

Known gaps:

- **Sony/PSN services are not available.** The port answers PSN offline and implements the title
  service's `sys/get_env` reply. Online play uses LAN Battle plus the launcher's
  invite-code lobbies (host/join over the internet or a LAN; Network > Online play is Off / Host /
  Join, with the invite code in Host and Join). The game still shows its offline "Server
  communication failed." notice once at startup (as MaxiboostPort does); OK continues to the main
  menu, LAN Battle and the invite-code path. The menus that need Sony's and the publisher's servers
  (matchmaking, shops, rankings) remain out of reach.
- Effects and particles drawn through the compute path show as red triangles.
- Model pop-in at the start of a match.
- `libSceCes` string conversion is stubbed and reports an argument error instead of writing a
  possibly wrong string.
- 4K is not available: the 4K render target overflows the GPU address library.
- The two 1.15 releases above are the profiled ones. Other regions/title IDs may reach further
  with the shared runtime, but they are not profiled or tested.
- The port has been driven through the title, menus and matches; the rest of the game has not been
  validated end to end.

## Your own music

The game can import your own MP3 files as background music, as it does from a USB stick on the PS4:

1. Put the MP3s (up to 300, no subfolders) in the launcher's **Game > Folders > Music folder**. Left
   empty, that is the `music` folder in the launcher's data folder; **Open** creates it.
2. In the game, open the BGM import screen and confirm. The game copies the files to its own data, so
   they take the space twice. Your folder is only read.
3. Choose the imported tracks in the game's BGM settings.

Remove imported tracks with the game's own delete option, not by deleting its files.

## Getting your game ready

1. Dump **MOBILE SUIT GUNDAM EXTREME VS. MAXIBOOST ON** (CUSA18683 EU, CUSA18758 US or CUSA15006 Asia) from your
   own PS4 as fake PKG files: the 1.00 base game and the 1.15 update. This project does not provide
   the game or help obtaining it.
2. Install them with the launcher's **Game → Install from PKG**, or point the port at an already
   extracted dump. The launcher installs the game to `~/Games/PS4/<TITLE_ID>` and the update to
   `<TITLE_ID>-UPDATE`. From a terminal:

   ```bash
   launcher-rust/target/release/exmbo-launcher --install-pkg <base.pkg> ~/Games/PS4
   launcher-rust/target/release/exmbo-launcher --install-pkg <update.pkg> ~/Games/PS4
   ```

3. Keep the base and the update in separate folders:

   ```text
   ~/Games/PS4/CUSA18683/          # base 1.00: eboot.bin, sce_module, sce_sys, ...
   ~/Games/PS4/CUSA18683-UPDATE/   # update 1.15
   # or the same with CUSA18758 / CUSA18758-UPDATE for the US release
   ```

   The port reads the update over the base; the base game is not modified. If the update ships no
   `sce_module/` of its own (the EU package does not), the command-line start below uses
   `EXMBO_UPDATE_VIEW=1` to combine the two folders into one view. The launcher does the same
   kind of layering for you.

## Running

### The launcher

```bash
cargo build --release --manifest-path launcher-rust/Cargo.toml
./launcher-rust/target/release/exmbo-launcher
```

The launcher is still called `exmbo-launcher` internally; its window and branding are
Robot vs exMBO. It has six tabs:

- **Home** — the port's own key art and PLAY.
- **Graphics** — display mode, frame rate, V-Sync, render resolution, upscaling (FSR 1 / FSR 3),
  sharpening, and the in-game picture options.
- **Game** — the game and update folders, language, saves, and **Install from PKG**.
- **Trophies** — the 36 trophies and which ones this port has recorded.
- **Controls** — keyboard, mouse and gamepad mapping, plus the button-icon style.
- **Advanced** — launcher options, shortcuts, and the last start's log.

It works with a gamepad or the keyboard alone. A focus ring follows the D-pad, the left stick or
the arrow keys: **A / Enter** activates the focused item, **B / Escape** backs out of a page, menu
or dialog, **LB / RB** change tab, **Start** starts the game, and left/right adjust sliders and
pick lists. Text fields keep their keys; the system's file dialogs are still mouse-driven.
Useful command-line options:

```text
--play                 start the game with the saved settings, without the launcher
--game DIR             the game folder (with eboot.bin), for this start
--update DIR           the update folder, for this start
--data-dir DIR         keep settings, saves and generated files in DIR
--fullscreen | --borderless | --windowed
--set KEY=VALUE        any exmbo.ini setting (saved; repeatable)
--install-pkg PKG DIR  install a game, update or add-on PKG into the games folder DIR
--version, --help
```

For example:

```bash
./launcher-rust/target/release/exmbo-launcher --play --fullscreen \
  --game ~/Games/PS4/CUSA18683 --update ~/Games/PS4/CUSA18683-UPDATE
# or --game ~/Games/PS4/CUSA18758 --update ~/Games/PS4/CUSA18758-UPDATE
```

### From the repository

Build the runtime once, then start it:

```bash
./run.sh
```

`run.sh` builds if needed, finds the dump in `extracted/CUSA18758` or `extracted/CUSA18683` (or next
to the port, or under `~/Games/PS4`), uses its `-UPDATE` folder, and opens the launcher. Its **PLAY**
starts the game. The first start writes the detected folders into the launcher's `settings.json`;
later starts keep whatever you choose in the launcher.

For a direct game start without the launcher:

```bash
EXMBO_NO_LAUNCHER=1 ./run.sh
# build the launcher again after changing its source:
EXMBO_REBUILD_LAUNCHER=1 ./run.sh
```

The long form is still available when the dump is somewhere else:

```bash
bash build.sh

EXMBO_GAME_DIR=$HOME/Games/PS4/CUSA18683 \
EXMBO_PATCH_DIR=$HOME/Games/PS4/CUSA18683-UPDATE \
EXMBO_UPDATE_VIEW=1 \
python3 run.py
# US release: the same with CUSA18758 and CUSA18758-UPDATE
```

The old `SANCTUARY_*` variable names are still accepted: at start-up each one is copied to its
`EXMBO_*` name (a new name you set wins), with one deprecation note. A settings file from before
the rename (`sanctuary.ini`) is copied to `exmbo.ini`; the old file is kept.

`bash build.sh` now routes normal builds through the portable Deck image
(`localhost/exmbo-deck:24.04`) by default; `build-portable.sh` is the explicit release
entrypoint. `EXMBO_HOST_TOOLCHAIN=1` keeps the legacy host/Fedora build for development
and `build.sh --test`.

`EXMBO_DATA_DIR` chooses where settings, saves and generated files go (the repository folder by
default); the launcher and the Deck package set it to a per-user data folder.

### Steam Deck package

```bash
bash build-portable.sh             # portable probe + GPU + net, in the Deck image
bash packaging/deck/launcher.sh    # optional: the launcher for the package
bash packaging/deck/build.sh       # dist/Robot-vs-exMBO.AppImage from the portable out/
```

The build scripts stage the portable tree and record the current stage pointer in their
scratch area; see `packaging/deck/PORTABLE.md` for the compatibility ceilings and RUNPATH policy.

To run the AppImage you need Linux x86-64, Vulkan 1.3, and **Python 3.10+ on `PATH`**
(`python3 --version`). The AppImage does not bundle Python. It uses the system's FUSE support; if
that is unavailable, the `.tar.gz` needs no FUSE (see [How to install](#how-to-install)).

Put `CUSA18683/` or `CUSA18758/` next to the AppImage (or in `extracted/`), with its `-UPDATE/`
folder (or set `EXMBO_GAME_DIR`), and run it. The AppImage can also be extracted; in that layout,
`packaging/deck/play.sh` is the development wrapper. It sets
the game folders, enables LAN play by default (`LAN=0`, or an exported `EXMBO_LAN=0`,
turns it off) and adds the diagnostics below.

## Save sync (SaveServ)

The port hosts recomp plugins through the same C interface as the Switch ports (the
saveserv-plugin). **Windows:** put `plugins\saveserv.dll` next to `exmbo.exe`. **Linux/Deck:**
put `plugins/saveserv.so` next to `run.py`. Set `EXMBO_PLUGINS_DIR` to another folder if needed.
A **SaveServ** tab then appears after the port's own
tabs: find or type your server, pair the device once, and sync. The device pairing is shared with
every other SaveServ-enabled game.

The synced save is MBON's `SaveDataMemory` blob,
`user/savedata/<profile>/<title id>.memory/memory.dat`. Its layout is the same in CUSA18683 and
CUSA18758, so both regions use the `mbon` save on the server; `param.bin` (the save dialog's
metadata, rewritten at every boot) is deliberately left out. While the game runs the plugin only
uploads (at most once a minute, plus the last save at quit); it receives a newer save at the next
start, before the game reads it. A conflict is settled in the SaveServ tab, and the menu opens
that tab when the plugin asks for the player.

## Controls

Gamepads (Xbox, DualSense, DualShock 4, anything SDL recognises) work out of the box. The default
keyboard mapping is:

| Key | PS4 button |
| --- | --- |
| W A S D | left stick |
| Arrow keys | right stick |
| J | Cross (Xbox A) |
| K | Circle (Xbox B) |
| I | Square (Xbox X) |
| O | Triangle (Xbox Y) |
| [ / P | L1 / R1 (LB / RB) |
| ; / L | L2 / R2 (LT / RT) |
| Z / C | L3 / R3 |
| Unbound | d-pad (WASD remains the left stick) |
| Enter | Options |
| Tab / Right Shift | touchpad left / right (Select equivalent) |

The attack rows are **I O P [** and **J K L ;**. Right Shift presses the existing right
touchpad click, not a separate PS Share action. Saved custom layouts and controller bindings
are retained; **Reset keyboard & mouse to defaults** selects this layout.

The mapping can be changed in the launcher's **Controls** tab, or with `EXMBO_KEY_MAP` and
`EXMBO_PAD_MAP` (for example `EXMBO_KEY_MAP="cross=Q,square=Left Shift"`). Sticks, triggers
and the real touchpad click are not remapped.

In game:

- **F1**, **Insert**, or **Select + Start** opens the port's menu. The pad combination is stripped
  before the game sees it, so the game's own pause menu does not open behind the port menu.
- **F10** cycles the performance overlay: off, FPS only, everything.
- **F12** saves a screenshot to `user/screenshots/`.
- **Esc**, **B** or **Circle** closes the port menu.
- On the title screen, **B** or **Circle** (or a right click) asks **Quit Robot vs exMBO?**;
  **Yes** quits cleanly, **No** goes back.

MBON has no mouse control of its own (`EXMBO_MOUSE_FREE=1`), so the system cursor is hidden while
you play with a controller or the keyboard; moving the mouse brings it back, and the next key or pad
button hides it again. The port's menu always has its own cursor.

With the port's menu closed, the left mouse button presses Cross and the right one Circle,
wherever the pointer is; those two buttons are not also mapped to other game buttons, so a click
that focuses the window presses nothing. On a main-menu item or a dialog row the pointer takes the
mouse: hovering makes the item the game's selection at once and a click confirms it, the right
button goes back or lowers a slider, and the wheel changes a slider — in whichever layout
**Menu confirmation** chose, so a click keeps meaning confirm and the right button back (a click
before the pointer has woken — no mouse movement on that screen yet, e.g. right after a pad press —
is the plain Cross/Circle press). The choice is **Mouse clicks confirm and go back** in the
launcher's **Controls** tab and in the port's in-game menu (`EXMBO_MOUSE_CLICK=0` turns it off).

**Menu confirmation** (launcher **Controls** → *Menu confirmation*) picks which button the game's
own menus treat as confirm: *Cross confirms, Circle cancels* — the default, and what a US or EU
console reports — or *Circle confirms, Cross cancels*, which is what an Asia console reports (the
`CUSA15006` dump; expected, not yet seen on a real Asia install). The port answers the game's
`sceSystemServiceParamGetInt(1000)` with it, so the game draws its own prompts, dialogs and lists
accordingly, the way the same disc would behave on that console, and the mouse's click and right
button follow it once the pointer is awake (above); it does not change gameplay or the combat buttons. `exmbo.ini`'s
`menu_confirm_swap` is the one place it is kept (`1` = circle confirms, `0` = cross, the default;
`circle`/`cross`, `true`/`false`, `yes`/`no`, `on`/`off` and the older `menu_confirm` also read),
for example `exmbo-launcher --set menu_confirm_swap=1`, and a change applies at the next start.
The launcher writes that row and sends no `EXMBO_MENU_CONFIRM_SWAP` of its own, so the saved
choice is what applies; a value exported before starting `run.sh`/`run.py` directly still wins
(an A/B test), never a stale one. The answer is per installation, not per title or online room:
the pad buttons the game sends to other players are unchanged either way, so players who chose
different layouts can still play together.

## Building from source (Linux)

You need a C/C++ toolchain (GCC or Clang), CMake, Ninja, `pkg-config`, libudev (`libudev-dev` on
Debian/Ubuntu; the launcher reads gamepads through it), SDL3, the Vulkan headers and loader, the
FFmpeg libraries (`libavcodec`, `libavutil`, `libswscale`), Python 3.10+, and
[rustup](https://rustup.rs) for the launcher (it installs the version pinned by
`launcher-rust/rust-toolchain.toml`). On Ubuntu 24.04, `bash packaging/linux/ci-deps.sh` installs
the native dependencies; with Nix, `nix-shell`.

```bash
git clone --recursive <public-repository-url>
cd Robot-vs-exMBO
bash build.sh
cargo build --release --manifest-path launcher-rust/Cargo.toml
```

Replace `<public-repository-url>` with the public repository URL.

`build.sh` builds the runtime and the GPU library into `out/`. By default it routes through
`build-portable.sh` and `Containerfile.deck` (Ubuntu 24.04) so the desktop and Deck share one
toolchain, the same binaries and the same GLIBC 2.38 / GLIBCXX 3.4.32 ceilings.
`EXMBO_HOST_TOOLCHAIN=1` keeps the legacy host build (`EXMBO_NO_CONTAINER=1` forces a
host build); the legacy container image is `Containerfile.build`, built for the host's Fedora
release by `build-container.sh`. See `packaging/deck/PORTABLE.md`.

The GPU library and shader recompiler build from the third-party trees committed in
`gpu/third_party/`; a plain clone needs nothing extra.

The working target is Linux (including SteamOS and the Steam Deck). The fork also carries the
inherited Windows/MSYS2 build and packaging, but MBON has not been validated there.

## How it works

MBON's Bandai Namco `VDK::FWK` engine is native C++ (no scripting VM). The port provides what the
game asks of a PS4 beyond the shared runtime:

- `scripts/game_profiles.py` — the `CUSA18683`/`CUSA18758` profile: `libc.prx`, `libSceFios2.prx`
  and `libSceNpToolkit2.prx`; mailbox presents (`EXMBO_VSYNC=0`) with no end-of-frame GPU
  drain; a free mouse; and the resolution list `native;720p;900p;1440p;1800p`.
- `src/runtime_exvs.c` — real `libSceFiber` on `ucontext`, exact `libSceRtc` helpers, and offline
  answers for USB, PSN (tournaments, scores, TUS, matching, Web API), share/streaming and coredump.
- `src/runtime_ajm.c`, `src/runtime_audio.c` — Ajm batch decode (AT9/MP3), `sceAudioOut`, and the
  Sound tab's master volume/mute and per-port diagnostics.
- `src/runtime_savedata.c` — MBON's v2 save-memory calls over the port's save blob.
- `src/runtime_menu_pointer.c` — reads the main menu and dialogs from the game's own objects and
  drives their selection through the game's own focus/redraw/sound functions.
- `patches/MBON.xml` — LAN Battle in ONLINE BATTLE, and the 720p/900p/1440p/1800p resolution patches.
  Every site is an address plus a SHA-256 of the original window; the file contains no game code.
- `assets/glyphs/mbon_xbox.spg` — the optional Xbox glyph overlay (our clean-room art). Trophy
  names/icons are extracted from the user's own `TROPHY.TRP` on first run and cached in the data
  dir; the ESFM texts are decrypted with a trophy key you supply (Advanced, or one already in
  shadPS4's config) and the game's NP communication ID. Without a working key the names fall back
  to neutral `Trophy <id>` names.
- `gpu/` — the shadPS4-derived Vulkan core, the presenter, the overlay and the audio shim.

Further notes:

- [docs/online.md](docs/online.md) — the title service, PSN identity, local HTTP and the `get_env`
  blocker.
- [docs/smart-delay.md](docs/smart-delay.md) — the adaptive input delay: what it changes, the
  environment-only diagnostic off and what to report from a match.
- [docs/shadnet.md](docs/shadnet.md) — the shadNet option for a real NpMatching2 backend.
- [docs/parallel_gpu.md](docs/parallel_gpu.md), [docs/motion_vectors.md](docs/motion_vectors.md)
  and [docs/upscaler.md](docs/upscaler.md) — the shared GPU/upscaling work.

`COMO_JOGAR.md` is translated SanctuaryPort material. `scripts/game_profiles.py` still carries
the shared runtime's other game profiles; the MBON profile is the one this repository is built
around.

## Diagnostics

Useful environment variables:

```text
EXMBO_FPS_LOG=1            log the frame rate
EXMBO_FRAME_STATS=1        frame pacing and long frames
EXMBO_IO_STATS=1           file-read latency
EXMBO_AUDIO_STATS=1        per-port audio buffer counts
EXMBO_AUDIO_DUMP=<prefix>  dump audio
EXMBO_SCREENSHOT_EVERY=<s> periodic screenshots
EXMBO_TRACE_IMPORTS=sceNp,sceHttp
EXMBO_FILE_TRACE=1
EXMBO_NET_TRACE=1
```

The launcher's **Advanced → Troubleshooting** opens `user/last_run.log`; after a crash,
`user/last_crash.log` also exists.

## Credits

Robot vs exMBO stands on the work of others:

- [SanctuaryPort](https://github.com/CaduGimenes/SanctuaryPort) by Cadu Gimenes — the fork base,
  the launcher and the PKG installer;
- [knack_pc](https://github.com/AbdelmoumenDeghbouche/knack_pc) and
  [wipeout_pc](https://github.com/AbdelmoumenDeghbouche/wipeout_pc) by Abdelmoumen Deghbouche —
  the native PS4 runtime the port is built on (its full history is kept in this repository);
- [shadPS4](https://github.com/shadps4-emu/shadPS4) — the video core and shader recompiler;
- [SpartanPort](https://github.com/FelipePrado0/SpartanPort) by Felipe Prado — the launcher;
- [bbport](https://github.com/deadinside28/bloodborne_pc) — the native-port approach;
- [MaxiboostPort](https://github.com/johnnygentoo/MaxiboostPort) — the 1.15 resolution offsets, the
  title-service `get_env` encoding, and `data/maxiboost_env.json` (GPL-2.0);
- [LibOrbisPkg](https://github.com/maxton/LibOrbisPkg) — the PKG/PFS format knowledge behind the
  installer;
- fonts: Rajdhani, Alegreya, Metamorphous, Cinzel (SIL Open Font License) and DejaVu.

## License

[GPL-2.0](LICENSE), like the projects it derives from. Third-party code under `gpu/third_party/`
and `third_party/` keeps its own licenses. The license covers this project's code only; it grants
nothing over the game, which belongs to its owners.
