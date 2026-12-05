# Robot-vs-exMBO

Native Linux x86-64 port of **MOBILE SUIT GUNDAM EXTREME VS. MAXIBOOST ON** (PS4, `CUSA18683`,
base 1.00 + update 1.15), forked from
[SanctuaryPort](https://github.com/CaduGimenes/SanctuaryPort) (itself derived from
[shadPS4](https://github.com/shadps4-emu/shadPS4) for the video core).

No game files, keys or dumps are part of this repository. A dump you make from your own copy is
required; the launcher/PKG installer path is inherited from SanctuaryPort.

## State (2026-11-23)

- Boots to the title screen and into a match at a locked 59.6-60 FPS at 1080p (RTX 2000 Ada),
  with audio through `libSceAjm` (AT9/MP3) and `sceAudioOut`.
- `scripts/game_profiles.py` has the `CUSA18683` profile: modules `libc.prx`, `libSceFios2.prx`,
  `libSceNpToolkit2.prx`; mailbox presents (`EXMBO_VSYNC=0`) and no end-of-frame GPU drain.
- `src/runtime_exvs.c` adds what this engine needs beyond the shared runtime: real
  `libSceFiber` (ucontext), exact `libSceRtc` helpers, and offline answers for USB, PSN
  (tournaments, scores, TUS, matching, web API), share/streaming and coredump.
- The update is read in place over the base (`EXMBO_PATCH_DIR` + `EXMBO_UPDATE_VIEW=1`,
  because the update PKG ships no `sce_module/`).
- Known gaps: `libSceCes` string conversion is stubbed (argument error), effects/particles show as
  red triangles (compute path), model pop-in at match start, no BGM (the game never writes its
  BGM port).
- In-game menu (Dear ImGui, drawn by the presenter): F1 / Insert, or Select+Start on the pad
  (the pair is stripped before the game sees it, so its own pause menu cannot open behind ours),
  with tabs Game,
  Image, Sound, Controls, Performance, Overlay (`gpu/shim/sanctuary_overlay.cpp`), plus a tab per
  recomp plugin. The SaveServ plugin (`plugins/saveserv.so`, absent by default) syncs the
  `SaveDataMemory` blob; `src/runtime_savedata.c` calls its hooks. The Sound tab is
  new here: master volume and mute, applied by the audio runtime after the game's own per-channel
  volumes, plus each `sceAudioOut` port's channels, buffers, starvation and level
  (`src/runtime_audio.c`, `gpu/shim/sanctuary_audio.h`). F10 cycles the performance overlay
  off / FPS / full.
- Steam Deck package: `packaging/deck/build.sh` builds `dist/Robot-vs-exMBO.AppImage` from an Ubuntu
  24.04 container (`Containerfile.deck`: glibc 2.39, SDL3 3.4.20, GCC 14 for the C++23 deducing-this
  in the shader recompiler) with its own AppRun, and the tarball carries the AppImage, the extracted
  AppDir (no libfuse2 needed) and the game dump.
- Headless checks for the menu (llvmpipe, Xvfb, no desktop): `tools/overlay-shot.sh` opens a tab
  through `EXMBO_OPEN_MENU_AFTER=<seconds>:<tab>` and captures the screen with ImageMagick;
  `tools/xkey.c` presses a key through XTest (F10) and `tools/overlay-cycle-shot.sh` captures the
  three overlay states; `tools/volume-check.sh <percent>` runs with `EXMBO_VOLUME` and reports
  port 0's dumped peak (0% -> 0.0000, 100% -> 0.1256).

## Boot

```sh
EXMBO_GAME_DIR=../CUSA18683 EXMBO_PATCH_DIR=../CUSA18683-UPDATE \
EXMBO_UPDATE_VIEW=1 EXMBO_DATA_DIR="$PWD" python3 run.py
```

Diagnostics: `EXMBO_FPS_LOG=1`, `EXMBO_IO_STATS=1`, `EXMBO_AUDIO_STATS=1`,
`EXMBO_AUDIO_DUMP=<prefix>`, `EXMBO_SCREENSHOT_EVERY=<seconds>`.
