# Online network / PSN module

MAXIBOOST ON's online modes (PSN sign-in, NpMatching2 rooms, signaling and the peer-to-peer
game connection) run through a separate library, `gpu/libexmbonet.so`, built from
`gpu/bbnet/`. Offline the port never loads it: if the library is missing, the loader prints
`Online: the online module is not available (...): offline play` and the game behaves exactly
as before (LAN play through `runtime_net.c`, the offline NP/HTTP stubs in the C runtime).

## Origin

Vendored from **MaxiboostPort** (`gpu/bbnet`), the sibling of this port that uses `BB_`/`bbport`
naming where this port uses `EXMBO_` (formerly `SANCTUARY_`). MaxiboostPort in turn carries the
network and NP libraries of **shadp2p**, a shadPS4 fork by Wozzardman, plus the **shadNet**
client (`shadps4/shadnet`). All of it is GPL-2.0-or-later, the same license as this repository.
The C interface (`gpu/bbnet/bbnet.h`) keeps MaxiboostPort's ABI; only its names changed to
`exmbonet_init` / `exmbonet_resolve` / `SanctuaryNetHost`.

`gpu/third_party/httplib` (cpp-httplib, MIT) is vendored from the reference tree because the
network library's HTTP implementation needs it.

## Architecture

```
src/probe.c  --app0 --> runtime_net_configure(app0, TITLE_ID, TITLE, APP_VER)
                              |
src/runtime.c  runtime_resolve(nid)
      |  EXMBO_ONLINE=1 first
      v
src/runtime_net_online.c  runtime_net_online_resolve
      |  dlopen("$exe_dir/gpu/libexmbonet.so", RTLD_NOW|RTLD_LOCAL)
      |  exmbonet_init(SanctuaryNetHost{app0, serial, title, app_ver,
      |                                     runtime_thread_spawn, runtime_thread_join_spawned})
      v
gpu/libexmbonet.so  (gpu/bbnet)
   net/netctl/epoll/sockets, HTTP/SSL, np_manager, np_auth, np_matching2,
   np_signaling, np_score, np_tus, np_web_api(2), shadNet protobuf client
      |
      v
gvnet-server (gpu/bbnet/server/gvnet_server.cpp): TCP 31333 (UDP 31334) matchmaking server
```

- The module only answers imports whose symbol names start with `sceNet`, `sceNp`, `sceHttp`
  or `sceSsl`. `sceNpTrophy`, `sceNpCommerce` and `sceNpProfileDialog` stay in the C runtime.
- When the module is loaded it wins over `runtime_np.c` (the local LAN PSN account).
- The library is compiled with hidden visibility, `-Bsymbolic`, `--exclude-libs,ALL` and a
  version script (`gpu/bbnet/exmbonet.map`): it exports only `exmbonet_init` and
  `exmbonet_resolve`. It links `libexmbogpu.so` for shadPS4's common code.
- NP threads call back into the game, so the module creates real guest threads through the
  host callbacks (`runtime_thread_spawn` / `runtime_thread_join_spawned` in
  `src/runtime_thread.c`).

## Environment variables

| Variable | Default | Meaning |
| --- | --- | --- |
| `EXMBO_ONLINE` | unset | `1` loads the online module and prefers it over LAN/offline imports |
| `EXMBO_ONLINE_MODE` | unset | `local`, `host` or `join`; `run.sh` starts `gvnet-server` for the first two |
| `EXMBO_NET_MODULE` | `<exe>/gpu/libexmbonet.so` | module path override |
| `EXMBO_SHADNET_SERVER` | `127.0.0.1:31333` | shadNet matching server (`host:port`) |
| `EXMBO_SHADNET_NPID` | `$USER` (tools) / empty (module) | player's online ID |
| `EXMBO_SHADNET_PASSWORD` | `local` (tools) | sign-in password; `gvnet-server --password` must match it when set |
| `EXMBO_SHADNET_TOKEN` | empty | sign-in token. It admits an INTERNET client to the server (a 16-character base32 code registered by the local host signing in with it) and is a label for LOCAL peers; it does not split the room list (`""` = no code) |
| `EXMBO_SHADNET_WEBAPI` | unset | WebAPI base URL; `gvnet-server` has no WebAPI, so leave it unset unless another server serves one |
| `EXMBO_UPNP` | on unless `0` | Host `gvnet-server` UPnP port mapping only. The launcher passes the saved toggle; `EXMBO_UPNP=0` or `SANCTUARY_UPNP=0` always wins. |
| `EXMBO_GAME_UPNP` | `0` | Disabled by design: the game module's UPnP client is permanently off and is never a mapper. `run.py` forces `EXMBO_GAME_UPNP=0` and drops any `SANCTUARY_GAME_UPNP` for every launch path, so a joiner maps nothing and there is no opt-in. `UpnpMap` in `gvnet-server` is the only UPnP mapper. |
| `EXMBO_GAME_ENV` | `<repo>/data/maxiboost_env.json` | the game's service configuration answered by the module |
| `EXMBO_GAME_ENV_TSS_SLOT` | `1` | title-storage slot holding that configuration |
| `EXMBO_GAME_SERVICE_HOST` | publisher's service | host answered locally when online |
| `EXMBO_HTTP_INTERNET` | unset | `1` lets HTTP reach arbitrary internet hosts |
| `EXMBO_CLIENT_VERSION` | module default | client version sent to the server |
| `EXMBO_NP_COUNTRY` | `us` | PSN account country |
| `EXMBO_NP_LANGUAGE` | `en` | PSN account language |
| `EXMBO_TUS_DIR` | `<EXMBO_GPU_USER_DIR>/tus` | title user storage files |
| `EXMBO_PRESENCE_DIR` | unset | Discord Rich Presence cooperative file |
| `EXMBO_USER_NAME` | `Player` | local user name |
| `EXMBO_GPU_USER_DIR` | set by the GPU library | save/user root (mapped from `BB_GPU_USER_DIR`) |
| `EXMBO_P2P_BIND` | unset (all interfaces) | dotted-decimal IPv4 address the P2P UDP transport binds; `127.0.0.1` keeps an instance loopback-only |
| `EXMBO_P2P_RELAY` | on unless `0` | destination-granted one-hop peer relay: a member whose direct matching2 handshake does not complete is carried through the member with the best links to both ends (the host when it is that member). `0` turns the relay and its link reports off. |
| `EXMBO_TEST_NET` | `OFF` | build-time only: `EXMBO_TEST_NET=1 bash build.sh` compiles the test-only `EXMBO_P2P_RELAY_DROP_PAIRS` hook into the module. Release builds do not contain it. |

`SHADPS4_P2P_PORT`, `SHADPS4_HTTP_HOST_OVERRIDES_JSON` and `GVNET_WORLDS` keep their original
names. `EXMBO_GVNET_NAME` (host name shown by LAN discovery), `EXMBO_GVNET_STATUS_PORT`
(default 31336, loopback only) and `EXMBO_GVNET_LOG` are read by `tools/gvnet-start.sh` and
`tools/online.sh`. `GVNET_PASSWORD` and `GVNET_STATUS_TOKEN` are read by `gvnet-server` itself (so
the launcher can pass secrets without putting them in argv); `EXMBO_SERVER_MANAGED=1` tells
`run.sh`, `AppRun` and `gvnet-start.sh` that a launcher already started the server.

## Dependencies

Fedora 45 package names (the build container installs these):

```
protobuf-devel protobuf-compiler json-devel miniupnpc-devel openssl-devel zlib-ng-compat-devel
```

Nix (`shell.nix`): `protobuf nlohmann_json openssl zlib miniupnpc`.

The module and `gvnet-server` are optional. `gpu/CMakeLists.txt` enables them only when
protobuf, nlohmann_json, OpenSSL, zlib and miniupnpc are found (`-DEXMBO_NET=OFF` disables
them explicitly). `build.sh` builds them after `exmbogpu` when the targets exist; if they are missing or fail
it prints one line (`Online module not built: <reason>; online play unavailable`) and the offline
port still builds.

On this machine the host lacks the development packages, so `build.sh` runs the whole build in
the podman image defined by `Containerfile.build` (`build-container.sh` rebuilds the image when
that file changes). The container writes `out/gpu/libexmbonet.so` and
`out/gpu/gvnet-server` into the shared checkout.

By default `build.sh` now routes to the portable Deck image instead
(`build-portable.sh`, `Containerfile.deck`); the `Containerfile.build` path above is the
legacy development path selected with `EXMBO_HOST_TOOLCHAIN=1`.

## Running online

In the launcher, **Game > Online play** selects Off, Host or Join. The host starts hosting and
shares **Your invite code** (the 20-character `RVX …` code); the other player chooses Join and uses
**Enter invite code**. LAN discovery needs no code. Lobby privacy is the game's own private-room or
password setting, not a second launcher password.

Two instances on one PC need distinct player names/NPIDs: the saved `player_name` setting wins over
an exported `EXMBO_PLAYER_NAME`, which wins over the hostname. A second login with the same npid on
the same server and game title replaces the first connection (the game's protocol; names are one
namespace per server and title, whatever the room code). Off is the default. Local and Host
start `gvnet-server` (`127.0.0.1` / `0.0.0.0`) from `run.sh`'s
game branch, so the launcher re-exec path and a direct launch behave the same. Join leaves the
server to the host and pins `SHADPS4_P2P_PORT=3658`, as Host does.

### Several instances on one PC

`tools/multi-instance.sh` starts 1–4 instances against one `gvnet-server`
(`start N`, `status`, `stop`). The online module does not use the `EXMBO_LAN_IP` loopback mode in
`src/runtime_net.c`: with `EXMBO_ONLINE=1` the `sceNet*` imports go to `libexmbonet.so`, whose P2P
transport binds one UDP socket and multiplexes every virtual socket over it. Distinguish instances
with `SHADPS4_P2P_PORT` instead (the script uses 3660, 3661, … and leaves 3658, the game's
self-check port, unused). Same machine, same address, different ports is a valid member set:
`gvnet-server` keys STUN by NPID and advertises the observed `(addr, port)`.

`EXMBO_P2P_BIND=a.b.c.d` (dotted-decimal IPv4 only) binds that transport socket to one address.
The script sets it to `127.0.0.1` by default so extra instances are loopback-only; `--lan` leaves
it unset (`0.0.0.0`) and starts `gvnet-server --bind 0.0.0.0 --announce`, with a generated password,
because a Deck then has to reach every instance.

An instance is only reachable by a Deck if the address `gvnet-server` records for it is not
loopback: `PublicAddr::ForRecipient` never rewrites a LOCAL member for a LOCAL recipient. The
script therefore points **every** desktop instance at the host's LAN address in `--lan` mode
(`EXMBO_SHADNET_SERVER=<LAN address>:31333`), so all of them are advertised as that address and told
apart by port. Pointing extras at `127.0.0.1` is fine for a desktop-only match but makes them
unreachable from the Deck.

Per-instance state: `EXMBO_USER_DIR` (saves, shader/pipeline cache, net-diag), `EXMBO_DATA_DIR`
(private `out/` copy so `game-update-*` and `mod-game-*` views never race), `EXMBO_CONFIG`,
`EXMBO_PLUGINS_DIR` (an empty directory for instances 2+, so the save-sync plugin cannot upload),
`EXMBO_PAD_INDEX` (0-based SDL gamepad index for player 1; the other pads stay out of local co-op)
and `EXMBO_INSTANCE_LABEL` (window title suffix). `EXMBO_AUDIO=none` gives an extra instance a
silent timer sink. Instance 1 keeps the normal save, plugins and shared `out/`.

### Automatic LAN discovery (launcher-side)

`Find LAN servers at launch` (`server_auto_discovery`, on by default) is independent of
`EXMBO_LAN` and of **Game > Online play**. It probes `127.0.0.1:<server_port>` at launcher start,
sends one `GVNET1 ?` query with a 1.5 s reply window only when no local server answers, and lists
the replies on the Network page. The listener uses an ephemeral port, so it hears query replies but
not `--announce` broadcasts; an explicit PLAY with an empty list sends one fresh bounded query (one
per PLAY, never per tick). Only **Local** mode may use one discovered open server for PLAY (several
ask in a chooser); Join, room code, shadNet, Host and Off are never redirected. A non-empty room code
disables automatic selection and is never sent to a discovered host; password-protected hosts need
an explicit Join. Off still discovers and lists (it never forces online play). Turning the checkbox
off closes the listener and local probe; **Find hosts** still performs one 3 s scan. Use discovery
only on a trusted LAN.

Without the launcher:

```
tools/online.sh                 # one PC: server on 127.0.0.1:31333, started if needed
tools/online.sh host            # LAN host: 0.0.0.0:31333, announced on the LAN, prints this PC's IP
tools/online.sh join 203.0.113.20   # join a host (port 31333 unless given)
run.sh --server                 # headless: only gvnet-server, 0.0.0.0 + LAN announcement
```

`tools/online.sh` sets the variables above and runs `EXMBO_NO_LAUNCHER=1 run.sh`. Both the
script and `run.sh` use `tools/gvnet-start.sh`, which reuses a server already listening and logs to
`out/gvnet-server.log`. Host mode adds `--announce` and `--name` (the launcher's LAN discovery then
finds the host without an address) and keeps the status endpoint loopback-only on 31336.
`gvnet-server` binds `127.0.0.1` by default; LAN hosting passes `--bind 0.0.0.0` explicitly. The
Deck package installs the module at `bin/gpu/libexmbonet.so` (where `runtime_net_online.c`
looks) and `gvnet-server` in `bin/`.

`gvnet-server`'s own options (status HTTP/JSON, discovery, room-code lobbies, password) and the
headless container/systemd setups are documented in `docs/online-server.md`.

## Server options

```
gvnet-server [--port 31333] [--bind 127.0.0.1] [--name NAME] [--verbose]
             [--status-port 31336|0] [--status-bind 127.0.0.1]
             [--status-token T | --status-token-file P] [--status-trust-loopback]
             [--status-file PATH] [--announce] [--discovery-port 31337]
             [--password PW | --password-file P] [--public-url URL]
             [--max-clients 256] [--max-clients-per-ip 8] [--idle-timeout 1800]
             [--max-unauth 32] [--login-timeout 10] [--conn-rate 60] [--conn-burst 20]
             [--cmd-rate 600] [--cmd-burst 1200] [--stun-any-source]
```

- `--status-port`/`--status-bind` serve `GET /healthz`, `/status` and `/join/<CODE>`. Detail needs
  a bearer token; without one only aggregate counts are returned (even on loopback) unless
  `--status-trust-loopback`. `--status-file` writes the same JSON atomically every two seconds
  (mode 0600). `GVNET_STATUS_TOKEN` is the environment alternative to `--status-token`.
- `--announce` is off by default; it broadcasts a `GVNET1 {...}` line on UDP 31337 every two
  seconds and answers `GVNET1 ?` queries from private/link-local/loopback/CGNAT sources, rate
  limited. Use it only on a trusted LAN.
- **Source classes:** at accept the server classifies the peer as LOCAL (loopback, link-local,
  RFC1918/ULA, IPv4-mapped forms, an address inside a host interface subnet, an on-link route,
  or a route through a VPN-class interface) or INTERNET. Tailscale `100.64/10` and
  `fd7a:115c:a1e0::/48` are LOCAL only through an interface subnet or a specific route, never by
  range alone. The route lookup honours policy routing (Linux netlink `RTM_GETROUTE`, Windows
  `GetBestRoute2`, macOS route socket), caches answers for 30 s in a bounded table, rate-limits
  lookups, and fails closed. A VPN default `/0` or `/1` route (Tailscale exit node, full-tunnel
  VPN) is INTERNET; a tailnet `/32`/`/128` host route is LOCAL. A public on-link subnet is not
  LOCAL unless the interface address **inside that same route prefix** is private/ULA/link-local
  or the interface is VPN-class; a private alias elsewhere on the NIC does not re-trust it.
- **Containers (best effort, codes-only):** `/.dockerenv`, `/run/.containerenv`,
  `/run/systemd/container`, `container=` in `/proc/1/environ`, the Kubernetes service-account
  environment/directory, LXC, WSL and cgroup v1/v2 markers are detected. A detected container
  makes every peer INTERNET with no opt-out; run the server natively for LAN play. A runtime that
  hides every marker can be missed, so `--all-peers-internet` remains the safe choice for
  anything forwarded.
- **Proxies/NAT:** a reverse proxy, nginx stream, socat, stunnel, SSH `-R`, WSL `portproxy` or
  source-NAT makes peers look LOCAL and cannot be detected from the peer address. The startup
  notice is printed for every bind, including loopback. Use `--all-peers-internet` in those
  deployments (and for `-p` containers); it requires a registered code for every peer.
- **Startup registration:** `--room-codes-file PATH` (0600 regular file owned by the server uid,
  preferred) and `--generate-room-code --room-code-out PATH` (new 0600 file, O_EXCL/O_NOFOLLOW;
  prints only the path) register fingerprints before any client connects, so a container or
  proxied server is usable without a LOCAL client. A loose Linux file is refused and the error
  names `chmod 600 <path>`; on native Windows the rule is the owner-only DACL instead
  (`icacls "C:\path" /inheritance:r /grant:r "%USERNAME%":F`), while Wine/Proton on Linux applies
  and verifies Unix `0600` on the same handle. Group/other write and world access are refused;
  only group-read `0640`/`0750` is tightened. `--room-code CODE` works but is visible in `ps`.
  Supplied and generated codes are never logged.
- **Per-source limits:** unauthenticated slots are capped per source
  (`--max-unauth-per-ip`, default 2; IPv6 aggregated to `/64`) as well as globally; connection
  rate and code back-off use the same `/64` key. The accept-bucket map is hard-capped with LRU
  eviction.
- **Sign-in token:** it admits an INTERNET client to the server; for LOCAL peers it is a label
  (`A-Z`/`0-9`, normalized upper case without `-`/spaces; empty = none). For INTERNET peers it must
  be a strong (>=80-bit) code
  registered by a LOCAL host signing in with it or at startup (`--room-code`/
  `--room-codes-file`/`--generate-room-code`). The server stores only a keyed
  HMAC-SHA-256 fingerprint, never the plaintext, and compares in constant time. A missing, weak
  or unknown code gets the same error as a bad code, and the connection is closed before any room,
  member or address data is read or created. Failed codes back off per source
  address (1 s, 2 s, 4 s ... capped at 5 minutes, bounded table). There is no option that
  re-enables open internet entry.
- One room list per server: rooms, room details, joining, user info and friends are server-wide,
  whatever code (or none) a client used; signaling addresses are still only given to members of the
  requester's room. `--password`/`GVNET_PASSWORD` makes the game's sign-in password mandatory (a
  second factor; it is not what blocks internet peers).
- Exposure limits are independent of the code gate: `--max-unauth 32`, `--login-timeout 10`,
  `--conn-rate 60`/min with `--conn-burst 20` per source, and `--cmd-rate 600`/s with
  `--cmd-burst 1200` per connection.
- Every socket is non-blocking with bounded output queues; packets are capped at 256 KiB, room
  messages at 16 KiB and one attribute at 64 KiB. Attributes are also bounded in aggregate:
  256 KiB per user-info entry and 32 MiB globally (oldest evicted first); 128 KiB per room; and
  every large reply is preflighted against one 256 KiB frame before serialization. The P2P transport
  bounds each internal channel at 341 packets/2 MiB (evicting only within that channel, so
  signaling cannot displace control/matching2) and all internal queues together at
  1024 packets/8 MiB. Each game virtual socket is bounded at 1024 packets/8 MiB, all game
  sockets together at 32 MiB, and at most 256 virtual sockets exist; overflow drops the oldest
  packet and is counted. The client handshake waits with `poll()` (no `FD_SETSIZE` descriptor
  limit) against one total deadline, and a rejected/exceptional queue push releases its byte
  reservation through RAII. `--max-clients`/`--max-clients-per-ip` and `--idle-timeout`
  bound connections; a valid 5 s UDP matching ping refreshes the idle timer.
  UDP endpoints require a signed-in npid from the same IP (unless `--stun-any-source`, which
  accepts the first endpoint from another source for dual-stack/CGNAT), expire after 120 s and
  are capped; the user-info and user-id tables have global entry/byte caps. `SIGTERM`/`SIGINT` close
  every socket, remove the status file and exit 0.
- UDP 31334 answers both the 4-byte `FF FF FF FF` signaling header and real shadNet's 6-byte
  `FF 83 FF FF FF FF` header, replying in the same framing.
- `EXMBO_SERVER_MANAGED=1` (launcher-managed server) makes `run.sh`, `AppRun` and
  `tools/gvnet-start.sh` skip starting one.

### Threat model

The matching server is trusted to name the room and every member endpoint. It already supplies the
addresses the game sends matching/signaling and game traffic to, so a malicious server could point
that traffic at any address it chose. The self-check rule is part of the same trust boundary: the
server can set `self_addr` to a victim and add a member at `(victim, 3658)`, which makes the
game's 60 pps self-check go to that victim. This is a low-rate, client-originated send, not a
reflection or amplification, and it is no worse than the server's existing ability to direct the
game's traffic to arbitrary member endpoints. Restricting the known-peer exception to
handshake-validated endpoints, or using only a trusted matching server, is required before exposing
the client to an untrusted server.

The one-hop relay does not widen this boundary. A relay frame is accepted only when it arrives from
a current room member endpoint and carries a source member whose known endpoint matches the header;
reserved vports (0, the internal 0xFFFF channel, and the relay marker) are rejected before anything
is delivered. The destination must have granted that exact relay for that exact pair, and the relay
must have received the destination's assignment before it forwards. A frame that already hopped, a
member claiming a relay it was not granted, and a non-member source are all dropped. Forwarded
traffic is capped per authenticated sender and globally. The relay does not authenticate the
original sender beyond the direct path's endpoint rule, so a same-IP member could forge relayed
traffic, exactly as it could forge a direct packet. Relayed payloads are not encrypted: the relay
member can read them, the same visibility the host has when traffic goes through it and a TURN
server would have.

A relayed pair's **reverse** channel is the ordered input plane's 4-byte NACK carried inside the
same relay frame (`[u16 ordinal][u16 kFlagNack]`, nothing else), and its answer is a normal framed
input message carried back through the same relay member. No new grant or assignment exists for it:
the request rides the reverse direction the two peers already granted each other for game traffic
(a relay-only pair has both directions installed), the relay forwards it one-for-one under a
separate per-pair control window, and the answer is data in the authorised direction. A body that
claims a NACK in any other shape is refused at the relay and again at the destination, and a
request for an ordinal outside the sender's 5 s history is a named miss, never a skip. A pair with
an active direct link keeps the direct NACK/retransmit path unchanged. The wire is byte-identical
to what rc13 already sends, so no compat bit is involved and a mixed rc13/rc14 pair simply keeps
rc13's behaviour (the relay-only stall) until both ends are rc14; the relay member may be either
version.

The request budget is sized for that mixed room, because it is the only place the relay version
matters and there is no version signal on the wire. A pair's relayed window is 250 frames/s and a
3-copy live stream already spends 3 x 62.5 = 188 of it, so the reverse requests are capped at
**60/s per pair** at the sender and at the relay: control can never take more than a quarter of the
pair window, on either relay version. An rc14 relay charges a request to its own window, so the
cap costs nothing there; an rc13 relay charges it to the pair's one window, where the same cap is
what keeps the live stream's frames in it (in the 8 s test scenario a 250/s request rate had 494 frames
refused by the relay, against 36 with the cap). The shared 600/s global window keeps a **200/s
control reservation**, so data - above all the answers a recovery needs - always
keeps 400/s of it however many relayed pairs recover at once. Recovery is therefore window-bound:
the channel leaves the stalled state within ~40 ms of the outage ending, which is what the 3 s
fatal deadline measures, and a hole of N ordinals then drains at about 62/s once N is above one
window's worth (measured: 2 s blackout, 125 ordinals, 2.04 s; 50 ms outage, 3 ordinals, 36 ms).

## Testing

1. Build: `bash build.sh` (on a host without the dev packages this enters the container).
   Check the module and its server, and that no runtime library is missing:

   ```
   ls -l out/gpu/libexmbonet.so out/gpu/gvnet-server
   ldd out/gpu/libexmbonet.so out/gpu/gvnet-server | grep 'not found'   # empty
   nm -D --defined-only out/gpu/libexmbonet.so                          # two entry points
   ```

2. Offline unchanged: boot with Xvfb, the lavapipe ICD and `EXMBO_TIMEOUT`, without
   `EXMBO_ONLINE`. The game must reach its menus as before, with no `Online:` line.

3. Module absent: boot with `EXMBO_ONLINE=1` but no module (e.g.
   `EXMBO_NET_MODULE=/nonexistent`). Expect
   `Online: the online module is not available (...): offline play` and the offline game.

4. Online: start the server and boot through the script; expect
   `Online: gvnet-server on 127.0.0.1:31333`, then `Online: module .../gpu/libexmbonet.so`,
   `Online: <n> network and PSN functions`, and the game's sign-in/matching log lines.
