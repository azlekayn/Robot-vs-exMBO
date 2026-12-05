# shadNet as the online backend

[shadNet](https://github.com/shadps4-emu/shadNet) is shadPS4's custom replacement for Sony's NP
services. This note records what it is, what the port would have to do to use it, and the state of
the work (2026-11-24).

## What shadNet is (and is not)

It is a small server, not a relay: accounts, rooms, leaderboards, and a STUN endpoint. Gameplay
traffic never goes through it — after NpMatching2 signaling the game's own UDP netcode runs
peer-to-peer, exactly as on a PS4. So a LAN server is enough for a LAN session; over the internet
the peers' own hole punching and relay logic decide, not the server.

| Port | What |
| --- | --- |
| TCP 31313 | game protocol: login, accounts, friends, NpMatching2 rooms, score, TUS |
| UDP 31314 | STUN: records each client's external UDP endpoint (`Matching2Enabled=true`) |
| TCP 31315 | Web API (game custom data, invitations, profiles) |
| TCP 31350 | admin API (accounts, worlds, client-version rules) |

Protocol: 15-byte header (type u8, command u16 LE, size u32 LE, packet id u64 LE), then a payload;
protobuf3 for accounts and most commands, each message preceded by its length as u32 LE. The server
ships `documentation/{protocol,matching,signaling}.md` — complete enough to implement a client.

## Where the port stands

`src/runtime_exvs.c` answers 51 `sceNp*` imports offline (matching2, score, TUS, WebAPI, signaling,
toolkit). Sign-in is faked: the game is told it is signed in, so its online menus appear, but every
matchmaking call fails and no traffic leaves the machine.

The client side is the whole job. shadPS4 implements it in C++:

| Part | Size | Needed for MBON online |
| --- | --- | --- |
| `np_manager` (sign-in, account, WebAPI session) | ~57 KB | yes |
| `np_matching2` (guest API: contexts, rooms, room data, events) | ~250 KB | yes |
| `np_signaling` (UDP transport, STUN ping, peer state) | ~90 KB | yes |
| `np_score` (leaderboards) | ~115 KB | no (offline answers are fine) |
| `np_tus` (stored player data) | ~280 KB | no |
| `np_handler` (WebAPI routes) | ~160 KB | partly |

## Verified so far (M0)

- shadNet builds from source in a container (`Containerfile.shadnet`, Fedora 42, Qt 6.10 — Ubuntu
  24.04's Qt 6.4 is too old for its `QHttpServer` use), runs on 31313/31315, and answered the
  sample client's `register` with "Account created successfully".
- `tools/shadnet-ping.c` (plain C, no protobuf library) speaks the handshake, logs in, prints the
  `user_id` and avatar the reply carries, and reports `LoginInvalidPassword` for a wrong password.

Run the server locally:

```sh
podman build -q -t localhost/shadnet-build:fedora42 -f Containerfile.shadnet shadNet checkout
podman run --rm --network=host -v shadNet checkout:/src -w /src localhost/shadnet-build:fedora42 \
    bash -lc 'cmake -S . -G Ninja -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build --parallel'
# then, from the build folder: cp worlds.cfg scoreboards.cfg . && ./shadnet
# shadnet.cfg: Host=0.0.0.0 for a LAN, Matching2Enabled=true for matchmaking + STUN
```

## Plan

- **M1 — real sign-in.** A `src/runtime_np.c` that opens the shadNet session (protocol from
  `tools/shadnet-ping.c`), and `sceNpManager*` reporting the server's account id, online id and
  avatar; the offline fake stays as the fallback when `EXMBO_SHADNET` is unset. `sceNpWebApi*`
  needs the HTTP side of `np_handler` (title-level data is small).
- **M2 — matching2 + signaling.** Either vendor shadPS4's `np_matching2`/`np_signaling` into a
  `libsanctuarynp.so` (needs shims for its `core/` dependencies: user manager, kernel threads, TLS,
  logging, guest-memory access) or reimplement the guest API in C on top of the documented
  commands. The bulk of the work is the guest semantics (room data bitmaps, async operation and
  event bookkeeping), not the wire protocol.
- **M3 — score and TUS** only if rankings matter; the offline answers keep the game happy today.

## Risks

- Upstream's compatibility note for this title reads "ShadNet login stuck", so MBON is not proven
  against shadNet even in shadPS4: the port would be the first client that gets it working.
- NAT traversal over the internet is the game's own netcode plus the STUN endpoint; a LAN session
  (two Decks on one router) is the realistic first target.
- `libSceNpToolkit2.prx` is linked by this game; its session API is a separate layer from
  NpMatching2 and would need its own mapping onto the same rooms.
