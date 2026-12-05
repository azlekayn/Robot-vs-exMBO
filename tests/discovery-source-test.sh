#!/usr/bin/env bash
# Reviewer regression: a discovery query whose *source* is a subnet broadcast must not get a
# reply. The reply would otherwise be sent to that broadcast (with SO_BROADCAST on the old
# single socket), exposing the room code and amplifying 8 B into ~156 B on the whole LAN.
#
#   GVNET_SERVER=/path/to/gvnet-server bash tests/discovery-source-test.sh
#
# A normal unicast query from the same /24 must still receive the code, and the periodic
# announcement must still be broadcast without the code. Inside Podman the server must be a test
# build that honors GVNET_TEST_ASSUME_HOST=1 (otherwise the container guard makes every peer
# INTERNET and no code is returned); natively the shipped binary works too. Needs a user+network
# namespace; skips cleanly when unavailable.
set -euo pipefail

repo=$(cd -- "$(dirname -- "$0")/.." && pwd)
work=${DISCOVERY_SOURCE_WORK:-$repo/.build/discovery-source}
case "$work" in
    "$repo"/*) ;;
    *) echo "DISCOVERY_SOURCE_WORK must be under $repo" >&2; exit 1 ;;
esac
server=${GVNET_SERVER:-}
if [ -z "$server" ] || [ ! -x "$server" ]; then
    echo "discovery-source-test: set GVNET_SERVER to an instrumented gvnet-server" >&2
    exit 2
fi
if ! command -v unshare >/dev/null 2>&1 || ! unshare -rn true >/dev/null 2>&1; then
    echo "discovery-source-test: skip (user+network namespace not permitted)"
    exit 0
fi
if [ "${DISCOVERY_IN_NS:-0}" != 1 ]; then
    exec unshare -rn env DISCOVERY_IN_NS=1 GVNET_SERVER="$server" \
        DISCOVERY_SOURCE_WORK="$work" bash "$0" "$@"
fi

mkdir -p "$work"
"${CXX:-g++}" -std=c++20 -O2 -I "$repo/gpu/bbnet/server" \
    "$repo/tests/route-netns-test.cpp" "$repo/gpu/bbnet/server/platform.cpp" \
    -o "$work/route-netns-test"
"$work/route-netns-test" --setup-discovery

umask 077
code=ABCD-EFGH-JKLM-NPQR
printf '%s\n' "$code" > "$work/room-codes.txt"
chmod 600 "$work/room-codes.txt"

tcp=32550
disc=32552
GVNET_TEST_ASSUME_HOST=1 "$server" --bind 0.0.0.0 --port "$tcp" --status-port 0 \
    --announce --discovery-port "$disc" --room-codes-file "$work/room-codes.txt" \
    --name discovery-source-test > "$work/server.log" 2>&1 &
pid=$!
cleanup() {
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
}
trap cleanup EXIT
for _ in $(seq 1 100); do
    grep -q "announcing on the LAN" "$work/server.log" 2>/dev/null && break
    sleep 0.1
done
if ! grep -q "announcing on the LAN" "$work/server.log"; then
    echo "discovery-source-test: server did not start" >&2
    cat "$work/server.log" >&2
    exit 1
fi

CODE=$code DISC=$disc TCP_PORT=$tcp python3 - <<'PY'
import json
import os
import socket
import struct

code = os.environ["CODE"]
disc = int(os.environ["DISC"])
dst = "192.168.1.1"
broadcast = "192.168.1.255"
source_port = 40000


def checksum(data):
    if len(data) % 2:
        data += b"\0"
    total = sum(struct.unpack("!%dH" % (len(data) // 2), data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return ~total & 0xFFFF


def raw_query(src, sport, payload):
    src_raw = socket.inet_aton(src)
    dst_raw = socket.inet_aton(dst)
    udp = struct.pack("!HHHH", sport, disc, 8 + len(payload), 0) + payload
    total = 20 + len(udp)
    ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, total, 0, 0, 64, socket.IPPROTO_UDP, 0,
                     src_raw, dst_raw)
    ip = ip[:10] + struct.pack("!H", checksum(ip)) + ip[12:]
    sock = socket.socket(socket.AF_INET, socket.SOCK_RAW, socket.IPPROTO_RAW)
    try:
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_HDRINCL, 1)
        sock.sendto(ip + udp, (dst, 0))
    finally:
        sock.close()


# Listener that would receive a broadcast reply to 192.168.1.255:40000.
listener = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
listener.bind(("0.0.0.0", source_port))
listener.settimeout(1.5)
try:
    raw_query(broadcast, source_port, b"GVNET1 ?")
    try:
        data, addr = listener.recvfrom(4096)
        raise AssertionError("broadcast-source query got a reply from %s: %r" % (addr, data))
    except socket.timeout:
        pass
finally:
    listener.close()

# The same server must still answer a normal unicast query, with the code.
client = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
try:
    client.bind(("192.168.1.2", 0))
    client.settimeout(2.0)
    client.sendto(b"GVNET1 ?", (dst, disc))
    data, addr = client.recvfrom(4096)
    reply_len = len(data)
finally:
    client.close()
text = data.decode("ascii")
assert text.startswith("GVNET1 "), text
reply = json.loads(text[len("GVNET1 "):])
assert reply.get("room_code") == code.replace("-", ""), reply

# The split announce socket must still broadcast, and the periodic line must never carry the
# code. A second socket on the discovery port joins the SO_REUSEPORT group and sees broadcasts.
announce = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
announce.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
announce.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
announce.bind(("0.0.0.0", disc))
announce.settimeout(4.0)
try:
    data, addr = announce.recvfrom(4096)
finally:
    announce.close()
text = data.decode("ascii")
assert text.startswith("GVNET1 "), text
announcement = json.loads(text[len("GVNET1 "):])
assert "room_code" not in announcement, announcement
assert announcement.get("addr") == dst, announcement
print("ok: broadcast source dropped; unicast source got the code (%d bytes); "
      "announcement has no code (%d bytes)" % (reply_len, len(data)))
PY

if grep -qF "$code" "$work/server.log"; then
    echo "discovery-source-test: FAIL: code appeared in the server log" >&2
    exit 1
fi
echo "discovery-source-test: PASS"
