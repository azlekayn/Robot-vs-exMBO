#!/usr/bin/env bash
# Opens the launcher (render resolution and other settings, controls, saves); PLAY starts the game.
# play.sh already opens the launcher by default; this explicit wrapper stays for existing shortcuts.
EXMBO_OPEN_LAUNCHER=1 exec "$(dirname -- "$(readlink -f -- "$0")")/play.sh" "$@"
