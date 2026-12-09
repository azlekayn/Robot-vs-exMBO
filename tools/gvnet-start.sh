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
# (--name): EXMBO_GVNET_NAME when set, otherwise a neutral default. The machine host name is
# never used or announced. The status endpoint stays loopback-only (EXMBO_GVNET_STATUS_PORT,
# default 31336; 0 = off); an invalid value is rejected with a message and the default is used,
# and a busy port falls back to the next free one, then to 0, so it can never stop online play.
#
# EXMBO_SERVER_MANAGED=1 means a launcher already runs the server: gvnet_start does nothing.
# Secrets are inherited from the environment (GVNET_PASSWORD, GVNET_STATUS_TOKEN), never argv.
#
# shellcheck shell=bash

gvnet_root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)

# The announced server name. Only an explicit setting changes it; the host name would leak a
# private name to LAN peers and the status page.
gvnet_default_name() {
    printf '%s\n' "${EXMBO_GVNET_NAME:-Robot vs exMBO host}"
}

# A private log path for display: relative to the data dir, in ~/ form, or just the file name.
gvnet_display_path() {
    local path=$1 data=${EXMBO_DATA_DIR:-} home=${HOME:-}
    if [[ -n $data && $path == "$data"/* ]]; then
        printf 'data/%s\n' "${path#"$data"/}"
        return 0
    fi
    if [[ -n $home && $path == "$home"/* ]]; then
        printf '~/%s\n' "${path#"$home"/}"
        return 0
    fi
    printf '%s\n' "$(basename -- "$path")"
}

gvnet_server_up() {
    (exec 9<>"/dev/tcp/$1/$2") 2>/dev/null
}

# Validate EXMBO_GVNET_STATUS_PORT: exact 0 disables the endpoint; otherwise a decimal port
# 1024..65535 with no leading zeros. Anything else is rejected with a clear message and the
# default is used (the status endpoint must never make online play fail).
gvnet_status_port_base() {
    local want=${EXMBO_GVNET_STATUS_PORT:-31336}
    [[ $want == 0 ]] && { echo 0; return 0; }
    if [[ ! $want =~ ^[1-9][0-9]{0,4}$ ]] || (( 10#$want < 1024 || 10#$want > 65535 )); then
        echo "Online: invalid EXMBO_GVNET_STATUS_PORT '$want' (want 0 or 1024-65535); using 31336" >&2
        echo 31336
        return 0
    fi
    echo "$((10#$want))"
}

# Pick the managed game server's loopback status port: the configured one if free, else the next
# ten, else 0 (disabled). The game port itself is never reused.
gvnet_status_port_for() {
    local game=$1 want port _
    want=$(gvnet_status_port_base) || return 1
    (( want == 0 )) && { echo 0; return 0; }
    port=$want
    for _ in $(seq 11); do
        (( port > 65535 )) && break
        if (( port != game )) && ! gvnet_server_up 127.0.0.1 "$port"; then
            echo "$port"
            return 0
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

# Create/verify the server log: refuse a symlink or a non-regular file, create it owner-only,
# and fail closed when chmod 600 fails (the log can contain NPIDs and peer addresses).
gvnet_log_prepare() {
    local log=$1 dir shown
    dir=$(dirname -- "$log")
    shown=$(gvnet_display_path "$log")
    mkdir -p "$dir" 2>/dev/null || {
        echo "Online: cannot create the gvnet-server log directory ($shown); not starting" >&2
        return 1
    }
    if [[ -L $log ]]; then
        echo "Online: refusing a symlinked gvnet-server log ($shown); set EXMBO_GVNET_LOG to a regular file" >&2
        return 1
    fi
    if [[ -e $log && ! -f $log ]]; then
        echo "Online: gvnet-server log is not a regular file ($shown); not starting" >&2
        return 1
    fi
    if [[ ! -e $log ]]; then
        ( umask 077; : > "$log" ) 2>/dev/null || {
            echo "Online: cannot create the gvnet-server log ($shown); not starting" >&2
            return 1
        }
    fi
    chmod 600 "$log" 2>/dev/null || {
        echo "Online: cannot make the gvnet-server log owner-only ($shown); not starting" >&2
        return 1
    }
    return 0
}

# Process identity for PID-reuse checks: the start time (field 22 of /proc/<pid>/stat) survives
# an exec but changes when a PID is reused, and /proc/<pid>/exe names the binary.
gvnet_proc_start() {
    [[ -r /proc/$1/stat ]] || return 1
    local rest
    rest=$(sed 's/^[0-9]* (.*) //' "/proc/$1/stat" 2>/dev/null) || return 1
    [[ -n $rest ]] || return 1
    printf '%s\n' "$rest" | awk '{print $20}'
}

gvnet_proc_exe() {
    readlink -f "/proc/$1/exe" 2>/dev/null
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
        (( has_name )) || args+=(--name "$(gvnet_default_name)")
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
    gvnet_log_prepare "$log" || return 1
    "$gvnet" --bind "$bind" --port "$port" "${args[@]}" </dev/null >>"$log" 2>&1 &
    local pid=$!
    local server_start server_exe _
    server_start=$(gvnet_proc_start "$pid") || server_start=
    server_exe=$(gvnet_proc_exe "$pid") || server_exe=
    for _ in $(seq 50); do
        gvnet_server_up 127.0.0.1 "$port" && break
        sleep 0.1
    done
    # Alive means the same process we started (start time), not just the same PID number.
    if [[ -z $server_start || $(gvnet_proc_start "$pid") != "$server_start" ]] ||
        { [[ -n $server_exe ]] && [[ $(gvnet_proc_exe "$pid") != "$server_exe" ]]; }; then
        echo "Online: gvnet-server did not start ($(gvnet_display_path "$log"))" >&2
        return 1
    fi
    # $$ becomes the game after exec: stop the server with it. The watcher verifies both PIDs
    # (start time, and the server's executable when readable) before signalling, so a reused
    # PID number is never killed.
    local parent_start
    parent_start=$(gvnet_proc_start $$) || parent_start=
    (
        while kill -0 $$ 2>/dev/null; do
            [[ -n $parent_start ]] || break
            [[ $(gvnet_proc_start $$) == "$parent_start" ]] || break
            sleep 2
        done
        [[ -n $server_start && $(gvnet_proc_start "$pid") == "$server_start" ]] || exit 0
        [[ -z $server_exe || $(gvnet_proc_exe "$pid") == "$server_exe" ]] || exit 0
        kill -TERM "$pid" 2>/dev/null
    ) </dev/null >/dev/null 2>&1 &
    echo "Online: gvnet-server on $bind:$port ($(gvnet_display_path "$log"))"
    if [[ $status_port != 0 ]]; then
        echo "Online: status http://127.0.0.1:$status_port/status"
    else
        echo "Online: status port busy or disabled (set EXMBO_GVNET_STATUS_PORT)"
    fi
}
