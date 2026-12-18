# Smart delay — trace evaluation

`replay.py` evaluates the input-delay controller (`src/runtime_smart_delay.c`) over the rc12
net-diag sessions. It is offline: no game, no guest, no network.

```sh
# from the worktree (the rc12 bundles live in the main checkout)
python3 tools/smart-delay/replay.py --logs ../../rc12/test-logs --out tools/smart-delay/RESULT.md
```

Bundles: host session `20261214-150742.jsonl` battle 1 (LAN) and battle 2 (hotspot), and deck
`20261214-151448.jsonl` (hotspot). The deck's LAN bundle is not used: its input rows are a
post-battle tail with no `battle/end` marker.

## What the controller does

`EXMBO_SMART_DELAY` is read once. rc13 ships it **on in `auto`** (an unset or empty value is the
default); the launcher always passes `auto`, and `off` in the environment is the diagnostic
escape hatch:

| value | behaviour |
|---|---|
| unset, empty, `auto` | **the default:** a pre-battle class is applied once, at the first live frame of each battle; with no class nothing is stored (the first 4 frames only bind and read the current delay) |
| `0`, `off`, `false`, any typo or unknown value | off: no guest read, no store |
| `on`/`1`/`true`/`forced` | the class plus an in-match fallback (needs a recent stall, one jump, then stepped/spaced); never a default |

The class comes from the transport's own probe (`exmbonet_connection_class_v3` →
`P2PConnectionClass::Compute`): RTT p95/2 + lateness p95, clamped to [4,20], with a loss margin.
A LAN never moves. The runtime fetches it once per battle from the module and passes it to
`exmbo_smart_delay_set_start_frames`.

## What is measured

- **D** (generated − consumed), the game's own lookahead.
- **Hold episodes**: a run of frames the gate held for the peer. This is what a player feels.
  The holds that pay for raises total final D − initial D; the gate also holds for a stalled
  peer, which buys no lookahead. A controller can only change *when* the raises happen.

The scheduled series is `D'(t) = max(class, D(t))`: the trace's D(t) is the delay the link
demanded and the gate paid, and a class applied at the first frame can only put the gate ahead of
that curve. This is a bound, not a simulation of the ratchet.

The harness computes the class with the same arithmetic as `p2p_connection_class.h`, from the
trace's own fields: `p2p_peer.rtt_us` for the RTT samples (one value per handshake; the
once-per-second diagnostics row repeats it, so neighbours are deduped) and no loss figure (the
net-diag writer does not export the transport's seen/delivered window, so `loss_known` is false).

## Result (2026-12-14)

| trace | observed | class | scheduled |
|---|---|---|---|
| LAN | D 4, 0 episodes | invalid (no RTT rows in the battle) | unchanged, 0 stores |
| hotspot host | 5 episodes over 0.1–8.7 s (2,2,1,1,7 frames) | invalid (no RTT rows in the battle) | unchanged |
| hotspot deck | 4 episodes over 15.1–23.3 s (2,3,1,8 frames) | invalid (1 distinct RTT, < 8 samples) | unchanged |

**The feature is unproven and the default is off.** The traces expose one constant handshake RTT
per session (or none inside the battle window), so the class is invalid; even crediting every
repeated row as a sample, the deck's class is 7 against a gate that settled at 18, and the
mid-combat episodes remain. A live hotspot run has to show the class beating the gate before
`auto` can become the default. The 2 s blackouts still stop the input path — no lookahead covers
them; that is transport work.

Regenerate `RESULT.md` after any policy change; the constants in `replay.py` must match
`src/runtime_smart_delay.c` and `p2p_connection_class.h`.
