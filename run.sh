#!/usr/bin/env bash
set -euo pipefail
# The EXMBO_* names replaced SANCTUARY_*: apply the shared rules before the first read.
script_dir=$(dirname -- "$(readlink -f -- "${BASH_SOURCE[0]}")")
# shellcheck source=scripts/env_compat.sh
source "$script_dir/scripts/env_compat.sh"
exmbo_env_compat || exit $?
unset script_dir
cd -- "$(dirname -- "$0")"
# Headless matching server: run.sh --server [gvnet-server args] starts only gvnet-server, before the
# launcher, the game and the GPU build, so a box with no GPU, X11 or Vulkan can host. It defaults to
# --bind 0.0.0.0 with LAN discovery OFF; pass --lan for a trusted LAN (adds --announce), and
# --bind/--status-port/--password/--public-url/... to override (later options win). The server is
# built alone when out/gpu/gvnet-server is missing and the host has protoc and g++; otherwise run
# bash build.sh. Containers are codes-only (every peer is INTERNET); run this script natively for
# LAN play.
if [[ ${1:-} == --server ]]; then
    shift
    server=
    for candidate in "$PWD/out/gpu/gvnet-server" "$PWD/bin/gvnet-server" \
                     "$PWD/tools/gvnet-server/out/gvnet-server"; do
        if [[ -x $candidate ]]; then server=$candidate; break; fi
    done
    if [[ -z $server ]]; then
        if command -v protoc >/dev/null 2>&1 && command -v g++ >/dev/null 2>&1; then
            bash tools/gvnet-server/build.sh || exit 1
            server=$PWD/tools/gvnet-server/out/gvnet-server
        else
            echo 'gvnet-server is not built and protoc/g++ are missing.' >&2
            echo 'Run bash build.sh (or build the container: podman build -f Containerfile.server -t gvnet-server .).' >&2
            exit 1
        fi
    fi
    # --announce is opt-in (LAN discovery is a trusted-LAN feature): pass --lan for a LAN host.
    # Everything else goes to the server unchanged, and later options win over these defaults.
    server_args=()
    lan=0
    for arg in "$@"; do
        if [[ $arg == --lan ]]; then lan=1; else server_args+=("$arg"); fi
    done
    # Published port / reverse proxy / source-NAT / container: every peer is INTERNET and needs
    # a code. A detected container always behaves this way, with no opt-out.
    all_internet=()
    [ "${EXMBO_ALL_PEERS_INTERNET:-0}" = 1 ] && all_internet+=(--all-peers-internet)
    # Startup code registration for that mode (a file is safer than the argv-visible code).
    room=()
    [ -n "${EXMBO_ROOM_CODE:-}" ] && room+=(--room-code "$EXMBO_ROOM_CODE")
    [ -n "${EXMBO_ROOM_CODES_FILE:-}" ] && room+=(--room-codes-file "$EXMBO_ROOM_CODES_FILE")
    [ "${EXMBO_GENERATE_ROOM_CODE:-0}" = 1 ] && room+=(--generate-room-code)
    [ -n "${EXMBO_ROOM_CODE_OUT:-}" ] && room+=(--room-code-out "$EXMBO_ROOM_CODE_OUT")
    defaults=(--bind 0.0.0.0 --port "${GVNET_PORT:-31333}"
              --status-port "${GVNET_STATUS_PORT:-31336}")
    (( lan )) && defaults+=(--announce)
    exec "$server" "${defaults[@]}" "${all_internet[@]}" "${room[@]}" "${server_args[@]}"
fi
software=0
if [[ ${1:-} == --software ]]; then
    software=1
    shift
    if [[ -z ${VK_DRIVER_FILES:-} ]]; then
        # Prefer the host architecture: a plain glob also matches lvp_icd.i686.json, whose 32-bit
        # ICD cannot make a Vulkan surface in this 64-bit process.
        for candidate in /run/opengl-driver/share/vulkan/icd.d/lvp_icd.x86_64.json \
                         /run/opengl-driver/share/vulkan/icd.d/lvp_icd.aarch64.json \
                         /run/opengl-driver/share/vulkan/icd.d/lvp_icd.json \
                         /usr/share/vulkan/icd.d/lvp_icd.x86_64.json \
                         /usr/share/vulkan/icd.d/lvp_icd.aarch64.json \
                         /usr/share/vulkan/icd.d/lvp_icd.json; do
            if [[ -f $candidate ]]; then export VK_DRIVER_FILES=$candidate; break; fi
        done
    fi
    if [[ -z ${VK_DRIVER_FILES:-} ]]; then echo 'Lavapipe not found; set VK_DRIVER_FILES.' >&2; exit 1; fi
    export VK_LOADER_LAYERS_DISABLE='~implicit~'
fi
# EXMBO_PREBUILT=1 (packaged builds, the AppImage): bin/exmbo and its GPU library are installed
# next to this script; nothing is built and no nix-shell is needed.
# EXMBO_DATA_DIR: writable directory for the generated files (out/), saves (user/) and exmbo.ini;
# by default this directory. The preparation itself is in run.py.
data=${EXMBO_DATA_DIR:-.}
# Online play: the module answers the game's title service from this file (the same one
# src/runtime_http.c finds), and MBON also reads it from PSN title storage slot 1. Every launch
# path (launcher, tools/online.sh, a direct EXMBO_ONLINE=1) gets them; without the file the
# module's get_env answer is a harmless 404 and the game stays on its offline path.
lan_now=${EXMBO_LAN:-1}
lan_now=${lan_now//[[:space:]]/}
if [[ $lan_now != 0 || ${EXMBO_ONLINE:-0} == 1 ]]; then
    if [[ -z ${EXMBO_GAME_ENV:-} && -f $PWD/data/maxiboost_env.json ]]; then
        export EXMBO_GAME_ENV=$PWD/data/maxiboost_env.json
    fi
    export EXMBO_GAME_ENV_TSS_SLOT=${EXMBO_GAME_ENV_TSS_SLOT:-1}
fi
# A dump next to the port (CUSA18758/, CUSA18683/ or CUSA15006/, with its -UPDATE/ beside it) is found
# automatically; EXMBO_GAME_DIR / EXMBO_PATCH_DIR still override it.
if [[ -z ${EXMBO_GAME_DIR:-} ]]; then
    # In the package this script is at <app>/usr/share/exmbo, so the folder next to the
    # AppImage is three levels up. AppRun exports it; the layout check covers a direct run of
    # run.sh from the tarball, where the README says a dump may sit beside the launcher.
    port_root=${EXMBO_PORT_ROOT:-}
    if [[ -z $port_root && -f $PWD/../../../AppRun ]]; then
        port_root=$(readlink -f -- "$PWD/../../..")
    fi
    search=("$PWD" "$PWD/.." "$PWD/extracted" "$PWD/../extracted" \
            "$PWD/../cusa18758-dump" "$PWD/../cusa18683-dump" "$PWD/../cusa15006-dump" \
            "$PWD/game" "$HOME/Games/PS4" "$HOME/Games")
    if [[ -n $port_root ]]; then
        # Only inside the port root: `..` from an AppImage mount is /tmp, and a
        # world-writable /tmp/extracted must never be preferred over the real dump.
        search=("$port_root" "$port_root/extracted" "$port_root/game" "${search[@]}")
    fi
    for id in CUSA18758 CUSA18683 CUSA15006; do
        for base in "${search[@]}"; do
            if [[ -f $base/$id/eboot.bin ]]; then
                export EXMBO_GAME_DIR=$(readlink -f -- "$base/$id")
                if [[ -z ${EXMBO_PATCH_DIR:-} && -f $base/$id-UPDATE/eboot.bin ]]; then
                    export EXMBO_PATCH_DIR=$(readlink -f -- "$base/$id-UPDATE")
                    export EXMBO_UPDATE_VIEW=${EXMBO_UPDATE_VIEW:-1}
                fi
                break 2
            fi
        done
    done
fi
if [[ -z ${EXMBO_PREBUILT:-} && -z ${EXMBO_IN_NIX_SHELL:-} ]] && ! { command -v pkg-config >/dev/null && pkg-config --exists vulkan sdl3; } && command -v nix-shell >/dev/null; then
    args=''; if (( $# )); then args=$(printf '%q ' "$@"); fi
    exec env EXMBO_IN_NIX_SHELL=1 nix-shell shell.nix --run "bash run.sh $args"
fi
if [[ -z ${PYTHON:-} ]]; then
    PYTHON=$(command -v python3 || true)
    if [[ -z $PYTHON ]]; then
        for candidate in /nix/store/*-python3-*/bin/python3; do
            if [[ -x $candidate ]]; then PYTHON=$candidate; break; fi
        done
    fi
fi
if [[ -z ${PYTHON:-} ]]; then
    {
        echo 'Robot vs exMBO needs Python 3.10 or newer to prepare and start the game.'
        echo 'No python3 was found. Install it (Debian/Ubuntu: sudo apt install python3;'
        echo 'Fedora: sudo dnf install python3; Arch: sudo pacman -S python), or set'
        echo 'PYTHON=/path/to/python3 and start again.'
    } >&2
    exit 1
fi
version=$("$PYTHON" -c 'import sys; print("%d.%d" % sys.version_info[:2])' 2>/dev/null || true)
if [[ -z $version ]] || ! "$PYTHON" -c 'import sys; raise SystemExit(0 if sys.version_info >= (3, 10) else 1)' 2>/dev/null; then
    echo "Robot vs exMBO needs Python 3.10 or newer; ${PYTHON} is ${version:-not a working Python 3}." >&2
    echo 'Install a newer python3 or set PYTHON=/path/to/python3.10+.' >&2
    exit 1
fi
# FSR 4: faster post passes next to the downloaded ones (incremental; tools/fsr4_optimize.sh).
if [[ -z ${EXMBO_PREBUILT:-} && -d fsr4_shaders ]] && command -v spirv-cross >/dev/null; then
    bash tools/fsr4_optimize.sh || echo 'FSR 4: optimized post passes not built' >&2
fi
if [[ -z ${EXMBO_PREBUILT:-} ]]; then bash build.sh; fi
export EXMBO_DATA_DIR=$data

# Open the launcher first; its PLAY runs this script again with EXMBO_LAUNCHER_ACTIVE=1,
# which falls through to the game below. --software (headless/software GPU) and
# EXMBO_NO_LAUNCHER=1 go straight to the game.
if [[ ${EXMBO_LAUNCHER_ACTIVE:-0} != 1 && ${EXMBO_NO_LAUNCHER:-0} != 1 && $software == 0 ]]; then
    launcher=
    for candidate in "$PWD/out/launcher-deck/release/exmbo-launcher" \
                     "$PWD/launcher-rust/target/release/exmbo-launcher"; do
        if [[ -x $candidate ]]; then launcher=$candidate; break; fi
    done
    if [[ ${EXMBO_REBUILD_LAUNCHER:-0} == 1 ]] && command -v cargo >/dev/null; then
        echo 'Building the launcher...'
        if (cd launcher-rust && cargo build --release --bin exmbo-launcher); then
            launcher=$PWD/launcher-rust/target/release/exmbo-launcher
        fi
    fi
    if [[ -z $launcher && -z ${EXMBO_PREBUILT:-} ]] && command -v cargo >/dev/null; then
        echo 'Building the launcher (first run; this takes a few minutes)...'
        if (cd launcher-rust && cargo build --release --bin exmbo-launcher); then
            launcher=$PWD/launcher-rust/target/release/exmbo-launcher
        fi
    fi
    if [[ -n $launcher && -x $launcher ]]; then
        # First start: give the launcher the dump run.sh found. Later launches keep its settings.
        if [[ ! -f $data/settings.json && -n ${EXMBO_GAME_DIR:-} ]]; then
            "$PYTHON" - "$data/settings.json" "$EXMBO_GAME_DIR" "${EXMBO_PATCH_DIR:-}" <<'PY'
import json, os, sys
path, game, update = sys.argv[1:4]
os.makedirs(os.path.dirname(path) or '.', exist_ok=True)
data = {'game_dir': game, 'online_mode': 'off', 'online_server': ''}
if update:
    data['update_dir'] = update
with open(path, 'w', encoding='utf-8') as f:
    json.dump(data, f, indent=2)
PY
        fi
        export EXMBO_PORT_DIR=$PWD
        export EXMBO_DATA_DIR=$data
        export EXMBO_LAUNCHER_ACTIVE=1
        exec "$launcher" "$@"
    fi
    echo 'Launcher not available; starting the game directly.' >&2
fi

# LAN play is always on (the game's own LAN Battle, local PSN identity, local title service).
# A direct start (EXMBO_NO_LAUNCHER=1, --software, or no launcher) needs the defaults the
# launcher's environment would otherwise supply. EXMBO_LAN=0 is the troubleshooting override.
lan=${EXMBO_LAN:-1}
lan=${lan//[[:space:]]/}
if [[ $lan == 0 ]]; then
    export EXMBO_LAN=0
    unset EXMBO_NP EXMBO_HTTP EXMBO_HTTP_ENV
    [[ ${EXMBO_ONLINE:-0} == 1 ]] || unset EXMBO_GAME_ENV EXMBO_GAME_ENV_TSS_SLOT
else
    export EXMBO_LAN=1
    export EXMBO_NP=${EXMBO_NP:-lan}
    export EXMBO_HTTP=${EXMBO_HTTP:-local}
    export EXMBO_HTTP_ENV=${EXMBO_HTTP_ENV:-file}
    export EXMBO_PLAYER_NAME=${EXMBO_PLAYER_NAME:-Player}
fi

# Online play, local or LAN host: start the matching server for this launch (the launcher sets
# EXMBO_ONLINE_MODE; tools/online.sh does too). It runs until this shell, which execs the
# game, exits. A server already listening on the port is reused.
# A launcher-managed server (EXMBO_SERVER_MANAGED=1) is already running: never start another
# one, whatever mode was passed. Without a launcher, local/host still start it here.
if [[ ${EXMBO_SERVER_MANAGED:-0} != 1 && ${EXMBO_ONLINE:-0} == 1 &&
      ( ${EXMBO_ONLINE_MODE:-} == local || ${EXMBO_ONLINE_MODE:-} == host ) ]]; then
    mode=${EXMBO_ONLINE_MODE:-}
    server=${EXMBO_SHADNET_SERVER:-}
    bind=127.0.0.1
    if [[ $mode == host ]]; then
        bind=0.0.0.0
        if [[ -z $server ]]; then
            lan_ip=$(ip -4 route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p')
            [[ -n $lan_ip ]] || lan_ip=$(hostname -I 2>/dev/null | awk '{print $1}')
            if [[ -z $lan_ip ]]; then
                echo "Online host: this PC has no LAN IPv4 address; not starting the server." >&2
                server=
            else
                server=$lan_ip:31333
            fi
        fi
    else
        server=${server:-127.0.0.1:31333}
    fi
    # Host mode maps the router ports by default; local play never does.
    if [[ $mode == host ]]; then
        export EXMBO_UPNP=${EXMBO_UPNP:-1}
    else
        export EXMBO_UPNP=0
    fi
    if [[ -n $server ]]; then
        port=${server##*:}
        [[ $port =~ ^[0-9]+$ ]] || port=31333
        if [[ -f tools/gvnet-start.sh ]]; then
            # shellcheck source=tools/gvnet-start.sh
            source tools/gvnet-start.sh
            gvnet_start "$bind" "$port" "${EXMBO_GVNET_LOG:-$data/out/gvnet-server.log}" || true
        else
            echo "Online: tools/gvnet-start.sh is missing; online play unavailable" >&2
        fi
    fi
fi
# The game module has its own UPnP client and must never map; EXMBO_UPNP belongs to gvnet-server.
export EXMBO_GAME_UPNP=0
exec "$PYTHON" run.py "$@"
