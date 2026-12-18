# Adaptive input delay (smart delay)

Online play runs the game's own delay lockstep: every player's input must arrive a fixed number
of frames ahead, and the game holds a frame when one is late. The port can set that lookahead
once, at the start of a match, from the connection's own measurements, instead of paying the
same lookahead as a series of mid-match hitches.

It is **on by default** (`auto`) in rc13, and the launcher has no switch for it: it always passes
`auto` unless the environment already sets `EXMBO_SMART_DELAY`. D is per player (per-cab local
scheduling), and the game also raises it natively; see below. It is not a rollback: the simulation
still runs at 60 Hz delay lockstep and the port only ever *raises* the game's delay, never lowers
it (D is never reduced below 4).

## What it changes, and what it does not

- **LAN, or a link with no measurement:** no delay change. `auto` applies only a class the
  transport supplies; with no class (LAN, no peers yet, relay, stale samples, no online module)
  nothing is stored and the match runs exactly as before. Its only work then is the start-of-battle
  binding check: the first 4 frames read the manager pointers and the current delay (D) and write
  nothing.
- **D is per player and the game raises it natively.** Each seat samples its own input through
  `consumed + D` and remote seats through `consumed`; peers do not need the same D and nothing in
  the transport negotiates one. The game itself raises D by holding frames when a peer's input is
  late, and it never gives the hold back, so D ratchets even with this feature off (the rc12
  traces show 5→18). Smart delay only supplies a better start value from each side's own
  measurements; it never lowers D below 4. The rc13 `SMART-DELAY-AUTHORITY.md` evidence note is
  the authority for this.
- **A pre-battle class:** the class (RTT p95/2 + lateness p95, clamped to 4..20 frames, 12
  without a measured loss window) is applied once, at the first frame of the battle. The class is
  per battle and never survives into the next one.
- **`forced`** (`EXMBO_SMART_DELAY=on`/`1`/`true`/`forced`) adds an in-match fallback on top of
  the start class: a raise needs a recent stall, is applied as one episode, then stepped and
  spaced. This is a diagnostic mode; it is never a default.

The controller writes only to the game's input delay in the guest, re-checks the manager,
serial and consumed pointers and the impl identity before every store, and disables itself with
a named reason in the session log if any of them no longer match. Diagnostics land in the
net-diag session as `input` records (`smart_delay` events: `bind`, `start`, `raise`, `disabled`,
`class_late`, `class_unavailable`; see `docs/net-diagnostics.md`)
with numbers only, never a button value.

## Turning it off

There is **no launcher switch** in rc13: the launcher always requests `auto`. For diagnostics, set
the environment for one run:

```sh
EXMBO_SMART_DELAY=off ./run.sh     # off for this run (environment only)
EXMBO_SMART_DELAY=auto ./run.sh    # the default, spelled out
```

| value | behaviour |
|---|---|
| unset, empty, `auto` | **the default:** apply the transport's start class once per battle; store nothing without one |
| `off`, `0`, `false`, any unknown value | off: no guest read, no store |
| `1`, `on`, `true`, `forced` | the start class plus the in-match fallback (diagnostic) |

An unknown value is always off: a typo must never enable a guest store. Values are matched
lowercase (`AUTO` counts as unknown and is off). The environment is the only override; the
launcher always requests `auto`.

## If a match feels worse

Start the run with `EXMBO_SMART_DELAY=off` in the environment (there is no launcher switch), then
open **Advanced → Collect logs** and attach the zip to an **Online match report** issue with what
felt wrong (which match, LAN or internet, phone hotspot, and whether it was 1v1 or 2v2). The log
records the class the transport reported and every raise, so "on but worse" is diagnosable from
the session alone.

## Honest limits (rc13)

- The 2v2 split (the smooth-then-"synchronising" 25 s wait) is **not fixed** in rc13; it is a
  known issue. The ordered input channel narrows it, and the split detector and route logging in
  the rc13 logs exist to explain it. A single dropped or duplicated battle key did not split a
  real match in the 2026-12-15 B2/D runs.
- R3 and R2 accepted the **default-off** candidate on the code and its tests; the on-by-default
  (`auto`) default was reviewed with the same code, and the live comparison (LAN unchanged,
  hotspot no worse, relay) is a release-gate item, not a finished measurement.
- A Windows runtime run of the linked module is still outstanding (the link is proven).
