/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Connection-aware input delay for the game's own delay lockstep.
 *
 * The game holds its lookahead in CInputManager+0x08 (a literal 4 from its eight ctors) and
 * reads it once per frame in the frame gate: the local seat must be sampled through
 * consumed+D, every remote seat only through consumed. D is therefore *local scheduling*:
 * it decides when a frame is consumed, never which key feeds it (the ring is indexed by the
 * serial both cabs agree on). Two cabs may run different values safely.
 *
 * The controller only ever raises D, inside [4,20], and only while a net-diag session says a
 * battle is live. The manager comes from the impl object the existing input vtable hook already
 * receives: the impl ctor stores mgr+0x18 in impl+0x10, the consumed pointer (*(mgr+0x10)) in
 * impl+0x08 and mgr+0x08 in impl+0x4048, so mgr = *(impl+0x10)-0x18. All three relations are
 * re-checked, together with address identity against the bound impl/serial/manager, before every
 * store; a mismatch disables with a named reason and never exits.
 *
 * Two modes:
 *  - auto (the default): only the start class is applied, once, at the first frame of the battle
 *    (the transport's `exmbo_smart_delay_set_start_frames`, from p2p_connection_class.h). This
 *    is the one that matters: every unit of lookahead is bought by holding one frame, so moving
 *    the holds to the start is what turns mid-combat hitches into a single start episode.
 *    Without a class it does nothing at all: no reads, no store.
 *  - forced: the start class (if any) plus an in-match fallback. A fallback raise needs a recent
 *    stall, is jumped as one episode, and is stepped/spaced afterwards.
 *
 * The default is `auto` (rc13: the connection-aware delay ships on). With no transport class it
 * stores nothing at all, so LAN play and every run without a measured class keep the gate's own
 * delay (the start-of-battle binding check still reads the manager pointers and D for the first
 * few frames). `EXMBO_SMART_DELAY=off` (also `0`, `false`) is the environment-only diagnostic
 * switch; the launcher always writes `auto` in rc13. `forced` is never a default; an unknown value
 * is OFF, because a typo must never enable a guest store. See tools/smart-delay/RESULT.md for the
 * measured behaviour.
 *
 * Fallback target: need = ceil((p95 of the recoverable quiet time + margin) / frame), clamped
 * [4,20]. Quiet samples above 300 ms are outages, not jitter: no lookahead covers a hole, so they
 * fix the percentile bound instead of dragging it to the maximum. Margin is two frames while a
 * loss window is recent. When the link has shown neither loss nor a stall the target is the floor
 * 4. It never lowers: the observed D cannot fall inside a battle because generated and consumed
 * both advance at 60 Hz.
 */
#ifndef EXMBO_RUNTIME_SMART_DELAY_H
#define EXMBO_RUNTIME_SMART_DELAY_H
#include <stddef.h>
#include <stdint.h>

#define EXMBO_SMART_DELAY_MIN 4
#define EXMBO_SMART_DELAY_MAX 20
/* Without a measured loss window only the RTT/lateness half of the class is trusted, so a class
 * from a stale or foreign probe ring may not buy more than this (12 frames = 200 ms). */
#define EXMBO_SMART_DELAY_CLASS_CAP_NO_LOSS 12
#define EXMBO_SMART_DELAY_OFF 0
#define EXMBO_SMART_DELAY_AUTO 1
#define EXMBO_SMART_DELAY_FORCED 2
#define EXMBO_SMART_DELAY_DEFAULT EXMBO_SMART_DELAY_AUTO

/* Guest memory access. The runtime passes its checked readers and its page-safe writer; the unit
 * test passes a fake. `mapped` is the runtime's mapping test (the writer itself handles page
 * protection). */
typedef struct ExmboSmartDelayMemory {
    int (*mapped)(uintptr_t address, size_t bytes);
    int (*read)(uintptr_t address, void *dst, size_t bytes);
    int (*write32)(uintptr_t address, uint32_t value);
} ExmboSmartDelayMemory;

/* Diagnostics sink: category "input", one record per bind/start/raise/disable/class_late.
 * Numeric fields only, never a key or a button value. */
typedef void (*ExmboSmartDelayEventSink)(const char *name, const char *fields_json);

/* Reads EXMBO_SMART_DELAY once: unset/empty or `auto` (the default) selects auto, 0/off/false
 * is OFF, 1/on/true/forced selects forced. Any other value is OFF: a typo must never enable a
 * guest store. */
void exmbo_smart_delay_configure(void);
int exmbo_smart_delay_enabled(void); /* nonzero for auto/forced */
int exmbo_smart_delay_mode(void);    /* 0 off, 1 auto, 2 forced */

void exmbo_smart_delay_set_memory(const ExmboSmartDelayMemory *memory);
void exmbo_smart_delay_set_event_sink(ExmboSmartDelayEventSink sink);

/* Forgets the bound managers, the measurement window and the class. Called for a new party. */
void exmbo_smart_delay_reset(void);

/* Pre-battle link class in frames, from the transport's own probe. Clamped to [4,20]; 0 clears.
 * Safe to call from any thread. Honoured while the battle is still in its first frames (before
 * the gate can have consumed a frame at D=4, see SD_CLASS_WATCH_FRAMES); a later class would be a
 * mid-match jump, so it is ignored once and reported as class_late. */
void exmbo_smart_delay_set_start_frames(int frames);

/* The transport could not supply a class: report the named reason once per battle (reason codes
 * match SANCTUARYNET_CLASS_REASON_*; 6 = no online module). Never changes D. */
void exmbo_smart_delay_note_class_reason(int reason);

/* 1 while the current battle is still inside its class watch window (and again after a battle
 * ends). The caller fetches the transport class on each of those frames and passes it to
 * set_start_frames, so a class that converges just after p2p_established is still applied at the
 * start; the class is per battle. */
int exmbo_smart_delay_class_pending(void);

/* One local generate step, from the Execute hook (game thread, after the original Execute
 * returned and before the frame gate reads D). `impl` is the hooked object, `generated` its
 * serial, `last_recv_ns` the last game-vport receive time (0 = none), `rx_packets` the
 * cumulative receive count, `battle_active` the net-diag live-battle flag. */
void exmbo_smart_delay_frame(uintptr_t impl, uint32_t generated, uint64_t now_ns,
                             uint64_t last_recv_ns, uint64_t rx_packets, int battle_active);

/* Introspection for the tests and the counters. */
int32_t exmbo_smart_delay_current(void);
int32_t exmbo_smart_delay_target(void);
int exmbo_smart_delay_writes(void);
int exmbo_smart_delay_raises(void);
const char *exmbo_smart_delay_disable_reason(void);

#ifdef RD_TESTING
/* Shipped-test support: the knob is read once per process, so the tests steer the mode. */
void exmbo_smart_delay_test_set_mode(int mode); /* 0 off, 1 auto, 2 forced */
#endif

#endif
