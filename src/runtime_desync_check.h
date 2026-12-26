/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Log-only peer state-hash check, v1 (see .agent-work/rollback/DESYNC-CHECK-DESIGN.md r2).
 *
 * The game's delay lockstep has no desync detection: peers never exchange state. This module
 * samples a small, provably peer-equal part of the battle state once per 60 consumed frames,
 * hands the sample to our own signaling plane (vport 0xFFFF, SHAD subtype 0x25) and compares
 * the peer's sample with the local one. It only writes net-diag records: it never changes the
 * simulation, never exits and is off in public builds unless EXMBO_DESYNC_CHECK=1.
 *
 * Frame identity is the **linear consumed serial**: `serial_gen - d_frames` (the same value
 * tools/net-diag and cross-test compare-hash.py derive). The ring cursor byte (serial_con)
 * repeats every 256 frames, so it cannot be the cadence, the label or the tail. When the
 * generate leg is unavailable the module falls back to a wrap-aware count of cursor deltas,
 * reset per battle session (R3 C1).
 *
 * The wire body is 12 bytes, native (little-endian) order, built with memcpy on both sides:
 *   {u16 seq, u16 frame_lo, u16 kind, u8 layout_ver, u8 title_tag, u32 hash32}
 * The SHAD payload is 5 (magic + type) + 12 = 17 bytes; the carrier's 4-byte vport header is
 * added by SendFrame, so the datagram is 21 bytes. Every other payload size is refused (R2 B1).
 *
 * Nothing here reads or logs input contents: the digest covers scalars only and the log carries
 * frame numbers, 32-bit hashes, kind masks, build tags, counters and booleans.
 */
#ifndef EXMBO_RUNTIME_DESYNC_CHECK_H
#define EXMBO_RUNTIME_DESYNC_CHECK_H

#include <stddef.h>
#include <stdint.h>

#include "host_export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* v1 kind mask. The bits are part of the wire protocol and frozen with EXMBO_DESYNC_LAYOUT_VER:
 * a build that adds, removes or redefines a bit must bump the layout version, otherwise a
 * different mask is only caught by the mask comparison itself (still `config`, never `desync`). */
#define EXMBO_DESYNC_KIND_MANAGER 0x0001u
#define EXMBO_DESYNC_KIND_DEPOT_COUNT 0x0002u
#define EXMBO_DESYNC_KIND_DEPOT_STATE 0x0004u
#define EXMBO_DESYNC_KIND_INPUT_CURSOR 0x0008u
#define EXMBO_DESYNC_KIND_INPUT_CONSUMED 0x0010u
#define EXMBO_DESYNC_KIND_V1                                                        \
    (EXMBO_DESYNC_KIND_MANAGER | EXMBO_DESYNC_KIND_DEPOT_COUNT |                    \
     EXMBO_DESYNC_KIND_DEPOT_STATE | EXMBO_DESYNC_KIND_INPUT_CURSOR |                \
     EXMBO_DESYNC_KIND_INPUT_CONSUMED)

/* Identity of the offset set and the pointer-normalisation rule. Frozen: any change bumps it,
 * so a peer with a different rule is `config`, never `desync`.
 *
 * v2 (round 2): the manager kind is the documented written-field set only, and the depot team
 * table is hashed only for slots the depot actually holds (R3 C2: peer-equal without any
 * allocator fill).
 *
 * K_MANAGER fields (all written by the replay-manager code the oracle reads, 0164 offsets):
 *   +0x000 vptr (image pointer, normalised), +0x008 valid u8, +0x00a play u8,
 *   +0x00d active u8, +0x014 frame u32, +0x0b8 count u32, +0x908 count2 u32.
 *   The rest of the 0x920 header is **not** hashed: its padding was only ever proven equal with
 *   EXMBO_DIAG_ALLOC_FILL on. Coverage limit, stated rather than hidden.
 *
 * K_DEPOT_COUNT: +0x2008 signed highest used index (u32).
 * K_DEPOT_STATE: for i in 0..count, a presence marker plus depot+0x1008+i*4 only when the slot's
 *   unit pointer (depot+0x8+i*8) is non-null. Slots the depot does not hold are never read: their
 *   team ids are never cleared (`0x729b92` only nulls the pointer), so they are stale bytes.
 *
 * K_INPUT_CURSOR/CONSUMED: per input object, the consumed byte `*(u8*)(*(u64*)(impl+0x08))`. Scalars only, hashed raw (never through
 *   the normaliser). The objects are the ones the **slot hooks actually see** (`self+0x08` of
 *   GetKeyBlockSlot, slot A then slot B, deduplicated if identical), because the Update hook never
 *   fires in a real online match (measured `update: 0`; R3 N1). One missing object is tolerated
 *   (hashed alone, `desync/coverage` once); the Update self is no longer used.
 *   v3: the generated serial (`*(u32*)(*(u64*)(impl+0x10))`) is out. It is the consumed frame plus
 *   the local input delay, which the peers do not share: after a Wi-Fi roam one side ran at 6 and
 *   the other at 5, and every sample from there on was a false mismatch.
 *   +0x18 (last written) and +0x4024 (recv cursor) are not in 0164's proven set and stay out
 *   until a two-copy round proves them.
 */
#define EXMBO_DESYNC_LAYOUT_VER 3u
/* Body bytes (seq..hash32). The vport header and the SHAD magic/type are added by the carrier. */
#define EXMBO_DESYNC_BODY_SIZE 12u
#define EXMBO_DESYNC_SHAD_HEADER_SIZE 5u
#define EXMBO_DESYNC_PAYLOAD_SIZE (EXMBO_DESYNC_SHAD_HEADER_SIZE + EXMBO_DESYNC_BODY_SIZE)
#define EXMBO_DESYNC_WIRE_SIZE_V1 (4u + EXMBO_DESYNC_PAYLOAD_SIZE)
#define EXMBO_DESYNC_SAMPLE_EVERY 60u
#define EXMBO_DESYNC_WARMUP_FRAMES 30u
#define EXMBO_DESYNC_WINDOW_SAMPLES 96u
/* Design §3.3: the last ~30 sampled frames are the WinLose tail and are not verdict-counted. */
#define EXMBO_DESYNC_TAIL_SAMPLES 30u
#define EXMBO_DESYNC_TAIL_FRAMES \
    ((int32_t)(EXMBO_DESYNC_TAIL_SAMPLES * EXMBO_DESYNC_SAMPLE_EVERY))
/* The consume hook runs once per consumed frame, so a correct label advances by at most a few
 * frames between calls. A larger jump means the 8-bit lag wrapped (>= 256), where the
 * derivation is invalid; the sample is refused rather than mislabelled. */
#define EXMBO_DESYNC_MAX_LABEL_JUMP 8

typedef struct ExmboDesyncSample {
    uint16_t seq;
    uint16_t frame_lo;
    uint16_t kind;
    uint8_t layout_ver;
    uint8_t title_tag;
    uint32_t hash32;
} ExmboDesyncSample;

/* Non-zero when the check is compiled in and enabled (tester/private default or
 * EXMBO_DESYNC_CHECK=1) and net diagnostics are recording. Safe to call every frame. */
EXMBO_HOST_EXPORT int runtime_desync_check_enabled(void);

/* Called once after the diag hooks install succeeded (title/bytes/layout verified). image is
 * the prepared guest image the diag module already validates. */
void runtime_desync_check_init(unsigned char *image, size_t size, const char *serial);

/* Called when the diag install refuses: one desync/refused record (never a crash, never a
 * sample).
 */
void runtime_desync_check_refuse(const char *reason);

/* One consumed frame, from the rollback diag consume hook (game thread), before its battle
 * gate: battle_active is sanctuary_net_diag_battle_active().
 *
 *   consume_linear  serial_gen - d_frames: the shared linear consumed serial, -1 when the
 *                   generate leg is unavailable.
 *   consume_byte    the 8-bit ring cursor (serial_con); used only as the wrap-aware fallback.
 *   impl_a/impl_b   the two input objects the slot hooks recorded, in slot order (0 when not
 *                   seen yet). At least one is required; a missing one is tolerated.
 *
 * No work when disabled. A held frame repeats the consumed frame and is ignored. A label jump
 * larger than EXMBO_DESYNC_MAX_LABEL_JUMP means the derived lag exceeds the 8-bit ring (>= 256
 * frames of stall), where `gen - ((gen - cursor) & 0xff)` is no longer the consumed frame: that
 * sample is refused (`lag`) and the label is re-synced (R3 N4).
 */
void runtime_desync_check_frame(int32_t consume_linear, int32_t consume_byte, uintptr_t impl_a,
                                uintptr_t impl_b, int battle_active);

/* Transport bridge. Called from libexmbonet (resolved from the exe, like the net-diag writer):
 *   runtime_desync_tx_next   the next sample that is due to be sent (the second copy of a
 *                            sample is due ~35 ms after the first); 0 when none.
 *   runtime_desync_rx        one received body (exactly EXMBO_DESYNC_BODY_SIZE bytes, after
 *                            the SHAD magic/type), from a source already member-gated by the
 *                            transport. Pairs, compares and logs.
 *   runtime_desync_note_drop  a transport-side drop to count: 1 non-member, 2 wrong size,
 *                            3 over rate, 4 queue full.
 *   runtime_desync_note_unchecked  a peer pair that v1 cannot check (relay-only link).
 *   runtime_desync_note_no_roster  the transport had no member roster to send to (e.g. relay
 *                                  disabled): one named refusal row instead of a silent no-op.
 */
EXMBO_HOST_EXPORT int runtime_desync_tx_next(ExmboDesyncSample *out);
EXMBO_HOST_EXPORT int runtime_desync_rx(uint16_t member, uint32_t addr_nbo, uint16_t port_nbo,
                      const uint8_t *body, size_t size);
EXMBO_HOST_EXPORT void runtime_desync_note_drop(int reason);
EXMBO_HOST_EXPORT void runtime_desync_note_unchecked(uint16_t member, uint32_t addr_nbo, uint16_t port_nbo);

/* No room-member roster was available when a sample was due (the relay snapshot is the roster),
 * so nothing could be sent. One `desync/refused {"reason":"roster"}` row per session: a match
 * whose summary shows zero sent samples and no refusal would otherwise be unreadable. */
EXMBO_HOST_EXPORT void runtime_desync_note_no_roster(void);

#ifdef DESYNC_TESTING
/* Test-only seams: the shipped binary has no way to inject a digest, a reader or a poke. The
 * forced-mismatch environment variable exists only in a DESYNC_TESTING build (R2 C2). */
void runtime_desync_test_set_reader(int64_t (*fn)(uintptr_t, void *, uint64_t));
void runtime_desync_test_set_mapped(int (*fn)(uintptr_t, uint64_t));
void runtime_desync_test_set_user_range(uint64_t lo, uint64_t hi);
int runtime_desync_test_normalise(uint64_t word, uint64_t *out);
uint64_t runtime_desync_test_digest(void *object, size_t size);
void runtime_desync_test_reset(void);
uint32_t runtime_desync_test_rows(void);
void runtime_desync_test_enable(void);
void runtime_desync_test_set_poke(int32_t consume_linear);
void runtime_desync_test_set_grace(uint64_t ns);
void runtime_desync_test_set_force_digest(int on);
void runtime_desync_test_set_summary_interval(uint64_t ns);
void runtime_desync_test_refuse(const char *reason);
uint8_t runtime_desync_test_title_tag(const char *serial);
int runtime_desync_test_impl_coverage(void);
void runtime_desync_test_add_sample(int64_t consume_index, uint32_t hash32);
void runtime_desync_test_counters(uint64_t *samples_tx, uint64_t *matched, uint64_t *mismatched,
                                  uint64_t *unpaired, uint64_t *late, uint64_t *rejects,
                                  uint64_t *dups, uint64_t *tail_diff,
                                  uint64_t *input_shift_frames, uint64_t *over_rate,
                                  uint64_t *stale);
#endif

#ifdef __cplusplus
}
#endif
#endif
