# Smart delay — trace evaluation

## lan
- observed: D 4 -> 4 over 91.1 s, episodes none (longest 0 frames)
- class from the trace: 1 distinct RTT value(s) (20243 us), samples 0, valid 0, p95 0 us, lateness p95 0 us, lan 0, loss known 0 -> suggested 4 frames
- scheduled (class at the first frame): D -> 4, episodes none (longest 0 frames)
- episodes after 1s: observed=0 scheduled=0
- episodes after 2s: observed=0 scheduled=0
- episodes after 5s: observed=0 scheduled=0
- episodes after 10s: observed=0 scheduled=0
- episodes after 30s: observed=0 scheduled=0

## hotspot-host
- observed: D 5 -> 18 over 147.3 s, episodes 0.1s/2f, 0.6s/2f, 1.0s/1f, 1.7s/1f, 8.7s/7f (longest 7 frames)
- class from the trace: no RTT rows in this battle, samples 0, valid 0, p95 0 us, lateness p95 0 us, lan 0, loss known 0 -> suggested 4 frames
- scheduled (class at the first frame): D -> 18, episodes 0.1s/2f, 0.6s/2f, 1.0s/1f, 1.7s/1f, 8.7s/7f (longest 7 frames)
- episodes after 1s: observed=2 scheduled=2
- episodes after 2s: observed=1 scheduled=1
- episodes after 5s: observed=1 scheduled=1
- episodes after 10s: observed=0 scheduled=0
- episodes after 30s: observed=0 scheduled=0

## hotspot-deck
- observed: D 4 -> 18 over 145.8 s, episodes 15.1s/2f, 15.6s/3f, 16.5s/1f, 23.3s/8f (longest 8 frames)
- class from the trace: 1 distinct RTT value(s) (203539 us), samples 0, valid 0, p95 0 us, lateness p95 0 us, lan 0, loss known 0 -> suggested 4 frames
- scheduled (class at the first frame): D -> 18, episodes 15.1s/2f, 15.6s/3f, 16.5s/1f, 23.3s/8f (longest 8 frames)
- episodes after 1s: observed=4 scheduled=4
- episodes after 2s: observed=4 scheduled=4
- episodes after 5s: observed=4 scheduled=4
- episodes after 10s: observed=4 scheduled=4
- episodes after 30s: observed=0 scheduled=0
- for reference only, crediting every repeated row as a sample: start 7, D -> 18, episodes 0.0s/3f, 15.7s/2f, 16.5s/1f, 23.3s/8f; this is not a valid class

## Verdict
- lan: class invalid (0 sample(s) < 8); auto stores nothing; episodes observed 0 -> scheduled 0
- hotspot-host: class invalid (0 sample(s) < 8); auto stores nothing; episodes observed 5 -> scheduled 5
- hotspot-deck: class invalid (0 sample(s) < 8); auto stores nothing; episodes observed 4 -> scheduled 4
- These traces cannot demonstrate the win. The transport class reads the matching handshake's RTT, and these sessions expose one constant value per session, so the class is either invalid (< 8 samples) or far below the delay the gate actually paid (D up to 18). With a class at or below the floor nothing is stored. The feature is unproven: the default stays OFF, and a live hotspot run must show the class beating the gate before it can be enabled.
- The 2 s blackouts in the hotspot traces stop the input path entirely; no lookahead covers them. That is transport work, not delay.

## rc13 update (2026-12-15)

This evaluation is over the rc12 traces, where the transport gave one constant handshake RTT per
session; the repeated pre-battle probe (and the ABI-3 class) that this measured verdict asked for
is what rc13 ships. The user's decision of 2026-12-15 is that the feature ships **on** in `auto`,
with the 2v2 split as a known issue, and the live LAN/hotspot comparison is a release-gate item
(see `docs/smart-delay.md`). `auto` stores nothing without a valid class, so a LAN and every run
these traces describe behave exactly as measured here; the off switch exists so a run that feels
worse can go back to the gate's own delay.
