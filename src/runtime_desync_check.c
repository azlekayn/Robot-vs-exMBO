/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Log-only peer state-hash check, v1. See runtime_desync_check.h for the contract and
 * .agent-work/rollback/DESYNC-CHECK-DESIGN.md r2 for the design.
 *
 * Everything here runs on the game thread inside the existing rollback-diag consume hook, at
 * the same quiescent point the replay sampler uses, and only once per 60 consumed frames.
 * The receive side runs on the matching2 worker thread, through the transport's own bounded
 * queue. Records go through the net-diag writer's enqueue-only API: no file I/O, no lock and
 * no allocation on the game thread.
 */
#define _GNU_SOURCE
#include "runtime_desync_check.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

/* net-diag writer (gpu/shim/sanctuary_net_diag.cpp). Declared here, not by including its
 * header, so the standalone test can provide its own writer without the whole GPU tree. */
extern int sanctuary_net_diag_enabled(void);
extern void sanctuary_net_diag_event(const char *category, const char *name,
                                     const char *fields_json);
extern void sanctuary_net_diag_peer_event(const char *category, const char *name,
                                          uint32_t addr_nbo, uint16_t port_nbo,
                                          const char *fields_json);

/* Guest image constants, identical to the rollback diag's verified 1.15 layout (EU/US). */
enum {
    DS_MANAGER = 0x1e4cfc0,
    DS_FRAMEWORK_HANDLE = 0x26e88c0,
    DS_FRAMEWORK_INSTANCE = 0x1ea0,
    DS_FRAMEWORK_CAPTURE = 0x8,
    DS_FRAMEWORK_DEPOT = 0x28,
    DS_DEPOT_TABLE_OFF = 0x8,
    DS_DEPOT_COUNT_OFF = 0x2008,
    DS_DEPOT_STATE_OFF = 0x1008,
    DS_DEPOT_SLOTS = 512,
    DS_INPUT_GEN_PTR = 0x10,
    DS_INPUT_CON_PTR = 0x08,
    DS_IMAGE_SIZE = 0x271c5bc,
};

/* The replay-manager fields the oracle reads and the replay code writes (0164 offsets). Only
 * these are hashed: the rest of the 0x920 header was never proven peer-equal without the
 * allocator-fill knob. See the header comment (EXMBO_DESYNC_LAYOUT_VER). */
static const struct {
    uint16_t offset;
    uint8_t size;
} ds_manager_fields[] = {
    {0x000, 8}, /* vptr: an image pointer, equal on both peers, normalised */
    {0x008, 1}, /* valid */
    {0x00a, 1}, /* play */
    {0x00d, 1}, /* active */
    {0x014, 4}, /* frame counter */
    {0x0b8, 4}, /* count from the replay header */
    {0x908, 4}, /* count from the input-array trailer */
};

#define DS_USER_MIN_DEFAULT UINT64_C(0x1000000000)
#define DS_USER_MAX_DEFAULT UINT64_C(0xfc00000000)
#define DS_PHYS_PTR_MIN UINT64_C(0x01000000)

/* Bounds: one sample per second, 200 verdict rows and 32 diagnostic rows per match, 4 config
 * rows per peer (R2 C3), 64 peers (the relay's own cap; member ids above 63 are rejected and
 * counted, never guessed). */
#define DS_MAX_SAMPLES EXMBO_DESYNC_WINDOW_SAMPLES
#define DS_PAIRING_FRAMES \
    ((int64_t)(EXMBO_DESYNC_WINDOW_SAMPLES * EXMBO_DESYNC_SAMPLE_EVERY))
#define DS_TX_RING 8
#define DS_TX_REPEAT_NS (35ull * 1000000ull)
#define DS_MAX_PEERS 64
#define DS_ROW_CAP_MISMATCH 200
#define DS_ROW_CAP_OTHER 32
#define DS_CONFIG_PER_PEER 4
#define DS_MISMATCH_INTERVAL_NS (1ull * 1000000000ull)
#define DS_UNPAIRED_INTERVAL_NS (60ull * 1000000000ull)
/* R3 C7: a sample queued at the end of the previous battle cannot reach us minutes later over
 * UDP, but an instant rematch can overlap by a few hundred ms. Ignore samples for the first
 * 500 ms of a session (the first sample is at consumed frame 60, ~1 s) so a stale
 * (seq, frame_lo) pair cannot be compared against the new one. */
#define DS_SESSION_GRACE_NS (500ull * 1000000ull)
/* A flapping battle flag (local only) must not write one summary per flap (R2 round 2). */
#define DS_SUMMARY_INTERVAL_NS (10ull * 1000000000ull)
/* Mismatch indices kept for the tail reclassification: the last 30 samples are 30 entries. */
#define DS_MISMATCH_RING 256

typedef struct {
    ExmboDesyncSample sample;
    int64_t consume_index;
    uint64_t ns;
    int tail;
} DsLocalSample;

typedef struct {
    int used;
    uint16_t member;
    uint32_t addr_nbo;
    uint16_t port_nbo;
    int have_seq;
    uint16_t last_seq;
    uint16_t last_frame_lo;
    int have_cfg;
    uint16_t cfg_kind;
    uint8_t cfg_layout;
    uint8_t cfg_title;
    int cfg_rows;
    uint64_t last_mismatch_ns;
    uint64_t last_unpaired_ns;
    int unchecked_logged;
} DsPeer;

typedef struct {
    ExmboDesyncSample sample;
    uint64_t due_ns;
    int sent;
} DsTx;

/* One lock for the session state and the tx ring. Statically initialised so a refusal path
 * (install failed before init) and a later successful install can both use it. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static struct {
    int enabled;
    int inited;
    unsigned char *image;
    size_t image_size;
    int have_image;
    uint8_t title_tag;

    /* battle session */
    int session;
    uint32_t seq;
    int have_last;
    int64_t last_index; /* linear consumed frame */
    int32_t last_byte;
    int64_t tail_from;
    uint64_t session_ns;
    uint64_t grace_ns;
    uint64_t hash_us_max;
    int ambiguous_logged;
    const char *refuse_reasons[8];
    int refuse_reason_count;
    int coverage_logged;
    int impl_coverage;
    uint64_t lag_breaks;
    uint64_t flaps;
    /* Summary budget: the stamp is the last written summary at the time the session began
     * (per session, so a flap chain is decided on that session's own snapshot); the process
     * value is only the source for the next snapshot. */
    uint64_t last_summary_ns;
    uint64_t summary_stamp_ns;
    uint64_t summary_interval_ns;
    int mismatch_rows;
    int other_rows;
    /* consumed indices of this session's mismatched samples, newest 256 (>= 30 samples = the
     * whole tail), so the last-30-sample verdicts can be reclassified at session end (R3 N2). */
    int64_t mismatch_index[DS_MISMATCH_RING];
    int mismatch_head;
    int mismatch_count;

    /* local samples, newest at (head-1) */
    DsLocalSample samples[DS_MAX_SAMPLES];
    int sample_head;
    int sample_count;

    /* tx ring: single producer (game thread), consumers serialised by lock */
    DsTx tx[DS_TX_RING];
    int tx_head;
    int tx_tail;

    /* counters stashed from flap-suppressed sessions; merged into the next written summary so
     * a flap's mismatched/tail_diff is never lost (R3 D3-C2) */
    uint64_t pending_frames;
    uint64_t pending_samples_tx, pending_samples_rx, pending_matched, pending_mismatched;
    uint64_t pending_unpaired, pending_lost, pending_late, pending_rejects;
    uint64_t pending_over_rate, pending_tail_diff, pending_input_shift_frames, pending_dups;
    uint64_t pending_stale, pending_lag_breaks, pending_hash_us_max;

    /* counters (per match) */
    uint64_t frames;
    uint64_t samples_tx;
    uint64_t samples_rx;
    uint64_t matched;
    uint64_t mismatched;
    uint64_t unpaired;
    uint64_t lost;
    uint64_t late;
    uint64_t rejects;
    uint64_t over_rate;
    uint64_t tail_diff;
    uint64_t input_shift_frames;
    uint64_t dups;
    uint64_t stale;

    DsPeer peers[DS_MAX_PEERS];

    /* depot discovery cache (revalidated every sample) */
    uintptr_t depot;
    int find_attempts;

    /* forced-mismatch seam and a synthetic digest: test builds only (R2 C2) */
    int32_t poke_frame;
    int poke_done;
    int force_digest;

    uint64_t user_lo;
    uint64_t user_hi;
} g = {
    .grace_ns = DS_SESSION_GRACE_NS,
    .summary_interval_ns = DS_SUMMARY_INTERVAL_NS,
    .poke_frame = -1,
    .user_lo = DS_USER_MIN_DEFAULT,
    .user_hi = DS_USER_MAX_DEFAULT,
};

/* The wire body is built with memcpy on both sides; the struct must stay exactly 12 bytes. */
_Static_assert(sizeof(ExmboDesyncSample) == EXMBO_DESYNC_BODY_SIZE,
               "desync sample body must stay 12 bytes");
_Static_assert(EXMBO_DESYNC_PAYLOAD_SIZE == 17u, "SHAD payload is 5 + 12 = 17 bytes");
_Static_assert(EXMBO_DESYNC_WIRE_SIZE_V1 == 21u, "21 B on the wire, vport header included");

/* ---- memory access ------------------------------------------------------------------- */

extern int64_t runtime_host_read_some(uintptr_t address, void *dst, uint64_t size)
    __attribute__((weak));
extern int runtime_memory_is_mapped(uintptr_t address, uint64_t size) __attribute__((weak));

#ifdef DESYNC_TESTING
static int64_t (*ds_test_read)(uintptr_t, void *, uint64_t);
static int (*ds_test_mapped)(uintptr_t, uint64_t);
#endif

static int ds_read(uintptr_t address, void *dst, size_t size) {
#ifdef DESYNC_TESTING
    if (ds_test_read) return ds_test_read(address, dst, (uint64_t)size) == (int64_t)size;
#endif
    if (runtime_host_read_some)
        return runtime_host_read_some(address, dst, (uint64_t)size) == (int64_t)size;
#ifdef DESYNC_TESTING
    memcpy(dst, (const void *)address, size);
    return 1;
#else
    return 0;
#endif
}

static int ds_mapped(uintptr_t address, uint64_t size) {
#ifdef DESYNC_TESTING
    if (ds_test_mapped) return ds_test_mapped(address, size);
#endif
    return runtime_memory_is_mapped ? runtime_memory_is_mapped(address, size) : 0;
}

static uint64_t ds_pool_size(void) {
    static uint64_t size;
    if (!size) {
        const char *env = getenv("EXMBO_DMEM_MB");
        uint64_t mb = env ? strtoull(env, NULL, 10) : 0;
        if (mb < 5056 || mb > 16384) mb = 5056;
        size = mb << 20;
    }
    return size;
}

/* Pointer normalisation (design §2.4), unconditional and identical on both peers: not behind a
 * knob and not narrowed to 8-aligned words.
 *
 *   (a) 0 stays 0
 *   (b) a direct-pool physical offset [0x01000000, pool) is layout
 *   (c) a guest address in the user range is layout. The design says "and resolves to a live
 *       allocation"; this line (main, no rollback arena tracker) keeps the blanket range rule.
 *       It is conservative, identical on both peers, and it also zeroes an in-window data word
 *       (for example a float 1.0f zero-extended is 0x3F800000): a real difference in such a
 *       word is invisible. That coverage cap is stated in the request (R3 C5).
 *   (d) an interior pointer at +4 (value % 8 == 4) whose base resolves is layout. This is the
 *       F15 case (app+0x13c0): a word that is data on one peer and a pointer on the other.
 */
static uint64_t ds_normalise(uint64_t w) {
    if (!w) return 0;
    if (w >= DS_PHYS_PTR_MIN && w < ds_pool_size()) return 0;
    if (w >= g.user_lo && w < g.user_hi) return 0;
    if ((w & 7) == 4 && ds_mapped((uintptr_t)(w - 4), 8)) return 0;
    return w;
}

static uint64_t ds_mix(uint64_t h, uint64_t w) {
    h ^= w;
    h *= UINT64_C(0x9e3779b185ebca87);
    h ^= h >> 29;
    return h;
}

#define DS_SEED UINT64_C(0xcbf29ce484222325)

#ifdef DESYNC_TESTING
/* Test seam: hash [address,address+size) word-wise with the same mix and normaliser as the
 * product digest. The product digest hashes named fields, not ranges, so this is not linked
 * into a shipped build. */
static int ds_hash_range(uint64_t *h, uintptr_t address, size_t size, int *ambiguous) {
    unsigned char buf[4096];
    for (size_t base = 0; base < size; base += sizeof(buf)) {
        const size_t n = size - base < sizeof(buf) ? size - base : sizeof(buf);
        if (!ds_read(address + base, buf, n)) return 0;
        for (size_t i = 0; i + 8 <= n; i += 8) {
            uint64_t w;
            memcpy(&w, buf + i, sizeof(w));
            if (w && w >= g.user_lo && w < g.user_hi && (w & 7) == 4) {
                if (ambiguous) ++*ambiguous;
            }
            *h = ds_mix(*h, ds_normalise(w));
        }
    }
    return 1;
}
#endif

/* ---- object discovery ---------------------------------------------------------------- */

/* The vtable's typeinfo name, as the 1.15 prepared image stores it (32-bit name offset). */
static int ds_vtable_name(uint64_t vtable, char *out, size_t cap) {
    if (!g.image || !cap || !vtable || (vtable & 7)) return 0;
    const uint64_t base = (uint64_t)(uintptr_t)g.image;
    uint64_t voff;
    if (vtable >= base && vtable - base < g.image_size) voff = vtable - base;
    else if (vtable < g.image_size) voff = vtable;
    else return 0;
    if (voff < 8 || voff + 8 > g.image_size) return 0;
    uint64_t ti;
    memcpy(&ti, g.image + voff - 8, sizeof(ti));
    uint64_t tioff;
    if (ti >= base && ti - base < g.image_size) tioff = ti - base;
    else if (ti < g.image_size) tioff = ti;
    else return 0;
    if (tioff + 12 > g.image_size) return 0;
    uint32_t nameoff;
    memcpy(&nameoff, g.image + tioff + 8, sizeof(nameoff));
    if (!nameoff || nameoff >= g.image_size) return 0;
    const char *name = (const char *)(g.image + nameoff);
    size_t room = g.image_size - nameoff, n = 0;
    while (n + 1 < cap && n < room && name[n]) {
        out[n] = name[n];
        ++n;
    }
    out[n] = 0;
    return n != 0;
}

static int ds_name_has(const char *name, const char *needle) {
    const size_t n = strlen(needle);
    for (const char *p = name; *p; ++p)
        if (strncmp(p, needle, n) == 0) return 1;
    return 0;
}

static int ds_class_ok(uintptr_t address, uint64_t size, const char *needle) {
    if (!address || !size || !ds_mapped(address, size)) return 0;
    uint64_t vtable = 0;
    if (!ds_read(address, &vtable, sizeof(vtable))) return 0;
    char name[128];
    return ds_vtable_name(vtable, name, sizeof(name)) && ds_name_has(name, needle);
}

/* Read a pointer through the fault-safe reader; 0 unless it is in the guest user range. */
static uintptr_t ds_read_ptr(uintptr_t at) {
    uint64_t p = 0;
    if (!ds_read(at, &p, sizeof(p))) return 0;
#ifdef DESYNC_TESTING
    if (g.force_digest) return (uintptr_t)p; /* host-memory fixture in the tests */
#endif
    if (p < g.user_lo || p >= g.user_hi) return 0;
    return (uintptr_t)p;
}

static uintptr_t ds_find_depot(void) {
    if (!g.have_image || g.image_size < DS_IMAGE_SIZE) return 0;
    uintptr_t holder = ds_read_ptr((uintptr_t)g.image + DS_FRAMEWORK_HANDLE);
    if (!holder) return 0;
    uintptr_t target = ds_read_ptr(holder + DS_FRAMEWORK_INSTANCE);
    if (!target) return 0;
    uintptr_t capture = ds_read_ptr(target + DS_FRAMEWORK_CAPTURE);
    static const uint64_t deltas[] = {0ull, 0xb8ull, 0xc0ull, 0x6600ull};
    uintptr_t fw = 0;
    if (capture && ds_class_ok(capture, 0x6608, "CFrameworkBattle")) {
        fw = capture;
    } else {
        for (size_t i = 0; i < sizeof deltas / sizeof deltas[0] && !fw; ++i) {
            if (target <= deltas[i]) continue;
            const uintptr_t candidate = target - (uintptr_t)deltas[i];
            if (ds_class_ok(candidate, 0x6608, "CFrameworkBattle")) fw = candidate;
        }
    }
    if (!fw) return 0;
    uintptr_t depot = ds_read_ptr(fw + DS_FRAMEWORK_DEPOT);
    if (!depot) return 0;
    if (!ds_class_ok(depot, 0x2010, "CFrameworkDepotUnit")) return 0;
    return depot;
}

/* ---- logging ------------------------------------------------------------------------- */

static int ds_diag_on(void) { return sanctuary_net_diag_enabled() != 0; }

static int ds_row_mismatch(void) {
    if (g.mismatch_rows >= DS_ROW_CAP_MISMATCH) return 0;
    ++g.mismatch_rows;
    return 1;
}

static int ds_row_other(void) {
    if (g.other_rows >= DS_ROW_CAP_OTHER) return 0;
    ++g.other_rows;
    return 1;
}

static void ds_refuse(const char *reason) {
    if (!ds_diag_on()) return;
    /* First occurrence of each reason, not one reason per session: a lag break must not hide a
     * later depot/input refusal (R2 nit 2). The fixed set is small; the row caps still apply. */
    for (int i = 0; i < g.refuse_reason_count; ++i) {
        if (strcmp(g.refuse_reasons[i], reason) == 0) return;
    }
    if (g.refuse_reason_count < (int)(sizeof g.refuse_reasons / sizeof g.refuse_reasons[0])) {
        g.refuse_reasons[g.refuse_reason_count++] = reason;
    }
    char fields[160];
    snprintf(fields, sizeof(fields), "\"reason\":\"%s\",\"layout\":%u", reason,
             (unsigned)EXMBO_DESYNC_LAYOUT_VER);
    sanctuary_net_diag_event("desync", "refused", fields);
}

static void ds_config_row(const DsPeer *p, uint16_t kind, uint8_t layout, uint8_t title) {
    if (!ds_diag_on() || !ds_row_other()) return;
    char fields[224];
    snprintf(fields, sizeof(fields),
             "\"kinds_local\":%u,\"kinds_remote\":%u,\"layout_local\":%u,"
             "\"layout_remote\":%u,\"title_local\":%u,\"title_remote\":%u",
             (unsigned)EXMBO_DESYNC_KIND_V1, (unsigned)kind,
             (unsigned)EXMBO_DESYNC_LAYOUT_VER, (unsigned)layout, (unsigned)g.title_tag,
             (unsigned)title);
    sanctuary_net_diag_peer_event("desync", "config", p->addr_nbo, p->port_nbo, fields);
}

static void ds_mismatch_row(const DsPeer *p, uint16_t frame_lo, uint16_t kind, uint32_t local,
                            uint32_t remote, uint64_t age_ns, int input_shift) {
    char fields[256];
    snprintf(fields, sizeof(fields),
             "\"frame\":%u,\"kinds\":%u,\"local\":%u,\"remote\":%u,\"age_ms\":%llu,"
             "\"input_shift\":%d",
             (unsigned)frame_lo, (unsigned)kind, (unsigned)local, (unsigned)remote,
             (unsigned long long)(age_ns / 1000000ull), input_shift);
    sanctuary_net_diag_peer_event("desync", "mismatch", p->addr_nbo, p->port_nbo, fields);
}

static void ds_unpaired_row(const DsPeer *p, uint16_t frame_lo, uint64_t count) {
    if (!ds_diag_on() || !ds_row_other()) return;
    char fields[160];
    snprintf(fields, sizeof(fields), "\"frame\":%u,\"unpaired\":%llu", (unsigned)frame_lo,
             (unsigned long long)count);
    sanctuary_net_diag_peer_event("desync", "unpaired", p->addr_nbo, p->port_nbo, fields);
}

static void ds_emit_sample(int64_t index) {
    if (!ds_diag_on()) return;
    char fields[224];
    snprintf(fields, sizeof(fields),
             "\"frame\":%u,\"kinds\":%u,\"samples_tx\":%llu,\"lost\":%llu,"
             "\"unpaired\":%llu,\"hash_us\":%llu",
             (unsigned)(index & 0xffff), (unsigned)EXMBO_DESYNC_KIND_V1,
             (unsigned long long)g.samples_tx, (unsigned long long)g.lost,
             (unsigned long long)g.unpaired, (unsigned long long)g.hash_us_max);
    sanctuary_net_diag_event("desync", "sample", fields);
}

static void ds_emit_summary(void) {
    if (!ds_diag_on() || !g.frames) return;
    char fields[576];
    snprintf(fields, sizeof(fields),
             "\"frames\":%llu,\"samples_tx\":%llu,\"samples_rx\":%llu,\"matched\":%llu,"
             "\"mismatched\":%llu,\"unpaired\":%llu,\"lost\":%llu,\"late\":%llu,"
             "\"rejects\":%llu,\"over_rate\":%llu,\"tail_diff\":%llu,\"dups\":%llu,"
             "\"stale\":%llu,\"input_shift_frames\":%llu,\"hash_us_max\":%llu,"
             "\"flaps\":%llu,\"lag_breaks\":%llu,\"impls\":%d,"
             "\"kinds\":%u,\"layout\":%u",
             (unsigned long long)g.frames, (unsigned long long)g.samples_tx,
             (unsigned long long)g.samples_rx, (unsigned long long)g.matched,
             (unsigned long long)g.mismatched, (unsigned long long)g.unpaired,
             (unsigned long long)g.lost, (unsigned long long)g.late,
             (unsigned long long)g.rejects, (unsigned long long)g.over_rate,
             (unsigned long long)g.tail_diff, (unsigned long long)g.dups,
             (unsigned long long)g.stale, (unsigned long long)g.input_shift_frames,
             (unsigned long long)g.hash_us_max, (unsigned long long)g.flaps,
             (unsigned long long)g.lag_breaks, (int)g.impl_coverage,
             (unsigned)EXMBO_DESYNC_KIND_V1, (unsigned)EXMBO_DESYNC_LAYOUT_VER);
    sanctuary_net_diag_event("desync", "summary", fields);
}

/* ---- clock --------------------------------------------------------------------------- */

static uint64_t ds_now_ns(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (uint64_t)((now.QuadPart * 1000000000ll) / freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

/* ---- session ------------------------------------------------------------------------- */

static void ds_reset_peers_locked(void) { memset(g.peers, 0, sizeof(g.peers)); }

static void ds_stash_pending_locked(void) {
    g.pending_frames += g.frames;
    g.pending_samples_tx += g.samples_tx;
    g.pending_samples_rx += g.samples_rx;
    g.pending_matched += g.matched;
    g.pending_mismatched += g.mismatched;
    g.pending_unpaired += g.unpaired;
    g.pending_lost += g.lost;
    g.pending_late += g.late;
    g.pending_rejects += g.rejects;
    g.pending_over_rate += g.over_rate;
    g.pending_tail_diff += g.tail_diff;
    g.pending_input_shift_frames += g.input_shift_frames;
    g.pending_dups += g.dups;
    g.pending_stale += g.stale;
    g.pending_lag_breaks += g.lag_breaks;
    if (g.hash_us_max > g.pending_hash_us_max) g.pending_hash_us_max = g.hash_us_max;
}

static void ds_absorb_pending_locked(void) {
    g.frames += g.pending_frames;
    g.samples_tx += g.pending_samples_tx;
    g.samples_rx += g.pending_samples_rx;
    g.matched += g.pending_matched;
    g.mismatched += g.pending_mismatched;
    g.unpaired += g.pending_unpaired;
    g.lost += g.pending_lost;
    g.late += g.pending_late;
    g.rejects += g.pending_rejects;
    g.over_rate += g.pending_over_rate;
    g.tail_diff += g.pending_tail_diff;
    g.input_shift_frames += g.pending_input_shift_frames;
    g.dups += g.pending_dups;
    g.stale += g.pending_stale;
    g.lag_breaks += g.pending_lag_breaks;
    if (g.pending_hash_us_max > g.hash_us_max) g.hash_us_max = g.pending_hash_us_max;
    g.pending_frames = 0;
    g.pending_samples_tx = g.pending_samples_rx = g.pending_matched = 0;
    g.pending_mismatched = g.pending_unpaired = g.pending_lost = g.pending_late = 0;
    g.pending_rejects = g.pending_over_rate = g.pending_tail_diff = 0;
    g.pending_input_shift_frames = g.pending_dups = g.pending_stale = 0;
    g.pending_lag_breaks = g.pending_hash_us_max = 0;
}

static void ds_end_session_locked(uint64_t now) {
    if (!g.session) return;
    /* Design §3.3: the last ~30 sampled frames are the WinLose tail. 30 samples = 1800 consumed
     * frames, so every sample of the last 30 s before the flag dropped is tagged. */
    g.tail_from = g.have_last ? g.last_index - EXMBO_DESYNC_TAIL_FRAMES : 0;
    for (int i = 0; i < g.sample_count; ++i) {
        const int index = (g.sample_head - 1 - i + DS_MAX_SAMPLES * 2) % DS_MAX_SAMPLES;
        if (g.have_last && g.samples[index].consume_index >= g.tail_from)
            g.samples[index].tail = 1;
        if (i >= (int)EXMBO_DESYNC_TAIL_SAMPLES) break;
    }
    /* R3 N2: a mismatch decided before the flag dropped still belongs to the WinLose tail if
     * its consumed index is inside the last 30 samples. Reclassify it here, not as a verdict. */
    int tail_count = 0;
    int64_t tail_first = 0, tail_last = 0;
    for (int i = 0; i < g.mismatch_count; ++i) {
        const int slot = (g.mismatch_head - 1 - i + 2 * DS_MISMATCH_RING) % DS_MISMATCH_RING;
        const int64_t at = g.mismatch_index[slot];
        if (!g.have_last || at < g.tail_from) continue;
        ++tail_count;
        ++g.tail_diff;
        if (g.mismatched) --g.mismatched;
        if (!tail_first || at < tail_first) tail_first = at;
        if (at > tail_last) tail_last = at;
    }
    if (tail_count && ds_diag_on() && ds_row_other()) {
        char fields[160];
        snprintf(fields, sizeof(fields),
                 "\"count\":%d,\"first_frame\":%u,\"last_frame\":%u", tail_count,
                 (unsigned)(tail_first & 0xffff), (unsigned)(tail_last & 0xffff));
        sanctuary_net_diag_event("desync", "tail", fields);
    }
    if (!g.frames) {
        /* A flag flap that never consumed a frame has nothing to summarize and must not
         * suppress the next real session's summary. */
    } else if (g.summary_stamp_ns && now - g.summary_stamp_ns < g.summary_interval_ns) {
        /* Flagged battle inside the budget: no new row, but keep its counters for the next
         * summary (mismatched/tail_diff must not vanish with the session, D3-C2). */
        ds_stash_pending_locked();
        ++g.flaps;
    } else {
        ds_absorb_pending_locked();
        ds_emit_summary();
        g.last_summary_ns = now;
    }
    g.session = 0;
    g.sample_head = 0;
    g.sample_count = 0;
    g.tx_head = g.tx_tail = 0;
    ds_reset_peers_locked();
}

static void ds_begin_session_locked(uint64_t now) {
    g.session = 1;
    g.summary_stamp_ns = g.last_summary_ns;
    g.seq = 0;
    g.have_last = 0;
    g.last_index = 0;
    g.last_byte = 0;
    g.tail_from = 0;
    g.session_ns = now;
    g.frames = 0;
    g.samples_tx = g.samples_rx = g.matched = g.mismatched = 0;
    g.unpaired = g.lost = g.late = g.rejects = g.over_rate = 0;
    g.tail_diff = g.input_shift_frames = g.dups = g.stale = 0;
    g.hash_us_max = 0;
    g.ambiguous_logged = 0;
    g.refuse_reason_count = 0;
    g.coverage_logged = 0;
    g.impl_coverage = 0;
    g.lag_breaks = 0;
    g.mismatch_head = g.mismatch_count = 0;
    g.mismatch_rows = g.other_rows = 0;
    g.sample_head = g.sample_count = 0;
    g.tx_head = g.tx_tail = 0;
    g.depot = 0;
    g.find_attempts = 0;
    g.poke_done = 0;
    ds_reset_peers_locked();
}

/* ---- sampling ------------------------------------------------------------------------ */

/* The v1 digest: the written replay-manager fields, the depot count and the team ids of the
 * slots the depot holds, and the input generated/consumed scalars. Every read goes through the
 * fault-safe guest reader; a missing object refuses the sample with a named reason (never a
 * partial digest, never a guess). */
static int ds_digest(int64_t index, uintptr_t impl_a, uintptr_t impl_b, uint32_t *out,
                     int *ambiguous, const char **reason) {
    uint64_t h = DS_SEED;
    (void)index; /* used by the test seam only */
    *ambiguous = 0;

#ifdef DESYNC_TESTING
    const int ds_force = g.force_digest;
    if (ds_force && !impl_a && !impl_b) {
        /* Unit-test seam: the scheduling tests pass no input objects and do not need a guest
         * image. With objects present the input path still runs, so a test that drives the real
         * hook pattern proves the objects are actually used (R3 N1). */
        *out = (uint32_t)index;
        return 1;
    }
#else
    const int ds_force = 0;
#endif

    if (!ds_force) {
        if (!g.image || g.image_size < DS_IMAGE_SIZE) {
            *reason = "image";
            return 0;
        }

        uintptr_t manager = 0;
        if (!ds_read((uintptr_t)g.image + DS_MANAGER, &manager, sizeof(manager))) {
            *reason = "manager_slot";
            return 0;
        }
        if (!manager || !ds_class_ok(manager, 0x920, "CReplayManager")) {
            *reason = "manager_class";
            return 0;
        }
        for (size_t i = 0; i < sizeof ds_manager_fields / sizeof ds_manager_fields[0]; ++i) {
            const uint16_t offset = ds_manager_fields[i].offset;
            const uint8_t size = ds_manager_fields[i].size;
            unsigned char buf[8];
            if (!ds_read(manager + offset, buf, size)) {
                *reason = "manager_field";
                return 0;
            }
            uint64_t w = 0;
            memcpy(&w, buf, size);
            if (size == 8) {
                if (w && w >= g.user_lo && w < g.user_hi && (w & 7) == 4) ++*ambiguous;
                w = ds_normalise(w);
            }
            h = ds_mix(h, w);
        }

        if (!g.depot) g.depot = ds_find_depot();
        if (!g.depot) {
            *reason = "depot_slot";
            return 0;
        }
        if (!ds_class_ok(g.depot, 0x2010, "CFrameworkDepotUnit")) {
            g.depot = 0;
            *reason = "depot_class";
            return 0;
        }
        uint32_t count = 0;
        if (!ds_read(g.depot + DS_DEPOT_COUNT_OFF, &count, sizeof(count))) {
            *reason = "depot_count";
            return 0;
        }
        h = ds_mix(h, count);
        int32_t live = (int32_t)count;
        if (live < -1) live = -1;
        if (live >= DS_DEPOT_SLOTS) live = DS_DEPOT_SLOTS - 1;
        /* R3 C2: peer-equal without allocator fill. Only a slot the depot holds has a team id
         * written this battle; a freed slot's id is never cleared, so it is not read at all. */
        for (int32_t i = 0; i <= live; ++i) {
            uint64_t unit = 0;
            if (!ds_read(g.depot + DS_DEPOT_TABLE_OFF + (uint64_t)i * 8, &unit, sizeof(unit))) {
                *reason = "depot_table";
                return 0;
            }
            h = ds_mix(h, unit ? 1u : 0u);
            if (!unit) continue;
            uint32_t team = 0;
            if (!ds_read(g.depot + DS_DEPOT_STATE_OFF + (uint64_t)i * 4, &team, sizeof(team))) {
                *reason = "depot_state";
                return 0;
            }
            h = ds_mix(h, team);
        }
    }

    /* The input objects the slot hooks recorded (R3 N1): the Update hook never fires in a real
     * online match, so it cannot be required. Order is slot A then slot B on both peers; a
     * missing object is tolerated and counted, and the count is part of the digest so a
     * 1-object vs 2-object peer pair is a definite difference rather than a silent partial. */
    const uintptr_t impls[2] = {impl_a, impl_b};
    int impls_hashed = 0;
    for (int i = 0; i < 2; ++i) {
        const uintptr_t impl = impls[i];
        if (!impl) continue;
        if (i == 1 && impls[1] == impls[0]) break; /* one input object: hash it once */
        ++impls_hashed;
        uintptr_t gen = ds_read_ptr(impl + DS_INPUT_GEN_PTR);
        if (!gen) {
            *reason = "input_gen";
            return 0;
        }
        uint32_t generated = 0;
        if (!ds_read(gen, &generated, sizeof(generated))) {
            *reason = "input_gen";
            return 0;
        }
        h = ds_mix(h, generated);
        uintptr_t holder = ds_read_ptr(impl + DS_INPUT_CON_PTR);
        if (!holder) {
            *reason = "input_consumed";
            return 0;
        }
        uint8_t consumed = 0;
        if (!ds_read(holder, &consumed, sizeof(consumed))) {
            *reason = "input_consumed";
            return 0;
        }
        h = ds_mix(h, consumed);
    }
    if (!impls_hashed) {
        *reason = "input_none";
        return 0;
    }
    g.impl_coverage = impls_hashed;
    if (impls_hashed == 1 && !g.coverage_logged && ds_diag_on() && ds_row_other()) {
        g.coverage_logged = 1;
        char fields[96];
        snprintf(fields, sizeof(fields), "\"impls\":1");
        sanctuary_net_diag_event("desync", "coverage", fields);
    }
    h = ds_mix(h, (uint64_t)impls_hashed);

    *out = (uint32_t)(h ^ (h >> 32));
    return 1;
}

static void ds_push_sample_locked(const ExmboDesyncSample *s, int64_t index, uint64_t now,
                                  int tail) {
    DsLocalSample *slot = &g.samples[g.sample_head];
    slot->sample = *s;
    slot->consume_index = index;
    slot->ns = now;
    slot->tail = tail;
    g.sample_head = (g.sample_head + 1) % DS_MAX_SAMPLES;
    if (g.sample_count < (int)DS_MAX_SAMPLES) ++g.sample_count;
}

static void ds_queue_tx_locked(const ExmboDesyncSample *s, uint64_t now) {
    if (g.tx_head - g.tx_tail >= DS_TX_RING) return; /* never grow; latest sample wins */
    DsTx *entry = &g.tx[g.tx_head % DS_TX_RING];
    entry->sample = *s;
    entry->due_ns = now;
    entry->sent = 0;
    ++g.tx_head;
}

static void ds_sample(int64_t index, uintptr_t impl_a, uintptr_t impl_b, uint64_t now) {
    const uint64_t started = ds_now_ns();
    uint32_t hash32 = 0;
    int ambiguous = 0;
    const char *reason = "objects";
    if (!ds_digest(index, impl_a, impl_b, &hash32, &ambiguous, &reason)) {
        /* Name the failing object (R3 C6): a match with `refused` and no `sample` is not
         * "nothing to report". */
        ds_refuse(reason);
        ++g.find_attempts;
        return;
    }

    ExmboDesyncSample s;
    memset(&s, 0, sizeof(s));
    s.seq = (uint16_t)(++g.seq);
    s.frame_lo = (uint16_t)(index & 0xffff);
    s.kind = (uint16_t)EXMBO_DESYNC_KIND_V1;
    s.layout_ver = (uint8_t)EXMBO_DESYNC_LAYOUT_VER;
    s.title_tag = g.title_tag;
    s.hash32 = hash32;

    /* Forced-mismatch seam (design §7.3): flips one bit of the *sent* digest at one frame. The
     * local sample keeps the true hash, so exactly one row is produced at that frame and the
     * next sample matches again. Test builds only; a product build has no way to arm it. */
    int sent_hash = (int)s.hash32;
#ifdef DESYNC_TESTING
    if (g.poke_frame >= 0 && !g.poke_done && index == (int64_t)g.poke_frame) {
        sent_hash ^= 1;
        g.poke_done = 1;
    }
#endif

    const uint64_t cost = ds_now_ns() - started;
    if (cost / 1000ull > g.hash_us_max) g.hash_us_max = cost / 1000ull;
    if (ambiguous && !g.ambiguous_logged) {
        g.ambiguous_logged = 1;
        if (ds_diag_on() && ds_row_other()) {
            char fields[96];
            snprintf(fields, sizeof(fields), "\"ambiguous\":%d", ambiguous);
            sanctuary_net_diag_event("desync", "ambiguous", fields);
        }
    }

    ds_push_sample_locked(&s, index, now, 0);
    ExmboDesyncSample out = s;
    out.hash32 = (uint32_t)sent_hash;
    ds_queue_tx_locked(&out, now);
    ++g.samples_tx;
    ds_emit_sample(index);
}

void runtime_desync_check_frame(int32_t consume_linear, int32_t consume_byte, uintptr_t impl_a,
                                uintptr_t impl_b, int battle_active) {
    if (!g.enabled) return;
    const uint64_t now = ds_now_ns();
    pthread_mutex_lock(&g_lock);
    if (!battle_active) {
        ds_end_session_locked(now);
        pthread_mutex_unlock(&g_lock);
        return;
    }
    if (!g.session) ds_begin_session_locked(now);

    int64_t index;
    if (consume_linear >= 0) {
        /* R3 C1: the shared linear consumed serial (gen - d). Both peers derive the same value
         * at the same consumed frame, so the cadence and the label never repeat. */
        index = (int64_t)consume_linear;
        if (g.have_last) {
            const int64_t delta = index - g.last_index;
            if (delta <= 0) {
                /* delta == 0 is a held frame. delta < 0 is a label that went backwards: only a
                 * new battle/rematch does that, and the battle flag is what ends and restarts
                 * the session, so without a flag drop it is treated as a repeat (no sample),
                 * never as a rewind. */
                pthread_mutex_unlock(&g_lock);
                return;
            }
            if (delta > EXMBO_DESYNC_MAX_LABEL_JUMP) {
                /* The lag exceeded the 8-bit ring: the derived label is not the consumed
                 * frame. Refuse this sample, re-sync and keep going (R3 N4). */
                ++g.lag_breaks;
                ds_refuse("lag");
                g.last_index = index;
                g.last_byte = consume_byte;
                pthread_mutex_unlock(&g_lock);
                return;
            }
        }
    } else if (consume_byte >= 0) {
        /* Fallback when the generate leg is unavailable: accumulate cursor deltas mod 256,
         * reset per battle session. It cannot be shared across peers if the two sessions start
         * on different frames, which is why the linear leg is preferred. */
        if (!g.have_last) {
            index = 0;
        } else {
            const unsigned delta = (unsigned)((consume_byte - g.last_byte) & 0xff);
            if (delta == 0) {
                pthread_mutex_unlock(&g_lock); /* held frame */
                return;
            }
            index = g.last_index + (int64_t)delta;
        }
    } else {
        pthread_mutex_unlock(&g_lock);
        return;
    }

    g.have_last = 1;
    g.last_index = index;
    g.last_byte = consume_byte;
    ++g.frames;
    if (index < (int64_t)EXMBO_DESYNC_WARMUP_FRAMES ||
        (index % (int64_t)EXMBO_DESYNC_SAMPLE_EVERY) != 0) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    ds_sample(index, impl_a, impl_b, now);
    pthread_mutex_unlock(&g_lock);
}

/* ---- transmit ------------------------------------------------------------------------ */

int runtime_desync_tx_next(ExmboDesyncSample *out) {
    if (!g.enabled || !out) return 0;
    const uint64_t now = ds_now_ns();
    int have = 0;
    pthread_mutex_lock(&g_lock);
    if (g.session && g.tx_tail != g.tx_head) {
        DsTx *entry = &g.tx[g.tx_tail % DS_TX_RING];
        if (now >= entry->due_ns) {
            *out = entry->sample;
            ++entry->sent;
            if (entry->sent >= 2) {
                ++g.tx_tail;
            } else {
                entry->due_ns = now + DS_TX_REPEAT_NS;
            }
            have = 1;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return have;
}

/* ---- receive ------------------------------------------------------------------------- */

static DsPeer *ds_peer_locked(uint16_t member, uint32_t addr_nbo, uint16_t port_nbo) {
    if (member == 0 || member >= DS_MAX_PEERS) return NULL;
    DsPeer *p = &g.peers[member];
    if (!p->used) {
        memset(p, 0, sizeof(*p));
        p->used = 1;
        p->member = member;
    }
    p->addr_nbo = addr_nbo;
    p->port_nbo = port_nbo;
    return p;
}

static int64_t ds_expected_index_locked(uint16_t frame_lo) {
    if (!g.have_last) return -1;
    return g.last_index - (int64_t)(((uint32_t)g.last_index - frame_lo) & 0xffffu);
}

int runtime_desync_rx(uint16_t member, uint32_t addr_nbo, uint16_t port_nbo,
                      const uint8_t *body, size_t size) {
    if (!g.enabled) return 0;
    if (!body || size != EXMBO_DESYNC_BODY_SIZE) {
        runtime_desync_note_drop(2);
        return 0;
    }
    uint16_t seq, frame_lo, kind;
    uint32_t hash32;
    uint8_t layout, title;
    memcpy(&seq, body + 0, 2);
    memcpy(&frame_lo, body + 2, 2);
    memcpy(&kind, body + 4, 2);
    memcpy(&layout, body + 6, 1);
    memcpy(&title, body + 7, 1);
    memcpy(&hash32, body + 8, 4);

    const uint64_t now = ds_now_ns();
    pthread_mutex_lock(&g_lock);
    DsPeer *p = ds_peer_locked(member, addr_nbo, port_nbo);
    if (!p) {
        ++g.rejects;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    ++g.samples_rx;

    /* R3 C7: a sample from the previous battle (or a queued duplicate) cannot be compared
     * against the new session's samples. */
    if (g.session && now >= g.session_ns && now - g.session_ns < g.grace_ns) {
        ++g.stale;
        pthread_mutex_unlock(&g_lock);
        return 1;
    }

    /* Build/offset identity: a different kinds mask, layout rule or title is configuration,
     * never a desync. One row per peer per distinct value, and at most 4 rows per peer so a
     * member cycling values cannot silence a real mismatch (R2 C3). */
    if (kind != (uint16_t)EXMBO_DESYNC_KIND_V1 || layout != (uint8_t)EXMBO_DESYNC_LAYOUT_VER ||
        title != g.title_tag) {
        if (!p->have_cfg || p->cfg_kind != kind || p->cfg_layout != layout ||
            p->cfg_title != title) {
            p->have_cfg = 1;
            p->cfg_kind = kind;
            p->cfg_layout = layout;
            p->cfg_title = title;
            if (p->cfg_rows < DS_CONFIG_PER_PEER) {
                ++p->cfg_rows;
                ds_config_row(p, kind, layout, title);
            }
        }
        pthread_mutex_unlock(&g_lock);
        return 1;
    }

    /* Replay / late: the peer's own per-match sample counter, newest accepted wins. */
    if (p->have_seq && seq <= p->last_seq) {
        if (seq == p->last_seq && frame_lo == p->last_frame_lo) {
            ++g.dups; /* our own second copy (and any exact replay): no second verdict */
        } else if (seq == p->last_seq) {
            ++g.rejects;
        } else {
            ++g.late;
        }
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    if (p->have_seq && (uint16_t)(seq - p->last_seq) > 1) g.lost += (uint16_t)(seq - p->last_seq) - 1;
    p->have_seq = 1;
    p->last_seq = seq;
    p->last_frame_lo = frame_lo;

    /* Pair on the shared frame label, newest first, inside the pairing window. */
    DsLocalSample *match = NULL;
    const int64_t expected = ds_expected_index_locked(frame_lo);
    for (int i = 0; i < g.sample_count; ++i) {
        const int index = (g.sample_head - 1 - i + DS_MAX_SAMPLES * 2) % DS_MAX_SAMPLES;
        const DsLocalSample *candidate = &g.samples[index];
        if (candidate->sample.frame_lo == frame_lo) {
            match = &g.samples[index];
            break;
        }
        if (expected > 0 && candidate->consume_index < expected - DS_PAIRING_FRAMES)
            break; /* everything older is outside the pairing window */
    }
    if (!match) {
        ++g.unpaired;
        if (!p->last_unpaired_ns || now - p->last_unpaired_ns >= DS_UNPAIRED_INTERVAL_NS) {
            p->last_unpaired_ns = now;
            ds_unpaired_row(p, frame_lo, g.unpaired);
        }
        pthread_mutex_unlock(&g_lock);
        return 1;
    }

    if (match->tail) {
        ++g.tail_diff;
        pthread_mutex_unlock(&g_lock);
        return 1;
    }

    /* The two peers were not consuming the same frame at this label: derived from the serial
     * counters alone (never from input contents). */
    const int input_shift = expected > 0 && match->consume_index != expected;
    if (input_shift) ++g.input_shift_frames;

    if (match->sample.hash32 == hash32) {
        ++g.matched;
        pthread_mutex_unlock(&g_lock);
        return 1;
    }

    ++g.mismatched;
    g.mismatch_index[g.mismatch_head] = match->consume_index;
    g.mismatch_head = (g.mismatch_head + 1) % DS_MISMATCH_RING;
    if (g.mismatch_count < DS_MISMATCH_RING) ++g.mismatch_count;
    if (p->last_mismatch_ns && now - p->last_mismatch_ns < DS_MISMATCH_INTERVAL_NS) {
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    p->last_mismatch_ns = now;
    if (ds_diag_on() && ds_row_mismatch()) {
        ds_mismatch_row(p, frame_lo, kind, match->sample.hash32, hash32, now - match->ns,
                        input_shift);
    }
    pthread_mutex_unlock(&g_lock);
    return 1;
}

void runtime_desync_note_drop(int reason) {
    if (!g.enabled) return;
    pthread_mutex_lock(&g_lock);
    switch (reason) {
    case 3: ++g.over_rate; break;
    case 1: /* source not a live member */
    case 2: /* wrong size / not a 0x25 body */
    case 4: /* own queue full */
    default: ++g.rejects; break;
    }
    pthread_mutex_unlock(&g_lock);
}

void runtime_desync_note_no_roster(void) {
    if (!g.enabled) return;
    pthread_mutex_lock(&g_lock);
    ds_refuse("roster");
    pthread_mutex_unlock(&g_lock);
}

void runtime_desync_note_unchecked(uint16_t member, uint32_t addr_nbo, uint16_t port_nbo) {
    if (!g.enabled) return;
    pthread_mutex_lock(&g_lock);
    DsPeer *p = ds_peer_locked(member, addr_nbo, port_nbo);
    if (p && !p->unchecked_logged) {
        p->unchecked_logged = 1;
        if (ds_diag_on() && ds_row_other())
            sanctuary_net_diag_peer_event("desync", "unchecked", addr_nbo, port_nbo,
                                          "\"reason\":\"relay\"");
    }
    pthread_mutex_unlock(&g_lock);
}

/* ---- lifecycle ----------------------------------------------------------------------- */

/* House rule: only exactly "1" enables and exactly "0" disables. Any other value keeps the
 * build default and says so once, with the variable name (R2 C1). */
static int ds_env_enabled(void) {
    const char *value = getenv("EXMBO_DESYNC_CHECK");
    if (value && value[0]) {
        if (strcmp(value, "1") == 0) return 1;
        if (strcmp(value, "0") == 0) return 0;
        fprintf(stderr,
                "Desync check: EXMBO_DESYNC_CHECK=\"%s\" is not 0 or 1; using the build "
                "default\n",
                value);
    }
#ifdef EXMBO_DESYNC_DEFAULT_ON
    return EXMBO_DESYNC_DEFAULT_ON ? 1 : 0;
#else
    return 0;
#endif
}

/* The build fingerprint: FNV-1a of the title serial, folded to 8 bits. The three supported
 * serials fold to different values (CUSA18683 -> 0x47, CUSA18758 -> 0xc8, CUSA15006 -> 0x7b), so
 * a collision cannot happen today; a fourth title must widen the field or bump
 * EXMBO_DESYNC_LAYOUT_VER. A peer with a different tag is configuration, not a desync: the sample
 * handler skips the comparison (so an Asia peer matched with EU/US reports no desync verdict). */
static uint8_t ds_title_tag(const char *serial) {
    uint64_t h = DS_SEED;
    if (serial)
        for (const char *p = serial; *p; ++p) h = ds_mix(h, (unsigned char)*p);
    return (uint8_t)(h ^ (h >> 32) ^ (h >> 16));
}

void runtime_desync_check_init(unsigned char *image, size_t size, const char *serial) {
    if (g.inited) return;
    g.inited = 1;
    g.image = image;
    g.image_size = size;
    g.have_image = image && size != 0;
    g.title_tag = ds_title_tag(serial);
    g.poke_frame = -1;
    if (!ds_env_enabled()) return;
    if (!sanctuary_net_diag_enabled()) {
        /* The events are net-diag records; without a recording session there is nothing to
         * write and no reason to add traffic. */
        return;
    }
#ifdef DESYNC_TESTING
    const char *poke = getenv("EXMBO_DESYNC_HASH_POKE");
    if (poke && poke[0]) g.poke_frame = (int32_t)strtol(poke, NULL, 0);
#endif
    g.enabled = 1;
    fprintf(stderr,
            "Desync check: on (layout %u, kinds 0x%x, one sample per %u consumed frames)\n",
            (unsigned)EXMBO_DESYNC_LAYOUT_VER, (unsigned)EXMBO_DESYNC_KIND_V1,
            (unsigned)EXMBO_DESYNC_SAMPLE_EVERY);
}

void runtime_desync_check_refuse(const char *reason) {
    if (!ds_env_enabled() || !sanctuary_net_diag_enabled()) return;
    ds_refuse(reason ? reason : "install");
}

int runtime_desync_check_enabled(void) { return g.enabled; }

/* ---- test seams ---------------------------------------------------------------------- */

#ifdef DESYNC_TESTING
void runtime_desync_test_set_reader(int64_t (*fn)(uintptr_t, void *, uint64_t)) {
    ds_test_read = fn;
}

void runtime_desync_test_set_mapped(int (*fn)(uintptr_t, uint64_t)) { ds_test_mapped = fn; }

void runtime_desync_test_set_user_range(uint64_t lo, uint64_t hi) {
    g.user_lo = lo;
    g.user_hi = hi;
}

int runtime_desync_test_normalise(uint64_t word, uint64_t *out) {
    if (!out) return 0;
    *out = ds_normalise(word);
    return 1;
}

uint64_t runtime_desync_test_digest(void *object, size_t size) {
    uint64_t h = DS_SEED;
    int ambiguous = 0;
    if (!ds_hash_range(&h, (uintptr_t)object, size, &ambiguous)) return 0;
    return h;
}

void runtime_desync_test_reset(void) {
    pthread_mutex_lock(&g_lock);
    g.session = 0;
    g.sample_head = g.sample_count = 0;
    g.tx_head = g.tx_tail = 0;
    g.have_last = 0;
    g.last_index = 0;
    g.last_byte = 0;
    g.session_ns = 0;
    g.seq = 0;
    g.frames = 0;
    g.samples_tx = g.samples_rx = g.matched = g.mismatched = 0;
    g.unpaired = g.lost = g.late = g.rejects = g.over_rate = 0;
    g.tail_diff = g.input_shift_frames = g.dups = g.stale = 0;
    g.mismatch_rows = g.other_rows = 0;
    g.mismatch_head = g.mismatch_count = 0;
    g.refuse_reason_count = 0;
    g.coverage_logged = 0;
    g.impl_coverage = 0;
    g.lag_breaks = 0;
    g.flaps = 0;
    g.last_summary_ns = 0;
    g.summary_stamp_ns = 0;
    g.summary_interval_ns = DS_SUMMARY_INTERVAL_NS;
    g.pending_frames = 0;
    g.pending_samples_tx = g.pending_samples_rx = g.pending_matched = 0;
    g.pending_mismatched = g.pending_unpaired = g.pending_lost = g.pending_late = 0;
    g.pending_rejects = g.pending_over_rate = g.pending_tail_diff = 0;
    g.pending_input_shift_frames = g.pending_dups = g.pending_stale = 0;
    g.pending_lag_breaks = g.pending_hash_us_max = 0;
    g.poke_done = 0;
    ds_reset_peers_locked();
    pthread_mutex_unlock(&g_lock);
}

uint32_t runtime_desync_test_rows(void) {
    return (uint32_t)(g.mismatch_rows + g.other_rows);
}

void runtime_desync_test_enable(void) {
    g.inited = 1;
    g.enabled = 1;
    g.title_tag = 0;
    g.poke_frame = -1;
    g.have_image = 0;
    g.force_digest = 1; /* the module tests do not have a guest image */
    g.grace_ns = 0;     /* tests that need the grace opt in explicitly */
}

void runtime_desync_test_set_poke(int32_t consume_linear) { g.poke_frame = consume_linear; }

void runtime_desync_test_set_grace(uint64_t ns) { g.grace_ns = ns; }

void runtime_desync_test_set_force_digest(int on) { g.force_digest = on ? 1 : 0; }

void runtime_desync_test_set_summary_interval(uint64_t ns) { g.summary_interval_ns = ns; }

void runtime_desync_test_refuse(const char *reason) { ds_refuse(reason); }

uint8_t runtime_desync_test_title_tag(const char *serial) { return ds_title_tag(serial); }

int runtime_desync_test_impl_coverage(void) { return g.impl_coverage; }

void runtime_desync_test_add_sample(int64_t consume_index, uint32_t hash32) {
    pthread_mutex_lock(&g_lock);
    if (!g.session) g.session = 1;
    ExmboDesyncSample s;
    memset(&s, 0, sizeof(s));
    s.seq = 0;
    s.frame_lo = (uint16_t)(consume_index & 0xffff);
    s.kind = (uint16_t)EXMBO_DESYNC_KIND_V1;
    s.layout_ver = (uint8_t)EXMBO_DESYNC_LAYOUT_VER;
    s.title_tag = g.title_tag;
    s.hash32 = hash32;
    ds_push_sample_locked(&s, consume_index, ds_now_ns(), 0);
    g.have_last = 1;
    g.last_index = consume_index;
    g.last_byte = (int32_t)(consume_index & 0xff);
    pthread_mutex_unlock(&g_lock);
}

void runtime_desync_test_counters(uint64_t *samples_tx, uint64_t *matched, uint64_t *mismatched,
                                  uint64_t *unpaired, uint64_t *late, uint64_t *rejects,
                                  uint64_t *dups, uint64_t *tail_diff,
                                  uint64_t *input_shift_frames, uint64_t *over_rate,
                                  uint64_t *stale) {
    pthread_mutex_lock(&g_lock);
    if (samples_tx) *samples_tx = g.samples_tx;
    if (matched) *matched = g.matched;
    if (mismatched) *mismatched = g.mismatched;
    if (unpaired) *unpaired = g.unpaired;
    if (late) *late = g.late;
    if (rejects) *rejects = g.rejects;
    if (dups) *dups = g.dups;
    if (tail_diff) *tail_diff = g.tail_diff;
    if (input_shift_frames) *input_shift_frames = g.input_shift_frames;
    if (over_rate) *over_rate = g.over_rate;
    if (stale) *stale = g.stale;
    pthread_mutex_unlock(&g_lock);
}
#endif
