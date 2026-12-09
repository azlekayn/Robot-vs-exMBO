#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Online play for MAXIBOOST ON: starts (or joins) the shadNet matching server and launches the
# game with the online module (gpu/bbnet, libexmbonet.so). Run.sh is left untouched: this
# script only sets the environment and then execs it with EXMBO_NO_LAUNCHER=1.
#
#   tools/online.sh                 play on this PC (server 127.0.0.1:31333, started if needed)
#   tools/online.sh host            host a LAN game: server on 0.0.0.0:31333, announced on the LAN
#                                   (name EXMBO_GVNET_NAME), prints this PC's IP
#   tools/online.sh join <addr>     join the host at <addr> (port 31333 unless given)
#   tools/online.sh [mode] args...  extra args go to run.sh (e.g. --software)
#
# Environment (all may be preset): EXMBO_SHADNET_NPID (default $USER), EXMBO_SHADNET_PASSWORD
# (default "local"), EXMBO_UPNP (host: on unless 0; local/join: 0), EXMBO_GAME_ENV (default
# data/maxiboost_env.json), EXMBO_GAME_ENV_TSS_SLOT=1. EXMBO_SHADNET_WEBAPI stays unset:
# gvnet-server has no WebAPI.
# The server log goes to out/gvnet-server.log (EXMBO_GVNET_LOG overrides).
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
# The EXMBO_* names replaced SANCTUARY_*: the shared rules run before the first read.
# shellcheck source=scripts/env_compat.sh
source "$root/scripts/env_compat.sh"
exmbo_env_compat || exit $?

usage() {
    sed -n '2,13p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit 2
}

mode=local
join_target=
case ${1:-} in
host) mode=host; shift ;;
join)
    mode=join; shift
    [[ $# -ge 1 ]] || usage
    join_target=$1; shift
    ;;
local) mode=local; shift ;;
esac

export EXMBO_ONLINE=1
export EXMBO_ONLINE_MODE=$mode
# The game module never maps; gvnet-server owns host mappings. EXMBO_UPNP stays the server switch.
export EXMBO_GAME_UPNP=0
export EXMBO_SHADNET_NPID=${EXMBO_SHADNET_NPID:-${USER:-Player}}
export EXMBO_SHADNET_PASSWORD=${EXMBO_SHADNET_PASSWORD:-local}
# Host mode opens the ports by default; a joiner and local play never map.
if [[ $mode == host ]]; then
    export EXMBO_UPNP=${EXMBO_UPNP:-1}
else
    export EXMBO_UPNP=0
fi
export EXMBO_GAME_ENV=${EXMBO_GAME_ENV:-$root/data/maxiboost_env.json}
export EXMBO_GAME_ENV_TSS_SLOT=${EXMBO_GAME_ENV_TSS_SLOT:-1}

case $mode in
host)
    lan_ip=$(ip -4 route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p')
    [[ -n $lan_ip ]] || lan_ip=$(hostname -i 2>/dev/null | awk '{print $1}')
    [[ -n $lan_ip ]] || { echo 'STOP: this PC has no network address for the other PCs to reach' >&2; exit 1; }
    bind=0.0.0.0
    export EXMBO_SHADNET_SERVER=${EXMBO_SHADNET_SERVER:-$lan_ip:31333}
    export SHADPS4_P2P_PORT=${SHADPS4_P2P_PORT:-3658}
    echo "Online: hosting, other PCs join at ${EXMBO_SHADNET_SERVER}"
    ;;
join)
    [[ $join_target == *:* ]] || join_target+=:31333
    export EXMBO_SHADNET_SERVER=${EXMBO_SHADNET_SERVER:-$join_target}
    export SHADPS4_P2P_PORT=${SHADPS4_P2P_PORT:-3658}
    bind=
    echo "Online: joining ${EXMBO_SHADNET_SERVER}"
    ;;
*)
    bind=127.0.0.1
    export EXMBO_SHADNET_SERVER=${EXMBO_SHADNET_SERVER:-127.0.0.1:31333}
    ;;
esac

server=${EXMBO_SHADNET_SERVER}
server_host=${server%:*}
server_port=${server##*:}
[[ $server_port =~ ^[0-9]+$ ]] || { echo "STOP: bad server address '$server' (want host:port)" >&2; exit 1; }

# gvnet-server has no WebAPI listener: EXMBO_SHADNET_WEBAPI is left unset unless the player
# points it at one (an empty/unset WebAPI only makes the game's session calls fail harmlessly).
if [[ $mode != join && ( $server_host == 127.0.0.1 || $server_host == localhost || $mode == host ) ]]; then
    # shellcheck source=tools/gvnet-start.sh
    source "$root/tools/gvnet-start.sh"
    log=${EXMBO_GVNET_LOG:-${EXMBO_DATA_DIR:-$root}/out/gvnet-server.log}
    # Host mode announces itself on the LAN so the other launchers find it without an address;
    # the status endpoint stays loopback-only (EXMBO_GVNET_STATUS_PORT, default 31336).
    gvnet_args=()
    if [[ ${bind:-127.0.0.1} == 0.0.0.0 ]]; then
        # The announced name is an explicit setting or the neutral default, never the host name.
        gvnet_args+=(--announce --name "$(gvnet_default_name)")
        echo "Online: announcing on the LAN (name: $(gvnet_default_name))"
    fi
    gvnet_start "${bind:-127.0.0.1}" "$server_port" "$log" "${gvnet_args[@]}" || true
    # The server owns the host mappings. Keep the game module from adding a second UDP 3658
    # mapping (the duplicate would make the router refuse one of them).
    if [[ $mode == host ]]; then
        export EXMBO_GAME_UPNP=0
    fi
fi

exec env EXMBO_NO_LAUNCHER=1 "$root/run.sh" "$@"
