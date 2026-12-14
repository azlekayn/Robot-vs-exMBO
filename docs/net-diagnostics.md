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
`0700` on POSIX). Console output prints one `Net diag: recording under …` line. The flag is
read once at startup; `0` (or the toggle off) starts no file, no writer thread and no queue. At
start the writer keeps the newest 8 sessions and at most 50 MB under `user/net-diag/`. One
session stops at 20 MB: it gets one final `capped` record, later records are dropped (counted as
`cap_dropped`) and the closing `session_end` is still written.

Only `user/net-diag` is forced owner-only. An existing ancestor such as `user/` is never
chmod'd; missing ancestors are created by the process umask. The JSONL itself is always
`0600` on POSIX.

## What is recorded

| record | content |
|---|---|
| `session` | schema, session start time, a random session id, pid, platform/arch, param.sfo title/serial, mode, SHA-256 of probe/GPU/net module, and the measured writer-side `hash_ms` |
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
| `battle` | approximate `start`/`end` from the established high-rate match peer: a sample at `EXMBO_NET_DIAG_MATCH_MIN_PPS` (default 10 pps) while at least one `signaling/p2p_established` peer is live opens a block; `EXMBO_NET_DIAG_BATTLE_IDLE_MS` (default 5000) without one, or session end, closes it. Fields carry `basis=match_peer`, the opening `pps` and `approx=true`; this is not a game-tick battle hook. |
| `session_end` | final accounting: `records_written`, `lines_written`, `lines_dropped` (overflow + late rejects + writer failures), queue high-water/limits, flush count, frame total, input queued/written/dropped/cap-dropped/detail/captures/suppressed/end-captures/snippets, dropped battle controls, and `final_record_included=false` |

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
     pad_us, gen_us, send_age_us, recv_age_us, consume_us, recv_delta, recv_stall, status]
```

Negative values mean unknown/empty (the v2 JSON used `null`). `status` is `0` for ok and `1`
for partial; the old constant `frame_source` field is gone. Each row has either an absolute
`ts_ns` or `dt`, the nanosecond delta from the previous `input/frame` row in file order. The
writer uses `dt` only for a row within one second of its predecessor and falls back to
`ts_ns` at the start of a block or after a gap, so a trace can be reconstructed sequentially
without losing the absolute anchor.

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
