#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Several MAXIBOOST ON instances on one Linux PC, playing each other through gvnet-server.
#
#   tools/multi-instance.sh start 2          # instance 1 + one more, loopback only
#   tools/multi-instance.sh start 3          # 3 players on this PC
#   tools/multi-instance.sh start 3 --lan    # same, reachable from a Steam Deck on the LAN
#   tools/multi-instance.sh status
#   tools/multi-instance.sh stop
#
# Instance 1 keeps the normal save, settings, plugins and shared out/. Instances 2+ get their own
# user dir, settings copy, empty plugin dir (so SaveServ cannot upload), private out/ copy and
# 127.0.0.x offline identity. Every instance gets a distinct NPID and P2P UDP port, which is what
# lets the online path (libexmbonet / NpMatching2 / gvnet-server) tell them apart. The old
# EXMBO_LAN_IP loopback mode in src/runtime_net.c is not used by the online module; distinct
# SHADPS4_P2P_PORT values are. See docs/network-module.md ("Several instances on one PC").
#
# Everything runs in the calling user's session; no root, no podman, no network namespaces.
# The default is loopback-only: the matching server binds 127.0.0.1 and the P2P sockets bind
# 127.0.0.1. --lan is the explicit opt-in that exposes the server and the game ports on the LAN.
#
# Environment (all optional):
#   EXMBO_MULTI_DIR       state root (default: $PWD/.multi when run from the port root)
#   MULTI_MODE            desktop (default) or lan; --lan sets it
#   MULTI_SERVER_PORT     gvnet-server TCP port (default 31333)
#   MULTI_STATUS_PORT     gvnet-server status port, loopback-only (default 31336, 0 = off)
#   MULTI_DISCOVERY_PORT  LAN discovery UDP port (default 31337, LAN mode only)
#   MULTI_P2P_PORT_BASE   first SHADPS4_P2P_PORT (default 3660; the rest count up). 3658, the
#                         game's standard self-check port, is deliberately left unused: a
#                         self-check sent to 127.0.0.1:3658 must never look like traffic to
#                         another instance that happens to hold 3658
#   MULTI_NAME_PREFIX     names for instances 2+ (default MBO; 1-12 ASCII letters/digits;
#                         instance 1 uses the saved name)
#   MULTI_TOKEN           optional shadNet login token: all instances (and a Deck with the same
#                         room code) share that lobby instead of the public one
#   MULTI_PASSWORD        shadNet sign-in / server password (default "local" desktop,
#                         generated and kept in $EXMBO_MULTI_DIR/password.txt in LAN mode)
#   MULTI_COPY_SAVES      1 (default) copies user/savedata, profiles.txt and trophies.txt into
#                         each extra user dir; 0 starts them empty
#   MULTI_COPY_CACHES     1 also copies the shader/pipeline caches into extra user dirs
#   MULTI_AUDIO_EXTRAS    1 gives instances 2+ sound; 0 (default) sets EXMBO_AUDIO=none and
#                         EXMBO_MUTE=1, a silent timer sink
#   MULTI_REFRESH_CONFIG  1 overwrites extra exmbo.ini copies from the port's exmbo.ini
#   MULTI_EXTRA_RENDER_RES  one of the game's built-in render sizes (native, 480p, 720p, 900p,
#                         1440p, 1800p, 4K, or a listed 16:10/ultrawide/4:3 size): sets
#                         render_resolution in each extra's exmbo.ini copy. Useful for 3-4
#                         instances on one GPU; `native` is the 1920x1080 output.
#   EXMBO_P2P_RELAY       0 disables the one-hop peer relay (default on).
#   EXMBO_P2P_RELAY_DROP_PAIRS  test builds only (EXMBO_TEST_NET=1): "3-5" (member ids) makes that
#                         pair behave as unreachable so the relay path is exercised. Off by default;
#                         pass the same value to every instance.
#
# Exit status: 0 on success, 1 on a refused start (port in use, not prepared, already running).

set -euo pipefail

root=$(cd -- "$(dirname -- "$0")/.." && pwd)

die() { printf 'multi-instance: %s\n' "$*" >&2; exit 1; }
note() { printf 'multi-instance: %s\n' "$*"; }

if [[ -n ${EXMBO_MULTI_DIR:-} ]]; then
    base=$EXMBO_MULTI_DIR
elif [[ -f $PWD/run.sh && -f $PWD/run.py ]]; then
    base=$PWD/.multi
else
    base=$root/.multi
fi
[[ $base == /* ]] || base=$PWD/$base
[[ $base == / || $base == /.* ]] && die "refusing state directory '$base'"

server_port=${MULTI_SERVER_PORT:-31333}
status_port=${MULTI_STATUS_PORT:-31336}
discovery_port=${MULTI_DISCOVERY_PORT:-31337}
p2p_base=${MULTI_P2P_PORT_BASE:-3660}
max_instances=${MULTI_MAX_INSTANCES:-4}
name_prefix=${MULTI_NAME_PREFIX:-MBO}
copy_saves=${MULTI_COPY_SAVES:-1}
copy_caches=${MULTI_COPY_CACHES:-0}
audio_extras=${MULTI_AUDIO_EXTRAS:-0}
refresh_config=${MULTI_REFRESH_CONFIG:-0}
extra_render=${MULTI_EXTRA_RENDER_RES:-}
multi_token=${MULTI_TOKEN:-}
run_dir=$base/run
log_dir=$base/logs
empty_plugins=$base/empty-plugins
session_file=$run_dir/session.env
server_pidfile=$run_dir/server.pid
password_file=$base/password.txt
session_id=

usage() {
    sed -n '2,50p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
}

valid_number() { [[ $1 =~ ^[0-9]+$ ]]; }
valid_number "$server_port" && (( server_port >= 1 && server_port <= 65534 )) ||
    die "bad MULTI_SERVER_PORT $server_port"
valid_number "$status_port" && (( status_port >= 0 && status_port <= 65535 )) ||
    die "bad MULTI_STATUS_PORT $status_port"
valid_number "$discovery_port" && (( discovery_port >= 1 && discovery_port <= 65535 )) ||
    die "bad MULTI_DISCOVERY_PORT $discovery_port"
valid_number "$max_instances" && (( max_instances >= 1 && max_instances <= 4 )) ||
    die "MULTI_MAX_INSTANCES must be 1..4"
valid_number "$p2p_base" && (( p2p_base >= 1 && p2p_base + max_instances - 1 <= 65535 )) ||
    die "bad MULTI_P2P_PORT_BASE $p2p_base"
[[ $name_prefix =~ ^[A-Za-z0-9]{1,12}$ ]] ||
    die "MULTI_NAME_PREFIX must be 1-12 ASCII letters/digits"
case ${extra_render:-} in
'') ;;
native|480p|720p|900p|1440p|1800p|4K|\
2560x1080|3440x1440|3840x1600|5120x1440|1920x1200|2560x1600|1280x800|\
1440x900|1360x768|1280x960|1440x1080|1920x1440|2048x1536|2560x1920|5120x2160) ;;
*) die "MULTI_EXTRA_RENDER_RES '$extra_render' is not one of the game's built-in sizes" ;;
esac
[[ ${multi_token:-} == *[[:cntrl:]]* ]] && die "MULTI_TOKEN contains control characters"
[[ ${MULTI_PASSWORD:-} == *[[:cntrl:]]* ]] && die "MULTI_PASSWORD contains control characters"
instance_name() { printf '%s-%d' "$name_prefix" "$1" | cut -c1-16; }
valid_name() {
    local n=$1 len
    len=$(LC_ALL=C printf '%s' "$n" | wc -c)
    [[ $len -ge 1 && $len -le 16 ]] || return 1
    [[ $n == *[[:cntrl:]]* ]] && return 1
    return 0
}

port_busy_tcp() {
    local port=$1
    if command -v ss >/dev/null 2>&1; then
        ss -H -ltn 2>/dev/null | awk -v p=":$port" '$4 ~ p"$" { found=1 } END { exit !found }'
    else
        (exec 9<>"/dev/tcp/127.0.0.1/$port") 2>/dev/null
    fi
}
port_busy_udp() {
    local port=$1
    command -v ss >/dev/null 2>&1 || return 1
    ss -H -lun 2>/dev/null | awk -v p=":$port" '$4 ~ p"$" { found=1 } END { exit !found }'
}

pid_starttime() {
    local pid=$1 line
    local -a fields
    line=$(cat "/proc/$pid/stat" 2>/dev/null) || return 1
    # /proc/<pid>/stat: "pid (comm) state ... starttime(22) ..."; comm may contain ")" and
    # spaces, so drop everything through the last ") " and starttime is then field 20.
    line=${line##*) }
    [[ -n $line ]] || return 1
    read -ra fields <<< "$line"
    [[ ${#fields[@]} -ge 20 && -n ${fields[19]:-} ]] || return 1
    printf '%s' "${fields[19]}"
}
pid_env_has() {
    local pid=$1 want=$2
    [[ -r /proc/$pid/environ ]] || return 1
    tr '\0' '\n' < "/proc/$pid/environ" 2>/dev/null | grep -qxF -- "$want"
}
# A pidfile is "pid starttime". The process must still be that pid with that start time, carry
# this session's token and role in its environment (inherited through bash -> run.py -> probe),
# and, when known, the instance's window label. A recycled PID, a stale pidfile or an unrelated
# process cannot satisfy this even in the same directory.
pid_belongs() {
    local pid=$1 want_start=$2 role=$3 label=${4:-}
    local cwd= exe=
    kill -0 "$pid" 2>/dev/null || return 1
    [[ -n $want_start && $(pid_starttime "$pid" 2>/dev/null) == "$want_start" ]] || return 1
    [[ -n ${session_id:-} ]] || return 1
    pid_env_has "$pid" "EXMBO_MULTI_SESSION=$session_id" || return 1
    pid_env_has "$pid" "EXMBO_MULTI_ROLE=$role" || return 1
    [[ -z $label ]] || pid_env_has "$pid" "EXMBO_INSTANCE_LABEL=$label" || return 1
    # Defense in depth: the process still runs from this checkout (probe/server exe, or cwd for
    # the short bash/python stages before exec).
    cwd=$(readlink -f "/proc/$pid/cwd" 2>/dev/null) || cwd=
    exe=$(readlink -f "/proc/$pid/exe" 2>/dev/null) || exe=
    [[ $cwd == "$root" || $exe == "$root"/* ]] || return 1
    return 0
}
pid_alive() {
    local file=$1 role=$2 label=${3:-} pid start
    [[ -f $file ]] || return 1
    read -r pid start < "$file" 2>/dev/null || return 1
    valid_number "${pid:-}" && valid_number "${start:-}" || return 1
    pid_belongs "$pid" "$start" "$role" "$label"
}
# Refuse a state directory owned by anyone else, or readable by group/other. Everything under
# it (session, pidfiles, logs, copied saves) is personal data. A missing directory is fine:
# start creates it 0700 below; status/stop simply have no session to show.
check_state_dir() {
    [[ -e $base ]] || return 0
    [[ -d $base ]] || die "state path $base is not a directory"
    local owner mode
    owner=$(stat -c %u -- "$base" 2>/dev/null) || die "cannot stat state dir $base"
    mode=$(stat -c %a -- "$base" 2>/dev/null) || die "cannot stat state dir $base"
    [[ $owner == "$EUID" ]] || die "state dir $base is not owned by this user"
    [[ $mode == 700 ]] || die "state dir $base must be mode 0700 (is $mode; run: chmod 700 '$base')"
}
info_label() {
    local file=$run_dir/i$1.info
    [[ -f $file ]] && sed -n '3p' "$file" 2>/dev/null || true
}

normal_game_running() {
    local p line
    for p in /proc/[0-9]*; do
        [[ -r $p/cmdline ]] || continue
        line=$(tr '\0' ' ' < "$p/cmdline" 2>/dev/null) || continue
        case $line in
        *out/exmbo*"--user $root/user"*) return 0 ;;
        esac
    done
    return 1
}

session_running() {
    local i
    pid_alive "$server_pidfile" server "" && return 0
    for ((i=1; i<=max_instances; ++i)); do
        pid_alive "$run_dir/i$i.pid" instance "$(info_label "$i")" && return 0
    done
    return 1
}

lan_ip() {
    local ip
    ip=$(ip -4 route get 1.1.1.1 2>/dev/null | sed -n 's/.* src \([0-9.]*\).*/\1/p')
    [[ -n $ip ]] || ip=$(hostname -I 2>/dev/null | awk '{print $1}')
    printf '%s' "$ip"
}

saved_player_name() {
    local name=
    if [[ -f $root/settings.json ]]; then
        name=$(python3 - "$root/settings.json" <<'PY' 2>/dev/null || true
import json, sys
try:
    value = json.load(open(sys.argv[1], encoding='utf-8')).get('player_name', '')
except Exception:
    value = ''
print(value.strip() if isinstance(value, str) else '')
PY
)
    fi
    # The neutral default, never the machine hostname: this name is shown to other players.
    [[ -n $name ]] || name=Player
    printf '%.16s' "$name"
}

prepare_instance_out() {
    local inst=$1
    local src=$root/out dest=$inst/data/out marker=$inst/data/out.source-cache
    local name
    mkdir -p "$inst/data"
    if [[ -f $dest/prepare-cache.json && -f $src/prepare-cache.json && -f $marker ]] &&
       cmp -s "$src/prepare-cache.json" "$marker"; then
        return 0
    fi
    note "preparing the private image copy for $(basename "$inst") (~160 MiB, once per changed build)"
    rm -rf -- "$dest"
    mkdir -p "$dest"
    for name in analysis.json boot.bin eboot.elf entry.bin boot-libc.bin libc-link.json \
                boot-linked.bin link.json content.bin content-profile.json isa-rewrite.bin \
                patches.bin patches-merged.xml trophies.tsv prepare-cache.json patch-cache.json \
                patch_status.json; do
        [[ -e $src/$name ]] || continue
        cp --reflink=auto -f -- "$src/$name" "$dest/$name"
    done
    cp -f -- "$src/prepare-cache.json" "$marker"
}

prepare_instance_user() {
    local inst=$1 i=$2
    mkdir -p "$inst/user"
    if [[ $refresh_config == 1 && -f $inst/data/exmbo.ini ]]; then
        rm -f -- "$inst/data/exmbo.ini"
    fi
    if [[ ! -f $inst/data/exmbo.ini && -f $root/exmbo.ini ]]; then
        cp -f -- "$root/exmbo.ini" "$inst/data/exmbo.ini"
    fi
    if [[ -n $extra_render && -f $inst/data/exmbo.ini ]]; then
        sed -i "s/^render_resolution=.*/render_resolution=$extra_render/" "$inst/data/exmbo.ini"
    fi
    if (( i > 1 )) && [[ $copy_saves == 1 ]]; then
        if [[ ! -e $inst/user/savedata && -d $root/user/savedata ]]; then
            cp -a -- "$root/user/savedata" "$inst/user/"
        fi
        local f
        for f in profiles.txt trophies.txt; do
            [[ -f $root/user/$f && ! -e $inst/user/$f ]] && cp -f -- "$root/user/$f" "$inst/user/$f"
        done
        if [[ $copy_caches == 1 ]]; then
            for f in shader cache; do
                [[ -d $root/user/$f && ! -e $inst/user/$f ]] && cp -a -- "$root/user/$f" "$inst/user/$f"
            done
        fi
    fi
}

write_password_file() {
    local pass=$1
    mkdir -p "$base"
    (umask 077; printf '%s\n' "$pass" > "$password_file")
    chmod 600 -- "$password_file"
}

write_session() {
    local mode=$1 count=$2 addr=$3
    [[ $session_id =~ ^[0-9a-f]{16}$ ]] || die "internal: bad session id"
    mkdir -p "$run_dir"
    {
        printf 'MULTI_SESSION_ID=%s\n' "$session_id"
        printf 'MULTI_SESSION_MODE=%s\n' "$mode"
        printf 'MULTI_SESSION_COUNT=%s\n' "$count"
        printf 'MULTI_SESSION_SERVER=%s\n' "$addr"
        printf 'MULTI_SESSION_P2P_BASE=%s\n' "$p2p_base"
    } > "$session_file"
    chmod 600 "$session_file" 2>/dev/null || true
}

# Parses (never sources) <state>/run/session.env. Keys are an allow-list, values are validated,
# and the file must belong to this user; a planted file in a shared directory cannot execute.
read_session() {
    MULTI_SESSION_ID= MULTI_SESSION_MODE= MULTI_SESSION_COUNT= MULTI_SESSION_SERVER=
    MULTI_SESSION_P2P_BASE=
    [[ -f $session_file ]] || return 0
    [[ -O $session_file ]] || die "session file $session_file is not owned by this user"
    local line key value
    while IFS= read -r line || [[ -n $line ]]; do
        [[ -z $line || $line == \#* ]] && continue
        [[ $line == *=* ]] || die "malformed line in $session_file"
        key=${line%%=*}
        value=${line#*=}
        case $key in
        MULTI_SESSION_ID)
            [[ $value =~ ^[0-9a-f]{16}$ ]] || die "bad session id in $session_file"
            MULTI_SESSION_ID=$value ;;
        MULTI_SESSION_MODE)
            [[ $value == desktop || $value == lan ]] || die "bad mode in $session_file"
            MULTI_SESSION_MODE=$value ;;
        MULTI_SESSION_COUNT)
            valid_number "$value" && (( value >= 1 && value <= 4 )) ||
                die "bad instance count in $session_file"
            MULTI_SESSION_COUNT=$value ;;
        MULTI_SESSION_SERVER)
            [[ $value =~ ^[A-Za-z0-9.:-]{1,64}$ ]] || die "bad server address in $session_file"
            MULTI_SESSION_SERVER=$value ;;
        MULTI_SESSION_P2P_BASE)
            valid_number "$value" && (( value >= 1 && value <= 65535 )) ||
                die "bad P2P port base in $session_file"
            MULTI_SESSION_P2P_BASE=$value ;;
        *)
            die "unexpected key '$key' in $session_file" ;;
        esac
    done < "$session_file"
    session_id=$MULTI_SESSION_ID
}

start_server() {
    local mode=$1 bind=127.0.0.1 extra=()
    local server=$root/out/gpu/gvnet-server
    [[ -x $server ]] || die "gvnet-server is not built ($server); run bash tools/gvnet-server/build.sh or bash build.sh"
    port_busy_tcp "$server_port" && die "TCP port $server_port is already in use; stop that server or set MULTI_SERVER_PORT"
    port_busy_udp $((server_port + 1)) && die "UDP port $((server_port + 1)) is already in use; stop that server or set MULTI_SERVER_PORT"
    if [[ $mode == lan ]]; then
        bind=0.0.0.0
        extra+=(--announce --discovery-port "$discovery_port")
        port_busy_udp "$discovery_port" && die "UDP discovery port $discovery_port is already in use; stop that server or set MULTI_DISCOVERY_PORT"
    fi
    mkdir -p "$run_dir" "$log_dir"
    local args=(--bind "$bind" --port "$server_port" --status-port "$status_port"
                --status-bind 127.0.0.1 --no-upnp --name "$name_prefix host")
    # The secret stays in a 0600 file; only its path is in argv. The session token/role let
    # stop prove the process is ours.
    [[ -s $password_file ]] && args+=(--password-file "$password_file")
    [[ $mode == lan ]] && args+=("${extra[@]}")
    setsid env EXMBO_MULTI_SESSION="$session_id" EXMBO_MULTI_ROLE=server \
        "$server" "${args[@]}" </dev/null >>"$log_dir/gvnet-server.log" 2>&1 &
    local pid=$! start=
    local _
    for _ in $(seq 20); do
        start=$(pid_starttime "$pid" 2>/dev/null) && break
        sleep 0.01
    done
    [[ -n $start ]] || die "cannot read the server's start time"
    printf '%s %s\n' "$pid" "$start" > "$server_pidfile"
    chmod 600 "$server_pidfile" 2>/dev/null || true
    for _ in $(seq 100); do
        port_busy_tcp "$server_port" && { note "gvnet-server on $bind:$server_port (pid $pid)"; return 0; }
        kill -0 "$pid" 2>/dev/null || break
        sleep 0.1
    done
    tail -n 20 "$log_dir/gvnet-server.log" 2>/dev/null >&2 || true
    die "gvnet-server did not start"
}

launch_instance() {
    local i=$1 mode=$2 server_addr=$3 password=$4 name=$5 port=$6
    local inst=$base/instance$i label
    local -a envs=()
    local -a unset_env=(
        EXMBO_LAN_IP EXMBO_P2P_BIND EXMBO_USER_DIR EXMBO_GPU_USER_DIR EXMBO_DATA_DIR
        EXMBO_CONFIG EXMBO_PLUGINS_DIR EXMBO_NET_MODULE EXMBO_SHADNET_TOKEN
        EXMBO_UPDATE_VIEW EXMBO_AUDIO EXMBO_MUTE EXMBO_INSTANCE_LABEL EXMBO_PAD_INDEX
        EXMBO_PAD_PROFILES EXMBO_PROFILE_CHOICE EXMBO_MULTI_SESSION EXMBO_MULTI_ROLE
        EXMBO_P2P_RELAY EXMBO_P2P_RELAY_DROP_PAIRS
    )
    label="$name_prefix #$i"
    envs+=(
        EXMBO_PREBUILT=1
        EXMBO_NO_LAUNCHER=1
        EXMBO_ONLINE=1
        EXMBO_ONLINE_MODE=join
        EXMBO_SERVER_MANAGED=1
        EXMBO_UPNP=0
        EXMBO_GAME_UPNP=0
        EXMBO_SHADNET_SERVER="$server_addr"
        EXMBO_SHADNET_PASSWORD="$password"
        EXMBO_SHADNET_NPID="$name"
        EXMBO_USER_NAME="$name"
        EXMBO_PLAYER_NAME="$name"
        EXMBO_INSTANCE_LABEL="$label"
        EXMBO_MULTI_SESSION="$session_id"
        EXMBO_MULTI_ROLE=instance
        EXMBO_PAD_INDEX=$((i - 1))
        SHADPS4_P2P_PORT="$port"
        EXMBO_UPDATE_VIEW=0
        EXMBO_NET_DIAGNOSTICS="${EXMBO_NET_DIAGNOSTICS:-1}"
    )
    if [[ $mode == desktop ]]; then
        envs+=(EXMBO_P2P_BIND=127.0.0.1)
    fi
    [[ -n $multi_token ]] && envs+=(EXMBO_SHADNET_TOKEN="$multi_token")
    [[ -n ${EXMBO_P2P_RELAY:-} ]] && envs+=(EXMBO_P2P_RELAY="$EXMBO_P2P_RELAY")
    [[ -n ${EXMBO_P2P_RELAY_DROP_PAIRS:-} ]] && \
        envs+=(EXMBO_P2P_RELAY_DROP_PAIRS="$EXMBO_P2P_RELAY_DROP_PAIRS")
    if (( i == 1 )); then
        # The normal setup: user/save, root out/, root exmbo.ini and the normal plugins folder.
        :
    else
        envs+=(
            EXMBO_USER_DIR="$inst/user"
            EXMBO_GPU_USER_DIR="$inst/user"
            EXMBO_DATA_DIR="$inst/data"
            EXMBO_CONFIG="$inst/data/exmbo.ini"
            EXMBO_PLUGINS_DIR="$empty_plugins"
            EXMBO_LAN_IP="127.0.0.$((i + 1))"
        )
        [[ -d $root/patches ]] && envs+=(EXMBO_PATCHES_DIR="$root/patches")
        [[ -f $root/patches.json ]] && envs+=(EXMBO_PATCHES_CONFIG="$root/patches.json")
        [[ -d $root/mods ]] && envs+=(EXMBO_MODS_DIR="$root/mods")
        [[ -f $root/mods.json ]] && envs+=(EXMBO_MODS_CONFIG="$root/mods.json")
        if [[ $audio_extras != 1 ]]; then
            envs+=(EXMBO_AUDIO=none EXMBO_MUTE=1)
        fi
    fi

    local -a command=(env)
    local key
    for key in "${unset_env[@]}"; do command+=(-u "$key"); done
    command+=("${envs[@]}")
    command+=(bash "$root/run.sh")
    note "instance $i: name '$name', P2P UDP $port, server $server_addr, pad index $((i - 1))"
    if [[ ${MULTI_DRY_RUN:-0} == 1 ]]; then
        printf '  (cd %q && ' "$root"
        local shown=()
        for key in "${command[@]}"; do
            if [[ $key == EXMBO_SHADNET_PASSWORD=* ]]; then shown+=("EXMBO_SHADNET_PASSWORD=***"); else shown+=("$key"); fi
        done
        printf '%q ' "${shown[@]}"
        printf '>>%q 2>&1 &)\n' "$log_dir/i$i.log"
        return 0
    fi
    mkdir -p "$inst" "$log_dir"
    setsid "${command[@]}" </dev/null >>"$log_dir/i$i.log" 2>&1 &
    local pid=$! start=
    local _
    for _ in $(seq 20); do
        start=$(pid_starttime "$pid" 2>/dev/null) && break
        sleep 0.01
    done
    [[ -n $start ]] || die "cannot read instance $i's start time"
    printf '%s %s\n' "$pid" "$start" > "$run_dir/i$i.pid"
    chmod 600 "$run_dir/i$i.pid" 2>/dev/null || true
    printf '%s\n%s\n%s\n' "$name" "$port" "$label" > "$run_dir/i$i.info"
    chmod 600 "$run_dir/i$i.info" 2>/dev/null || true
    sleep 0.5
    kill -0 "$pid" 2>/dev/null || {
        tail -n 20 "$log_dir/i$i.log" 2>/dev/null >&2 || true
        die "instance $i exited during startup (log: $log_dir/i$i.log)"
    }
}

stop_pidfile() {
    local file=$1 role=$2 label=${3:-} pid start
    [[ -f $file ]] || return 0
    read -r pid start < "$file" 2>/dev/null || { rm -f -- "$file"; return 0; }
    rm -f -- "$file"
    valid_number "${pid:-}" && valid_number "${start:-}" || return 0
    kill -0 "$pid" 2>/dev/null || return 0
    if ! pid_belongs "$pid" "$start" "$role" "$label"; then
        note "pid $pid in $file is not this session; not killing it"
        return 0
    fi
    kill -TERM -- "-$pid" 2>/dev/null || kill -TERM "$pid" 2>/dev/null || true
    local _
    for _ in $(seq 100); do
        kill -0 "$pid" 2>/dev/null || return 0
        sleep 0.1
    done
    kill -KILL -- "-$pid" 2>/dev/null || kill -KILL "$pid" 2>/dev/null || true
}

cmd_start() {
    local count=${1:-} mode=${MULTI_MODE:-desktop} dry=0 arg
    shift || true
    for arg in "$@"; do
        case $arg in
        --lan) mode=lan ;;
        --dry-run) dry=1 ;;
        *) usage ;;
        esac
    done
    valid_number "$count" || usage
    (( count >= 1 && count <= max_instances )) || die "start takes 1..$max_instances instances"
    [[ $mode == desktop || $mode == lan ]] || die "unknown mode '$mode' (desktop or lan)"
    export MULTI_DRY_RUN=$dry

    check_state_dir
    read_session
    if session_running; then
        die "a multi-instance session is already running; run 'tools/multi-instance.sh stop' first"
    fi
    if [[ -e $server_pidfile || -e $run_dir/i1.pid ]] && [[ -z $session_id ]]; then
        die "pidfiles exist in $run_dir but session.env is missing; check them by hand before starting"
    fi
    if normal_game_running; then
        die "the normal game instance is running (it owns user/ and out/); close it first"
    fi
    # A stale pidfile is not a session; remove it so a refused port check is the only obstacle.
    local i
    for ((i=1; i<=max_instances; ++i)); do
        pid_alive "$run_dir/i$i.pid" instance "$(info_label "$i")" || rm -f -- "$run_dir/i$i.pid"
    done
    pid_alive "$server_pidfile" server "" || rm -f -- "$server_pidfile"

    [[ -x $root/out/exmbo ]] || die "$root/out/exmbo is missing; build the port or start the game once normally"
    [[ -f $root/out/gpu/libexmbonet.so ]] || die "$root/out/gpu/libexmbonet.so is missing; online play needs the module"
    if (( count > 1 )); then
        local f
        for f in prepare-cache.json boot-linked.bin content.bin patches.bin; do
            [[ -f $root/out/$f ]] || die "$root/out/$f is missing; start the game once normally to prepare out/"
        done
    fi
    [[ -x $root/out/gpu/gvnet-server ]] || die "gvnet-server is missing; build it first"

    # A per-start token and role travel in every child's environment (through bash -> run.py ->
    # probe) and are matched by stop/start against the pid's start time. Nothing else can be
    # mistaken for one of our processes.
    session_id=$(od -An -N8 -tx1 /dev/urandom | tr -d ' \n')
    [[ $session_id =~ ^[0-9a-f]{16}$ ]] || die "cannot generate a session id"
    [[ $dry == 1 ]] && session_id=0000000000000000

    local ip= addr= password=${MULTI_PASSWORD:-}
    if [[ $mode == lan ]]; then
        ip=$(lan_ip)
        [[ -n $ip ]] || die "LAN mode needs an IPv4 LAN address; connect to the network first"
        if [[ -z $password ]]; then
            if [[ $dry == 1 ]]; then
                password='(generated at start)'
            elif [[ -f $password_file ]]; then
                password=$(cat "$password_file")
            else
                password=$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')
            fi
        fi
        [[ -n $password ]] || die "LAN mode needs a non-empty password"
        addr=$ip:$server_port
        note "LAN mode: server 0.0.0.0:$server_port, instances advertise $ip, Deck joins $addr"
        note "LAN password: $password (set it as the join password on the Deck)"
    else
        password=${password:-local}
        addr=127.0.0.1:$server_port
    fi

    local p port
    for ((i=1; i<=count; ++i)); do
        port=$((p2p_base + i - 1))
        if port_busy_udp "$port" || port_busy_tcp "$port"; then
            die "UDP/TCP port $port is already in use (another game or instance?); set MULTI_P2P_PORT_BASE"
        fi
    done
    port_busy_tcp "$server_port" && die "TCP port $server_port is already in use; stop the running server or set MULTI_SERVER_PORT"
    port_busy_udp $((server_port + 1)) && die "UDP port $((server_port + 1)) is already in use; stop the running server or set MULTI_SERVER_PORT"
    [[ $status_port != 0 ]] && port_busy_tcp "$status_port" && die "status port $status_port is already in use; set MULTI_STATUS_PORT or 0"

    if [[ $dry == 1 ]]; then
        note "dry run: no server is started, no directory is written"
    else
        (umask 077; mkdir -p "$base" "$run_dir" "$log_dir" "$empty_plugins")
        chmod 700 "$base" "$run_dir" "$log_dir" "$empty_plugins" 2>/dev/null || die "cannot secure $base"
        check_state_dir
        write_password_file "$password"
        # Make sure the state dir cannot be committed by accident even in an older checkout.
        if [[ -f $root/.gitignore ]] && ! grep -qx '/.multi/' "$root/.gitignore"; then
            printf '/.multi/\n' >> "$root/.gitignore"
        fi
        write_session "$mode" "$count" "$addr"
    fi

    local name1 name
    name1=$(saved_player_name)
    valid_name "$name1" || name1=Player
    # The NPID spaces are shared: a saved name that happens to equal a generated one would make
    # the server treat one instance as the other's replacement.
    for ((i=2; i<=count; ++i)); do
        name=$(instance_name "$i")
        [[ $name == "$name1" ]] && name1=$(instance_name 1)
    done
    valid_name "$name1" || name1=Player

    if [[ $dry == 1 ]]; then
        launch_instance 1 "$mode" "$addr" "$password" "$name1" "$p2p_base"
        for ((i=2; i<=count; ++i)); do
            name=$(instance_name "$i")
            launch_instance "$i" "$mode" "$addr" "$password" "$name" "$((p2p_base + i - 1))"
        done
        return 0
    fi

    start_server "$mode"
    launch_instance 1 "$mode" "$addr" "$password" "$name1" "$p2p_base"
    for ((i=2; i<=count; ++i)); do
        name=$(instance_name "$i")
        prepare_instance_out "$base/instance$i"
        prepare_instance_user "$base/instance$i" "$i"
        launch_instance "$i" "$mode" "$addr" "$password" "$name" "$((p2p_base + i - 1))"
        sleep 1
    done
    note "started $count instance(s); 'tools/multi-instance.sh status' shows the ports and logs"
    [[ $mode == lan ]] && note "Deck: Join $addr with password from $base/password.txt"
    return 0
}

cmd_stop() {
    local i upto=$max_instances
    check_state_dir
    read_session
    if valid_number "${MULTI_SESSION_COUNT:-}" && (( MULTI_SESSION_COUNT > upto )); then
        upto=$MULTI_SESSION_COUNT
    fi
    for ((i=upto; i>=1; --i)); do
        stop_pidfile "$run_dir/i$i.pid" instance "$(info_label "$i")"
        rm -f -- "$run_dir/i$i.info"
    done
    stop_pidfile "$server_pidfile" server ""
    rm -f -- "$session_file"
    note "stopped"
}

cmd_status() {
    check_state_dir
    read_session
    local i inst pid start spid sstart port state name label bind user
    if [[ -n ${MULTI_SESSION_MODE:-} ]]; then
        printf 'session: %s, %s instance(s), server %s\n' "${MULTI_SESSION_MODE:-?}" \
            "${MULTI_SESSION_COUNT:-?}" "${MULTI_SESSION_SERVER:-?}"
    else
        printf 'session: none recorded (state dir %s)\n' "$base"
    fi
    if [[ -z $session_id && ( -e $server_pidfile || -e $run_dir/i1.pid ) ]]; then
        printf 'note: session.env is missing; pidfiles cannot be verified against this session\n'
    fi
    bind=127.0.0.1
    [[ ${MULTI_SESSION_MODE:-} == lan ]] && bind='0.0.0.0'
    if pid_alive "$server_pidfile" server ""; then
        read -r spid sstart < "$server_pidfile" 2>/dev/null || spid=?
        if [[ $status_port != 0 ]]; then
            printf 'server: pid %s, tcp %s, udp %s, status http://127.0.0.1:%s/status\n' \
                "$spid" "$server_port" "$((server_port + 1))" "$status_port"
        else
            printf 'server: pid %s, tcp %s, udp %s, status off\n' \
                "$spid" "$server_port" "$((server_port + 1))"
        fi
    else
        printf 'server: not running\n'
    fi
    for ((i=1; i<=max_instances; ++i)); do
        inst=$base/instance$i
        pid=
        name=
        [[ -f $run_dir/i$i.info ]] && name=$(sed -n '1p' "$run_dir/i$i.info" 2>/dev/null || true)
        port=$(sed -n '2p' "$run_dir/i$i.info" 2>/dev/null || true)
        valid_number "$port" || port=$((p2p_base + i - 1))
        label=$(sed -n '3p' "$run_dir/i$i.info" 2>/dev/null || true)
        [[ -n $label ]] || label="$name_prefix #$i"
        if pid_alive "$run_dir/i$i.pid" instance "$label"; then
            read -r pid start < "$run_dir/i$i.pid" 2>/dev/null || pid=?
            state=running
        else
            state=stopped
            pid=
        fi
        if [[ $i == 1 ]]; then user=$root/user; else user=$inst/user; fi
        if [[ $state == running ]]; then
            printf 'instance %d: %s, pid %s, P2P %s:%d, name %s, label "%s", user %s, log %s\n' \
                "$i" "$state" "$pid" "$bind" "$port" "${name:-?}" "$label" "$user" \
                "$log_dir/i$i.log"
        else
            printf 'instance %d: %s\n' "$i" "$state"
        fi
    done
}

case ${1:-} in
start) shift; cmd_start "$@" ;;
stop) cmd_stop ;;
status) cmd_status ;;
-h|--help|help|'') usage ;;
*) usage ;;
esac
