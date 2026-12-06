#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Windows functional/interop gate under pinned Wine (DESIGN §9.2 T1).
#
# W0 a guest fiber created on one thread and run on another, W1 DLL load/exports/init,
# W2 matching2 + P2P with native Linux peers in both room-ownership
# directions, W3 Wine-hosted gvnet-server with a Linux client and LAN discovery, W4 the lite
# protocol golden under Wine, W5 UPnP off/on against a recording fake IGD, W6 malformed frames,
# W7 TLS verification, W8 the launcher's Host -> Start server room-code path under Z: and C:.
#
# This is functional evidence only. It is never security sign-off: the native shortlist in
# DESIGN §9.8 still has to run on Windows.
#
# Usage:
#   tests/win-net-wine.sh [--package ZIP | --build-dir DIR] [--build] [--golden-dir DIR]
#                         [--work DIR] [--evidence DIR] [--port-base N] [--keep]
#
# Ports start at 32333 and never use the production 31333/31334/31337 set.
set -euo pipefail

repo=$(cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"

wine_image=${WIN_NET_WINE_IMAGE:-localhost/sanctuary-wine:10.0}
win_image=${WIN_NET_WINDOWS_IMAGE:-localhost/sanctuary-netdeps:windows}
linux_image=${WIN_NET_LINUX_IMAGE:-localhost/exmbo-deck:24.04}
base=${WIN_NET_PORT_BASE:-32333}
package=
# Public defaults live under the repo-relative .build/ tree. Developers on the private
# cabinets source a local env file to point these at their scratch paths.
work_root=${WIN_NET_WORK_ROOT:-$repo/.build}
sysroot=${WIN_NET_SYSROOT:-$work_root/windows-sysroot/root}
netdeps=${WIN_NET_NETDEPS:-$work_root/net-deps/windows}
linux_netdeps=${WIN_NET_LINUX_NETDEPS:-$work_root/net-deps/linux}
build_dir=${WIN_NET_BUILD_DIR:-$work_root/build-windows}
work=${WIN_NET_RUN_DIR:-$work_root/run}
evidence_root=${WIN_NET_EVIDENCE_ROOT:-$work_root/evidence}
golden_dir=${WIN_NET_GOLDEN_DIR:-$work_root/proto-golden}
linux_harness=${WIN_NET_LINUX_HARNESS:-$work_root/linux/win-net-harness}
linux_server=${WIN_NET_LINUX_SERVER:-$work_root/linux/gvnet/gvnet-server}
host_ip=${WIN_NET_HOST_IP:-127.0.0.1}
tmp_root="$work_root/tmp"
build=0
keep=0
skip_w5=0

usage() {
    sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --package) package=${2:?}; shift 2 ;;
        --build-dir) build_dir=${2:?}; shift 2 ;;
        --golden-dir) golden_dir=${2:?}; shift 2 ;;
        --work) work=${2:?}; shift 2 ;;
        --evidence) evidence_root=${2:?}; shift 2 ;;
        --port-base) base=${2:?}; shift 2 ;;
        --build) build=1; shift ;;
        --keep) keep=1; shift ;;
        --skip-w5) skip_w5=1; shift ;;
        -h|--help) usage ;;
        *) echo "unknown argument: $1" >&2; usage ;;
    esac
done

work=$(realpath -m "$work")
evidence_root=$(realpath -m "$evidence_root")
golden_dir=$(realpath -m "$golden_dir")
launcher_image=${WIN_NET_LAUNCHER_IMAGE:-localhost/exmbo-winlauncher:2}
launcher_exe=${WIN_NET_LAUNCHER:-}
launcher_target=${WIN_NET_LAUNCHER_TARGET:-$work/launcher-target}
cargo_home=${WIN_NET_CARGO_HOME:-$work/cargo-home}
case "$work" in "$repo"/*) ;; *) echo "--work must be under $repo" >&2; exit 2 ;; esac
case "$evidence_root" in "$repo"/*) ;; *) echo "--evidence must be under $repo" >&2; exit 2 ;; esac
case "$golden_dir" in "$repo"/*) ;; *) echo "--golden-dir must be under $repo" >&2; exit 2 ;; esac
[[ $base -ge 32333 ]] || { echo "port base must be >= 32333" >&2; exit 2; }

run="$evidence_root/$(date -u +%Y%m%dT%H%M%SZ)"
mkdir -p "$run" "$work" "$tmp_root"
exec > >(tee "$run/gate.log") 2>&1

declare -a pids=() containers=()
declare -a case_names=() case_status=() case_detail=()
t1_net=${WIN_NET_T1_NETWORK:-sanctuary-t1-$$}
t1_created=1
t1_holder=
t1_ip=

cleanup() {
    for pid in "${pids[@]:-}"; do
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    done
    # Reverse order: the holder owns the netns, so dependent containers must go first.
    for ((i = ${#containers[@]} - 1; i >= 0; i--)); do
        podman rm -f "${containers[i]}" >/dev/null 2>&1 || true
    done
    if [[ ${t1_created:-0} -eq 1 ]]; then
        podman network rm -f "$t1_net" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

fail() {
    echo "FAIL: $*"
    exit 1
}

record() {
    case_names+=("$1")
    case_status+=("$2")
    case_detail+=("$3")
    printf '%-3s %-7s %s\n' "$1" "$2" "$3"
}

wait_tcp() {
    local host=$1 port=$2
    for _ in $(seq 1 100); do
        (exec 3<>"/dev/tcp/$host/$port") 2>/dev/null && { exec 3>&- 3<&-; return 0; }
        sleep 0.1
    done
    return 1
}

wait_http() {
    local port=$1
    for _ in $(seq 1 100); do
        python3 - "$port" <<'PY' >/dev/null 2>&1 && return 0
import socket, sys
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), 0.2)
s.close()
PY
        sleep 0.1
    done
    return 1
}

start_t1_holder() {
    podman network create --internal --subnet 10.214.0.0/24 "$t1_net" >/dev/null
    t1_created=1
    t1_holder="gate-t1-$$-holder"
    podman run -d --name "$t1_holder" --network "$t1_net" --security-opt label=disable \
        -v "$repo:$repo" -w "$repo" --entrypoint sleep "$linux_image" 900 >/dev/null
    containers+=("$t1_holder")
    t1_ip=
    for _ in $(seq 1 100); do
        t1_ip=$(podman inspect -f '{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}' \
            "$t1_holder" 2>/dev/null || true)
        [[ -n $t1_ip ]] && break
        sleep 0.1
    done
    [[ -n $t1_ip ]] || fail "isolated T1 holder has no address"
}

t1_wait_tcp() {
    local port=$1
    for _ in $(seq 1 100); do
        podman exec "$t1_holder" python3 -c \
            "import socket; socket.create_connection(('127.0.0.1', $port), 0.2).close()" \
            >/dev/null 2>&1 && return 0
        sleep 0.1
    done
    return 1
}

linux_bg() {
    local name=$1; shift
    podman run -d --name "$name" --network "container:$t1_holder" --security-opt label=disable \
        -v "$repo:$repo" -w "$repo" "$linux_image" "$@" >/dev/null
    containers+=("$name")
}

linux_fg() {
    timeout 120 podman run --rm --network "container:$t1_holder" --security-opt label=disable \
        -v "$repo:$repo" -w "$repo" "$linux_image" "$@"
}

wine_t1_bg() {
    local name=$1; shift
    podman run -d --name "$name" --network "container:$t1_holder" --security-opt label=disable \
        -v "$repo:$repo" -v "$build_dir:$build_dir" -w "$win_bin" \
        -e WINEPREFIX=/opt/wineprefix -e WINEDEBUG=-all \
        "$wine_image" wine "$@" >/dev/null
    containers+=("$name")
}

wine_t1() {
    timeout 120 podman run --rm --network "container:$t1_holder" --security-opt label=disable \
        -v "$repo:$repo" -v "$build_dir:$build_dir" -w "$win_bin" \
        -e WINEPREFIX=/opt/wineprefix -e WINEDEBUG=-all \
        "$wine_image" wine "$@"
}

# W7 needs the runtime's online flag so http.cpp dispatches instead of synthesizing offline.
wine_t1_online() {
    timeout 120 podman run --rm --network "container:$t1_holder" --security-opt label=disable \
        -v "$repo:$repo" -v "$build_dir:$build_dir" -w "$win_bin" \
        -e WINEPREFIX=/opt/wineprefix -e WINEDEBUG=-all \
        -e EXMBO_ONLINE=1 "$wine_image" wine "$@"
}

# W7d needs a resolvable DNS name for hostname checking. A container that shares the holder's
# netns cannot also take --add-host, so run the harness on the isolated T1 network and map the
# wildcard test name to the holder IP.
wine_t1_net() {
    timeout 120 podman run --rm --network "$t1_net" --security-opt label=disable \
        -v "$repo:$repo" -v "$build_dir:$build_dir" -w "$win_bin" \
        -e WINEPREFIX=/opt/wineprefix -e WINEDEBUG=-all \
        -e EXMBO_ONLINE=1 -e EXMBO_HTTP_INTERNET=1 \
        --add-host "w1.127.0.0.1.nip.io:$t1_ip" "$wine_image" wine "$@"
}

container_rc() {
    local name=$1 rc
    rc=$(podman wait "$name" 2>/dev/null || true)
    [[ $rc =~ ^[0-9]+$ ]] || rc=1
    return "$rc"
}

start_linux_server() {
    local name=$1 port=$2 log=$3; shift 3
    linux_bg "$name" "$linux_server" --port "$port" --status-port 0 --password local --no-upnp "$@"
    t1_wait_tcp "$port" || {
        podman logs "$name" >"$log" 2>&1 || true
        cat "$log"
        fail "Linux server did not listen on $port"
    }
    podman logs "$name" >"$log" 2>&1 || true
}

start_wine_server() {
    local name=$1 port=$2 log_file=$3; shift 3
    wine_t1_bg "$name" gvnet-server.exe --port "$port" --status-port 0 --password local --no-upnp "$@" \
        >/dev/null 2>&1
    t1_wait_tcp "$port" || {
        podman logs "$name" >"$log_file" 2>&1 || true
        cat "$log_file"
        fail "Wine server did not listen on $port"
    }
}

wine_run() {
    local dir=$1; shift
    podman run --rm --network none --security-opt label=disable \
        -v "$repo:$repo" -v "$build_dir:$build_dir" -w "$dir" \
        -e WINEPREFIX=/opt/wineprefix -e WINEDEBUG=-all \
        "$wine_image" "$@"
}

wine_exec() {
    local dir=$1; shift
    timeout 120 podman run --rm --network none --security-opt label=disable \
        -v "$repo:$repo" -v "$build_dir:$build_dir" -w "$dir" \
        -e WINEPREFIX=/opt/wineprefix -e WINEDEBUG=-all \
        "$wine_image" wine "$@"
}

winepath_w() {
    local dir=$1 path=$2
    wine_run "$dir" winepath -w "$path" | tr -d '\r'
}

wait_room() {
    local log=$1
    for _ in $(seq 1 200); do
        grep -q '^ROOM=' "$log" 2>/dev/null && return 0
        sleep 0.1
    done
    return 1
}

wait_room_container() {
    local name=$1 log=$2
    for _ in $(seq 1 200); do
        podman logs "$name" >"$log" 2>&1 || true
        grep -q '^ROOM=' "$log" 2>/dev/null && return 0
        sleep 0.1
    done
    return 1
}

room_of() {
    sed -n 's/^ROOM=//p' "$1" | head -1 | tr -d '\r'
}

sha() {
    sha256sum "$1" | awk '{print $1}'
}

copy_runtime() {
    local dest=$1 src=$2
    mkdir -p "$dest"
    for dll in libc++.dll libwinpthread-1.dll libunwind.dll; do
        [[ -f "$src/$dll" ]] && cp -f "$src/$dll" "$dest/"
    done
}

# ---- prerequisites -------------------------------------------------------------------------

podman image exists "$wine_image" || fail "missing $wine_image (build packaging/wine/Containerfile)"
[[ -f packaging/wine/manifest.json ]] || fail "missing packaging/wine/manifest.json"

if [[ $build -eq 1 ]]; then
    echo "== building Windows gate tools =="
    mkdir -p "$build_dir" "$tmp_root"
    podman run --rm --security-opt label=disable -v "$repo:$repo" \
        -v "$netdeps:$netdeps:ro" -v "$sysroot:$sysroot:ro" -v "$build_dir:$build_dir" \
        -w "$repo" -e TMPDIR="$tmp_root" "$win_image" bash -lc "
            cmake -S gpu -B '$build_dir' -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
              -DEXMBO_PGO=off -DEXMBO_LTO=OFF \
              -DCMAKE_TOOLCHAIN_FILE='$repo/packaging/net-deps/windows-toolchain.cmake' \
              -DEXMBO_WIN_ROOT='$sysroot' \
              -DEXMBO_NET=ON -DEXMBO_NET_DEPS_ROOT='$netdeps' \
              >/dev/null && ninja -C '$build_dir' win-net-harness win-net-upnp win-net-upnp-map exmbonet gvnet-server fiber-cross-thread-test" \
        || fail "Windows gate tools did not build"
fi

# W8 runs the launcher's real Host -> Start server path. The probe is a cargo bin from the
# launcher library (not an imitation of it); build it once when --build is used.
if [[ -z $launcher_exe ]]; then
    if [[ $build -eq 1 ]]; then
        echo "== building the launcher host probe =="
        podman run --rm --security-opt label=disable -v "$repo:$repo" -w "$repo/launcher-rust" \
            -e CARGO_HOME="$cargo_home" -e CARGO_TARGET_DIR="$launcher_target" \
            -e CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER=x86_64-w64-mingw32-gcc \
            -e RUSTFLAGS="--remap-path-prefix=$repo=~ --remap-path-prefix=$HOME=~" \
            "$launcher_image" bash -lc \
            'export PATH=/usr/local/cargo/bin:$PATH; cargo build --release --target x86_64-pc-windows-gnu --bin host-start-probe' \
            || fail "launcher host probe did not build"
        launcher_exe="$launcher_target/x86_64-pc-windows-gnu/release/host-start-probe.exe"
    else
        fail "missing launcher host probe (pass --build or set WIN_NET_LAUNCHER)"
    fi
fi
[[ -f $launcher_exe ]] || fail "launcher host probe not found: $launcher_exe"

if [[ -n $package ]]; then
    [[ -f $package ]] || fail "package not found: $package"
    pkgzip=$(cd "$(dirname "$package")" && pwd)/$(basename "$package")
    pkg_sha=$(sha "$pkgzip")
    pkg_root="$work/package"
    rm -rf "$pkg_root"
    mkdir -p "$pkg_root"
    python3 - "$pkgzip" "$pkg_root" <<'PY'
import pathlib, sys, zipfile
with zipfile.ZipFile(sys.argv[1]) as z:
    z.extractall(sys.argv[2])
roots = [p for p in pathlib.Path(sys.argv[2]).iterdir() if p.is_dir()]
if len(roots) != 1:
    raise SystemExit(f"expected one package root, found {len(roots)}")
print(roots[0])
PY
    pkg_root=$(find "$pkg_root" -mindepth 1 -maxdepth 1 -type d | head -1)
    [[ -n $pkg_root ]] || fail "package extraction produced no root"
    if [[ -f $pkg_root/bin/gpu/exmbonet.dll ]]; then
        product_dll="$pkg_root/bin/gpu/exmbonet.dll"
    else
        product_dll="$pkg_root/bin/exmbonet.dll"
    fi
    product_server="$pkg_root/bin/gvnet-server.exe"
    [[ -f $product_dll ]] || fail "package has no exmbonet.dll"
    [[ -f $product_server ]] || fail "package has no gvnet-server.exe"
    if [[ -f $pkg_root/SHA256SUMS ]]; then
        line=$(awk '$2 ~ /exmbonet\.dll$/ {print; exit}' "$pkg_root/SHA256SUMS")
        [[ -n $line ]] || fail "SHA256SUMS has no exmbonet.dll entry"
        (cd "$pkg_root" && printf '%s\n' "$line" | sha256sum -c -) || fail "packaged DLL hash mismatch"
    fi
    # Negative assertion: test tooling must never ship. W's check_package.py owns the shared
    # import-closure/development-path checks; --test-assets-only is its test-tooling widening, so
    # the package gate and the release build use one list instead of two.
    checker="$repo/packaging/windows/check_package.py"
    [[ -f $checker ]] || fail "missing $checker (rc3-fixes must be applied first)"
    python3 -I "$checker" --test-assets-only "$pkg_root" >"$run/asset-check.log" 2>&1 ||
        { cat "$run/asset-check.log"; fail "package contains test tooling"; }
    runtime_src="$pkg_root/bin"
    echo "package: $pkgzip sha256=$pkg_sha"
else
    product_dll="$build_dir/gpu/exmbonet.dll"
    product_server="$build_dir/gpu/gvnet-server.exe"
    [[ -f $product_dll ]] || fail "missing $product_dll (pass --build)"
    [[ -f $product_server ]] || fail "missing $product_server (pass --build)"
    runtime_src="$sysroot/clang64/bin"
    echo "build: $build_dir"
fi

win_bin="$work/bin"
harness_exe="$win_bin/win-net-harness.exe"
upnp_exe="$win_bin/win-net-upnp.exe"
upnp_map_exe="$win_bin/win-net-upnp-map.exe"
server_exe="$win_bin/gvnet-server.exe"
golden_exe="$work/golden/proto-lite-roundtrip.exe"
rm -rf "$win_bin" "$work/golden"
mkdir -p "$win_bin" "$work/golden"
cp -f "$build_dir/gpu/win-net-harness.exe" "$harness_exe"
cp -f "$build_dir/gpu/win-net-upnp.exe" "$upnp_exe"
cp -f "$build_dir/gpu/win-net-upnp-map.exe" "$upnp_map_exe"
cp -f "$product_server" "$server_exe"
cp -f "$launcher_exe" "$win_bin/host-start-probe.exe"
cp -f "$build_dir/gpu/fiber-cross-thread-test.exe" "$win_bin/fiber-cross-thread-test.exe"
copy_runtime "$win_bin" "$runtime_src"
if [[ -f "$build_dir/gpu/libc++.dll" ]]; then
    copy_runtime "$win_bin" "$build_dir/gpu"
fi

[[ -x $linux_harness ]] || fail "missing Linux harness $linux_harness"
[[ -x $linux_server ]] || fail "missing Linux server $linux_server"

if [[ ! -f $golden_exe ]]; then
    if [[ ! -f $build_dir/gpu/proto-lite-roundtrip.exe ]]; then
        fail "missing $build_dir/gpu/proto-lite-roundtrip.exe (build it with tests/win-net-wine-build.sh)"
    fi
    cp -f "$build_dir/gpu/proto-lite-roundtrip.exe" "$golden_exe"
fi
copy_runtime "$work/golden" "$runtime_src"


# ---- metadata ------------------------------------------------------------------------------

dll_sha=$(sha "$product_dll")
harness_sha=$(sha "$harness_exe")
server_sha=$(sha "$server_exe")
script_sha=$(sha "$0")
wine_version=$(timeout 60 podman run --rm --network none --security-opt label=disable \
    -v "$repo:$repo" -w "$win_bin" -e WINEPREFIX=/opt/wineprefix -e WINEDEBUG=-all \
    "$wine_image" wine --version 2>/dev/null | tr -d '\r' | tail -1)
wine_digest=$(podman image inspect --format '{{.Digest}}' "$wine_image")
cat > "$run/metadata.txt" <<EOF
date=$(date -u +%Y-%m-%dT%H:%M:%SZ)
wine_version=$wine_version
wine_image=$wine_image
wine_digest=$wine_digest
containerfile_sha256=$(sha packaging/wine/Containerfile)
manifest_sha256=$(sha packaging/wine/manifest.json)
script_sha256=$script_sha
product_dll=$product_dll
product_dll_sha256=$dll_sha
product_server_sha256=$server_sha
harness_sha256=$harness_sha
package=${package:-}
package_sha256=${pkg_sha:-}
EOF
echo "Wine: $wine_version ($wine_digest)"
echo "DLL:  $dll_sha"

# ---- W0: a guest fiber created on one thread runs on another -----------------------------
if wine_exec "$win_bin" fiber-cross-thread-test.exe >"$run/W0.log" 2>&1; then
    grep -q 'fiber-cross-thread-ok' "$run/W0.log" || { cat "$run/W0.log"; fail "W0 did not report ok"; }
    record W0 PASS "fiber created on one thread runs on another"
else
    cat "$run/W0.log"
    fail "W0 cross-thread fiber switch failed"
fi

# ---- W1: load the shipped DLL, exports and init -------------------------------------------

dll_win=$(winepath_w "$win_bin" "$product_dll")
if wine_exec "$win_bin" win-net-harness.exe --load-dll "$dll_win" >"$run/W1.log" 2>&1; then
    grep -q 'W1: PASS' "$run/W1.log" || { cat "$run/W1.log"; fail "W1 did not report PASS"; }
    record W1 PASS "dll=$dll_sha exports=3 init=0"
else
    cat "$run/W1.log"
    fail "W1 DLL load/init failed"
fi

# ---- W2: matching2 + P2P, both room-ownership directions ----------------------------------

start_t1_holder
w2_code=JBSWY3DPEHPK3PXP
w2_port=$((base + 10))
w2_ua=$((base + 15))
w2_ub=$((base + 16))
start_linux_server gate-w2-server "$w2_port" "$run/W2-server.log" --room-code "$w2_code"

wine_t1_bg gate-w2-wine-host win-net-harness.exe --create-room --host 127.0.0.1 \
    --port "$w2_port" --npid WineHost --password local --token "$w2_code" \
    --udp-port "$w2_ua" --peer-udp "127.0.0.1:$w2_ub" --capture "$run/W2-wine-host.cap"
wait_room_container gate-w2-wine-host "$run/W2-wine-host.log" ||
    { cat "$run/W2-wine-host.log"; fail "Wine host never created a room"; }
w2_room=$(room_of "$run/W2-wine-host.log")

linux_fg "$linux_harness" --join-room "$w2_room" --host 127.0.0.1 --port "$w2_port" \
    --npid LinuxJoin --password local --token "$w2_code" --udp-port "$w2_ub" \
    --peer-udp "127.0.0.1:$w2_ua" \
    --capture "$run/W2-linux-join.cap" >"$run/W2-linux-join.log" 2>&1 \
    || { cat "$run/W2-linux-join.log"; fail "Linux join of the Wine-hosted room failed"; }
container_rc gate-w2-wine-host ||
    { podman logs gate-w2-wine-host >>"$run/W2-wine-host.log" 2>&1; cat "$run/W2-wine-host.log"; fail "Wine host failed"; }
podman logs gate-w2-wine-host >>"$run/W2-wine-host.log" 2>&1 || true
grep -q 'W2: PASS' "$run/W2-linux-join.log" || fail "Linux join did not report PASS"
grep -q 'W2: PASS' "$run/W2-wine-host.log" || fail "Wine host did not report PASS"
grep -q '^TX ' "$run/W2-linux-join.cap" && grep -q '^RX ' "$run/W2-linux-join.cap" \
    || fail "W2 P2P capture is missing a direction"
record W2a PASS "room=$w2_room wine-host linux-join p2p=both-ways"

w2_uc=$((base + 17))
w2_ud=$((base + 18))
linux_bg gate-w2-linux-host "$linux_harness" --create-room --host 127.0.0.1 \
    --port "$w2_port" --npid LinuxHost --password local --token "$w2_code" \
    --udp-port "$w2_uc" --peer-udp "127.0.0.1:$w2_ud" --capture "$run/W2-linux-host.cap"
wait_room_container gate-w2-linux-host "$run/W2-linux-host.log" ||
    { cat "$run/W2-linux-host.log"; fail "Linux host never created a room"; }
w2_room2=$(room_of "$run/W2-linux-host.log")
wine_t1 win-net-harness.exe --join-room "$w2_room2" --host 127.0.0.1 \
    --port "$w2_port" --npid WineJoin --password local --token "$w2_code" --udp-port "$w2_ud" \
    --peer-udp "127.0.0.1:$w2_uc" --capture "$run/W2-wine-join.cap" \
    >"$run/W2-wine-join.log" 2>&1 || { cat "$run/W2-wine-join.log"; fail "Wine join of the Linux-hosted room failed"; }
container_rc gate-w2-linux-host ||
    { podman logs gate-w2-linux-host >>"$run/W2-linux-host.log" 2>&1; cat "$run/W2-linux-host.log"; fail "Linux host failed"; }
podman logs gate-w2-linux-host >>"$run/W2-linux-host.log" 2>&1 || true
grep -q 'W2: PASS' "$run/W2-wine-join.log" || fail "Wine join did not report PASS"
grep -q 'W2: PASS' "$run/W2-linux-host.log" || fail "Linux host did not report PASS"
record W2b PASS "room=$w2_room2 linux-host wine-join p2p=both-ways"

# ---- W3: Wine gvnet-server, room code and discovery, Linux client --------------------------

w3_port=$((base + 20))
w3_disc=$((base + 27))
w3_code=JBSWY3DPEHPK3PXP
start_wine_server gate-w3 "$w3_port" "$run/W3-server.log" --bind 0.0.0.0 \
    --room-code "$w3_code" --announce --discovery-port "$w3_disc"
if linux_fg "$linux_harness" --host "$t1_ip" --discovery-port "$w3_disc" --discover \
    >"$run/W3-discovery.log" 2>&1; then
    grep -q '^W3: discovery reply=GVNET1 ' "$run/W3-discovery.log" \
        || fail "W3 discovery reply malformed"
    record W3a PASS "wine-server discovery via $t1_ip:$w3_disc (isolated net)"
else
    cat "$run/W3-discovery.log"
    fail "W3 discovery probe failed"
fi

w3_ua=$((base + 23))
w3_ub=$((base + 24))
linux_bg gate-w3-linux-host "$linux_harness" --create-room --host 127.0.0.1 \
    --port "$w3_port" --npid LinuxCode --password local --token "$w3_code" \
    --udp-port "$w3_ua" --peer-udp "127.0.0.1:$w3_ub" --capture "$run/W3-linux-host.cap"
wait_room_container gate-w3-linux-host "$run/W3-linux-host.log" ||
    { cat "$run/W3-linux-host.log"; fail "room-code host failed"; }
w3_room=$(room_of "$run/W3-linux-host.log")
wine_t1 win-net-harness.exe --join-room "$w3_room" --host 127.0.0.1 \
    --port "$w3_port" --npid WineCode --password local --token "$w3_code" \
    --udp-port "$w3_ub" --peer-udp "127.0.0.1:$w3_ua" --capture "$run/W3-wine-join.cap" \
    >"$run/W3-wine-join.log" 2>&1 || { cat "$run/W3-wine-join.log"; fail "Wine join via room code failed"; }
container_rc gate-w3-linux-host ||
    { podman logs gate-w3-linux-host >>"$run/W3-linux-host.log" 2>&1; cat "$run/W3-linux-host.log"; fail "room-code host failed"; }
podman logs gate-w3-linux-host >>"$run/W3-linux-host.log" 2>&1 || true
grep -q 'W2: PASS' "$run/W3-wine-join.log" || fail "Wine room-code join did not report PASS"
record W3b PASS "wine-server room-code linux-host wine-join p2p=both-ways"

# ---- W4: protocol golden under Wine --------------------------------------------------------

if [[ ! -f $golden_dir/manifest.tsv || ! -d $golden_dir/out ]]; then
    echo "== generating the Linux golden corpus =="
    podman run --rm --network none --security-opt label=disable -v "$repo:$repo" -w "$repo" \
        -e TMPDIR="$tmp_root" -e EXMBO_NET_DEPS_ROOT="$linux_netdeps" \
        -e PROTO_GOLDEN_WORK="$golden_dir" "$linux_image" tests/run-proto-golden.sh \
        >"$run/W4-generate.log" 2>&1 || { cat "$run/W4-generate.log"; fail "golden corpus generation failed"; }
fi
corpus_win=$(winepath_w "$work/golden" "$golden_dir/out")
manifest_win=$(winepath_w "$work/golden" "$golden_dir/manifest.tsv")
if wine_exec "$work/golden" proto-lite-roundtrip.exe "$corpus_win" "$manifest_win" \
    >"$run/W4.log" 2>&1; then
    grep -qi 'PASS' "$run/W4.log" || { cat "$run/W4.log"; fail "W4 did not report PASS"; }
    record W4 PASS "golden=$(sed -n 's/.*PASS//p' "$run/W4.log" | head -1 | xargs 2>/dev/null || true)"
else
    cat "$run/W4.log"
    fail "W4 lite round-trip under Wine failed"
fi

# ---- W5: UPnP off produces no SSDP; on reaches the recording fake IGD ---------------------

if [[ $skip_w5 -eq 1 ]]; then
    record W5 SKIP "--skip-w5"
else
    w5_record="$run/W5-fake-igd.jsonl"
    w5_http=$((base + 40))
    if REPO="$repo" WIN_BIN="$win_bin" W5_OUT="$run" W5_HTTP="$w5_http" \
        W5_PORT="$((base + 41))" WINE_IMAGE="$wine_image" \
        W5_RECORDER_IMAGE="${WIN_NET_W5_RECORDER_IMAGE:-localhost/sanctuary-netdeps:windows}" \
        "$repo/tests/win-net-w5.sh" >"$run/W5.log" 2>&1; then
        record W5a PASS "upnp=off ssdp=0 http=0"
        record W5b PASS "upnp=off/on/joiner fake-igd; host mapper mapped+renewed+deleted $(cat "$run/W5-summary.json")"
    else
        cat "$run/W5.log"
        fail "W5 UPnP off/on gate failed"
    fi
fi

# ---- W6: malformed frames against both servers --------------------------------------------

w6_port=$((base + 30))
w6_code=JBSWY3DPEHPK3PXP
start_linux_server gate-w6-linux-server "$w6_port" "$run/W6-linux-server.log" --room-code "$w6_code"
wine_t1 win-net-harness.exe --hostile --host 127.0.0.1 --port "$w6_port" \
    >"$run/W6-wine-client.log" 2>&1 || { cat "$run/W6-wine-client.log"; fail "W6 Wine client was killed by malformed frames"; }
grep -q 'W6: PASS' "$run/W6-wine-client.log" || fail "W6 Wine client did not report PASS"
wine_t1 win-net-harness.exe --create-room --host 127.0.0.1 --port "$w6_port" \
    --npid AfterHostile --password local --token "$w6_code" >"$run/W6-after.log" 2>&1 \
    || { cat "$run/W6-after.log"; fail "Linux server did not survive W6"; }
grep -q 'W2: PASS' "$run/W6-after.log" || fail "Linux server did not serve a good client after W6"
record W6a PASS "wine-client hostile linux-server survived"

w6w_port=$((base + 31))
start_wine_server gate-w6 "$w6w_port" "$run/W6-wine-server.log" --room-code "$w6_code"
linux_fg "$linux_harness" --hostile --host 127.0.0.1 --port "$w6w_port" \
    >"$run/W6-linux-client.log" 2>&1 \
    || { cat "$run/W6-linux-client.log"; fail "W6 Linux client was killed by malformed frames"; }
grep -q 'W6: PASS' "$run/W6-linux-client.log" || fail "W6 Linux client did not report PASS"
linux_fg "$linux_harness" --create-room --host 127.0.0.1 --port "$w6w_port" \
    --npid AfterHostile --password local --token "$w6_code" >"$run/W6-wine-after.log" 2>&1 \
    || { cat "$run/W6-wine-after.log"; fail "Wine server did not survive W6"; }
grep -q 'W2: PASS' "$run/W6-wine-after.log" || fail "Wine server did not serve a good client after W6"
record W6b PASS "linux-client hostile wine-server survived"

# ---- W7: HTTPS verification with sceHttpsLoadCert -----------------------------------------
# The shipped DLL's libSceHttp is driven through its real API. A CA-signed server must pass when
# the CA was loaded with sceHttpsLoadCert; a self-signed server must be rejected even then.
w7_port=$((base + 57))
w7="$run/W7"
mkdir -p "$w7"
command -v openssl >/dev/null || fail "openssl is required for the W7 TLS certificates"
(
    set -e
    openssl req -x509 -newkey rsa:2048 -sha256 -nodes -days 2 \
        -keyout "$w7/ca.key" -out "$w7/ca.pem" -subj '/CN=Sanctuary T1 Test CA' \
        -addext 'basicConstraints=critical,CA:TRUE' \
        -addext 'keyUsage=critical,keyCertSign,cRLSign'
    printf 'subjectAltName=IP:127.0.0.1\n' >"$w7/good.ext"
    openssl req -newkey rsa:2048 -sha256 -nodes -keyout "$w7/good.key" -out "$w7/good.csr" \
        -subj '/CN=127.0.0.1'
    openssl x509 -req -in "$w7/good.csr" -CA "$w7/ca.pem" -CAkey "$w7/ca.key" \
        -CAcreateserial -out "$w7/good.pem" -days 2 -sha256 -extfile "$w7/good.ext"
    # Partial wildcard: the chain is valid, so rejection must come from hostname checking.
    printf 'subjectAltName=DNS:w*.127.0.0.1.nip.io\n' >"$w7/wild.ext"
    openssl req -newkey rsa:2048 -sha256 -nodes -keyout "$w7/wild.key" -out "$w7/wild.csr" \
        -subj '/CN=w1.127.0.0.1.nip.io'
    openssl x509 -req -in "$w7/wild.csr" -CA "$w7/ca.pem" -CAkey "$w7/ca.key" \
        -CAcreateserial -out "$w7/wild.pem" -days 2 -sha256 -extfile "$w7/wild.ext"
    openssl req -x509 -newkey rsa:2048 -sha256 -nodes -days 2 \
        -keyout "$w7/bad.key" -out "$w7/bad.pem" -subj '/CN=127.0.0.1' \
        -addext 'subjectAltName=IP:127.0.0.1'
    openssl x509 -in "$w7/ca.pem" -outform DER -out "$w7/ca.der"
    openssl verify -CAfile "$w7/ca.pem" "$w7/good.pem"
    openssl verify -CAfile "$w7/ca.pem" "$w7/wild.pem"
    if openssl verify -CAfile "$w7/ca.pem" "$w7/bad.pem" >/dev/null 2>&1; then
        echo 'self-signed cert unexpectedly verifies' >&2
        exit 1
    fi
    chmod 600 "$w7"/*.key
) >"$run/W7-certs.log" 2>&1 || { cat "$run/W7-certs.log"; fail "W7 certificate generation failed"; }

cp "$w7/ca.der" "$win_bin/ca.der"
ca_win=$(winepath_w "$win_bin" "$win_bin/ca.der")

linux_bg gate-w7-good python3 tests/win-net-https-server.py --port "$w7_port" \
    --cert "$w7/good.pem" --key "$w7/good.key"
t1_wait_tcp "$w7_port" || {
    podman logs gate-w7-good >"$run/W7-server-good.log" 2>&1 || true
    cat "$run/W7-server-good.log"
    fail "W7 CA-signed TLS server did not start"
}
wine_t1_online win-net-harness.exe --https "https://127.0.0.1:$w7_port/" \
    --dll "$dll_win" --ca "$ca_win" --expect ok --abi documented >"$run/W7a.log" 2>&1 \
    || { cat "$run/W7a.log"; fail "W7 CA-signed server was not accepted"; }
grep -q 'W7: PASS' "$run/W7a.log" || { cat "$run/W7a.log"; fail "W7 good-cert case did not report PASS"; }
record W7a PASS "documented SceHttpsData** ABI verifies CA-signed cert"

# Malformed ABI: the old flat layout must fail closed, not be interpreted as CA descriptors.
wine_t1_online win-net-harness.exe --https "https://127.0.0.1:$w7_port/" \
    --dll "$dll_win" --ca "$ca_win" --expect fail --abi flat >"$run/W7c.log" 2>&1 \
    || { cat "$run/W7c.log"; fail "W7 flat caList ABI was not rejected"; }
grep -q 'W7: PASS' "$run/W7c.log" || { cat "$run/W7c.log"; fail "W7 flat ABI did not report PASS"; }
record W7c PASS "flat caList ABI fails closed"
podman rm -f gate-w7-good >/dev/null 2>&1 || true

linux_bg gate-w7-bad python3 tests/win-net-https-server.py --port "$w7_port" \
    --cert "$w7/bad.pem" --key "$w7/bad.key"
t1_wait_tcp "$w7_port" || {
    podman logs gate-w7-bad >"$run/W7-server-bad.log" 2>&1 || true
    cat "$run/W7-server-bad.log"
    fail "W7 self-signed TLS server did not start"
}
wine_t1_online win-net-harness.exe --https "https://127.0.0.1:$w7_port/" \
    --dll "$dll_win" --ca "$ca_win" --expect fail >"$run/W7b.log" 2>&1 \
    || { cat "$run/W7b.log"; fail "W7 self-signed server was not rejected"; }
grep -q 'W7: PASS' "$run/W7b.log" || { cat "$run/W7b.log"; fail "W7 self-signed case did not report PASS"; }
record W7b PASS "loaded CA rejects self-signed server cert"
podman rm -f gate-w7-bad >/dev/null 2>&1 || true

# Partial wildcard (w*.example): a valid chain must still be rejected by hostname checking.
linux_bg gate-w7-wild python3 tests/win-net-https-server.py --port "$w7_port" \
    --cert "$w7/wild.pem" --key "$w7/wild.key"
t1_wait_tcp "$w7_port" || {
    podman logs gate-w7-wild >"$run/W7-server-wild.log" 2>&1 || true
    cat "$run/W7-server-wild.log"
    fail "W7 partial-wildcard TLS server did not start"
}
wine_t1_net win-net-harness.exe --https "https://w1.127.0.0.1.nip.io:$w7_port/" \
    --dll "$dll_win" --ca "$ca_win" --expect fail >"$run/W7d.log" 2>&1 \
    || { cat "$run/W7d.log"; fail "W7 partial-wildcard cert was not rejected"; }
grep -q 'W7: PASS' "$run/W7d.log" || { cat "$run/W7d.log"; fail "W7 partial-wildcard case did not report PASS"; }
record W7d PASS "partial wildcard hostname rejected"
podman rm -f gate-w7-wild >/dev/null 2>&1 || true

# ---- W8: launcher Host -> Start server, room code under Z: and C: -------------------------
# The probe calls the launcher's own `ServerProcess::start` (and therefore `start_spec`) with
# host mode: it creates the room-code file, starts gvnet-server.exe, waits for the code to be
# readable and the port to listen, then stops it. The old bug was on the *read* path (a later
# launcher run), so each case runs the probe twice.
w8z_port=$((base + 70))
w8c_port=$((base + 72))
w8_root="$work/W8"
rm -rf "$w8_root"
mkdir -p "$w8_root/z-port/bin" "$w8_root/z-port/launcher" "$w8_root/z-data" "$w8_root/z-secret"
cp -f "$server_exe" "$w8_root/z-port/bin/gvnet-server.exe"
copy_runtime "$w8_root/z-port/bin" "$runtime_src"
touch "$w8_root/z-port/launcher/robot-vs-exmbo-port.png"
z_port=$(winepath_w "$w8_root" "$w8_root/z-port")
z_data=$(winepath_w "$w8_root" "$w8_root/z-data")
z_secret=$(winepath_w "$w8_root" "$w8_root/z-secret")
z_code="$z_secret\\gvnet\\room-codes"

wine_t1 host-start-probe.exe --port-dir "$z_port" --data-dir "$z_data" \
    --secret-dir "$z_secret" --port "$w8z_port" --expect-code-file "$z_code" \
    >"$run/W8a.log" 2>&1 || { cat "$run/W8a.log"; fail "W8 Z: launcher host start failed"; }
grep -q 'W8: PASS' "$run/W8a.log" || { cat "$run/W8a.log"; fail "W8 Z: no PASS"; }
wine_t1 host-start-probe.exe --port-dir "$z_port" --data-dir "$z_data" \
    --secret-dir "$z_secret" --port "$w8z_port" --expect-code-file "$z_code" \
    >"$run/W8a-read.log" 2>&1 || { cat "$run/W8a-read.log"; fail "W8 Z: second run could not read its code"; }
grep -q 'W8: PASS' "$run/W8a-read.log" || { cat "$run/W8a-read.log"; fail "W8 Z: second run did not PASS"; }
z_code_mode=$(stat -c '%a' "$w8_root/z-secret/gvnet/room-codes" 2>/dev/null || true)
z_dir_mode=$(stat -c '%a' "$w8_root/z-secret/gvnet" 2>/dev/null || true)
[[ $z_code_mode == 600 ]] || { fail "W8 Z: room-code mode is ${z_code_mode:-missing}, expected 600"; }
[[ $z_dir_mode == 700 ]] || { fail "W8 Z: room-code folder mode is ${z_dir_mode:-missing}, expected 700"; }
record W8a PASS "Z: host start created and re-read the room code (0600 file, 0700 folder)"

# Patch 11 wrote 0750 files and 0750 folders. A later launcher must tighten the group-only mode
# on the same inode and keep working; a world-readable 0644/0755 pair must be refused.
chmod 0750 "$w8_root/z-secret/gvnet/room-codes"
chmod 0750 "$w8_root/z-secret/gvnet"
wine_t1 host-start-probe.exe --port-dir "$z_port" --data-dir "$z_data" \
    --secret-dir "$z_secret" --port "$w8z_port" --expect-code-file "$z_code" \
    >"$run/W8c-upgrade.log" 2>&1 || { cat "$run/W8c-upgrade.log"; fail "W8 C: 0750 upgrade failed"; }
grep -q 'W8: PASS' "$run/W8c-upgrade.log" || { cat "$run/W8c-upgrade.log"; fail "W8 C: 0750 upgrade did not PASS"; }
[[ $(stat -c '%a' "$w8_root/z-secret/gvnet/room-codes") == 600 ]] \
    || { fail "W8 C: upgraded room-code mode is not 0600"; }
[[ $(stat -c '%a' "$w8_root/z-secret/gvnet") == 700 ]] \
    || { fail "W8 C: upgraded room-code folder mode is not 0700"; }
chmod 0644 "$w8_root/z-secret/gvnet/room-codes"
chmod 0755 "$w8_root/z-secret/gvnet"
if wine_t1 host-start-probe.exe --port-dir "$z_port" --data-dir "$z_data" \
    --secret-dir "$z_secret" --port "$w8z_port" >"$run/W8c-world.log" 2>&1; then
    cat "$run/W8c-world.log"; fail "W8 C: a world-readable room-code pair was accepted"
fi
grep -Eqi 'world access|Wine DACL|not owner-only|not owned' "$run/W8c-world.log" \
    || { cat "$run/W8c-world.log"; fail "W8 C: world-readable refusal did not name the reason"; }
record W8c PASS "Z: 0750/0750 upgraded to 0600/0700; 0644/0755 refused"

# Group or world WRITE must be refused, never tightened and trusted: another account could have
# changed the file before the launcher read it. Group-read-only (0640/0750) is the only migration.
chmod 0700 "$w8_root/z-secret/gvnet"
chmod 0660 "$w8_root/z-secret/gvnet/room-codes"
if wine_t1 host-start-probe.exe --port-dir "$z_port" --data-dir "$z_data" \
    --secret-dir "$z_secret" --port "$w8z_port" >"$run/W8d-group-write.log" 2>&1; then
    cat "$run/W8d-group-write.log"; fail "W8 D: a 0660 room code was accepted"
fi
grep -q 'group or world write' "$run/W8d-group-write.log" \
    || { cat "$run/W8d-group-write.log"; fail "W8 D: 0660 refusal did not name group write"; }
[[ $(stat -c '%a' "$w8_root/z-secret/gvnet/room-codes") == 660 ]] \
    || { fail "W8 D: a refused 0660 file was modified"; }
chmod 0600 "$w8_root/z-secret/gvnet/room-codes"
chmod 0770 "$w8_root/z-secret/gvnet"
if wine_t1 host-start-probe.exe --port-dir "$z_port" --data-dir "$z_data" \
    --secret-dir "$z_secret" --port "$w8z_port" >"$run/W8d-group-dir.log" 2>&1; then
    cat "$run/W8d-group-dir.log"; fail "W8 D: a 0770 secret folder was accepted"
fi
grep -q 'group or world write' "$run/W8d-group-dir.log" \
    || { cat "$run/W8d-group-dir.log"; fail "W8 D: 0770 folder refusal did not name group write"; }
chmod 0700 "$w8_root/z-secret/gvnet"
record W8d PASS "Z: 0660 file and 0770 folder refused without being modified"

# settings.json policy. A 0640 file (patch 11) is tightened and its room code/passwords kept, but
# its server commands are dropped and the file is rewritten so a later run cannot execute them.
# A 0660 file drops all seven secret/command fields and is not modified.
w8_settings="$w8_root/z-data/settings.json"
w8_marker="$w8_root/z-data/marker.txt"
w8_marker_win="$z_data\\marker.txt"
write_w8_settings() {
    python3 - "$1" "$2" <<'SETTINGS'
import json, sys
json.dump({
    "ui_language": "en",
    "room_code": "ABCDEFGHIJKLMNOP",
    "server_start_command": 'cmd /c echo marker > "' + sys.argv[2] + '"',
    "server_stop_command": 'cmd /c echo stop >> "' + sys.argv[2] + '"',
}, open(sys.argv[1], "w"))
SETTINGS
}
write_w8_settings "$w8_settings" "$w8_marker_win"
chmod 0640 "$w8_settings"
rm -f "$w8_marker"
wine_t1 host-start-probe.exe --port-dir "$z_port" --data-dir "$z_data" \
    --secret-dir "$z_secret" --port "$w8z_port" --print-state \
    >"$run/W8e-tight.log" 2>&1 || { cat "$run/W8e-tight.log"; fail "W8 E: 0640 settings run failed"; }
grep -q 'W8: PASS' "$run/W8e-tight.log" || { cat "$run/W8e-tight.log"; fail "W8 E: 0640 settings did not PASS"; }
grep -q 'tightened=true insecure=false commands_present=false room_code_len=16' "$run/W8e-tight.log" \
    || { cat "$run/W8e-tight.log"; fail "W8 E: 0640 settings did not keep secrets and drop commands"; }
grep -q 'Rotate your room code' "$run/W8e-tight.log" \
    || { cat "$run/W8e-tight.log"; fail "W8 E: 0640 settings did not log the rotate hint"; }
[[ ! -e "$w8_marker" ]] || { fail "W8 E: a command from a 0640 settings file ran"; }
[[ $(stat -c '%a' "$w8_settings") == 600 ]] || { fail "W8 E: tightened settings are not 0600"; }
python3 - "$w8_settings" <<'CHECK'
import json, sys
settings = json.load(open(sys.argv[1]))
assert settings.get("room_code") == "ABCDEFGHIJKLMNOP", "room code was not kept"
assert not settings.get("server_start_command"), "start command was kept in the file"
assert not settings.get("server_stop_command"), "stop command was kept in the file"
CHECK
write_w8_settings "$w8_settings" "$w8_marker_win"
chmod 0660 "$w8_settings"
rm -f "$w8_marker"
wine_t1 host-start-probe.exe --port-dir "$z_port" --data-dir "$z_data" \
    --secret-dir "$z_secret" --port "$w8z_port" --print-state \
    >"$run/W8e-group.log" 2>&1 || { cat "$run/W8e-group.log"; fail "W8 E: 0660 settings run failed"; }
grep -q 'W8: PASS' "$run/W8e-group.log" || { cat "$run/W8e-group.log"; fail "W8 E: 0660 settings did not PASS"; }
grep -q 'tightened=false insecure=true commands_present=false room_code_len=0' "$run/W8e-group.log" \
    || { cat "$run/W8e-group.log"; fail "W8 E: 0660 settings were not dropped"; }
[[ ! -e "$w8_marker" ]] || { fail "W8 E: a command from a 0660 settings file ran"; }
[[ $(stat -c '%a' "$w8_settings") == 660 ]] || { fail "W8 E: a refused 0660 settings file was modified"; }
rm -f "$w8_settings"
record W8e PASS "Z: 0640 settings kept secrets and dropped commands; 0660 dropped all and ran nothing"

# Raw Unix symlinks: FILE_FLAG_OPEN_REPARSE_POINT does not stop Wine from following them.
cp "$w8_root/z-secret/gvnet/room-codes" "$w8_root/target-codes"
chmod 0600 "$w8_root/target-codes"
rm "$w8_root/z-secret/gvnet/room-codes"
ln -s ../../target-codes "$w8_root/z-secret/gvnet/room-codes"
if wine_t1 host-start-probe.exe --port-dir "$z_port" --data-dir "$z_data" \
    --secret-dir "$z_secret" --port "$w8z_port" >"$run/W8f-code-link.log" 2>&1; then
    cat "$run/W8f-code-link.log"; fail "W8 F: a symlinked room code was accepted"
fi
grep -q 'Unix symlink' "$run/W8f-code-link.log" \
    || { cat "$run/W8f-code-link.log"; fail "W8 F: symlinked room code refusal did not name the link"; }
[[ $(stat -c '%a' "$w8_root/target-codes") == 600 ]] || { fail "W8 F: symlink target was modified"; }
rm "$w8_root/z-secret/gvnet/room-codes"
mv "$w8_root/target-codes" "$w8_root/z-secret/gvnet/room-codes"
record W8f PASS "Z: raw Unix symlink at the room-code path refused"

write_w8_settings "$w8_root/target-settings.json" "$w8_marker_win"
chmod 0640 "$w8_root/target-settings.json"
rm -f "$w8_settings" "$w8_marker"
ln -s ../target-settings.json "$w8_settings"
if wine_t1 host-start-probe.exe --port-dir "$z_port" --data-dir "$z_data" \
    --secret-dir "$z_secret" --port "$w8z_port" --print-state >"$run/W8g-settings-link.log" 2>&1; then
    cat "$run/W8g-settings-link.log"; fail "W8 G: a symlinked settings.json was accepted"
fi
grep -Eqi 'unreadable settings|Unix symlink|not a regular' "$run/W8g-settings-link.log" \
    || { cat "$run/W8g-settings-link.log"; fail "W8 G: symlinked settings refusal did not name the reason"; }
[[ ! -e "$w8_marker" ]] || { fail "W8 G: a command from a symlinked settings file ran"; }
[[ $(stat -c '%a' "$w8_root/target-settings.json") == 640 ]] || { fail "W8 G: symlink target was modified"; }
rm -f "$w8_settings"
record W8g PASS "Z: raw Unix symlink at settings.json refused, target untouched, no command ran"

rm -rf "$w8_root/secret-real" "$w8_root/secret-link"
mkdir -p "$w8_root/secret-real"
chmod 0755 "$w8_root/secret-real"
ln -s secret-real "$w8_root/secret-link"
z_secret_link=$(winepath_w "$w8_root" "$w8_root/secret-link")
if wine_t1 host-start-probe.exe --port-dir "$z_port" --data-dir "$z_data" \
    --secret-dir "$z_secret_link" --port "$w8z_port" >"$run/W8h-dir-link.log" 2>&1; then
    cat "$run/W8h-dir-link.log"; fail "W8 H: a symlinked EXMBO_SECRET_DIR was accepted"
fi
grep -Eq 'must not go through a symlink|symlink or non-directory' "$run/W8h-dir-link.log" \
    || { cat "$run/W8h-dir-link.log"; fail "W8 H: symlinked secret-dir refusal did not name the link"; }
[[ $(stat -c '%a' "$w8_root/secret-real") == 755 ]] || { fail "W8 H: symlink target folder was modified"; }
ln -s missing-real "$w8_root/secret-dangling"
z_secret_dangling=$(winepath_w "$w8_root" "$w8_root/secret-dangling")
if wine_t1 host-start-probe.exe --port-dir "$z_port" --data-dir "$z_data" \
    --secret-dir "$z_secret_dangling" --port "$w8z_port" >"$run/W8h-dangling.log" 2>&1; then
    cat "$run/W8h-dangling.log"; fail "W8 H: a dangling secret-dir symlink was accepted"
fi
grep -q 'symlink or non-directory' "$run/W8h-dangling.log" \
    || { cat "$run/W8h-dangling.log"; fail "W8 H: dangling component refusal did not name the link"; }
[[ ! -e "$w8_root/missing-real" ]] || { fail "W8 H: a dangling component created its target"; }
record W8h PASS "Z: raw Unix symlink at EXMBO_SECRET_DIR refused (existing and dangling), targets untouched"

# The server's own reader must apply the same rule (the shim uses the same helper). A 0660 or
# symlinked room-codes file exits 2; a 0640 patch-11 file is tightened, logs the rotate hint and
# starts normally.
w8s_port=$((base + 74))
chmod 0660 "$w8_root/z-secret/gvnet/room-codes"
if timeout 30 podman run --rm --network "container:$t1_holder" --security-opt label=disable \
    -v "$repo:$repo" -v "$build_dir:$build_dir" -w "$win_bin" \
    -e WINEPREFIX=/opt/wineprefix -e WINEDEBUG=-all \
    "$wine_image" wine gvnet-server.exe --port "$w8s_port" --status-port 0 \
    --discovery-port 0 --bind 127.0.0.1 --room-codes-file "$z_code" \
    >"$run/W8i-server-group.log" 2>&1; then
    cat "$run/W8i-server-group.log"; fail "W8 I: the server accepted a 0660 room-codes file"
fi
grep -q 'group or world write' "$run/W8i-server-group.log" \
    || { cat "$run/W8i-server-group.log"; fail "W8 I: server refusal did not name group write"; }
chmod 0600 "$w8_root/z-secret/gvnet/room-codes"
cp "$w8_root/z-secret/gvnet/room-codes" "$w8_root/target-codes"
chmod 0600 "$w8_root/target-codes"
rm "$w8_root/z-secret/gvnet/room-codes"
ln -s ../../target-codes "$w8_root/z-secret/gvnet/room-codes"
if timeout 30 podman run --rm --network "container:$t1_holder" --security-opt label=disable \
    -v "$repo:$repo" -v "$build_dir:$build_dir" -w "$win_bin" \
    -e WINEPREFIX=/opt/wineprefix -e WINEDEBUG=-all \
    "$wine_image" wine gvnet-server.exe --port "$w8s_port" --status-port 0 \
    --discovery-port 0 --bind 127.0.0.1 --room-codes-file "$z_code" \
    >"$run/W8j-server-link.log" 2>&1; then
    cat "$run/W8j-server-link.log"; fail "W8 J: the server accepted a symlinked room-codes file"
fi
grep -q 'Unix symlink' "$run/W8j-server-link.log" \
    || { cat "$run/W8j-server-link.log"; fail "W8 J: server symlink refusal did not name the link"; }
rm "$w8_root/z-secret/gvnet/room-codes"
mv "$w8_root/target-codes" "$w8_root/z-secret/gvnet/room-codes"
chmod 0600 "$w8_root/z-secret/gvnet/room-codes"
record W8i PASS "Z: server reader refuses a 0660 and a symlinked room-codes file"

# A dangling Unix symlink at the destination must not create its target. The atomic write replaces
# the link with a fresh 0600 file; the secret never lands outside the folder.
mv "$w8_root/z-secret/gvnet/room-codes" "$w8_root/saved-codes"
ln -s missing-code "$w8_root/z-secret/gvnet/room-codes"
wine_t1 host-start-probe.exe --port-dir "$z_port" --data-dir "$z_data" \
    --secret-dir "$z_secret" --port "$w8z_port" --expect-code-file "$z_code" \
    >"$run/W8j-dangling-code.log" 2>&1 || { cat "$run/W8j-dangling-code.log"; fail "W8 J: a dangling room-code link broke the atomic write"; }
grep -q 'W8: PASS' "$run/W8j-dangling-code.log" || { cat "$run/W8j-dangling-code.log"; fail "W8 J: dangling room-code link did not PASS"; }
[[ ! -e "$w8_root/z-secret/gvnet/missing-code" ]] || { fail "W8 J: the dangling link target was created"; }
[[ ! -L "$w8_root/z-secret/gvnet/room-codes" ]] || { fail "W8 J: the dangling link was not replaced"; }
[[ $(stat -c '%a' "$w8_root/z-secret/gvnet/room-codes") == 600 ]] \
    || { fail "W8 J: replaced room-code file is not 0600"; }
record W8j PASS "Z: dangling Unix symlink at room-codes did not create its target"

# C: uses the default %LOCALAPPDATA%\Robot-vs-exMBO path and seeds an old <data>/gvnet/room-codes
# file first, so the one-time migration is exercised under Wine too. One container: the prefix
# (and therefore C:) must survive the setup and both probe runs.
cat >"$w8_root/w8b.sh" <<EOF
set -euo pipefail
C=/opt/wineprefix/drive_c
rm -rf "\$C/w8" "\$C/users/root/AppData/Local/Robot-vs-exMBO"
mkdir -p "\$C/w8/port-c/bin" "\$C/w8/port-c/launcher"
cp '$win_bin/gvnet-server.exe' '$win_bin/host-start-probe.exe' '$win_bin/libc++.dll' '$win_bin/libwinpthread-1.dll' '$win_bin/libunwind.dll' "\$C/w8/port-c/bin/"
touch "\$C/w8/port-c/launcher/robot-vs-exmbo-port.png"
wine host-start-probe.exe --port-dir 'C:\\w8\\port-c' --data-dir 'C:\\w8\\data-c' \
    --port $w8c_port --seed-legacy ABCDEFGHIJKLMNOP --seed-only
chmod 0750 "\$C/w8/data-c/gvnet"
chmod 0750 "\$C/w8/data-c/gvnet/room-codes"
[ "\$(stat -c '%a' "\$C/w8/data-c/gvnet")" = 750 ]
[ "\$(stat -c '%a' "\$C/w8/data-c/gvnet/room-codes")" = 750 ]
wine host-start-probe.exe --port-dir 'C:\\w8\\port-c' --data-dir 'C:\\w8\\data-c' \
    --port $w8c_port
[ ! -e "\$C/w8/data-c/gvnet/room-codes" ]
wine host-start-probe.exe --port-dir 'C:\\w8\\port-c' --data-dir 'C:\\w8\\data-c' \
    --port $w8c_port
stat -c 'secret_file_mode=%a' "\$C/users/root/AppData/Local/Robot-vs-exMBO/gvnet/room-codes"
stat -c 'secret_dir_mode=%a' "\$C/users/root/AppData/Local/Robot-vs-exMBO/gvnet"
# A C: EXMBO_SECRET_DIR override exercises wine_create_dir_no_follow's drive-root branch.
wine host-start-probe.exe --port-dir 'C:\\w8\\port-c' --data-dir 'C:\\w8\\data-c2' \
    --secret-dir 'C:\\w8\\secret-c' --port $w8c_port
stat -c 'c_override_file_mode=%a' "\$C/w8/secret-c/gvnet/room-codes"
stat -c 'c_override_dir_mode=%a' "\$C/w8/secret-c/gvnet"
EOF
timeout 180 podman run --rm --network "container:$t1_holder" --security-opt label=disable \
    -v "$repo:$repo" -w "$win_bin" -e WINEPREFIX=/opt/wineprefix -e WINEDEBUG=-all \
    "$wine_image" bash "$w8_root/w8b.sh" >"$run/W8b.log" 2>&1 \
    || { cat "$run/W8b.log"; fail "W8 C: launcher host start/migration failed"; }
grep -Fq 'code_file=C:\users\root\AppData\Local\Robot-vs-exMBO\gvnet\room-codes' \
    "$run/W8b.log" || { cat "$run/W8b.log"; fail "W8 C: room code is not under LOCALAPPDATA"; }
[ "$(grep -c 'W8: PASS' "$run/W8b.log")" -eq 3 ] \
    || { cat "$run/W8b.log"; fail "W8 C: expected three PASS lines"; }
grep -Fq 'secret_file_mode=600' "$run/W8b.log" \
    || { cat "$run/W8b.log"; fail "W8 C: room-code file is not Unix 0600"; }
grep -Fq 'secret_dir_mode=700' "$run/W8b.log" \
    || { cat "$run/W8b.log"; fail "W8 C: room-code folder is not Unix 0700"; }
grep -Fq 'code_file=C:\w8\secret-c\gvnet\room-codes' "$run/W8b.log" \
    || { cat "$run/W8b.log"; fail "W8 C: C: override code path is wrong"; }
grep -Fq 'c_override_file_mode=600' "$run/W8b.log" \
    || { cat "$run/W8b.log"; fail "W8 C: C: override file is not 0600"; }
grep -Fq 'c_override_dir_mode=700' "$run/W8b.log" \
    || { cat "$run/W8b.log"; fail "W8 C: C: override folder is not 0700"; }
record W8b PASS "C: LOCALAPPDATA code, legacy migration, C: override (0600 file, 0700 folder)"

# ---- result --------------------------------------------------------------------------------

python3 - "$run" "${case_names[@]}" "${case_status[@]}" "${case_detail[@]}" <<'PY'
import json, os, sys
run = sys.argv[1]
n = (len(sys.argv) - 2) // 3
cases = [{"case": sys.argv[2 + i], "status": sys.argv[2 + n + i],
          "detail": sys.argv[2 + 2 * n + i]} for i in range(n)]
meta = {}
for line in open(os.path.join(run, "metadata.txt")):
    key, _, value = line.rstrip("\n").partition("=")
    meta[key] = value
result = {"tier": "wine-functional-interop", "security_signoff": False,
          "metadata": meta, "cases": cases,
          "passed": all(c["status"] == "PASS" for c in cases)}
json.dump(result, open(os.path.join(run, "result.json"), "w"), indent=2)
print("\nresult:", "PASS" if result["passed"] else "FAIL",
      f"({sum(c['status'] == 'PASS' for c in cases)}/{len(cases)} cases)")
raise SystemExit(0 if result["passed"] else 1)
PY

if [[ $keep -eq 0 ]]; then
    rm -rf "$work/bin" "$work/golden"
fi
echo "evidence: $run"
