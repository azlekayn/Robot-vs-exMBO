#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Starts (or reuses) gvnet-server, the shadNet matching server of the online module. Sourced by
# tools/online.sh and run.sh, so both the wrapper and the launcher start it the same way:
#
#   source tools/gvnet-start.sh
#   gvnet_start <bind> <port> [log] [extra server args...]
#
# The server runs for as long as the calling process ($$) lives: both callers exec the game, so
# the shell PID stays the game's. A server already listening on the port is reused.
#
# A host-mode server (-bind 0.0.0.0) announces itself on the LAN (--announce) and shows a name
# (--name, EXMBO_GVNET_NAME or the host name) unless the caller passes its own. The status
# endpoint stays loopback-only (EXMBO_GVNET_STATUS_PORT, default 31336; 0 = off); if that
# port is busy it falls back to the next free one, then to 0, so it can never stop online play.
#
# EXMBO_SERVER_MANAGED=1 means a launcher already runs the server: gvnet_start does nothing.
# Secrets are inherited from the environment (GVNET_PASSWORD, GVNET_STATUS_TOKEN), never argv.
#
# shellcheck shell=bash

gvnet_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)

gvnet_server_up() {
    (exec 9<>"/dev/tcp/$1/$2") 2>/dev/null
}

# Pick the managed game server's loopback status port: the configured one if free, else the next
# ten, else 0 (disabled). The game port itself is never reused.
gvnet_status_port_for() {
    local want=${EXMBO_GVNET_STATUS_PORT:-31336} game=$1 port _
    [[ $want =~ ^[0-9]+$ ]] || want=31336
    (( want > 65535 )) && want=31336
    [[ $want == 0 ]] && { echo 0; return; }
    port=$want
    for _ in $(seq 11); do
        if (( port != game )) && ! gvnet_server_up 127.0.0.1 "$port"; then
            echo "$port"
            return
        fi
        port=$((port + 1))
    done
    echo 0
}

# Whether the listening socket on `port` is bound to all IPv4 interfaces. Used to keep a
# loopback-only server from being mistaken for a host-mode one.
gvnet_bound_wildcard() {
    local port=$1 hex
    hex=$(printf '%04X' "$port")
    [[ -r /proc/net/tcp ]] || return 1
    awk -v p=":$hex" 'NR > 1 && $4 == "0A" && $2 == p && substr($2, 1, 8) == "00000000" { found = 1 } END { exit !found }' /proc/net/tcp
}

gvnet_start() {
    # A launcher that supervises the server itself sets EXMBO_SERVER_MANAGED=1: never start a
    # second one, whatever EXMBO_ONLINE_MODE says.
    if [[ ${EXMBO_SERVER_MANAGED:-0} == 1 ]]; then
        return 0
    fi
    local bind=$1 port=$2 log=${3:-$gvnet_root/out/gvnet-server.log}
    shift $(( $# < 3 ? $# : 3 ))
    local args=() arg has_announce=0 has_name=0
    for arg in "$@"; do
        [[ $arg == --announce ]] && has_announce=1
        [[ $arg == --name ]] && has_name=1
    done
    local status_port
    status_port=$(gvnet_status_port_for "$port")
    args+=(--status-port "$status_port" --status-bind 127.0.0.1)
    if [[ $bind == 0.0.0.0 ]]; then
        (( has_announce )) || args+=(--announce)
        if (( ! has_name )); then
            args+=(--name "${EXMBO_GVNET_NAME:-$(hostname 2>/dev/null || cat /etc/hostname 2>/dev/null || echo 'MBO host')}")
        fi
    fi
    args+=("$@")
    local gvnet=
    # A checkout builds into out/gpu; the Deck package installs it in bin/.
    for candidate in "$gvnet_root/out/gpu/gvnet-server" "$gvnet_root/bin/gvnet-server"; do
        if [[ -x $candidate ]]; then gvnet=$candidate; break; fi
    done
    if [[ -z $gvnet ]]; then
        echo "Online: gvnet-server is not built; online play unavailable" >&2
        return 1
    fi
    if gvnet_server_up 127.0.0.1 "$port"; then
        if [[ $bind == 0.0.0.0 ]] && ! gvnet_bound_wildcard "$port"; then
            echo "Online: a local-only gvnet-server already uses port $port; stop it so host mode can accept other PCs" >&2
            return 1
        fi
        return 0
    fi
    mkdir -p "$(dirname -- "$log")"
    # Server logs contain NPIDs and peer addresses: create/keep them owner-only.
    [[ -e $log ]] || (umask 077; : > "$log")
    chmod 600 "$log" 2>/dev/null || true
    "$gvnet" --bind "$bind" --port "$port" "${args[@]}" </dev/null >>"$log" 2>&1 &
    local pid=$!
    local _
    for _ in $(seq 50); do
        gvnet_server_up 127.0.0.1 "$port" && break
        sleep 0.1
    done
    if ! kill -0 "$pid" 2>/dev/null; then
        echo "Online: gvnet-server did not start (see $log)" >&2
        return 1
    fi
    # $$ becomes the game after exec: stop the server with it.
    ( while kill -0 $$ 2>/dev/null; do sleep 2; done; kill -TERM "$pid" 2>/dev/null ) \
        </dev/null >/dev/null 2>&1 &
    echo "Online: gvnet-server on $bind:$port ($log)"
    if [[ $status_port != 0 ]]; then
        echo "Online: status http://127.0.0.1:$status_port/status"
    else
        echo "Online: status port busy or disabled (set EXMBO_GVNET_STATUS_PORT)"
    fi
}
