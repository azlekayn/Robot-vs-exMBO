# Online server (`gvnet-server`): LAN, internet, room codes, headless

`out/gpu/gvnet-server` (built by `bash build.sh`, or alone by
`tools/gvnet-server/build.sh`) is the matching server MAXIBOOST ON's online module talks to. It
answers the game's shadNet login, NpMatching2 rooms and signaling, and it is also the interface the
launcher and invitees use: a small HTTP status endpoint, LAN discovery, room-code lobbies and an
invite page. Nothing here needs a GPU, X11, Vulkan or the launcher.

The default-on router mapping needs **miniupnpc 2.3.5** (API version 21) or newer. Both
`tools/gvnet-server/build.sh` and the CMake build check the header and refuse an older system
package; point `EXMBO_NET_DEPS_ROOT` at the pinned `packaging/net-deps` prefix to use its 2.3.5.

Related: `docs/network-module.md` (the module's environment variables), `docs/online.md` (what the
game itself does online), `docs/shadnet.md` (real shadNet compatibility).

## Ports

| Port | Proto | Where | Purpose |
| --- | --- | --- | --- |
| 31333 | TCP | host | game/matching protocol (`--port`) |
| 31334 | UDP | host | signaling/STUN, always TCP port + 1 |
| 31336 | TCP | host, optional | HTTP `/healthz`, `/status`, `/join/<CODE>` (`--status-port 0` disables) |
| 31337 | UDP | host, optional | LAN discovery (`--announce`, `--discovery-port`) |
| 3658 | UDP | host and each joiner | the game's peer-to-peer transport (`SHADPS4_P2P_PORT`); the host maps it automatically |

## LAN: just works

On the host:

```sh
tools/online.sh host                 # game + server on 0.0.0.0:31333, announced on the LAN
# or, without launching the game:
run.sh --server --lan                # server only; LAN discovery is opt-in
run.sh --server                      # server only, no discovery (safe default for a public host)
```

The host's launcher (or `--announce` on the command line) broadcasts a discovery line every two
seconds on UDP 31337 and answers a unicast `GVNET1 ?` query. Other launchers list the host by name
and address, and joining needs no typed address and no code. On the guests:

```sh
tools/online.sh join 203.0.113.20    # or pick the host from the launcher's LAN list
```

LAN play needs no router configuration. The host binds `0.0.0.0`, and gameplay is peer-to-peer, so
the players' own UDP 3658 must be reachable from each other (same LAN: normally yes). If the game's
own LAN Battle is enough for you, it does not use this server at all.

### Automatic LAN discovery in the launcher

`Find LAN servers at launch` (`server_auto_discovery`, on by default) is a launcher setting,
independent of `EXMBO_LAN` and of **Game > Online play**. At launcher start it probes
`127.0.0.1:<server_port>`; if a matching local server answers it sends no query. If none answers it
sends one `GVNET1 ?` query on the discovery UDP port (31337 by default) and listens 1.5 s for the
unicast replies, then stops. The launcher listens on an ephemeral port, not the announcement port, so
it does not receive `--announce` broadcasts: an explicit PLAY with no local server and an empty list
(entries expire after 10 s) sends one more bounded query for that PLAY. It never queries on UI ticks.

Only **Online play = Join with an empty address** may use a discovered open server for PLAY: one
host is used directly, several open the launcher's chooser, and a remembered choice is reused while
it is still answering. An explicit Join address is never redirected, and Host and Off never select
a discovered host. A non-empty room code disables automatic selection and is never sent to a
discovered host; a password-protected host requires an explicit Join with its credentials. The
hidden legacy values are still accepted: saved `local` and `code` are migrated on load, and
`shadnet` keeps working for development.
**Online play = Off (the default mode) still performs the startup probe and bounded query and lists
hosts on the Network page, but PLAY does not go online by itself: Off means no automatic online
join, not no LAN discovery.** Turning the checkbox off closes the listener and pauses the dedicated
local probe; **Find hosts** still sends one query with a 3 s listening window. Discovery is
unauthenticated; use it only on a trusted LAN.

## Internet

Players connect directly whenever they can. If a pair's direct matching2 handshake does not
complete (NAT on both sides is the usual cause), the port relays that pair through another room
member: the one with the best link to both ends (the host when it is the best link), one hop. The
destination grants the relay, only the broken pair is relayed, and a direct link takes over again
within about a second when one appears. `EXMBO_P2P_RELAY=0` turns the relay and its link reports
off. Relayed traffic uses UDP 3658 on the relaying member; the matching server never carries game
traffic, and no new port is opened.

A relay is one hop: if the relaying member also cannot reach one side, that pair still fails.
Relayed payloads are not encrypted: the relaying member can read them, and the host is trusted for
whether a relay (and the room) is available. Choose a host you trust.

**Host mode opens the ports itself.** The launcher's Network page has
**Open ports automatically (UPnP)**, on by default. While the host server runs on a non-loopback
address it asks the router for exactly three mappings, to its own LAN address:

- **the configured matching port** (`--port`, TCP) and **`--port` + 1** (UDP, signaling/STUN),
  plus
- **UDP 3658** for the host's peer-to-peer game traffic.

Nothing else is mapped: not the status port, not LAN discovery. The lease is one hour and is
renewed every thirty minutes; a normal server stop or launcher exit deletes the mappings. On
Windows the launcher first asks the bundled server to stop through its loopback status port and
waits briefly for that cleanup; only if the server does not exit is it force-killed, which leaves
the mapping until the lease expires. If the process crashes, the router keeps a stale mapping until
that lease expires. Joining players map nothing; their outbound game traffic creates the NAT
binding it needs (see the hole-punching note below). LAN-only (127.0.0.1) and offline play map
nothing.

When mapping fails, the launcher names the case and play still starts:

- **The server is not running** — Host mode did not get its matching server; choose **Host** again.
- **Automatic port opening is off** — turn the UPnP toggle on, or forward the ports by hand.
- **Your router didn't open the port: UPnP is unavailable** — the router does not answer UPnP.
- **Your router refused to open the port** — UPnP answered but rejected the mapping (some routers
  only accept one from their own admin page).
- **Your connection is behind carrier-grade NAT** — the router's WAN address is private, so no
  forward can make this host reachable from the internet. Another player should host, or use a VPN
  such as Tailscale.
- **The router opened the ports but did not report a public IPv4 address** — set your public IP on
  the Network page or check the router's WAN status.

The server retries the mapping on its own while it hosts (see below), so a router that recovers
does not need a restart. Forward the ports by hand if it still fails:

- the configured matching port (`--port`, TCP) and `--port` + 1 (UDP) to the server machine;
- **UDP 3658** to the host machine.

`EXMBO_UPNP=0` (or the legacy `SANCTUARY_UPNP=0`) turns mapping off whatever the toggle says, as
does unchecking the toggle. The server also accepts `--no-upnp`; containers and headless units that
bind `0.0.0.0` should pass it unless their host network really has an IGD. `EXMBO_UPNP` is the
host server's switch only: the game module's own UPnP client is disabled by design and `run.py`
forces it off on every launch path, so joiners and LAN Battle map nothing. `UpnpMap` in
`gvnet-server` is the only mapper.

Privacy: a UPnP mapping exposes the game's ports to the internet for as long as it exists. The
server still requires a registered 16-character room code from every internet peer, and it never
publishes your address or code, but a port scanner can see that something is listening. Delete the
mapping by stopping the server normally; check the router's port-forwarding page after a crash.

### LAN members shown to internet players

A room can mix LAN and internet players. The server keeps each member's observed address
internally, but a LAN member's private address (for example `192.0.2.10:3658`) is not routable
from the internet: for an **INTERNET** recipient it substitutes the host's public IPv4 and keeps
the member's P2P port. Pairs where both sides are on a LAN, or both are on the internet, are
never changed.

The public IPv4 comes from, in order:

1. `--public-ip A.B.C.D` (the operator's explicit value);
2. the UPnP IGD's `GetExternalIPAddress` when the port mapper is enabled (`EXMBO_UPNP=1`).

Both sources must be a **public unicast** IPv4. Loopback, RFC1918, CGNAT (`100.64/10`),
link-local, multicast, broadcast, `0/8`, reserved blocks and the TEST-NET documentation ranges
are refused. A private-IP IGD (`UPNP_PRIVATEIP_IGD`) is treated as double NAT and is not
accepted; the server logs
`upnp: router reports a private address: double NAT? set --public-ip` and falls back to the
warning path. If neither source is usable, the server logs once:
`internet players can't reach LAN members; set --public-ip or enable UPnP`. Set `--public-ip`
when forwarding UDP 3658 manually; UPnP also needs the runtime's mapper to open that port. The
value is operator-supplied and is never accepted from a client.

The mapper retries on its own while the server is hosting. A discovery or mapping failure is
followed by a retry after 5 s, then 15 s, then 60 s, then every 5 minutes; a success resets the
schedule and refreshes the public address, and the lease is renewed at half its length (or sooner)
so it never expires between renewals. A failed, private or otherwise unusable
`GetExternalIPAddress` refresh clears the published address, so a stale WAN address is never sent
to peers or turned into an invite code; `/status` exposes the current `upnp` state, the countdown
`upnp_retry_in` and the WAN class, so a router problem recovers without restarting the server.

`--all-peers-internet` is an access-control override for a forwarder, but it also classifies LAN
members as INTERNET, so their addresses are never rewritten. The server logs a startup warning
saying so; internet players may not reach LAN members in that mode.

When the two peers are behind NAT, a peer's UDP source port toward this client can differ from
the port the matching server saw (symmetric CGNAT). The runtime remembers the observed endpoint
after the first matching2 Offer/Accept only if the source IP equals the IP the server advertised
for that member. Check/CheckAck never move it, and the table is cleared on member/room leave and
capped at 64 entries. The handshake is not authenticated, so a same-IP attacker (for example,
another customer behind the same carrier NAT address) can still race that first packet; the
redirect never accepts a different IP, so it cannot reflect traffic at a third party.

A guest that creates a room and checks its own address is handled locally by the runtime: a send
to the server-reported self IP at the advertised port or at 3658 (the game's self-check) is
delivered in process to the game's virtual socket, with the source the game addressed, because
carrier NAT does not hairpin the guest's own public mapping. Any other port at that address stays
a peer, and a known room member is always a peer even at those two ports, so another player behind
the same carrier NAT is not hijacked. The first redirect of each kind prints one line to
`last_run.log`.

A VPN is usually easier and safer than port forwarding:

- **Tailscale** (or another WireGuard mesh): put host and guests in the same tailnet, use the
  host's `100.x.y.z` address, and forward nothing. The runtime's LAN filter already accepts
  `100.64.0.0/10`, and the P2P transport binds all interfaces. `run.sh --server` on the host and
  `tools/online.sh join 100.x.y.z` on the guests is enough.
- The status endpoint and discovery are not needed across the internet; keep status loopback-only
  (default) and read it on the host, or expose it through your VPN.

### Exposing to the internet: checklist

1. **Do not enable LAN discovery.** No `--announce` (it is off by default in the container, the
   systemd unit and `run.sh --server`), and do not publish UDP 31337. Discovery only answers
   private/link-local/loopback/CGNAT sources and is rate-limited, but it is still a public port.
2. **Set a password.** Best through the environment: `GVNET_PASSWORD=...` (or
   `--password-file /path`, mode 0600). `--password` works but is visible in `ps`/journal.
   `--password-file` and `--status-token-file` are strict on Linux: a regular file owned by the
   server uid with no group/other bits. A loose file is refused, and the error names the fix,
   `chmod 600 /path`. On Windows the server uses the native owner-only DACL instead; a loose file
   can be fixed with
   `icacls "C:\path\secret" /inheritance:r /grant:r "%USERNAME%":F`. Wine/Proton on Linux
   applies and verifies Unix `0600` on the same handle. Group/other write (`0660`, `0770`, ...)
   and world access are refused; only group-read `0640`/`0750` is tightened, and a `0640`
   `settings.json` drops its server commands until re-saved.
3. **Protect the status endpoint.** Keep `--status-bind 127.0.0.1`; if it must be reachable, set
   `GVNET_STATUS_TOKEN=...` (or `--status-token-file`) and send `Authorization: Bearer`. Full
   detail requires a token by default; only `--status-trust-loopback` grants detail to direct
   loopback peers (never use it behind a reverse proxy).
4. **Expose only what is needed.** Publish the configured matching port (`--port`, TCP) and
   `--port` + 1 (UDP) and the host's UDP 3658; Host mode does this with UPnP by default, or
   forward them by hand. Joining players need no inbound port. If you use a reverse proxy,
   forward **only `/join/` and `/join.css`/`/join.js`**, not `/status`.
5. **Use HTTPS for invite links** through the proxy, with
   `run.sh --server --public-url games.example.com` (the game address, not the proxy's own
   `:443`). The page never reads the request `Host` header.
6. **Firewall the rest** (SSH, container runtime, etc.), keep the binary updated, and watch the
   logs. Limits: `--max-clients 256`, `--max-clients-per-ip 8`, `--idle-timeout 1800`.
7. Prefer a **VPN/Tailscale** over a public port: the host's `100.x` address works with the
   game's LAN filter, and no port forwarding or public discovery is involved.

## Room codes (a sign-in credential, one room list per server)

The sign-in **token** is a room code (the launcher passes it as `EXMBO_SHADNET_TOKEN`). The
server normalizes it: upper case, `-` and spaces removed; only `A-Z` and `0-9` are allowed (any
other character rejects the sign-in with `InvalidInput`, and `/join` answers `400`).

**There is exactly one room list per server.** The code admits a client to the server; it does not
partition rooms, names, user info, friends or P2P addresses. A client that signed in with code
`AAAA-...`, a client with another code and a LAN client with no code at all see the same player
match list, can join the same room and resolve the same endpoints. This is the 2026-12-04 decision
("the code gates sign-in; lobby privacy is the game's own private rooms/passwords") and it removes
the 2026-12-14 "a LAN client saw no rooms" incident, where the code silently split one server into
disjoint lists.

An empty code is the public class **for LOCAL peers only**. An INTERNET peer must use a strong
16-character base32 code that a LOCAL host registered by signing in with it; short labels and the
empty public class are LOCAL-only. **INTERNET entry is the only thing the code gates** — see
"Security/Sign-in" below. P2P addresses are still only returned for members of the requester's
*room* (all the game needs), never for a name outside it.

Groups that must not meet are separate servers (a second port or host), never a hidden list
partition. Names are one namespace per server and game title as well: a second sign-in with the
same npid replaces the earlier session (see "Two instances on one PC"). The game title still
separates everything (the MBON regional SKUs share one title key), so "one namespace" means one
server *per game title*, not one server across unrelated games.

A strong internet code can be registered without a LOCAL client signing in first, which is what a
container or proxied server needs: `--room-codes-file PATH` (0600 regular file owned by the server
uid, one code per line, `#` comments allowed; preferred), `--generate-room-code` with
`--room-code-out PATH` (writes one fresh 80-bit code to a new 0600 file and prints only the path),
or `--room-code CODE` (repeatable, but visible in `ps`). The server stores only the keyed
HMAC-SHA-256 fingerprint and never logs a supplied or generated code. Group/other permission bits,
symlinks, FIFOs and files owned by another uid are refused with a clear error.

Room-data authorization follows RPCN (`RipleyTom/rpcn`,
`src/server/room_manager.rs`):

- `SetRoomDataInternal` (`:1558-1631`) requires room membership (`get_member_id`,
  `:720-727`). Flags, password configuration/mask and owner succession are owner-only
  (`:1572-1616`); the internal binary attributes (`:1618-1631`) are applied for **any** room
  member. A non-owner's flag/password fields are ignored while their bin attributes still apply.
- `SetRoomDataExternal` (`:1498-1510`) requires membership and the owner role for the
  searchable/external attributes.
- `GetRoomMemberDataExternalList` (`:1485-1496`) only requires that the room exists; any caller of
  the same game may read it. `FindRoom` scopes ids to the caller's game title only (one room list
  per server), so another game still gets `RoomMissing`. The shadnet proto has no succession
  request field; owner changes still happen through leave/kick succession.

```
host:   EXMBO_SHADNET_TOKEN=blue-team tools/online.sh host
guest:  EXMBO_SHADNET_TOKEN=blue-team tools/online.sh join host
other:  EXMBO_SHADNET_TOKEN=red-team  tools/online.sh join host   # same room list, same rooms
```

Codes are not secrets: anyone who knows a registered `ABCD-1234` and can reach the server can sign
in. Use `--password` for admission control (below); a second server for isolation.

### The game's room password is not enforced by the server (known limit, rc13)

A room created in game with a password asks for it on the guest side, but the protocol cannot check
it here: `CreateRoomRequest` carries the password bytes (`room_password`, field 27) and the server
still ignores them, while **`JoinRoomRequest` has no password field at all** — the client's
`roomPasswd` is reduced to the boolean `room_password_present` (field 7). A joiner therefore never
sends the password, so the server has nothing to compare and cannot enforce the room password; a
client that knows a room id can join a password-protected room by id (the room ids are enumerable
on a server, as they always were inside one code). What *is* enforced server-side: the room's
`allowed`/`blocked` name lists, `max_slot`/full, and membership for every room command.
Admission control is the server `--password` and the registered internet room code; privacy between
groups is separate servers. Do not treat the in-game room password as a security boundary on this
server, and the rc13 release notes must say so.

## Invite links

With the status port reachable (directly, or through a reverse proxy with HTTPS), the server serves

```
http://HOST:31336/join/ABCD-1234
```

a small page showing the code with a Copy button, a **Open in Robot vs exMBO** link, and an automatic
attempt to open the same link after a moment. The link is:

```
exmbo://join/ABCD-1234?server=host:31333
```

The `server=` value comes **only** from `--public-url` (its host and port; the game's TCP port is
appended when the URL has none). Without `--public-url` the link has no `server=` and the page says
"Ask the host for the server address." The request's `Host` header is never used: behind a reverse
proxy it is attacker-controlled and would send invitees to another server. Recommended setup
(HTTPS, same machine):

```sh
run.sh --server --status-port 31336 --status-bind 127.0.0.1 --public-url games.example.com
# nginx/Caddy: https://games.example.com/join/... and /join.css, /join.js -> http://127.0.0.1:31336
```

Do not put the status port on the internet without `--status-token` (see privacy below); the
`/join` page itself needs no token, because invitees are not operators. The page has a strict CSP
(`default-src 'none'; style-src 'self'; script-src 'self'`), `X-Content-Type-Options: nosniff`, no
inline script/style, only `[A-Z0-9]` codes, and HTML/attribute escaping for `< > & " ' / \``.
Invalid codes answer `400` without echoing the input.

## Password

LOCAL/LAN peers are open by default (any name signs in, as before). INTERNET peers are not:
they must present a registered 80-bit room code (see below). A password is still useful as a
second factor and for the LOCAL path:

```sh
GVNET_PASSWORD='choose-something-long' run.sh --server
# or, with a 0600 file:
run.sh --server --password-file ~/.config/mbnet-password
```

A sign-in whose game password does not match is rejected with `LoginInvalidPassword` (code 8),
compared in constant time. `--password` still works but appears in `ps` and the systemd journal;
prefer `GVNET_PASSWORD`, `--password-file`, or `EnvironmentFile=` in the unit. Set the same password
in the launcher/`EXMBO_SHADNET_PASSWORD`. This is a shared password, not per account; it stops
casual joining but is not a substitute for a VPN on an untrusted network.

## Headless

### `run.sh --server`

Early in `run.sh`, before the launcher, the game, the nix-shell check and the GPU build:

```sh
run.sh --server                          # --bind 0.0.0.0, no LAN discovery
run.sh --server --lan                    # trusted LAN: adds --announce
run.sh --server --bind 127.0.0.1         # later options win
run.sh --server --port 31333 --status-port 31336 --status-file /tmp/gvnet.json
GVNET_PASSWORD=secret run.sh --server --public-url games.example.com
```

If `out/gpu/gvnet-server` (or `bin/gvnet-server`) is missing, `run.sh` builds the server alone with
`tools/gvnet-server/build.sh` when `protoc` and `g++` exist; otherwise it tells you to run
`bash build.sh` or use the container. `EXMBO_SERVER_MANAGED=1` (set by a launcher that already
runs the server) makes `run.sh` and `tools/gvnet-start.sh` skip the local start entirely.
Containers are codes-only, so run `run.sh` natively for LAN play. For a port-published, proxied or
container server use `EXMBO_ALL_PEERS_INTERNET=1` plus `EXMBO_ROOM_CODES_FILE` (0600,
preferred) or `EXMBO_GENERATE_ROOM_CODE=1` with `EXMBO_ROOM_CODE_OUT` (a new 0600 file);
`EXMBO_ROOM_CODE` is also accepted but appears in `ps`.

### Container

**Containers are codes-only.** A detected container treats every peer as INTERNET, with no
opt-out: pasta/slirp/bridge NAT and published ports rewrite source addresses, so no heuristic can
prove a peer is local. **Run LAN play natively** (the launcher's normal Host mode), not in this
container.

Generate a code into a mounted directory (the code is never printed or logged):

```sh
podman build -f Containerfile.server -t gvnet-server .
podman run -d --name gvnet-server -p 31333:31333/tcp -p 31334:31334/udp \
  -v "$PWD/gvnet-data:/data:Z" \
  -e GVNET_STATUS_TOKEN="$TOKEN" -e GVNET_PASSWORD="$PW" \
  gvnet-server --all-peers-internet \
    --generate-room-code --room-code-out /data/room-code
cat gvnet-data/room-code        # mode 0600, created with O_EXCL; keep it secret
```

`--generate-room-code` writes exactly one fresh 80-bit code to a new file (`O_EXCL|O_NOFOLLOW`,
mode 0600) and prints only that path. It refuses to overwrite an existing file. The container log
contains the path, never the code. If you do not mount `--room-code-out`, the default is
`<data-dir>/gvnet/room-code` inside the container (for uid 10001,
`~/.local/share/gvnet/room-code`), which you would have to copy out; mounting a directory is
simpler.

Alternatively mount a 0600 codes file (`--room-codes-file`); it must be a regular file owned by
the server uid with no group/other permission bits, and symlinks/FIFOs are refused. A loose file
is refused with an error that names `chmod 600 <path>`. `--room-code CODE` also works but is
visible in `ps`, so it is the least preferred form.

With a code, a guest joins by entering it; empty, short, weak and unregistered tokens are refused.
The server keeps only keyed fingerprints. Never publish UDP 31337 (LAN discovery) on the internet.

**Any local forwarder defeats source classification.** A reverse proxy, nginx stream, socat,
stunnel, SSH `-R`, WSL `portproxy`, or router/firewall source-NAT makes every remote peer look
LOCAL (loopback or the proxy address). The server cannot distinguish that from a real LAN peer, so
it prints the startup notice for **every** bind, including `127.0.0.1` (the usual SSH `-R`,
stunnel and socat target). Use `--all-peers-internet` for any of those deployments.

**Detection is best effort.** The server looks for `/.dockerenv`, `/run/.containerenv`,
`/run/systemd/container`, `container=` in `/proc/1/environ`, `KUBERNETES_SERVICE_HOST` and
`/var/run/secrets/kubernetes.io`, `/dev/.lxc` or `/dev/lxd`, WSL (`microsoft`/`WSL` in
`/proc/sys/kernel/osrelease`, `/run/WSL`), and cgroup v1/v2 markers (`docker`, `libpod`,
`kubepods`, `containerd`, `lxc`, `machine-`, `nspawn`). A runtime that hides every marker can be
missed; that is another reason `--all-peers-internet` is recommended for anything forwarded.

The image is multi-stage Fedora 45, runs as uid 10001, and health-checks `/healthz` with
`curl-minimal`. Podman's default OCI image format drops the `HEALTHCHECK` instruction (a warning);
build with `podman build --format docker ...` to keep it, or pass `--health-cmd` to `podman run`.
LAN discovery is **off** in the image; append `--announce` only for a trusted LAN. The container's
status bind is `0.0.0.0`; without `--status-token` it only reports aggregate counts. Secrets should
be passed in the environment (`-e GVNET_STATUS_TOKEN`, `-e GVNET_PASSWORD`) or from a mounted 0600
file with `--status-token-file`/`--password-file`, not in the command line.

### systemd user unit

```sh
install -D -m 755 tools/gvnet-server/out/gvnet-server ~/.local/bin/mbnet-server
cp tools/gvnet-server/mbnet-server.service ~/.config/systemd/user/
printf 'GVNET_PASSWORD=%s\nGVNET_STATUS_TOKEN=%s\n' "$PW" "$TOKEN" \
  > ~/.config/mbnet-server.env && chmod 600 ~/.config/mbnet-server.env
systemctl --user daemon-reload
systemctl --user enable --now mbnet-server
loginctl enable-linger                       # survive logout
journalctl --user -u mbnet-server -f
```

The unit has no `--announce` (safe for an internet host; add it only for a trusted LAN) and uses
`--status-trust-loopback` because its status port is loopback-only. Secrets live in
`~/.config/mbnet-server.env`, not in `ExecStart`. The installed name is `mbnet-server`, which keeps
it distinct from a GUNDAM VERSUS port's `gvnet-server`.
`tools/gvnet-server/mbserver [start|stop|restart|toggle|status|log|follow]` is the shell-friendly
wrapper for a home server (binary in `~/mbnet-server/`, log in `~/mbnet-server/mbnet.log`,
`MBNET_ARGS` for extra flags; `MBNET_PASSWORD`/`MBNET_STATUS_TOKEN` are exported as the GVNET
environment variables, never argv). For a proxied/public server set `MBNET_ALL_PEERS_INTERNET=1`
and either `MBNET_ROOM_CODES_FILE` (0600) or `MBNET_GENERATE_ROOM_CODE=1` with
`MBNET_ROOM_CODE_OUT` (a new 0600 file; `mbnet.log` records only its path, never the code). LAN
discovery follows the documented default: it is off unless `MBNET_ANNOUNCE=1` is set.

## Security and privacy

- **LAN and internet peers are separated at accept time.** A source is LOCAL when it is loopback
  (`127/8`, `::1`), link-local (`169.254/16`, `fe80::/10`), RFC1918 (`10/8`, `172.16/12`,
  `192.168/16`) or ULA (`fc00::/7`), an IPv4-mapped form of those, inside a subnet of one of the
  host's own interfaces, on-link, or routed through a VPN-class interface. The interface list is
  refreshed every 30 s, and again (rate-limited to 5 s) when a source is not recognized.
- **Route rule:** VPN interfaces are usually `/32`/`/128` host routes (Tailscale, ZeroTier,
  WireGuard, `utun*`, TAP/TUN, and the Windows adapter descriptions), so interface subnets alone
  miss their peers. The server asks the OS for the best route to the source, honours policy
  routing (Linux netlink `RTM_GETROUTE`, Windows `GetBestRoute2`, macOS route socket), and
  accepts a route through a VPN interface or an on-link route only when it is more specific than
  `/1`. Linux also checks the matched route's table for a covering `<= /1` route through the
  same interface, because `RTM_GETROUTE` echoes the requested host length rather than the
  matched prefix. Lookups are cached for 30 s in a bounded table, rate-limited, and fail closed
  to INTERNET.
- **Tailscale exit nodes / full-tunnel VPNs:** a `0.0.0.0/0` or `::/0` route via the VPN is not
  local, so exit-node internet traffic stays INTERNET; a tailnet peer's `/32` route is LOCAL.
  Everything else is INTERNET.
- **Public on-link subnets are not LANs.** An interface subnet or an on-link route is LOCAL only
  when the interface's own address **inside that same route prefix** is private/ULA/link-local, or
  the interface is VPN-class. A private alias on the same NIC does not re-trust a public `/24`; a
  VPS/ISP-facing public `/24` does not make its neighbours LOCAL.
- **Containers fail closed (best effort).** `/.dockerenv`, `/run/.containerenv`,
  `/run/systemd/container`, `container=` in `/proc/1/environ`, the Kubernetes service-account
  environment/directory, LXC (`/dev/.lxc`, `/dev/lxd`), WSL (`microsoft`/`WSL` osrelease,
  `/run/WSL`) and cgroup v1/v2 markers (`docker`, `libpod`, `kubepods`, `containerd`, `lxc`,
  `machine-`, `nspawn`) are detected. A detected container makes every peer INTERNET, with no
  opt-out (containers are codes-only); run the server natively for LAN play. A runtime that hides
  every marker can be missed; use `--all-peers-internet` for anything forwarded instead of
  depending on detection.
- **Proxies/NAT are not detectable from the peer address.** A reverse proxy, nginx stream, socat,
  stunnel, SSH `-R`, WSL `portproxy` or source-NAT makes remote peers look LOCAL. The startup
  notice is printed for every bind, including loopback; use `--all-peers-internet` in those
  deployments.
- **Unauthenticated slots are capped per source** (`--max-unauth-per-ip 2`, IPv6 aggregated to
  `/64`) as well as globally, so a few addresses cannot fill `--max-unauth 32`. Connection rate
  and code back-off use the same per-source key. The accept-bucket table is hard-capped with LRU
  eviction.
- **LOCAL peers keep the legacy contract:** no token means the public class, a short token is a
  label only (it no longer scopes anything), and LAN discovery is unchanged.
- **INTERNET peers must present a registered room code.** A strong code is 16 base32 characters
  (80 bits) from the OS CSPRNG, normally grouped `XXXX-XXXX-XXXX-XXXX`. The host's LOCAL game
  registers the code by signing in with it; the server keeps only a keyed HMAC-SHA-256
  fingerprint, never the plaintext, and never logs it. Internet clients with no code, a weak
  code, an unregistered code, or the wrong server password get the same error and the connection
  is closed before any room, member or address state is read or allocated. There is no flag that
  re-enables open internet entry; `GVNET_TEST` builds may override this only for the test suite.
  This is the code's only job: it does not scope rooms, names, user info, friends or UDP bindings.
- **Failed internet codes back off per source address:** 1 s, 2 s, 4 s, ... capped at 5 minutes,
  with a bounded table that is pruned; a successful sign-in clears the entry.
- `--password`/`GVNET_PASSWORD` is still useful as a second factor and for the legacy LOCAL path,
  but it is not what keeps internet peers out; the registered room code is.
- **/status detail** requires `Authorization: Bearer TOKEN` (`--status-token` or
  `GVNET_STATUS_TOKEN`). Without a token, even a loopback client gets aggregate counts only; a
  direct loopback client can be trusted with `--status-trust-loopback` (never behind a reverse
  proxy, where every request looks like loopback). `?detail=0` always asks for counts.
- `/status` never contains lobby codes or player IP addresses. `/join` only contains the code from
  its URL; the `server=` target comes only from `--public-url`, never the `Host` header.
- Room codes are admission credentials for INTERNET peers and labels for LOCAL peers. They do not
  partition anything: every signed-in client of a server shares one room list, one name/UDP
  namespace and one friend-status stream, whatever code (or none) it used. Signaling addresses are
  only given to members of the same room. Names are shared by every client of the same game title
  on the server, so a second sign-in with the same npid replaces the earlier session (see "Two
  instances on one PC"); another game title keeps its own names.
- **Resource limits:** every socket is non-blocking and output is queued (a client above 1 MiB
  pending is dropped, never blocking the loop); one namespace means the name/attribute tables evict
  globally oldest-first, so a single client can churn them — accepted: the account id is derived
  from the name and attributes can be re-published, no room or match state is lost, and the
  per-source connection/command limits bound the rate. Packets are capped at 256 KiB, room messages at
  16 KiB, one attribute at 64 KiB, user-info entry/global attribute bytes at
  256 KiB/32 MiB (oldest entry evicted first; the name and attribute tables cap at 4096/1024
  entries), room attribute bytes at 128 KiB, and large replies are preflighted
  against one 256 KiB frame; game connections are capped (`--max-clients 256`,
  `--max-clients-per-ip 8`), concurrent unauthenticated connections are capped
  (`--max-unauth 32`, `--max-unauth-per-ip 2` per source, IPv6 `/64`), a new connection from one
  address is rate-limited
  (`--conn-rate 60`/min, `--conn-burst 20`), one connection is limited to
  `--cmd-rate 600` commands/s (`--cmd-burst 1200`), and an unauthenticated socket must sign in
  within `--login-timeout` seconds (default 10, measured from accept and not reset by partial
  frames); authenticated sockets idle out after `--idle-timeout` (default 1800 s; 0 = never).
  HTTP has 64 connections, 8 KiB requests and a 5 s deadline. The P2P transport bounds each internal channel at 341 packets/2 MiB (1024
  packets/8 MiB aggregate) and evicts only within the flooding channel; game virtual sockets are
  1024 packets/8 MiB each, 32 MiB across all sockets, with at most 256 sockets. Overflow drops the
  oldest packet.
- **STUN/UDP** endpoints are only accepted for a signed-in npid from the same source IP as its TCP
  connection, expire after 120 s and are capped at 1024 entries. Logging is rate-limited. A valid
  UDP matching ping counts as activity for `--idle-timeout` (the game pings every 5 s and sends no
  TCP keepalive). `--stun-any-source` / `GVNET_STUN_ANY_SOURCE=1` accepts the **first** endpoint
  from a different source IP (dual-stack, CGNAT, multi-homed); later source changes wait for the
  120 s TTL. Off by default: strict binding is what prevents endpoint hijacking.
- **Two instances on one PC** need distinct player names/NPIDs. The server follows the game's
  protocol: a second login with the same npid in the same game title replaces the first and takes
  its room over (`signs in again from ...: the earlier connection is closed`). The room code is not
  part of that decision any more: names are one namespace per server and title, so two instances
  with the same npid now replace each other whatever code they use. A name only re-claims its room
  seat when the new connection presents the previous session's resume token, otherwise the seat is
  given up. This is the accepted cost of one namespace: any signed-in player of a title who knows
  another player's npid can end that session (the victim can sign in again); separate servers keep
  namespaces apart. The server log names the case.
- **LAN discovery** is off by default (`--announce` is opt-in; the container, unit and
  `run.sh --server` do not enable it). It answers only private/link-local/loopback/CGNAT
  (`100.64/10`) sources, at most one reply per source per 2 s and ten per second overall, so it is
  not a public UDP reflector. It carries only the server name, its addresses, ports and counts.
- **Secrets:** prefer `GVNET_PASSWORD`/`GVNET_STATUS_TOKEN` or `--password-file`/
  `--status-token-file` (0600). A loose file is refused; the error names the one-line fix,
  `chmod 600 <path>`. `--password`/`--status-token` in argv are visible to local users via `ps`
  and the systemd journal. Passwords and tokens are compared in constant time. On native Windows
  the rule is the owner-only DACL (one-line fix:
  `icacls "C:\path" /inheritance:r /grant:r "%USERNAME%":F`); under Wine/Proton on Linux the server also
  sets and verifies Unix mode `0600` on the same handle; old group-readable `0750` files are
  tightened and world-readable files are refused.
- `--status-file` is written mode 0600 with an unpredictable temp name and atomic rename; it
  contains the same detail as a token-protected `/status`, so protect the directory too.
- Logs contain attacker-supplied names; control characters are rejected in npid/title. Still,
  inspect logs rather than copying them into HTML.

### Launcher Host-mode contract (not implemented in the reviewed UI files)

The launcher is the code holder. When Host starts the local server and game it should:

1. Generate 10 random bytes from the OS CSPRNG and encode them as 16 base32 characters
   (`A-Z2-7`, 80 bits), grouped `XXXX-XXXX-XXXX-XXXX` for display. The server-side helper is
   `GenerateRoomCode()` in `gvnet_server.cpp`; the launcher may implement the same encoding.
2. Pass the grouped code as the local game's sign-in token (`EXMBO_SHADNET_TOKEN`/the
   launcher's room-code field) so the LOCAL sign-in registers it. Do not write it to logs,
   settings exports or bug reports.
3. Display the code for the host to share. Internet players type it into Join; LOCAL players may
   still use an empty code or a short LAN label.
4. Treat the code as a secret: rotating it means signing the local host in again with a new code
   (or restarting the server and re-registering). The registry is in memory only, so after a
   server restart the host must sign in again before internet peers can join.

## Testing a server without the game

`tools/shadnet-ping.c` speaks the login/context/room commands from plain C (no protobuf library):

```sh
cc -O2 -o /tmp/shadnet-ping tools/shadnet-ping.c
/tmp/shadnet-ping 127.0.0.1 31333 Alice local                    # login
/tmp/shadnet-ping 127.0.0.1 31333 Alice local --token AAA-111 --create --hold 10 &
/tmp/shadnet-ping 127.0.0.1 31333 Bob   local --token aaa111 --search   # 1 room
/tmp/shadnet-ping 127.0.0.1 31333 Carol local --token BBB-222 --search  # 0 rooms
/tmp/shadnet-ping 127.0.0.1 31333 Bob   local --token aaa111 --join 1   # NoError
/tmp/shadnet-ping 127.0.0.1 31333 Carol local --token BBB-222 --join 1  # RoomMissing (14)
curl -s http://127.0.0.1:31336/status
```

## Interface specification (for the launcher)

### `GET /status` (and `--status-file`)

`Content-Type: application/json`, `Cache-Control: no-store`. Full detail (bearer token, or a
direct loopback peer with `--status-trust-loopback`; `?detail` not `0`):

```json
{
  "name": "Player1",
  "protocol": 1,
  "version": "gvnet-server 3",
  "started_unix": 1764600000,
  "bind": "0.0.0.0",
  "tcp_port": 31333,
  "udp_port": 31334,
  "udp_bound": true,
  "upnp": "mapped",
  "upnp_retry_in": 0,
  "lobbies": 2,
  "one_room_list": true,
  "totals": {"players": 2, "rooms": 1},
  "public_ip": "93.184.216.34",
  "public_ip_source": "upnp",
  "wan": "public",
  "players": [
    {"npid": "Alice", "title": "CUSA18683", "room_id": 1, "lobby_set": true}
  ],
  "rooms": [
    {"room_id": 1, "title": "CUSA18683", "world": 1, "owner": "Alice",
     "cur": 2, "max": 2, "lobby_set": true}
  ]
}
```

- `one_room_list` is always `true`: every client of this server shares one room list, whatever
  code it signed in with (see "Room codes" above). `lobbies` is the number of distinct sign-in
  code classes in use (no code counts as one); `lobby_set` says whether a player/room signed in
  with a non-public code. Both are operator information only — they no longer partition anything,
  and codes are never exposed.
- With `?detail=0`, or when no bearer token is configured and `--status-trust-loopback` is not
  set, the `players` and `rooms` arrays are omitted; everything else is the same. If a token is
  configured, requests without it get `401` (not aggregates). The decision uses the
  **peer address** of the HTTP connection, so a reverse proxy (which appears as loopback) still
  needs the token. At most 200 players and 200 rooms are listed.
- `--status-file PATH` writes the same object (full detail, plus a newline) atomically every two
  seconds via a temporary file and `rename()`.
- `upnp` is `off`, `searching`, `mapped`, `no_router` or `refused`; `upnp_retry_in` counts down to
  the next automatic retry (5 s, 15 s, 60 s, then every 5 minutes while hosting). `wan` is the
  class of the router's WAN address (`public`, `private`, `cgnat` or `unknown`) and
  `public_ip_source` is `argument`, `upnp` or empty. `public_ip` is empty when the source is not
  currently usable (a failed or private refresh clears it). The launcher uses these three to tell
  a router/UPnP failure from carrier-grade NAT without seeing the address itself.
- `GET /healthz` is always unauthenticated and returns `200` with `ok`.
- `GET /status` with `--status-token` requires `Authorization: Bearer TOKEN`; otherwise `401`.
- Unknown paths are `404`; anything but `GET` is `405`; requests over 8 KiB are `431`.

### LAN discovery line

UDP, port 31337 by default, one datagram per line:

```
GVNET1 {"name":"Player1","addr":"203.0.113.20","tcp":31333,"udp":31334,
        "players":2,"rooms":1,"protocol":1,"password":false}
```

The server broadcasts it to `255.255.255.255` and to each IPv4 interface's subnet broadcast every
two seconds while `--announce` is on, and answers a unicast `GVNET1 ?` query with the same line
(`addr` is the local address that reaches the sender). `password` says whether a password is set.
No player names or addresses are included. Only queries from private (`10/8`, `172.16/12`,
`192.168/16`), link-local (`169.254/16`), loopback (`127/8`) or CGNAT (`100.64/10`, Tailscale)
sources are answered, with at most one reply per source per 2 s and ten per second overall.
Discovery is off by default; `--announce` is only for a trusted LAN.

The **unicast reply only** may also carry the host's room code:

```
GVNET1 {...,"password":false,"room_code":"ABCDEFGHJKLMNPQR"}
```

`room_code` is the ungrouped 16-character base32 code. It is added only when all of these hold:
the query came from a source the same classifier as sign-in calls LOCAL, the server was started
with `--room-codes-file` holding exactly one code, and the server is neither
`--all-peers-internet` nor running in a detected container. The periodic broadcast never carries
it, files with zero codes or two different codes omit it, and the code is never logged, returned
by `/status`, or written to the status file. This is what lets a LAN guest select the host
without typing a code. Discovery is UDP, so a spoofed LOCAL source makes the server send the
reply to that spoofed address, not to the sender; the reply is always sent only to the packet
source. **Queries are answered only from a unicast source.** Before any reply is built or sent,
the server drops a source that is an interface or subnet broadcast address (including
`255.255.255.255` and `127.255.255.255`), a local subnet's network address, `0.0.0.0`,
multicast, or port 0; a spoofed subnet broadcast can therefore not turn the code into a LAN
broadcast. Replies use a socket without `SO_BROADCAST`; only the separate periodic-announce
socket enables broadcast, so the kernel also refuses a broadcast destination as defence in
depth. Announcements therefore originate from an ephemeral UDP source port; query replies come
from the discovery port and go to the query's source port. On-LAN source spoofing is possible but
the LAN/VPN is trusted by definition here; off-LAN sources are still filtered out before a reply
is built.

### Room codes

Normalize as the server does: remove `-`, spaces and tabs/CR/LF, then upper-case ASCII; only
`[A-Z0-9]` may remain (maximum 64 characters). An empty result means "no code". Any other
character rejects the sign-in (`InvalidInput`, code 3) and `/join` returns `400`. `AH82-JD91` and
`ah82jd91` are the same code.

### URL scheme

```
exmbo://join/<NAMEDCODE>?server=<host>:<tcp-port>
```

`<NAMEDCODE>` is the normalized code (`[A-Z0-9]`). `<host>:<port>` is the `--public-url` authority
(its port, or the server's TCP port when it has none). Without `--public-url` the `?server=` part is
omitted entirely; the page then asks the player to get the address from the host. The request
`Host` header is never used. The launcher should treat the link as: use `server` for
`EXMBO_SHADNET_SERVER` and the code as `EXMBO_SHADNET_TOKEN`.

### Mode-2 address codes

For sharing a server without typing `host:port`, the launcher may encode the address itself; the
server never sees these (they are never sent as sign-in tokens):

```
A-<base32(ipv4 4 bytes || port 2 bytes big-endian)>
```

using Crockford's base32 alphabet `0123456789ABCDEFGHJKMNPQRSTVWXYZ` (case-insensitive, `O`→`0`,
`I`/`L`→`1` on input). Six bytes are 48 bits, so the value is exactly 10 characters, e.g.
`203.0.113.20:31333` → `A-SC07253TCM`. The launcher strips the `A-` prefix, decodes, and joins
the given address; a server receiving such a value as a token would treat it as an ordinary lobby
code, so implementations must not send it as one.
