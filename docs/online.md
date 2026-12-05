# Online play: what the game asks for, and what the port answers

The PS4 game reaches its online menus through three separate things, in this order:

1. **The title service ("cosmos")** — an HTTPS API at `https://cosmos.channel.or.jp/000000/api/`
   that the game calls before it shows any menu: sign-in with the account, then `sys/get_env`.
   Without a successful answer the game loops back to the title screen and shows
   "Server communication failed".
2. **PNP identity** (`libSceNpManager`) — who is signed in. The game polls `sceNpGetAccountIdA`.
3. **NpMatching2** (`libSceNpMatching2`, through the game's own `libSceNpToolkit2.prx`) — the room
   service the online menus use. Gameplay is peer-to-peer over `libSceNet` sockets.

`EXMBO_ONLINE=1` alone loads the online module but starts no matching server; local play and
hosting also need `EXMBO_ONLINE_MODE=local` or `host`. The launcher and `tools/online.sh` set
both.

The port answers 1 and 2 locally (`EXMBO_NP=lan`, `EXMBO_HTTP=local`): the `sys/get_env`
reply's encoding is solved and produced from a shipped JSON file (below). The game shows its
offline "Server communication failed." notice once at startup (the same notice MaxiboostPort's
README reports); OK retries and it then reaches the main menu, ONLINE BATTLE > LAN Battle, and a
LAN room. 3 is the LAN work (see "Next" below).

## The title service protocol

The **request** body is MessagePack. What the game sends for `sys/get_env` (captured byte for byte):

```
92                        array(2)
  84                      map(4)
    a7 "titleCd"  a6 "025324"
    a6 "userId"   a0 ""              (empty until signed in)
    a7 "session"  a0 ""
    a8 "platform" 01
  92 00 a0                array(2): [0, ""]
```

The **reply is not MessagePack.** MAXIBOOST ON decodes its title-service configuration with a
small cipher of its own, the one MaxiboostPort implements as `EncodeGameEnv`:

- a **12-byte header**: the first 4 bytes are a header word whose byte sum modulo 10 is the number
  of padding words that follow the text (0 in this reply, because the text itself is padded);
- the next **two 4-byte seed words** are XORed into the seed of an `xorshift128`. Reply seed `0`
  gives the game's own state `x = 0x1cd9e3f0`, `y = 0x8187ab18`, `z = 0xd0cf11e0`, `w = 0x000002fd`;
- the **JSON text**, padded with spaces to a multiple of 4 bytes;
- each 4-byte little-endian word of the padded text is **XORed with the next `xorshift128` output
  word** (`t = x ^ (x << 11); x = y; y = z; z = w; w ^= (w >> 19) ^ t ^ (t >> 8)`, then XOR with
  `w`).

The port ships the JSON MaxiboostPort uses for 1.15, `data/maxiboost_env.json` (GPL-2.0, same
license as this repository), and encodes it per request: 12 + 78,896 = **78,908 bytes**, answered
200 with a `Content-Length` response header. On CUSA18758 1.15 the game reads all 78,908 bytes
(`HTTP: response body read (78908 bytes)`) and shows its offline "Server communication failed."
notice once; pressing OK retries the request and the game proceeds to the main menu (verified: the
ONLINE BATTLE list and a LAN room). The notice is the game's own offline sign-in result, the same
one MaxiboostPort's README reports, not a `get_env` decode failure. A two-machine LAN match is
still not verified. `EXMBO_GAME_ENV` names another JSON file; otherwise
`<port>/data/maxiboost_env.json` is tried, then `./data/maxiboost_env.json`. The JSON is not
modified by the port.

The retry reaches the main menu without another `sceHttp` request; the `sceNp` trace around it
shows `sceNpGetAccountIdA`, `sceNpAuthGetAuthorizationCodeA` and `sceNpSetContentRestriction`, which
`src/runtime_np.c` already answers for the local account.

### PSN title storage (TSS)

MAXIBOOST ON also reads its configuration from a PSN title-storage slot after signing in.
`src/runtime_np.c` answers that path in LAN mode the way MaxiboostPort's `np_tus.cpp` does:
`sceNpTssCreateNpTitleCtxA`, `sceNpTusCreateRequest`, `sceNpTssGetData`/`GetDataAsync` and
`sceNpTusPollAsync`/`WaitAsync`/`DeleteRequest`. Slot `EXMBO_GAME_ENV_TSS_SLOT` (default
`-1`, disabled; MBON's launch paths set `1`) copies the same encoded blob (respecting `dataSize`,
`offset` and `last`) and fills
`OrbisNpTssDataStatus` exactly: RTC-tick `modified` (or 0 for an empty slot), `Ok`/`Partial`, and
`contentLength`. Other slots answer empty (0 bytes, `Ok`, `contentLength` 0). The LAN flow observed
here did not call TSS before the main menu, so that path is implemented to the reference but not
exercised by this run.

Older experiments assumed a MessagePack reply (a map with `session`/`date`, `result` as an int, as
`"SUCCESS"`, wrapped in the `[map, [0, ""]]` envelope, the request echoed back) and were all
rejected. They remain only behind `EXMBO_HTTP_ENV=<number>` in `env_body()`, for experiments.

## PNP identity (`src/runtime_np.c`)

`EXMBO_NP=lan` makes the console signed in to a made-up local account:

| Variable | Meaning |
| --- | --- |
| `EXMBO_PLAYER_NAME` | online id shown by the game (default `Player`) |
| `EXMBO_NP_ACCOUNT` | numeric account id (default: FNV-1a of the online id) |
| `EXMBO_NP_COUNTRY` | two-letter country code (default `us`) |

Implemented: state/reachability, account id, online id, NP id, country, presence, parental
control, `sceNpCreateAsyncRequest` + `sceNpPollAsync` (ids `0x20000001..`, result 0 = success),
availability, Plus check, and `libSceNpAuth` (a local OAuth-style code and id token).

## Local HTTP (`src/runtime_http.c`)

`EXMBO_HTTP=local` gives the game HTTP objects that complete immediately with 200:

- real `sceHttpUriParse` (two-call pool protocol),
- templates/connections/requests, `sceHttpSendRequest`, status, content length, headers (including
  `Content-Length`), `ReadData`,
- every request is logged: `HTTP: GET <url>` plus the request body in text and hex.

`EXMBO_HTTP_BODY` overrides the body for every URL; `EXMBO_HTTP_STATUS` the status code.
`EXMBO_HTTP_ENV` defaults to `file`, which reads and encodes the JSON above; a number instead
selects one of the old MessagePack candidates in `env_body()`.

## What the game calls at startup (from the traces)

```
sceSslInit, sceHttpInit, sceHttpCreateTemplate("HTTPCLIENT/PS4")
sceSysmoduleLoadModule(...) x32            (the NP/SSL/HTTP system modules)
sceNpTrophyCreateContext/CreateHandle/RegisterContext
sceNetCtlRegisterCallback, sceNetCtlGetState/GetInfo   (per frame once connected)
sceNpGetAccountIdA                          (once with a valid account; 224 times and gives up without)
sceNpAuthCreateRequest, sceNpAuthGetAuthorizationCodeA
POST https://cosmos.channel.or.jp/000000/api/sys/get_env
```

`EXMBO_NET_TRACE=1`, `EXMBO_TRACE_IMPORTS=sceNp,sceHttp` and `EXMBO_FILE_TRACE=1`
are the diagnostics used for the above (`EXMBO_TRACE_IMPORTS` is implemented in
`src/runtime_trace.c` and prints each call with its first four arguments and the guest caller).

## Next: the room service (LAN)

`sceNpMatching2` has 48 exports; today 36 answer "not signed in" and two return a request id that
never completes. For a LAN room list the subset the game's toolkit uses is:

`CreateContext(A)`, `ContextStart`, `ContextStop`, `DestroyContext`, `GetWorldInfoList`,
`GetLobbyInfoList`, `SearchRoom`, `CreateJoinRoom(A)`, `JoinRoom(A)`, `LeaveRoom`,
`GetRoomDataExternalList`, `GetRoomDataInternal`, `GetUserInfoList(A)`, `SetUserInfo`,
`SetRoomDataExternal/Internal`, `SignalingGetConnectionInfo(A)`, `SignalingGetLocalNetInfo`,
plus the request completion callbacks.

Design: keep the guest-visible API and the room backend apart. A LAN registry (UDP broadcast, one
announcement per hosted room with its owner and LAN endpoint) is the first backend; shadNet can be
a second one later. The game's own netcode does the rest once it has the peer's address.

## Loopback test mode (two instances on one PC)

Give each instance a distinct `EXMBO_LAN_IP=127.0.0.x`; do not run two on the same address
(they share ports, `SO_REUSEADDR` hides the collision, and the runtime prints a warning). In this
mode a datagram the game sends to its own reported address, or to 255.255.255.255, is also
delivered to every peer in `EXMBO_LAN_PEERS` (comma or space separated 127.x addresses;
default 127.0.0.1..16). The sender's own address is always a target, so an instance on .1 or .10
still receives its own packets. Only 127.x entries are used. This is what lets the game's LAN
room beacons, which are addressed to the sender itself, reach the other instance on one machine.
