Robot vs exMBO for Windows
==========================

A native PC port of the PS4 version of Mobile Suit Gundam Extreme VS. Maxi Boost ON: the
European release (CUSA18683), the US release (CUSA18758) and the Asia release (CUSA15006), with
update 1.15.

The Windows build has been checked less than the Linux one. If something fails, send the log
bundle described under "Sending logs"; it is the fastest way to fix it.

No game files are included. You need your own copy of the game, dumped from your own PS4, as
fake PKG files or as a folder containing eboot.bin, sce_module and sce_sys.

Requirements
- Windows 10 (1903 or newer) or Windows 11, 64-bit.
- A 64-bit processor with AVX: Intel Sandy Bridge (2011) or newer, AMD FX or newer.
- A graphics card with Vulkan 1.3 and an up-to-date driver from Intel, AMD or NVIDIA.
- 16 GB of RAM is recommended.
  Nothing else: Python and the runtime libraries are inside this folder.

Starting
1. Extract this folder anywhere, for example C:\Games\Robot-vs-exMBO (not inside the zip).
2. Open "exMBO-Launcher.exe".
   - If Windows shows "Windows protected your PC", click More info, then Run anyway. The
     build is not code-signed.
   - If Windows 11 Smart App Control blocks it, use a PC where you can turn Smart App Control
     off, or wait for a signed build. Do not turn off Defender for this.
3. Game -> Install from PKG with the game and its update, or choose the folder with eboot.bin
   (and the update folder, if the update is in its own folder).
4. Click PLAY. The first start takes a little longer while the game image is prepared.

First-run Windows prompts
- SmartScreen: the launcher and bin\exmbo.exe are unsigned. "More info -> Run anyway" is the
  expected path. Verify the SHA-256 from the release page or SHA256SUMS first if you can.
- Defender or another antivirus: unsigned emulators are sometimes flagged. Do not disable
  Defender. Verify the SHA-256, restore the file from quarantine if you trust it, and report the
  detection with the file name and hash so it can be submitted to Microsoft.
- Firewall: the first online run asks for network access. Allow Private networks only. Public
  and Domain stay blocked. To add the rules yourself, run an Administrator PowerShell in this
  folder:
    .\firewall.ps1 -Action Add
    .\firewall.ps1 -Action Status
    .\firewall.ps1 -Action Remove
- GPU driver: Vulkan 1.3 is required. Update the driver from the GPU vendor, not Windows Update.
  On a laptop, force the discrete GPU for bin\exmbo.exe if the game picks the integrated one.

While playing
- F1 on the keyboard, or Select + Start on the controller, opens the port's menu: image,
  performance and the performance overlay. F12 takes a screenshot.
- LAN Battle is on by default: players on the same local network find each other in the game.
- Online play: the launcher's Game > Online play can host or join a 16-character room code over
  a LAN or the internet. The Sony/publisher services (matchmaking, shops, rankings) stay
  offline. Read TESTER-CHECKLIST.md before testing online play.
- Keyboard keys: Controls in the launcher.

Next time
- "exMBO-Launcher.exe --play" starts the game straight away with the saved settings, without the
  launcher window. Make a desktop shortcut to exMBO-Launcher.exe, or add it to Steam with
  "Add a Non-Steam Game" and set its launch options to `--play`.

Data
- Saves, shader cache and the log: user\ next to exMBO-Launcher.exe (keep it when updating).
- Settings: exmbo.ini next to exMBO-Launcher.exe; launcher options in %APPDATA%.
- Upgrading from an older package: Robot-vs-exMBO.exe and Play Robot vs exMBO.exe may still be in
  the folder. They are no longer used and can be deleted; the launcher never deletes them for you.
- Upgrading: an old sanctuary.ini is copied to exmbo.ini (the old file is kept), and the old
  SANCTUARY_* variable names still work.
- The host room code: %LOCALAPPDATA%\Robot-vs-exMBO\gvnet\room-codes (owner-only). Windows
  enforces the file's protected DACL. Group/other write and world access are refused; a
  group-readable file is tightened and asks you to rotate the code. An old
  <port>\gvnet\room-codes is read once, copied there and removed. If it cannot be read, move it
  under %LOCALAPPDATA%\Robot-vs-exMBO\gvnet, or delete it and let the launcher generate a new
  code.
  A loose file can be fixed with:
  icacls "%LOCALAPPDATA%\Robot-vs-exMBO\gvnet\room-codes" /inheritance:r /grant:r "%USERNAME%":F
- Generated files (prepared game image): out\.
- Keep the port and its data on an NTFS volume. A FAT32/exFAT USB stick or SD card cannot store
  the Windows ACL, so the launcher refuses to create an owner-only secret there instead of
  silently making it readable by others.

Sending logs
- Advanced -> Troubleshooting -> Collect logs writes one ZIP to the Desktop (or Downloads) and
  opens the folder. It contains the net-diag sessions, last_run.log, last_crash.log and
  BUILD-INFO.
- The run and crash logs are redacted before they enter the ZIP: home path, NPID/account,
  tokens, passwords, room codes and IP addresses; an IP keeps only its network class (LAN,
  internet, local).
- Net diagnostics are on by default. The Network page has a "Record connection stats" toggle;
  turning it off writes no net-diag file.
- Review the ZIP before sharing it. Do not add settings.json, saves, room codes or tokens.

Problems
- The game does not open: open Advanced -> Log, then use Collect logs and send the ZIP.
- Removing the package: run .\firewall.ps1 -Action Remove as Administrator, delete the extracted
  folder, and confirm .\firewall.ps1 -Action Status shows no rules. Nothing is installed elsewhere.
- Memory error (error 1450): increase the Windows page file. Win+R ->
  SystemPropertiesAdvanced -> Performance Settings -> Advanced -> Virtual memory Change ->
  set C: to 16384 MB initial, 24576 MB maximum -> Set -> OK, then restart your PC.
- RTSS/Afterburner and ReShade must target bin\exmbo.exe, not the launcher. Select
  Vulkan in the ReShade installer.

This project is not affiliated with Bandai Namco Entertainment or Sony Interactive
Entertainment. Gundam and Mobile Suit Gundam are trademarks of Sotsu and Bandai Namco.
