#!/usr/bin/env bash
# Starts Robot-vs-exMBO (MOBILE SUIT GUNDAM EXTREME VS. MAXIBOOST ON, PS4 CUSA18683, CUSA18758 or
# CUSA15006, v1.15) from the game dump that sits next to this script. Uses the extracted copy of the
# AppImage in Robot-vs-exMBO/, so it needs no FUSE (SteamOS does not ship libfuse2 by default).
#
#   ./play.sh                 open the launcher first (render resolution and other settings,
#                             controls, saves); its PLAY starts the game the same way
#   ./play.sh --help          options understood by run.py (timeout, resolution, ...)
#   EXMBO_NO_LAUNCHER=1 ./play.sh   start the game directly, without the launcher
#   ./launcher.sh             explicit launcher wrapper; the default now does the same. In the
#                             repository it is packaging/deck/open-launcher.sh.
#
# Diagnostics: FPS=1 ./play.sh logs frames per two seconds, IO=1 file-read latency,
# AUDIO=1 per-port audio buffer counts. They go to the terminal (or to the Steam log).
set -euo pipefail
here=$(dirname -- "$(readlink -f -- "$0")")
app=$here/Robot-vs-exMBO
# The EXMBO_* names replaced SANCTUARY_*: the shared rules run before the first read (the
# launcher path, EXMBO_GAME_DIR, LAN/online and the data folder below).
# shellcheck source=usr/share/exmbo/scripts/env_compat.sh
source "$app/usr/share/exmbo/scripts/env_compat.sh"
exmbo_env_compat || exit $?

# The Deck package is self-contained: settings, saves and shader cache live beside play.sh, and
# the port folder is the extracted AppImage. Export both so an inherited shared-launcher data dir
# (an old Robot vs exMBO install) is never imported and GameMode uses this package's settings.
# A package from before the rename kept its saves beside play.sh: copy them once (atomically,
# without following a symlink), never move or delete the old folder, so a rollback still finds
# its data. Both old names are merged into the new folder when it already exists.
for legacy in "$here/Robot-vs-exMBO-data" "$here/SanctuaryPort-data"; do
    exmbo_migrate_dir "$legacy" "$here/exmbo-data" data || exit $?
done
export EXMBO_DATA_DIR=$here/exmbo-data
export EXMBO_PORT_DIR=$app/usr/share/exmbo

if [[ -z ${EXMBO_GAME_DIR:-} ]]; then
    for id in CUSA18683 CUSA18758 CUSA15006; do
        for candidate in "$here/$id" "$here/extracted/$id"; do
            if [[ -f $candidate/eboot.bin ]]; then EXMBO_GAME_DIR=$candidate; break 2; fi
        done
    done
    EXMBO_GAME_DIR=${EXMBO_GAME_DIR:-$here/CUSA18683}
fi
export EXMBO_GAME_DIR
title=$(basename -- "$EXMBO_GAME_DIR")
for candidate in "$here/$title-UPDATE" "$here/extracted/$title-UPDATE"; do
    if [[ -f $candidate/eboot.bin ]]; then
        export EXMBO_PATCH_DIR=${EXMBO_PATCH_DIR:-$candidate}
        break
    fi
done
export EXMBO_PATCH_DIR=${EXMBO_PATCH_DIR:-$here/$title-UPDATE}
export EXMBO_UPDATE_VIEW=1
# Saves, settings and shader cache use EXMBO_DATA_DIR above; the pre-translated shaders
# shipped there are reused on first boot.

[[ -f $EXMBO_GAME_DIR/eboot.bin ]] || {
    echo "No game dump at $EXMBO_GAME_DIR (put CUSA18683/, CUSA18758/ or CUSA15006/ next to play.sh or in extracted/, or set EXMBO_GAME_DIR)." >&2
    exit 1
}

# LAN play (OPTIONS > LAN Battle): local network only, a local PSN identity, and a local stand-in
# for the game's servers. Each console needs its own name (it is also the account id).
# LAN=0 ./play.sh turns all of it off; an exported EXMBO_LAN=0 is not overridden.
lan=${EXMBO_LAN:-1}
[[ ${LAN:-1} == 0 ]] && lan=0
lan=${lan//[[:space:]]/}
if [[ $lan == 0 ]]; then
    export EXMBO_LAN=0
    unset EXMBO_NP EXMBO_HTTP EXMBO_HTTP_ENV
    [[ ${EXMBO_ONLINE:-0} == 1 ]] || unset EXMBO_GAME_ENV EXMBO_GAME_ENV_TSS_SLOT
else
    export EXMBO_LAN=1 EXMBO_NP=${EXMBO_NP:-lan} EXMBO_HTTP=${EXMBO_HTTP:-local} EXMBO_HTTP_ENV=${EXMBO_HTTP_ENV:-file}
    # Never the machine hostname: other players see this name in the lobby (privacy).
    export EXMBO_PLAYER_NAME=${EXMBO_PLAYER_NAME:-Player}
fi
# MBON reads its title-service configuration from PSN title storage slot 1; the runtime disables
# that by default (-1). LAN play and the online module both need it.
if [[ $lan != 0 || ${EXMBO_ONLINE:-0} == 1 ]]; then
    env_file=$here/Robot-vs-exMBO/usr/share/exmbo/data/maxiboost_env.json
    if [[ -z ${EXMBO_GAME_ENV:-} && -f $env_file ]]; then export EXMBO_GAME_ENV=$env_file; fi
    export EXMBO_GAME_ENV_TSS_SLOT=${EXMBO_GAME_ENV_TSS_SLOT:-1}
fi

# Diagnostics: STATS=1 ./play.sh logs the frame rate every 2 s, the frame-time spread every 5 s, a
# breakdown of every frame over 40 ms and where the GPU thread waits, in the Steam log (journalctl --user).
if [[ ${STATS:-0} == 1 ]]; then export EXMBO_FPS_LOG=1 EXMBO_FRAME_STATS=1 EXMBO_PERF_DIAG=1; fi
[[ ${FPS:-0} == 1 ]] && export EXMBO_FPS_LOG=1
[[ ${IO:-0} == 1 ]] && export EXMBO_IO_STATS=1
[[ ${AUDIO:-0} == 1 ]] && export EXMBO_AUDIO_STATS=1

# Open the launcher first, as run.sh does. Its PLAY runs the packaged usr/share/exmbo/run.sh
# (prebuilt: nothing is built), not this wrapper, so there is no loop. The game starts directly
# with EXMBO_NO_LAUNCHER=1, or when this package has no launcher binary.
# EXMBO_OPEN_LAUNCHER=1 is the old explicit wrapper (launcher.sh); it still works and wins
# over a stale EXMBO_NO_LAUNCHER because opening the launcher was requested explicitly.
# The Deck stage keeps the launcher in bin/; the Linux AppImage/tar installs it at the share
# root (packaging/linux/build.sh). Prefer the Deck path, then the packaged path.
launcher=$app/usr/share/exmbo/bin/exmbo-launcher
[[ -x $launcher ]] || launcher=$app/usr/share/exmbo/exmbo-launcher
use_launcher=0
if [[ ${EXMBO_OPEN_LAUNCHER:-0} == 1 ]]; then
    # Explicit launcher: drop both switches so a stale direct-start request cannot win.
    unset EXMBO_OPEN_LAUNCHER EXMBO_NO_LAUNCHER
    use_launcher=1
elif [[ ${EXMBO_NO_LAUNCHER:-0} != 1 && -x $launcher ]]; then
    use_launcher=1
fi
if [[ $use_launcher == 1 && -x $launcher ]]; then
    # Its PLAY runs the packaged run.sh; the active flag makes that script fall straight through
    # to the game instead of looking for another launcher.
    export EXMBO_LAUNCHER_ACTIVE=1
    export LD_LIBRARY_PATH="$app/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    export PATH="$app/usr/share/exmbo/bin:$PATH" EXMBO_PREBUILT=1
    mkdir -p "$EXMBO_DATA_DIR"
    exec "$launcher" "$@"
fi
if [[ $use_launcher == 1 ]]; then
    echo 'Launcher not available; starting the game directly.' >&2
fi
exec "$app/AppRun" "$@"
