#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# W5 orchestrator (DESIGN §9.2): UPnP off sends no SSDP; UPnP on reaches a recording fake IGD.
#
# A private, internal podman network gives the containers an interface with no route to the real
# LAN. The recorder adds the 239.0.0.0/8 route inside that namespace, so discovery can only reach
# the fake IGD; a real router is never contacted and no real port mapping is attempted.
#
# Called by tests/win-net-wine.sh; can also be run alone with the same env vars.
set -euo pipefail

: "${REPO:?}" "${WIN_BIN:?}" "${W5_OUT:?}" "${W5_HTTP:?}" "${W5_PORT:?}"
wine_image=${WINE_IMAGE:-localhost/sanctuary-wine:10.0}
recorder_image=${W5_RECORDER_IMAGE:-localhost/sanctuary-netdeps:windows}
network=${W5_NETWORK:-sanctuary-w5-$$}
tag="gate-w5-$$"
holder="$tag-holder"
recorder="$tag-rec"
cleanup() {
    podman rm -f "$recorder" "$holder" "$tag-redirect" "$tag-ours" "$tag-foreign" \
        >/dev/null 2>&1 || true
    podman network rm "$network" >/dev/null 2>&1 || true
}
trap cleanup EXIT

podman network create --internal --subnet 10.213.0.0/24 "$network" >/dev/null

podman run -d --name "$holder" --network "$network" --security-opt label=disable \
    -v "$REPO:$REPO" -w "$REPO" --entrypoint sleep "$recorder_image" 90 >/dev/null
holder_ip=
for _ in $(seq 1 100); do
    holder_ip=$(podman inspect -f \
        '{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}' "$holder" 2>/dev/null || true)
    [[ -n $holder_ip ]] && break
    sleep 0.1
done
[[ -n $holder_ip ]] || { echo "W5 holder has no address" >&2; exit 1; }
podman run -d --name "$recorder" --network "container:$holder" --cap-add=NET_ADMIN \
    --security-opt label=disable -v "$REPO:$REPO" -w "$REPO" "$recorder_image" \
    python3 "$REPO/tests/fake_igd.py" --add-multicast-route --http-port "$W5_HTTP" \
    --advertise-ip "$holder_ip" \
    --seconds 30 --record "$W5_OUT/W5-fake-igd.jsonl" >/dev/null

ready=0
for _ in $(seq 1 100); do
    if podman exec "$holder" python3 -c \
        "import socket; socket.create_connection(('127.0.0.1', $W5_HTTP), 0.2).close()" \
        >/dev/null 2>&1; then
        ready=1
        break
    fi
    sleep 0.1
done
if [[ $ready -ne 1 ]]; then
    podman logs "$recorder" >&2 || true
    echo "fake IGD HTTP port $W5_HTTP did not open" >&2
    exit 1
fi

wine_w5() {
    local game_upnp=$1 server_upnp=$2; shift 2
    podman run --rm --network "container:$holder" --security-opt label=disable \
        -v "$REPO:$REPO" -w "$WIN_BIN" -e WINEPREFIX=/opt/wineprefix -e WINEDEBUG=-all \
        -e EXMBO_GAME_UPNP="$game_upnp" -e EXMBO_UPNP="$server_upnp" \
        "$wine_image" wine win-net-upnp.exe "$@"
}
add_count() {
    python3 - "$1" <<'PYCOUNT'
import json, sys
try:
    print(sum(1 for line in open(sys.argv[1])
              if (rec := json.loads(line)).get("kind") == "http"
              and rec.get("action") == "AddPortMapping"))
except FileNotFoundError:
    print(0)
PYCOUNT
}

# The game module reads EXMBO_GAME_UPNP; EXMBO_UPNP=1 here proves the server switch cannot turn
# it on by accident.
wine_w5 0 1 --wait-ms 1500 >"$W5_OUT/W5-off.log" 2>&1
grep -q 'W5: upnp_enabled=0' "$W5_OUT/W5-off.log"
off_counts=$(python3 - "$W5_OUT/W5-fake-igd.jsonl" <<'PY'
import json, sys
ssdp = http = 0
try:
    for line in open(sys.argv[1]):
        kind = json.loads(line)["kind"]
        ssdp += kind == "ssdp"
        http += kind == "http"
except FileNotFoundError:
    pass
print(f"{ssdp} {http}")
PY
)
read -r off_ssdp off_http <<<"$off_counts"
[[ $off_ssdp -eq 0 && $off_http -eq 0 ]] ||
    { echo "UPnP off sent ssdp=$off_ssdp http=$off_http" >&2; exit 1; }

# The positive control sets the game switch on while the server switch is 0: the two names are
# independent, not aliases.
wine_w5 1 0 --map "$W5_PORT" --wait-ms 6000 >"$W5_OUT/W5-on.log" 2>&1
grep -q 'W5: upnp_enabled=1' "$W5_OUT/W5-on.log"
grep -q 'W5: ready=1 available=1' "$W5_OUT/W5-on.log"
grep -q 'W5: mapped=' "$W5_OUT/W5-on.log"

# A joiner's game process gets EXMBO_GAME_UPNP=0 while the host/server switch is still 1. It must
# perform zero AddPortMapping even when asked to map. The process exits 1 because it was asked to
# map and found the client disabled; the recorder count is the assertion.
joiner_before=$(add_count "$W5_OUT/W5-fake-igd.jsonl")
wine_w5 0 1 --map "$W5_PORT" --wait-ms 1500 >"$W5_OUT/W5-joiner.log" 2>&1 || true
grep -q 'W5: upnp_enabled=0' "$W5_OUT/W5-joiner.log"
joiner_after=$(add_count "$W5_OUT/W5-fake-igd.jsonl")
joiner_add=$((joiner_after - joiner_before))
[[ $joiner_add -eq 0 ]] || { echo "joiner added $joiner_add mapping(s)" >&2; exit 1; }
printf '{"joiner_add": %d}\n' "$joiner_add" >"$W5_OUT/W5-joiner.json"
echo "W5: joiner add=$joiner_add"

# W5c: the host mapper used by gvnet-server. A two-second lease with a one-second renew makes
# the gate see the initial three mappings, at least one renewal, and the explicit deletes.
wine_w5_map() {
    podman run --rm --network "container:$holder" --security-opt label=disable \
        -v "$REPO:$REPO" -w "$WIN_BIN" -e WINEPREFIX=/opt/wineprefix -e WINEDEBUG=-all \
        "$wine_image" wine win-net-upnp-map.exe "$@"
}
wine_w5_map --tcp "$W5_PORT" --udp "$((W5_PORT + 1))" --p2p 3658 \
    --lease 2 --renew 1 >"$W5_OUT/W5-map.log" 2>&1 || { cat "$W5_OUT/W5-map.log"; exit 1; }
# Wine's stdout is text mode: strip CR so the end-of-line anchors hold.
tr -d '\r' <"$W5_OUT/W5-map.log" | grep -Eq 'W5c: state=mapped .* external=203\.0\.113\.7$'
tr -d '\r' <"$W5_OUT/W5-map.log" | grep -q 'W5c: done state=off external=$'
# The mapper's own log must not contain the address: out/gvnet-server.log is shareable and the
# launcher's server-log panel reads the same stream.
tr -d '\r' <"$W5_OUT/W5-map.log" | grep -q 'gvnet: upnp: external IP found$'
if tr -d '\r' <"$W5_OUT/W5-map.log" | grep -Eq 'gvnet: upnp: external IP [0-9]'; then
    echo "mapper log contains the external IP address" >&2
    exit 1
fi

for _ in $(seq 1 100); do
    podman inspect -f '{{.State.Running}}' "$recorder" 2>/dev/null | grep -q false && break
    sleep 0.1
done
podman logs "$recorder" >"$W5_OUT/W5-recorder.log" 2>&1 || true
podman rm -f "$recorder" >/dev/null 2>&1 || true

python3 - "$W5_OUT/W5-fake-igd.jsonl" "$W5_OUT/W5-summary.json" "$W5_PORT" \
    "$W5_OUT/W5-joiner.json" <<'PY'
import json, sys
ssdp = http = add = delete = 0
joiner_add = json.load(open(sys.argv[4]))["joiner_add"]
server_adds = []
server_deletes = []
port = int(sys.argv[3])
expected = {(port, "TCP"), (port + 1, "UDP"), (3658, "UDP")}
for line in open(sys.argv[1]):
    rec = json.loads(line)
    if rec["kind"] == "ssdp":
        ssdp += 1
    elif rec["kind"] == "http":
        http += 1
        if rec.get("action") == "AddPortMapping":
            add += 1
            if rec.get("portmappingdescription") == "exmbo":
                server_adds.append(rec)
        elif rec.get("action") == "DeletePortMapping":
            delete += 1
            pair = (int(rec.get("externalport", 0)), rec.get("protocol"))
            if pair in expected:
                server_deletes.append(rec)
def pairs(records):
    return {(int(r["externalport"]), r["protocol"]) for r in records}
server_pairs = pairs(server_adds)
delete_pairs = pairs(server_deletes)
summary = {
    "ssdp": ssdp,
    "http": http,
    "add": add,
    "delete": delete,
    "server_add": len(server_adds),
    "server_delete": len(server_deletes),
    "server_ports_ok": server_pairs == expected,
    "server_deletes_ok": delete_pairs == expected,
    "joiner_add": joiner_add,
}
json.dump(summary, open(sys.argv[2], "w"), indent=2)
print(json.dumps(summary))
if joiner_add != 0:
    raise SystemExit(1)
if ssdp < 1 or add < 1 or delete < 1:
    raise SystemExit(1)
# The gate must see every requested port, the fixed short lease, an internal client that is this
# host's LAN address (never loopback), and at least one renewal (six adds for three ports).
if server_pairs != expected or delete_pairs != expected:
    raise SystemExit(1)
if not server_adds or any(r.get("leaseduration") != "2" for r in server_adds):
    raise SystemExit(1)
if any(r.get("internalport") != r.get("externalport") for r in server_adds):
    raise SystemExit(1)
if any(r.get("internalclient", "").startswith("127.") or not r.get("internalclient")
       for r in server_adds):
    raise SystemExit(1)
if len(server_adds) < 6:
    raise SystemExit(1)
PY

# ---- W5d/W5e/W5f: the mapper's hostile-IGD guards (still one T1 case) ---------------------
# The main recorder above has stopped, so each scenario gets a fresh fake on the same holder.
extra_fake() {
    local name=$1; shift
    podman run -d --name "$name" --network "container:$holder" --cap-add=NET_ADMIN \
        --security-opt label=disable -v "$REPO:$REPO" -w "$REPO" "$recorder_image" \
        python3 "$REPO/tests/fake_igd.py" --add-multicast-route --http-port "$W5_HTTP" \
        --advertise-ip "$holder_ip" --seconds 12 --record "$W5_OUT/$name.jsonl" "$@" >/dev/null
    local ready=0
    for _ in $(seq 1 100); do
        if podman exec "$holder" python3 -c \
            "import socket; socket.create_connection(('127.0.0.1', $W5_HTTP), 0.2).close()" \
            >/dev/null 2>&1; then
            ready=1
            break
        fi
        sleep 0.1
    done
    [[ $ready -eq 1 ]] || { podman logs "$name" >&2 || true; echo "$name did not start" >&2; exit 1; }
}
drop_fake() { podman rm -f "$1" >/dev/null 2>&1 || true; }

# Redirect: the description's controlURL points at another host. The mapper must refuse before
# any SOAP call.
extra_fake "$tag-redirect" --control-url "http://10.0.0.1:9/ctl/ip"
wine_w5_map --tcp "$W5_PORT" --udp "$((W5_PORT + 1))" --p2p 3658 --lease 2 --renew 1 \
    --expect-refused --wait-ms 4000 >"$W5_OUT/W5-redirect.log" 2>&1 || {
    cat "$W5_OUT/W5-redirect.log"; exit 1;
}
tr -d '\r' <"$W5_OUT/W5-redirect.log" | grep -q 'W5c: state=refused'
tr -d '\r' <"$W5_OUT/W5-redirect.log" |
    grep -q 'router UPnP refused (control URL points elsewhere)'
python3 - "$W5_OUT/$tag-redirect.jsonl" <<'PY'
import json, sys
records = [json.loads(line) for line in open(sys.argv[1])]
assert all(r.get("method") != "POST" for r in records if r["kind"] == "http")
PY
drop_fake "$tag-redirect"

# Stale mapping that is ours: 718, then GetSpecific says our client, so delete and re-add once.
extra_fake "$tag-ours" --stale-client "$holder_ip" \
    --stale-ports "$W5_PORT:TCP,$((W5_PORT + 1)):UDP,3658:UDP"
wine_w5_map --tcp "$W5_PORT" --udp "$((W5_PORT + 1))" --p2p 3658 --lease 2 --renew 1 \
    --wait-ms 4000 >"$W5_OUT/W5-conflict-ours.log" 2>&1 || {
    cat "$W5_OUT/W5-conflict-ours.log"; exit 1;
}
tr -d '\r' <"$W5_OUT/W5-conflict-ours.log" | grep -q 'W5c: state=mapped'
tr -d '\r' <"$W5_OUT/W5-conflict-ours.log" | grep -q 'replaced stale'
python3 - "$W5_OUT/$tag-ours.jsonl" <<'PY'
import json, sys
records = [json.loads(line) for line in open(sys.argv[1])]
deletes = sum(1 for r in records
              if r["kind"] == "http" and r.get("action") == "DeletePortMapping")
assert deletes >= 3, deletes
PY
drop_fake "$tag-ours"

# A mapping for another internal client is never touched; the mapper stays refused.
extra_fake "$tag-foreign" --stale-client "10.9.9.9" \
    --stale-ports "$W5_PORT:TCP,$((W5_PORT + 1)):UDP,3658:UDP"
wine_w5_map --tcp "$W5_PORT" --udp "$((W5_PORT + 1))" --p2p 3658 --lease 2 --renew 1 \
    --expect-refused --wait-ms 4000 >"$W5_OUT/W5-conflict-foreign.log" 2>&1 || {
    cat "$W5_OUT/W5-conflict-foreign.log"; exit 1;
}
tr -d '\r' <"$W5_OUT/W5-conflict-foreign.log" | grep -q 'W5c: state=refused'
python3 - "$W5_OUT/$tag-foreign.jsonl" <<'PY'
import json, sys
records = [json.loads(line) for line in open(sys.argv[1])]
deletes = sum(1 for r in records
              if r["kind"] == "http" and r.get("action") == "DeletePortMapping")
assert deletes == 0, deletes
PY
drop_fake "$tag-foreign"
