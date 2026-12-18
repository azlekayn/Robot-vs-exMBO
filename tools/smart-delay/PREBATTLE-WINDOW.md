# Pre-battle probe window (recorded sessions)

The probe only earns samples once it knows where to send: a room peer whose advertised port is 0
is not probed, and a probe request from an endpoint the transport has not learned is dropped. On a
NATed peer that endpoint is learned at the handshake, so `p2p_established to battle` is the bound
that matters; the `room join to battle` column is the room-phase ceiling, not the probe's window.

| session | room join to battle | p2p_established to battle | 50 ms samples from p2p_established |
|---|---|---|---|
| host-lan | 1.09 s | 0.06 s | 1 |
| host-hotspot | 5.08 s | 1.09 s | 21 |
| deck-hotspot | 4.56 s | 0.58 s | 11 |

The probe needs 8 samples (400 ms) before the first battle frame, so two of the three recorded
sessions clear it from `p2p_established` and one (a LAN) does not -- irrelevant there, because a
LAN leg is at the 4-frame floor and the watch keeps D at 4 anyway. The hotspot margin is 3
samples, not "comfortable".

This is a timing feasibility check from the recorded rc12 sessions, not a measurement of the
class: the logs predate the probe and carry only the handshake's single RTT. A live run is the only
evidence for the samples themselves.
