# Online diagnostics (Phase 0/1/2)

Per-session network/frame diagnostics for online play. It is **on by default** and is intended
for troubleshooting and for later input-delay/rollback research. The records hold connection and
input-timing statistics (counters and timings only, never button or controller contents), and
never names or addresses. The launcher can turn it off on the Network page.

## Enable

The launcher's **Network → Connection diagnostics** toggle is on by default, and `run.py`
defaults to on when the launcher does not pass a value. An explicit environment value wins:

```sh
EXMBO_NET_DIAGNOSTICS=0 ./run.sh   # off for this run
EXMBO_NET_DIAGNOSTICS=1 ./run.sh   # on even if the saved toggle is off
```

The game writes `user/net-diag/<UTC timestamp>.jsonl` (owner-only `0600`; the directory is
`0700` on POSIX). Console output prints one `Net diag: recording under …` line naming the
protection (`acl=owner` or `acl=volume`, see below). The flag is
read once at startup; `0` (or the toggle off) starts no file, no writer thread and no queue. At
start the writer keeps the newest 8 sessions and at most 50 MB under `user/net-diag/`. One
session stops at 20 MB: it gets one final `capped` record, later records are dropped (counted as
`cap_dropped`) and the closing `session_end` is still written.

Only `user/net-diag` is forced owner-only. An existing ancestor such as `user/` is never
chmod'd; missing ancestors are created by the process umask. The JSONL itself is always
`0600` on POSIX.

On Windows a `net-diag` folder that was restored or copied carries its parent's permissions and is
not private. The game renames it to `net-diag-old` (then `net-diag-old-2`, ...), leaves its files as
they are, and makes a new one; the console says so. Those old folders are not part of the log bundle
and are never pruned: delete them when you no longer need them. A link, a file in its place or an unsuitable
volume is still refused.

### Protection on Windows: NTFS and the exFAT volume mode

On Windows the leaf is created with an owner-only DACL at create time and verified on the open
handle. The session record and the console line name the result in `acl`:

| `acl` | meaning |
|---|---|
| `owner` | NTFS: the DACL was applied at create time and verified owner-only. The same rule save data uses. |
| `volume` | A volume that stores no per-file ACLs (`exFAT`, `FAT32`, `FAT`, `FAT16`, `FAT12`), e.g. a memory stick or the Voltex PC's `D:` drive. The file is still a regular file (no reparse point) but its protection is the volume's default access: **anyone who can open the drive can read it**. This mode is diagnostics only; save data keeps refusing the volume. |

The writer **refuses** (diagnostics off, nothing written) and names a fixed reason token on the
console. The possible tokens are at least:

| token | cause |
|---|---|
| `not-owner-only` | persistent ACLs, but the DACL is not the verified owner-only one |
| `volume-unknown` | the volume's ACL support cannot be read |
| `unsupported-filesystem` | no persistent ACLs and not a known no-ACL filesystem (e.g. a share) |
| `not-regular` | a reparse point/junction or the wrong file type |
| `wine-check` | the Wine path/mode check failed |
| `not-disk` | the handle is not a disk file |
| `acl-unreadable` | the ACL/owner query failed on an ACL-capable volume |
| `acl-descriptor` | the owner-only security descriptor could not be built |
| `open-failed` | the handle was opened but `_open_osfhandle`/`_fdopen` failed |
| `create-failed` | the directory/file could not be created (the generic fallback) |

`no-persistent-acls` is the save-data path's token for a no-ACL volume (diagnostics accepts the
known no-ACL filesystems above, with the `volume` marker). A success token (`owner`/`volume`) is
never printed as a refusal: the console maps it to `create-failed`. The line reads
`Net diag: session directory refused (<reason>); diagnostics off (the run folder must be on
NTFS, or on exFAT/FAT32 for the reduced, named protection)`, and the same for the session file.
On POSIX the same line names `symlink`, `not-directory`, `chmod-failed` or `create-failed`.

The `volume` mode never applies to save data: `EnsureDirectory`/`WriteFileAtomic` keep the
owner-only-or-refuse rule, so no save file can land outside it.

On POSIX the marker is `owner` when the `0600` file / `0700` leaf mode was applied and the leaf
is not a symlink. A filesystem that does not store Unix modes (e.g. a vfat mount) accepts the
chmod but the mount's masks decide the access, which is the same reduced situation as the
Windows `volume` mode; the marker does not claim more than the chmod result there.

## What is recorded

| record | content |
|---|---|
| `session` | schema, session start time, a random session id, pid, platform/arch, the protection mode `acl` (`owner` or `volume`, see above), param.sfo title/serial, mode, SHA-256 of probe/GPU/net module, and the measured writer-side `hash_ms` |

New `session` keys are additive: `acl` was added without a schema-version bump, so a reader must
ignore keys it does not know. The record type is the compatibility boundary, not the exact key
set.
| `event` | sign-in/out, matching context, room create/join/leave, room member join/leave, signaling P2P pending/established/teardown, `signaling/unresolved_endpoint` (a member whose UDP endpoint the matching server has not published yet, throttled to one record per 5 s with the number of warnings folded in), `matching/unauthorized` (a request rejected because the session is not signed in), `signaling/relay_selected` (an unreachable member is now carried through a room peer; fields are the room/member/relay aliases and `basis=rtt`), `signaling/relay_released` (the pair went direct, lost its relay, or the relay was disabled), `signaling/relay_delivery` (first relayed frame from a member arrived), `signaling/relay_traffic` (first outbound game datagram wrapped for a relayed pair), `signaling/relay_skip` (a blocked pair did not get a relay this pass; `reason` is `grace`, `no_report`, `no_link`, `no_candidate`, `zero_endpoint` or `rate`, with `wait_ms` and `candidates` counters, at most once per member per 10 s), `signaling/relay_configure` (the per-second transport snapshot: `epoch`, `accepted`, `reason` (`ok`/`epoch`/`bounds`) and member/rule/grant counts), `signaling/endpoint_published` / `signaling/endpoint_updated` (a member endpoint was first adopted or replaced: member alias, `source` (`server`/`offer`/`join`/`server_update`), `old_known`, `old_port`, `port`; no IP), `signaling/endpoint_expired` (a learned endpoint was dropped after the handshake budget; `learned_cleared`, `port`), `p2p/send_refused` (a game send was refused for lack of a usable endpoint; `reason` is `zero_endpoint` or `zero_address`, at most once per second), `p2p/internal_source_capped` (a sender went over the internal-plane per-source receive cap; `count` of datagrams dropped in the window, at most once per second), `p2p/internal_source_peak` (the largest number of internal-plane datagrams from one source in a 1 s window since the previous row, `peak`, with `sources` = entries in use; at most once per second and only when non-zero; numbers only), `signaling/source_drop` (an internal-plane datagram dropped by a source rule: `reason` is `stun_source`, `echo_source`, `echo_pong_source`, `handshake_source` or `control_source`, with the folded `count`, at most once per second per reason; never a payload or an online id), module load |
| `p2p_peer` | once per second per UDP peer: tx/rx packets and wire bytes, packets/s, inter-arrival jitter EWMA, gaps (> 100 ms), matching2 handshake RTT when available |
| `frame` | once per second: presented-frame min/avg/max/p99, stalls over 25 ms, and the raw samples |
| `input` | input-timing records: per-frame detail, per-second aggregates, baseline windows, captures and battle-end markers. Only counters and timings; never button, stick or controller contents. |
| `input/frame` | full per-frame input detail (serials, D, leg timings, tick) during the battle-start window, scattered 1-second snippets, flight-recorder captures and the end-of-battle flush. The payload is the compact array `a` (see below), with `ts_ns` or a `dt` delta. Never the 8-byte input block or button state. |
| `input/aggregate` | once per second while input flows. Every frame is counted: D min/avg/max, `pad`/`gen`/`send`/`recv`/`consume` p50/p99/max, D-stall count and longest stall, consumed-serial repeats and longest repeat run, ring/cap/late drops, dropped battle controls, trigger/capture counters and the number of detail frames. v3 uses short keys and a `p` player array. |
| `input/baseline` | start of a full-detail window: `startup=true` for the first 5 s of a battle, `startup=false` for a scattered 1-second snippet. |
| `input/capture` | one line per flight-recorder capture; its `ts_ns` is the exact trigger instant (the `input/frame` rows that follow start with the 120-frame ring). |
| `input/stall` | in-band serial-stall ring flush (`reason=serial_stall`). It does not end the battle or consume the end flush; the ring restarts so the real `input/battle_end` carries the recovered frames. |
| `input/battle_end` | end-of-battle flight-ring flush. `reason` is `session_end`, `teardown` (the last established peer detached) or `timeout` (the existing peer idle); a transient serial stall never writes this record. |
| `input/hook` | one hook install record (`hooks=4`). |
| `input/hook_unavailable` | one refusal record: `hook` and `reason` (`title`, `bytes`, `layout`, `vtable`) plus the checked offset, without any game bytes. |
| `input/hook_calls` | numbers-only live counter event every 60 s, at each battle end and at session end: calls per hooked slot (`execute`, `update`, `slot_a`, `slot_b`), `inactive`/`below2` gate hits, frames enqueued/failed and written/dropped, and player/player-argument histograms. |
| `input/smart_delay` | one adaptive-input-delay event: `state` is `bind` (the manager pointers were verified, with the current D and start frame), `start` (the class applied at the first battle frame: `old`/`new`/`class`), `raise` (the in-match fallback: `old`/`new`/`need`, `reason` `loss`/`hold`/`jitter` and its quiet-time and loss numbers), `class_late` (a class arrived after the gate had begun, so it was ignored), `disabled` (with its named `reason`) or `class_unavailable` (`reason` is `no-peers`, `samples`, `relay`, `stale`, `abi` or `no-module`). Numbers only; see [smart-delay.md](smart-delay.md). Bounded by construction: at most one `bind`/`start`, one `class_late` and one `class_unavailable` per battle (per-battle flags), and a `raise` only in `forced`, spaced to at most one per second. |
| `battle` | approximate `start`/`end` from the established high-rate match peer: a sample at `EXMBO_NET_DIAG_MATCH_MIN_PPS` (default 10 pps) while at least one `signaling/p2p_established` peer is live opens a block; `EXMBO_NET_DIAG_BATTLE_IDLE_MS` (default 5000) without one, or session end, closes it. Fields carry `basis=match_peer`, the opening `pps` and `approx=true`; this is not a game-tick battle hook. |
| `session_end` | final accounting: `records_written`, `lines_written`, `lines_dropped` (overflow + late rejects + writer failures), queue high-water/limits, flush count, frame total, input queued/written/dropped/cap-dropped/detail/captures/suppressed/end-captures/snippets, dropped battle controls, and `final_record_included=false` |

The launcher always requests `auto` in rc13 (there is no Network-page switch); only
`EXMBO_SMART_DELAY` in the environment can select `off` (diagnostic) or `forced`.

No payload bytes, NPIDs, player names, room codes, raw addresses or absolute paths are
written. Endpoint events name the peer by its salted alias and include at most the NAT-assigned
port (never the IP); a port is not an identity and is not reproducible on its own. Input records
contain only counters and timings; no button, stick or controller contents. Peers, rooms and contexts are short salted aliases. The 128-bit alias salt comes from
the OS CSPRNG, is **never written**, and is independent of the separate random session id; an
alias cannot be reproduced from the file alone. The session id is only for correlating files.
A module path passed to the diagnostics is an internal writer job; only the basename and
SHA-256 are written.

A "stall" is a presented-frame interval over 25 ms. It is not a proven wait on the network and
not a measured input delay; rollback delay `D` still needs a real battle trace.

## Input timing (phase 2)

The input records are measurement only: the hooks call the game's original functions unchanged
and never read the 8-byte input block, a button value or a packet byte. They install only when
the title, executable image extent, hooked bytes, whole-function/layout windows and vtable
qwords all match; otherwise the file gets one `input/hook_unavailable` record and no hook is
installed. The runtime passes `out/boot-linked.bin`, a G3PROBE5/6 container that embeds the
eboot segments at their original virtual addresses and appends the libc/system modules after
them. Its `size` is therefore at least the prepared eboot extent (`0x271c5bc`); the check
requires that minimum, not equality, while every byte, RD_TICK and vtable window below still
runs at the original offsets. The EU `CUSA18683` 01.15 and US `CUSA18758` 01.15 images were
both checked byte-for-byte, including the object offsets the hooks read and the tick reference.

The writer records input at three rates:

* **Every frame, per second.** `input/aggregate` counts every distinct input call (two per
  game frame in 2P): D min/avg/max, `pad_us`/`gen_us`/`send_age_us`/`recv_age_us`/`consume_us`
  p50/p99/max, the D-stall count (each frame with D above the settled baseline + 1) and
  longest stall, consumed-serial repeats and the longest repeat run, ring/cap/late drops,
  triggers, captures and suppressed triggers. A repeated consumed serial across frames is
  kept: it is the `serial_stall` liveness signal, not automatically a failure. The in-band
  `input/stall` capture fires only after `EXMBO_NET_DIAG_INPUT_END_STALL_FRAMES` (default
  240) consecutive repeats for one player. When the serial advances again the capture is
  re-armed, so the real end still writes `input/battle_end`. Only the same-frame duplicate
  from the two `GetKeyBlockSlot` implementations is dropped (same player, serial, tick; or
  <1 ms when the tick is unavailable).
* **Full detail when it matters.** One `input/frame` line per distinct call, with serials, D,
  tick and the measured legs. Full detail is written for
  * the first `EXMBO_NET_DIAG_INPUT_BASELINE_START_MS` (default 5000) of every battle, when
    peers sync and D settles;
  * scattered `EXMBO_NET_DIAG_INPUT_BASELINE_SNIPPET_MS` (default 1000) snippets at random
    gaps between `..._GAP_MIN_MS` and `..._GAP_MAX_MS` (default 40000..60000), for the whole
    battle, so normal play is represented;
  * a flight-recorder capture: the writer keeps the last 120 frames and, on a trigger, writes
    those plus the next 60 records (about 2 s at one row per game frame; 1 s in 2P). D is
    calibrated from the median of the first ~5 s of the battle; constant D=4 is normal. Triggers
    are D above that baseline + 1 for `EXMBO_NET_DIAG_INPUT_STALL_FRAMES` consecutive frames,
    a consumed-serial repeat run (three repeats for one player), or a receive age over 50 ms
    (one per player per contiguous gap; a healthy interleaved peer does not re-arm it). Captures
    are rate-limited to one per 10 s,
    `EXMBO_NET_DIAG_INPUT_CAPTURE_CAP` (default 24) per session and
    `EXMBO_NET_DIAG_INPUT_CAPTURE_HOUR_CAP` (default 12) per rolling hour of input time;
    suppressed triggers are counted, never silently lost;
  * the in-band serial-stall capture (`input/stall`): the same ring flush as a capture, but
    it marks a stall and leaves the battle open, so a recovery does not lose the real end;
  * the end-of-battle ring flush (`input/battle_end`), which does not count against the
    trigger limit and records `reason` as `session_end`, `teardown` or `timeout`. It is written
    by the real battle end only, never by a transient stall.
* **Never periodic.** The snippet gaps are random and seeded from
  `EXMBO_NET_DIAG_INPUT_SEED` when set; the same seed reproduces the same relative snippet
  starts in tests.

Battle boundaries are explicit and keyed to the real match peer. A peer sample opens a battle
only when it is at game traffic rates (`EXMBO_NET_DIAG_MATCH_MIN_PPS`, default 10 pps) **and**
at least one peer is currently marked by `signaling/p2p_established`;
`signaling/p2p_teardown` clears one mark (clamped at zero). When it takes the count from one
to zero, the battle closes immediately with `reason=teardown` and the end ring is flushed while
the process is still alive; it no longer waits for the idle timer that an abrupt Steam/OS exit
can pre-empt. The count is used rather than an exact endpoint key because signaling carries the
advertised endpoint while transport samples use the NAT-observed source endpoint, which can
differ by port. The 1-5 pps signaling/keep-alive peers still get `p2p_peer` rows but cannot
consume a startup window. The room creator's 60 pps self-check is not an established peer; with
the in-process self delivery it bypasses `DiagOnSend`/`DiagOnRecv` entirely, so it produces no
peer sample at all. A gap over `EXMBO_NET_DIAG_BATTLE_IDLE_MS` (default 5000) in high-rate
samples queues an `input/battle_end` control record with reason `timeout`; the flush does not
wait for another input frame. Each battle gets its own 5 s startup window, flight ring and end flush. The hook
records while the match battle flag is set; the local player list is reported in the frame but
is **not** used as a `>=2` gate, because each machine has one local player even in a 2P online
match. A pre-match menu object is therefore gated by the battle flag itself. When consumed
serials stop advancing, the earlier in-band `input/stall` capture flushes the ring without
ending the battle; if the serial recovers, the later `timeout`/`session_end` still writes
`input/battle_end` with the post-stall frames. End and Start share one serialised control
mailbox, so a close can never be overtaken by the next open, and control records never share
the input ring (a full ring cannot drop them). Posting a control is non-blocking: a full
mailbox drops it and increments `control_dropped`, and the next peer sample or idle tick
retries the transition. Neither the P2P receive thread nor the writer ever waits on a control
condition variable.

Projected bytes for a 2-player battle (measured from the shipped tests: 135 B per v3 frame
detail row including the `dt` chaining, 339 B per 2P v3 aggregate):

| source | bytes/hour of battle | 4 h of battle |
|---|---:|---:|
| per-second aggregates (3600/h) | 1.2 MB | 4.9 MB |
| 5 s battle-start windows (12 battles/hour; 48 in 4 h) | 1.0 MB | 3.9 MB |
| 1 s snippets every ~50 s (72/h) | 1.2 MB | 4.7 MB |
| end-of-battle ring flushes (12/h) | 0.2 MB | 0.8 MB |
| trigger captures (calm: 0, laggy: 12/h cap) | 0..0.3 MB | 0..1.2 MB |
| `input/hook_calls` (60/h + 2 per battle) | <0.01 MB | <0.04 MB |
| **input calm / laggy** | **3.5 / 3.8 MB/h** | **14.2 / 15.4 MB** |

The network and frame writers are unchanged; the 20 MB session cap is still the hard
backstop for all records together. Four-player input doubles the detail rows, so a very long
4P session can reach the cap and stop, which is the existing fail-safe. The projection assumes
60 fps and 2P.

### Compact input records (v3)

`input/frame` payload, in order:

```
a = [player, impl, d_frames, tick, serial_gen, serial_recv, serial_con, players,
     pad_us, gen_us, send_age_us, recv_age_us, consume_us, recv_delta, recv_stall, status,
     slot_mask, state_hash]
```

Negative values mean unknown/empty (the v2 JSON used `null`). `status` is `0` for ok, `1` for
partial (a known generate leg but no receive leg) and `-1` for unknown (the receive hook is not
installed, so no claim is made); `recv_stall` is `-1` when the receive leg is unknown or offline.
`slot_mask` has bit *p* set when input-ring slot *p* (0..3) still held the all-`0xff` sentinel for
the consumed serial; it is `-1` when the consume hook could not read the ring. `state_hash` is a
sampled, pointer-normalised fingerprint of the battle objects the replay oracle already hashes
(CReplayManager, the battle-flow object and `CBattleApp`, with heap/direct-pool address words
normalised to zero); it is written when the **full consumed serial**
(`serial_gen - d_frames`) is a multiple of `EXMBO_NET_DIAG_STATE_HASH_EVERY` (default 60,
`1` = every frame, `0` = off) and is `-1` on the other frames; the sample reads about 0.33 MiB
of objects through the fault-safe guest reader in `<= 4 KiB` chunks (so the kernel's pipe
fallback still applies if `process_vm_readv` is denied). The hash itself measured 52.6 us on the
dev host and the ~82 checked reads add well under a millisecond, so 1 Hz is negligible.

Two things a reader must not confuse. `serial_con` is the 8-bit ring cursor (the full serial mod
256); the full consumed serial is `serial_gen - d_frames`, and that is the join key across peers
(`serial_gen` alone is not, and neither is the cursor byte). And the `state_hash` **value** is
the replay-oracle digest, whose battle-flow and CBattleApp objects carry per-peer init fields:
it is *not* peer-comparable, so a difference between two peers' rows is not a desync. The
peer state check is the `desync/*` family below. `state_hash` is for the replay determinism gate
(same build and platform). The old constant `frame_source` field is gone. Each row has either an absolute
`ts_ns` or `dt`, the nanosecond delta from the previous `input/frame` row in file order. The
writer uses `dt` only for a row within one second of its predecessor and falls back to
`ts_ns` at the start of a block or after a gap, so a trace can be reconstructed sequentially
without losing the absolute anchor.

### Desync check records (log-only)

`desync/*` events are the log-only peer state-hash check. It is on by default in
tester/private builds
and off in a public build (`EXMBO_DESYNC_CHECK` exactly `1` or `0` overrides either way; any
other value keeps the build default); it never changes the simulation, never exits and never
writes input contents. One sample per 60 **linear consumed frames** (`serial_gen - d_frames`,
not the 8-bit cursor, which repeats every 256 frames) is sent to the other room members on our
own signaling plane (vport `0xFFFF`, SHAD subtype `0x25`; a 17-byte payload, 21 bytes on the
wire with the vport header; **0x25 is reserved for this check** — classification keys on the SHAD
magic plus 0x25 at any size, so a future genuine matching2 0x25 would be treated as a desync
sample, or ignored when the check is off, instead of reaching matching2; no new matching2 subtype
may use 0x25) and compared with the local sample for the same consumed frame. The
fields are frame numbers, 32-bit hashes, kind masks, build tags, counters and booleans only:

```
event desync/mismatch  {frame, kinds, local, remote, peer, age_ms, input_shift, dup}
event desync/sample    {frame, kinds, samples_tx, lost, unpaired, hash_us}     // ~1/s
event desync/config    {kinds_local, kinds_remote, layout_local, layout_remote,
                        title_local, title_remote, peer}                        // once per value
event desync/summary   {frames, samples_tx, samples_rx, matched, mismatched, unpaired, lost,
                        late, rejects, over_rate, tail_diff, dups, stale,
                        input_shift_frames, hash_us_max, kinds, layout}        // at battle end
event desync/refused   {reason, layout}    // image/manager/depot/input title/bytes/layout/vtable,
                                           // roster (no room-member roster to send to, e.g. relay
                                           // disabled); first row per distinct reason, not per session
event desync/unpaired  {frame, unpaired, peer}                                 // <= 1/min per peer
event desync/unchecked {reason, peer}                                          // relay-only pair, v1
event desync/ambiguous {ambiguous}                                             // pointer rule diagnostic, once
```

`peer` is the existing salted endpoint alias. A mismatch row is rate-limited to one per second
per peer and to 200 rows per match; `desync/config` is capped at 4 rows per peer and all other
diagnostic rows at 32 per match, so neither can silence a real `mismatch`. `desync/sample` is the
exception and is **not** row-capped: it is emitted locally once per 60 consumed frames (about one
per second) and no remote peer can raise that rate; the session byte cap is its only bound. A
different kind mask, `layout_ver` or title tag is `config`, never a desync. Samples that arrive in the first
500 ms of a battle session (a stale packet from the previous battle during an instant rematch)
are counted `stale` and never compared. The last ~30 samples before the battle flag drops are
the WinLose tail and are logged `tail_diff`, not a verdict.

`layout` is 3. The kinds are a written-field subset of the replay-manager header (vptr, valid,
play, active, frame, count, count2), the depot count and the team id of each slot the depot
actually holds (freed slots are never read), and the consumed scalar of the input
objects the two `GetKeyBlockSlot` hooks actually see (measured live: `update` fires 0 times in an
online match, so the Update self is not used; one missing object is tolerated, hashed alone, and
logged once as `desync/coverage`). The generated serial left the digest in layout 3: it carries each
machine's own input delay, which the game can raise on one side only. The label `serial_gen - d_frames` holds only while the true
lag is below 256 frames (the derivation is mod 256); a larger stall makes the label jump by more
than a few frames, that sample is refused (`desync/refused {"reason":"lag"}`) and the label
re-syncs, so a >4 s stall costs one sample, never a wrong comparison. A local pause longer than
**8 consumed frames** (~0.13 s) therefore refuses one sample and shows in `lag_breaks` of the
next summary: that is loss of coverage, not a desync signal (the acceptance run must not read it
as one). The wider manager header, depot objects/effect classes, the input receive cursor and
fighters are **not** covered yet; the check costs two passes (this digest and the older
`state_hash`), about 4.4 KB plus 0.33 MiB per second, and `hash_us_max` is the instrument. v1
does not carry the check through the relay, so a relay-only pair is logged `unchecked` and left
uncompared.

### Split and route records (log-only)

The 2026-12-09 2v2 split could not be read from the logs because nothing recorded the three
things a split is made of: the pair's route, a peer that stopped answering, and one seat's input
stream that stopped advancing. These rows fix that. They are produced once per second from the
transport's own per-peer snapshot, only while diagnostics are recording, and they cost nothing
when it is off (one cached flag at the call site).

```
event p2p/route    {peer, member, route, relay, changes, frame}                // on change only
event p2p/blackout {peer, member, route, relay, frame, start_frame, length_ms,
                    delivered, missing, state}                                // start, then end
event p2p/hole     {peer, member, route, relay, frame, start_frame, length_ms,
                    delivered, missing, state}                                // the same shape
event p2p/fatal    {peer, member, route, relay, frame, start_frame, length_ms,
                    delivered, missing, state}                                // once per episode
event p2p/split    {peer, member, route, relay, frame, start_frame, length_ms,
                    delivered, missing, state, kind}                          // kind: blackout|hole|fatal
event p2p/battle_roster {seat, seat_source, pos_matches_pad, members, self_pos,
                    order, self, roster, frame}                               // once per battle start, 3+ members
event signaling/relay_expired {kind, member, dst, relay}                      // a rule/grant TTL ran out
event p2p/roster_missing {reason:"relay-disabled", frame}                     // no room roster to log against
event p2p/relay_nack {sent, answered, unavailable, refused, history_miss,
                    reply_refused, bad_body}                                  // once per second while it moves
```

* `route` is `direct` or `relay`; `relay` is the relay member's alias and is present only on a
  relayed route. `changes` counts the pair's route changes in this session.
* A **blackout** opens when a room peer sends nothing for **1 s** while a battle is running and
  closes when its traffic resumes, with `length_ms` measured from the start and `start_frame` the
  battle frame the episode opened at. `delivered`/`missing` are the ordered input channel's plain
  ordinal counters for that endpoint at the report (`highest seen + 1 - delivered`), never a key.
* A **hole** is the same episode on the ordered input plane: the seat's channel had a gap open
  for **1 s** (the transport declares a stall at 250 ms and fatal at 3000 ms, so a one-frame late
  key never becomes an episode).
* A **split** row is the marker a reader should look for: the blackout, hole or fatal that lasted
  at least **1 s**, reported once as `state:start` when it reaches that age and once as
  `state:end` with its length. It exists so a tester's log has one obvious line at the incident
  without removing the raw episodes (a reconnect and a permanent loss look the same otherwise).
* `frame` is the game's linear consumed battle frame (`serial_gen - d_frames`, the same label the
  desync check uses; -1 when unknown). `input_wait` rows carry the same `frame` field.
* A peer that leaves the room (or whose per-peer row expires after 10 s of silence) closes its
  open episodes, so a file never keeps `state:start` without an end.
* The room roster the rows key on is the transport's member table (the same snapshot the relay
  uses). With `EXMBO_P2P_RELAY=0` that table is empty, so an endpoint that has an ordered input
  channel still counts as a peer (route `direct`, member alias of 0) and `p2p/roster_missing` says
  once at battle start why there is no member order; the rows are never silently absent.
* At most 16 rows are written per tick, and a closing row or split marker is always written before
  a new episode's start, so the bound can never hide the end of an episode already in the file.
* `p2p/relay_nack` is the reverse channel of a relayed pair, once per second while a counter
  moves. `sent`/`answered` are the requests and retransmit answers the relay carried; `unavailable`
  is a request a relay rule could not route, `refused`/`reply_refused` are the member-keyed in-rate
  and the route-changed refusals, `history_miss` is a request older than the 5 s history, and
  `bad_body` a control body that was not the exact 4-byte request. With this row a file can tell
  "the relay recovery never ran" from "it ran and the route failed".
* Identifiers only: the endpoint is the salted `peer` alias the writer already uses, the room
  member is the salted `member` alias, and the only numbers are frames, durations and counters.
  No address, port, endpoint, member id, room code, token or key byte is written.

`p2p/battle_roster` is one row at battle start when the room has at least three members (a 1v1
has no seat-order question). `seat` is the local pad index of the newest input record
(`sanctuary_net_diag_local_seat`, -1 when unknown), `roster` is the room member list in the order
the matching server listed it at the last create/join reply (`order:"id"` = the transport's sorted
member ids when no server list is available), `self` is this cab's member alias and `self_pos` its
position in that list. `pos_matches_pad` is 1 when the pad index equals that position, 0 when it
does not, -1 when either is unknown. Nothing in the transport keys on the position - member ids
are the identity - but the 2026-12-15 IB study found code that assumed "entry 0 is me" and
mislabelled a seat in four-player matches, so the row is there to prove the assumption is not
silently true here. In local co-op two pad indices belong to the same room member; the row then
shows the last pad index the input hook recorded, and `pos_matches_pad` is only meaningful for a
single-seat cab.

`signaling/relay_expired` records a relay rule or grant that was dropped on expiry
(`kind:"rule"|"grant"`, member/destination/relay aliases). Without it, a route change caused by an
expiring grant would look like a session error in the file. The TTL itself is not reported: a grant
is normally refreshed to 30 s but is retired after a 1 s grace once the source reports the direct
link, so one number would be wrong for exactly the interesting case; the row's `ts_ns` is the
ordering key. Every row in this family
carries the writer's `ts_ns`, so a route change, a grant expiry and a session error can be ordered
against each other.

At a real split the log therefore shows, in file order, a `p2p/route` row if the pair changed
path, a `p2p/blackout` or `p2p/hole` start with its battle frame, the `p2p/split` start for the
same instant, the matching `input_wait`/`input/aggregate` rows for the seats that waited, and
`desync/mismatch` rows if the peers also simulated different states. `desync/unchecked` still
names a pair whose route is the relay: v1 of the state hash is not carried over the relay.

`input/aggregate` top-level keys: `w` window_ms, `n` samples, `tg` triggers, `cp` captures,
`sp` suppressed, `dt` detail frames, `rd` ring drops, `cd` cap drops, `lt` late rejects,
`cxd` battle controls dropped because the control mailbox was full, `db` the settled D
baseline (-1 until the first ~5 s window completes).
`p` is one array per present player:

```
[player, impl, n, d_min, d_avg, d_max, stalls, longest_stall,
 pad_p50, pad_p99, pad_max, gen_p50, gen_p99, gen_max,
 send_p50, send_p99, send_max, recv_p50, recv_p99, recv_max,
 consume_p50, consume_p99, consume_max, serial_stalls, longest_serial_stall]
```

The analyzer normalises both v3 compact rows and the older v2 long-key rows, so existing
traces remain readable.

## Writer and off-path behavior

Timeline and peer records are formatted on the caller thread (when enabled) and appended to a
bounded queue; one writer thread performs all file writes and `fflush`. If the queue is full
(4096 records / 4 MiB by default) the producer drops the record and increments a counter; it
never blocks on disk. `EXMBO_NET_DIAG_QUEUE_LINES` / `EXMBO_NET_DIAG_QUEUE_BYTES`
lower the bounds for tests.

The writer also computes the `session` build hashes and hashes any `note_module` path, so
startup/online-init threads do not read the large probe/GPU/net files. The session record is
written first by the writer after hashing; `hash_ms` records the one-time read cost. The
module path itself is never written.

Closing the window and the game's own exit both run this shutdown. Every other end leaves a file
without `session_end`: a crash, a killed process, a restart from the in-game menu, a `STOP:` that
ends the process at once (some stops do run the shutdown), or a window close whose steps took longer than its 8 s limit. The rows before it are still valid.

Shutdown closes admission under the queue lock, counts in-flight producers rejected at that
point, joins the writer, drains accepted records, then writes `session_end`. Therefore
`lines_dropped = queue_overflow_dropped + late_rejected + write_failures`, and the file's real line count is
`lines_written + 1` (the final `session_end` is not included in `lines_written`).

All diagnostic call sites are gated by the cached enable flag. With diagnostics off, the
matching/room path does no alias hashing or string formatting, the P2P transport does one
atomic bool test per packet, and the present path does one cached bool test per frame.

## Analyze

```sh
tools/net-diag/analyze.py user/net-diag/<timestamp>.jsonl
tools/net-diag/analyze.py --json user/net-diag/*.jsonl
tools/net-diag/analyze.py --timeline <file>
```

Stdlib only. It prints session/build metadata, `session_end` accounting, timeline counts,
per-peer packet rates, jitter (avg/p95/max), gaps, RTT (avg/min/p95/max), frame
min/avg/p50/p95/p99/max, stall count/fraction, a fixed frame histogram (`<4 … ≥100 ms`), and
an **input** section: per `player`/`impl`, D min/avg/max, `pad`/`gen`/`send`/`recv`/`consume`
p50/p95/p99, stall count and longest stall; aggregate windows, detail frames, captures,
suppressed triggers and end-of-battle flushes. `--timeline` hides `input/frame`/`input/aggregate`
rows by default (they are once per frame/second); add `--timeline-input` to list them.
`tx_pps`/`rx_pps` are rates over active sample windows; `rtt_ms_avg` averages the per-second
copies of the last handshake RTT. If no handshake RTT was recorded, the rollback section says
so instead of implying a network one-way measurement. The report always states that present
stalls are not a proven network wait or a measured input delay, and that input records never
contain button bytes.

## Tests

`build.sh --test` builds `out-test/net-diag-test` and runs `tests/run-net-diag-test.sh`, which checks
the off guard, independent salt/session id, non-reproducible aliases, `0700/0600` modes, an
unchanged pre-existing user directory, module-path non-disclosure, bounded-queue saturation,
the input-record encoding and privacy canary, title/vtable refusal, a synthetic positive
install/restore, 2P dedup, an 8-thread ring burst with exact drop accounting, the 5 s
battle-start window, scattered-snippet randomisation (same seed reproduces, a different seed
does not), the trigger cooldown/cap, and the serial-stall end-of-battle flush. The saturation
and cap checks parse the JSONL and assert the real `session_end` fields, not just the process
counters. It does not start the game.

For a game run that exercises the diagnostics, use the project's isolated loopback test harness,
always with an explicit empty `EXMBO_PLUGINS_DIR`; the harness verifies `plugins: 0 loaded`.
That harness is a development tool and is not part of the tester package.

Keep `user/net-diag/*.jsonl` local. It is an investigation artifact, not a telemetry upload.
