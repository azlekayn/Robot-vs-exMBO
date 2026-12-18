/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Online diagnostics (Phase 0/1 + phase 2 input timing). On by default.
 *
 * Off costs one cached branch at the call sites: no file, no writer thread, no queue and no
 * alias work. When on, records are appended to <user dir>/net-diag/<UTC timestamp>.jsonl by a
 * dedicated writer thread. The launcher's Network page can turn it off.
 *
 * The file never contains payload bytes, NPIDs, player names, room codes, raw addresses,
 * absolute paths or input/button bytes. Peers, rooms and matching contexts are written as a
 * salted short hash ("alias"). The 128-bit alias salt is generated from the OS CSPRNG, is
 * never written, and is independent of the separate random session id. An alias is stable
 * within one file but cannot be reproduced from the file alone.
 *
 * Only the diagnostics leaf (<user dir>/net-diag) is forced owner-only (0700) and the
 * JSONL is 0600 on POSIX. Existing ancestor directories, including the user dir, are never
 * chmod'd; create_directories may create missing ancestors with the process umask.
 *
 * Records (one JSON object per line):
 *   session    build hashes (computed and written by the writer, with the measured
 *              hash_ms), title/serial, mode, platform, schema
 *   event      timestamped timeline: cat/name + small numeric or aliased fields
 *   p2p_peer   per-peer UDP counters, emitted once per second by the P2P transport
 *              (tx/rx packets and wire bytes, tx/rx packets per second, an inter-arrival
 *              jitter EWMA, gaps = inter-arrival > 100 ms, and the matching2 handshake RTT)
 *   frame      presented-frame pacing, emitted once per second (min/avg/max/p99, stalls,
 *              and the raw samples for a later histogram)
 *   input      input-timing records (detail/aggregate/baseline/capture/battle_end); counters
 *              and timings only, never button, stick or controller contents
 *   desync             the log-only peer state-hash check (cat "desync": mismatch, sample,
 *                      config, summary, refused, unchecked, ambiguous); frame numbers, 32-bit
 *                      hashes, kind masks, counters and booleans only
 *   input/frame        full per-frame input detail, only during the battle-start window,
 *                      scattered 1 s snippets, trigger captures and the end-of-battle flush
 *   input/aggregate    once per second while input flows; every frame is counted (D
 *                      min/avg/max, leg p50/p99/max, stalls/longest stall, ring/cap/late
 *                      drops, trigger/capture counters, detail count)
 *   input/baseline     marks the start of a full-detail window (startup or snippet)
 *   input/capture      the exact trigger instant of one flight-recorder capture
 *   input/stall        in-band serial-stall capture (not a battle end)
 *   input/battle_end   marks the real end-of-battle ring flush and its reason
 *   input/hook         a hook install record
 *   input/hook_unavailable  one refusal record (title/bytes/layout/vtable)
 *   input/hook_calls   live hook/gate/enqueue counters every 60 s, at battle end and session
 *                      end (numbers only)
 *   session_end
 *
 * input/frame payload (compact, v3): "a":[player, impl, d_frames, tick, serial_gen,
 * serial_recv, serial_con, players, pad_us, gen_us, send_age_us, recv_age_us, consume_us,
 * recv_delta, recv_stall, status, slot_mask, state_hash]. Negative means unknown/null; status
 * is 0 ok / 1 partial / -1 unknown (no receive hook), and recv_stall is -1 when the receive leg
 * is unknown. slot_mask has bit p set when input-ring slot p was still all-0xff at consume
 * (-1 unknown); state_hash is the sampled, pointer-normalised battle-state fingerprint
 * (-1 when not sampled this frame), written when the full consumed serial (`serial_gen -
 * d_frames`) is a multiple of EXMBO_NET_DIAG_STATE_HASH_EVERY. Its value is the replay-oracle
 * digest (flow/app carry per-peer fields), so it is not peer-comparable; the peer check is the
 * `desync` category (see docs/net-diagnostics.md).
 * The record carries an absolute "ts_ns", or "dt" (ns since the previous frame row in file
 * order) when the row is within one second of it. The old constant "frame_source" is gone.
 *
 * input/aggregate payload (compact, v3): short top-level keys w/n/tg/cp/sp/dt/rd/cd/lt/cxd/db
 * (window_ms, samples, triggers, captures, suppressed, detail, ring_drops, cap_drops, late,
 * dropped battle controls, settled D baseline)
 * and "p":[[player, impl, n, d_min, d_avg, d_max, stalls, longest_stall, pad_p50, pad_p99,
 * pad_max, gen_p50, gen_p99, gen_max, send_p50, send_p99, send_max, recv_p50, recv_p99,
 * recv_max, consume_p50, consume_p99, consume_max, serial_stalls, longest_serial_stall]].
 * Negative means null/empty. serial_stalls counts repeated consumed serials in the window;
 * longest_serial_stall is the longest repeat run in frames.
 *
 * The writer writes the session record first, after hashing the build artifacts. Start does
 * no build hashing. session_end accounting:
 *   records_written   data records successfully written (event, p2p_peer, frame, module,
 *                     input); excludes the session and session_end records
 *   lines_written     all lines successfully written before session_end; includes session,
 *                     excludes session_end
 *   lines_dropped     all rejected records (queue overflow + late shutdown rejects + write failures)
 *   queue_overflow_dropped / late_rejected / write_failures  components of lines_dropped
 *   queue_high_water  maximum queued records
 *   input_queued / input_written / input_dropped / input_cap_dropped / input_detail_frames
 *   input_captures / input_triggers_suppressed / input_end_captures / input_baseline_snippets
 *   input_control_dropped  battle controls dropped because the control mailbox was full
 *   final_record_included=false  session_end itself is not counted
 *
 * Timeline events used by the current code:
 *   timeline/signin, timeline/signout, timeline/signin_result
 *   matching/context_started, matching/context_stopped
 *   matching/room_create, matching/room_join, matching/room_leave
 *   matching/room_member_join, matching/room_member_leave
 *   signaling/p2p_pending, signaling/p2p_established, signaling/p2p_teardown
 *   battle/start, battle/end (approximate: first peer sample / last established-peer teardown,
 *                    peer idle or session end; fields say basis and approx=true)
 *   build/module
 *
 * Frame pacing: a stall is a presented-frame delta over 25 ms (EXMBO_NET_DIAG_STALL_MS
 * overrides it). This is a present interval, not a proven network wait or a measured
 * input delay. The analyzer uses the same default.
 *
 * Retention: at start the writer keeps the newest 8 sessions and at most 50 MB in
 * <user dir>/net-diag/. A session already recording is never pruned. One session stops at
 * 20 MB: the writer emits one "capped" record, drops later data records (counted as
 * cap_dropped) and still writes the final session_end.
 */
#ifndef EXMBO_NET_DIAG_H
#define EXMBO_NET_DIAG_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EXMBO_NET_DIAG_SCHEMA 1
#define EXMBO_NET_DIAG_STALL_MS_DEFAULT 25.0

/* The Windows network module resolves these entry points from the host exe (see
 * gpu/bbnet/shadps4/shadnet/diag_bridge_win.cpp). Only the writer translation unit defines
 * EXMBO_DIAG_BUILD_WRITER, so the bridge itself does not re-export them from the DLL. */
#ifdef _WIN32
#  ifdef EXMBO_DIAG_BUILD_WRITER
#    define EXMBO_DIAG_EXPORT __declspec(dllexport)
#  else
#    define EXMBO_DIAG_EXPORT
#  endif
#else
#  define EXMBO_DIAG_EXPORT
#endif

/* Starts the session if EXMBO_NET_DIAGNOSTICS=1, else returns 0 without side effects.
 * user_dir is the game's writable user folder (not the game install); the file goes to
 * user_dir/net-diag/. title/serial are param.sfo values; mode is "online", "lan" or
 * "offline". Idempotent; the first call wins. Returns 1 when the session is recording. */
int sanctuary_net_diag_start(const char *user_dir, const char *title, const char *serial,
                             const char *mode);

/* Cached opt-in flag. Cheap enough to call per frame; no lock or allocation. */
EXMBO_DIAG_EXPORT int sanctuary_net_diag_enabled(void);

/* How the session file is protected: "owner" (the DACL/POSIX mode was verified owner-only) or
 * "volume" (the volume stores no per-file ACLs, e.g. exFAT/FAT32: the reduced, volume-level
 * guarantee, named in the session record and on the console line); "" while diagnostics are
 * off. Never a path, a SID or a volume serial. */
EXMBO_DIAG_EXPORT const char *sanctuary_net_diag_protection(void);

/* Salted alias for a small identifier (peer, room, context, member). The returned pointer
 * is thread-local and valid until the next alias call on the same thread. Returns "" when
 * diagnostics are off; never returns the input value. */
EXMBO_DIAG_EXPORT const char *sanctuary_net_diag_alias(const char *kind, uint64_t value);

/* Timeline event. fields_json is an optional JSON object body without the outer braces,
 * e.g. "\"world\":1,\"owner\":true"; it must already be valid JSON. NULL/"" is allowed.
 * The line is enqueued for the writer thread; this call performs no file I/O. */
EXMBO_DIAG_EXPORT void sanctuary_net_diag_event(const char *category, const char *name, const char *fields_json);

/* Timeline event about one UDP peer, identified by its network-order address and port.
 * The file gets only the alias. Enqueued, no file I/O. */
EXMBO_DIAG_EXPORT void sanctuary_net_diag_peer_event(const char *category, const char *name, uint32_t addr_nbo,
                                   uint16_t port_nbo, const char *fields_json);

/* One per-second per-peer UDP sample. Counts are the deltas since the previous sample.
 * rtt_us is -1 when the signaling layer has not exposed one. Enqueued, no file I/O. */
EXMBO_DIAG_EXPORT void sanctuary_net_diag_peer_sample(uint32_t addr_nbo, uint16_t port_nbo, uint64_t tx_pkts,
                                    uint64_t tx_bytes, uint64_t rx_pkts, uint64_t rx_bytes,
                                    double jitter_ms, uint64_t gaps, int32_t rtt_us,
                                    uint32_t window_ms);

/* One presented frame, in milliseconds. Called from the present thread; only appends to
 * the bounded frame sample vector when enabled. */
void sanctuary_net_diag_frame(double frame_ms);

/* Phase 2 input timing. These records contain serials, player counts, timings and image
 * offsets only: never an 8-byte input block, button state, packet payload, address or path.
 * The producer API is lock-free and allocation-free so it is safe on the game thread; the
 * writer formats and writes the line. All calls are no-ops when diagnostics are off. */
typedef struct SanctuaryNetDiagInputFrame {
    uint64_t ts_ns;        /* host monotonic time the consume hook ran */
    uint64_t tick;         /* verified engine counter at ts_ns (0 when unreadable) */
    int64_t serial_gen;    /* generated serial, -1 when unknown */
    int64_t serial_recv;   /* received serial, -1 when unknown */
    int64_t serial_con;    /* consumed serial, -1 when unknown */
    int32_t d_frames;      /* (serial_gen - serial_con) & 0xff, -1 when unknown */
    int32_t players;       /* player-vector count, -1 when unknown */
    int32_t impl;          /* GetKeyBlockSlot implementation: 0 A, 1 B, -1 unknown */
    int32_t player;        /* player index passed to GetKeyBlockSlot, -1 unknown */
    int32_t status;        /* 0 ok, 1 partial (missing generate leg), -1 unknown (no recv hook) */
    int32_t pad_us;        /* pad sample -> generate start, -1 when unknown */
    int32_t gen_us;        /* Execute hook cost, -1 when unknown */
    int32_t send_age_us;   /* consume time - last game-vport send, -1 when none */
    int32_t recv_age_us;   /* consume time - last game-vport receive, -1 when none */
    int32_t consume_us;    /* receive start -> consume, -1 when unknown */
    int32_t recv_delta;    /* Update received-counter delta, -1 when unknown */
    int32_t recv_stall;    /* 1 when online and no receive for > 50 ms, 0 ok, -1 unknown/offline */
    int32_t slot_mask;     /* bit p = input-ring slot p unset (0xff) at consume, -1 unknown */
    int64_t state_hash;    /* sampled battle-state fingerprint, -1 when not sampled */
} SanctuaryNetDiagInputFrame;

typedef enum SanctuaryNetDiagInputHook {
    SANCTUARY_NET_DIAG_HOOK_INSTALL = 0,
    SANCTUARY_NET_DIAG_HOOK_EXECUTE = 1,
    SANCTUARY_NET_DIAG_HOOK_UPDATE = 2,
    SANCTUARY_NET_DIAG_HOOK_SLOT_A = 3,
    SANCTUARY_NET_DIAG_HOOK_SLOT_B = 4,
    SANCTUARY_NET_DIAG_HOOK_TITLE = 5,
    SANCTUARY_NET_DIAG_HOOK_LAYOUT = 6
} SanctuaryNetDiagInputHook;

typedef enum SanctuaryNetDiagInputReason {
    SANCTUARY_NET_DIAG_REASON_NONE = 0,
    SANCTUARY_NET_DIAG_REASON_TITLE = 1,
    SANCTUARY_NET_DIAG_REASON_BYTES = 2,
    SANCTUARY_NET_DIAG_REASON_VTABLE = 3,
    SANCTUARY_NET_DIAG_REASON_LAYOUT = 4
} SanctuaryNetDiagInputReason;

typedef struct SanctuaryNetDiagInputHookEvent {
    uint64_t ts_ns;
    uint64_t entry;      /* image offset, 0 when not applicable */
    uint64_t vtable;     /* image offset, 0 when not applicable */
    uint64_t expected;   /* image offset or qword value, 0 when not applicable */
    uint64_t actual;     /* image offset or qword value, 0 when not applicable */
    int32_t hook;        /* SanctuaryNetDiagInputHook */
    int32_t reason;      /* SanctuaryNetDiagInputReason */
    int32_t ok;          /* 1 installed, 0 refused */
    int32_t hooks;       /* number installed when ok */
} SanctuaryNetDiagInputHookEvent;

void sanctuary_net_diag_input_frame(const SanctuaryNetDiagInputFrame *frame);
void sanctuary_net_diag_input_hook(const SanctuaryNetDiagInputHookEvent *event);

/* Game-vport send/receive timestamps for the input path. Cheap atomics; no queue work. */
EXMBO_DIAG_EXPORT void sanctuary_net_diag_input_net_send(uint32_t bytes);
EXMBO_DIAG_EXPORT void sanctuary_net_diag_input_net_recv(uint32_t bytes);

/* Last game-vport send/receive time and counts, for the per-frame input record. Returns 0
 * when diagnostics are off or no event has happened yet. */
int sanctuary_net_diag_input_ages(uint64_t *send_ns, uint64_t *recv_ns, uint64_t *tx_packets,
                                  uint64_t *rx_packets);

/* Approximate battle state, already maintained from P2P peer samples. */
EXMBO_DIAG_EXPORT int sanctuary_net_diag_battle_active(void);

/* The game's linear consumed battle frame (`serial_gen - d_frames`) of the newest input record,
 * or -1 when diagnostics are off, no battle is running, or no input frame has been recorded.
 * Numbers only: it is the join key a split/route row uses, so a reader can line a network
 * episode up with the frame the simulation was on. */
EXMBO_DIAG_EXPORT int64_t sanctuary_net_diag_battle_frame(void);

/* The local pad index of the newest input record (the player argument the game passes to its
 * input slot hook), or -1 when diagnostics are off or no input frame has been recorded. It is the
 * seat this process drives; the battle-start roster row compares it with the room order. */
EXMBO_DIAG_EXPORT int sanctuary_net_diag_local_seat(void);

/* Enqueues a bounded path-only internal job. The writer hashes the actually loaded module
 * and records its role + basename + SHA-256; the path is never written. Off: no work. */
void sanctuary_net_diag_note_module(const char *role, const char *path);

/* Closes admission, rejects and counts in-flight late enqueues, stops the writer, drains
 * accepted records, writes session_end with final accounting and closes the file. Registered
 * with atexit; safe to call twice. */
void sanctuary_net_diag_shutdown(void);

/* Introspection for the regression tests and the release evidence. All counters are 0
 * when diagnostics are off. queue_limit_* are the active bounds; max_queue_depth is the
 * high-water mark. */
typedef struct SanctuaryNetDiagStats {
    uint64_t alias_hashes;
    uint64_t lines_queued;
    uint64_t lines_dropped;
    uint64_t overflow_dropped;
    uint64_t late_rejected;
    uint64_t records_written;
    uint64_t lines_written;
    uint64_t flush_calls;
    uint64_t write_failures;
    uint64_t max_queue_depth;
    uint64_t queue_depth;
    uint64_t queue_limit_lines;
    uint64_t queue_limit_bytes;
    uint64_t input_queued;    /* input records enqueued into the lock-free ring */
    uint64_t input_written;   /* input records formatted and written */
    uint64_t input_dropped;   /* input records rejected because the ring was full */
    uint64_t input_cap_dropped; /* input records dropped by the session byte cap */
    uint64_t input_detail_frames; /* per-frame detail records written */
    uint64_t input_captures;  /* flight-recorder captures started */
    uint64_t input_suppressed; /* triggers suppressed by cooldown or the session cap */
    uint64_t input_end_captures; /* real end-of-battle flushes (not input/stall) */
    uint64_t input_control_dropped; /* battle controls dropped on a full mailbox */
    int enabled;
} SanctuaryNetDiagStats;

void sanctuary_net_diag_stats(SanctuaryNetDiagStats *out);

/* Live hook-path counters (numbers only; no game bytes). Called from the hooked guest
 * methods and from the record gate. */
void sanctuary_net_diag_note_hook_call(int hook, int players, int player_arg);
void sanctuary_net_diag_note_hook_gate(int gate);

#ifdef RD_TESTING
/* Test-only: the console refusal-token mapping. A failure must never print a success token
 * ("ok"/"owner"/"volume"), so those map to "create-failed"; real refusal tokens pass through. */
const char *sanctuary_net_diag_test_refusal_token(const char *reason);
/* Test-only: arm a one-shot writer stall of ms milliseconds inside WriteBatch. */
void sanctuary_net_diag_test_stall_writer(uint64_t ms);
/* Test-only: true once the armed stall has been entered. */
int sanctuary_net_diag_test_writer_stall_entered(void);
/* Test-only: true once the one-time session record (module hashing) is written and the
 * writer loop can drain input. */
int sanctuary_net_diag_test_writer_ready(void);
/* Test-only: fill the control mailbox with no-op entries (never applied). */
void sanctuary_net_diag_test_fill_controls(int count);
#endif

#ifdef __cplusplus
}
#endif
#endif
