/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Connection-aware input delay (see runtime_smart_delay.h for the contract).
 *
 * Runs on the game thread inside the Execute hook. All guest access goes through the runtime's
 * checked readers and its page-safe writer; the unit test supplies a fake. No input key, button
 * value or packet payload is read. Allocation-free. */
#define _GNU_SOURCE
#include "runtime_smart_delay.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Game object offsets (US/EU 1.15, verified in runtime_rollback_diag.c and the netcode map).
 * The impl ctor (0x37daa0) writes mgr+0x18 into impl+0x10, the consumed pointer (*(mgr+0x10))
 * into impl+0x08, and mgr+0x08 into impl+0x4048. */
enum {
    SD_IMPL_GENERATED = 0x10,
    SD_IMPL_CONSUMED = 0x08,
    SD_MGR_CONSUMED_PTR = 0x10,
    SD_MGR_LOOKAHEAD = 0x08,
    SD_MGR_GENERATED = 0x18,
    SD_MGR_SPAN = 0x20,
    SD_IMPL_LOOKAHEAD = 0x4048, /* the ctor's third store: &mgr+0x08 */
    SD_LOOKAHEAD_SANE_MAX = 32
};

#define SD_FRAME_MS 16.667
#define SD_MARGIN_MS 16.667
#define SD_MARGIN_LOSS_MS 33.334
#define SD_RING 192
#define SD_QUIET_CAP_MS 2000
#define SD_OUTAGE_MS 300
#define SD_WINDOW_NS 1000000000ull
#define SD_SPACING_NS 1000000000ull
#define SD_LOSS_HOLD_NS 5000000000ull
#define SD_HOLD_MEMORY_NS 2000000000ull
#define SD_SUSTAIN_WINDOWS 2
/* The class may converge just after p2p_established, so the fetch is retried through the first
 * frames of the battle: at D = 4 the gate cannot have consumed a frame before the fifth. */
#define SD_CLASS_WATCH_FRAMES EXMBO_SMART_DELAY_MIN

enum { SD_STORE_OK = 0, SD_STORE_NO_WRITER, SD_STORE_WRITE, SD_STORE_READBACK };

static ExmboSmartDelayMemory sd_memory;
static ExmboSmartDelayEventSink sd_sink;

static _Atomic int sd_configured;
static _Atomic int sd_mode = EXMBO_SMART_DELAY_DEFAULT; /* 0 off, 1 auto, 2 forced */

/* The pre-battle class is written by the transport side and read by the game thread: atomics,
 * a release store and an acquire load, so a class is either fully visible or not at all. */
static _Atomic int32_t sd_class_frames;
static _Atomic uint32_t sd_class_watch; /* frames of the battle the controller has watched */
static _Atomic int sd_class_late_reported;
static int sd_class_applied;   /* this battle already used its class */
static int sd_class_unavailable_reported;
static uintptr_t sd_watch_impl; /* the seat whose frames drive the watch */

/* One local input manager per local seat (a split cab has two). Both are verified through their
 * own impl and both receive the same lookahead; the measurement runs on the first one. */
typedef struct {
    uintptr_t impl;
    uintptr_t mgr;
    uintptr_t serial_ptr;   /* impl+0x10 == mgr+0x18 */
    uintptr_t consumed_ptr;  /* impl+0x08 == *(mgr+0x10), the ctor's second store */
    uint32_t gen;            /* the serial last seen for THIS seat's manager */
    int bound;
} SdManager;

static SdManager sd_mgr[2];
static int sd_disabled;
static char sd_reason[32];
static uint32_t sd_last_gen;
static int32_t sd_d = -1;
static int32_t sd_target = -1;
static int sd_writes;
static int sd_raises;
static int sd_was_active;

static uint64_t sd_win_start_ns;
static uint32_t sd_win_frames;
static uint32_t sd_win_holds;
static uint32_t sd_win_rx;
static uint64_t sd_rx_total;
static uint8_t sd_prev_con;
static int sd_have_prev_con;

static uint16_t sd_quiet[SD_RING];
static int sd_quiet_pos;
static int sd_quiet_count;

static int sd_pending_windows;
static uint64_t sd_last_raise_ns;
static uint64_t sd_loss_until_ns;
static uint64_t sd_last_hold_ns;

static int sd_store32(uintptr_t address, uint32_t value) {
    if (!sd_memory.write32) return SD_STORE_NO_WRITER;
    if (!sd_memory.write32(address, value)) return SD_STORE_WRITE;
    uint32_t back = 0;
    if (!sd_memory.read || !sd_memory.read(address, &back, sizeof(back))) return SD_STORE_READBACK;
    return back == value ? SD_STORE_OK : SD_STORE_READBACK;
}

void exmbo_smart_delay_set_memory(const ExmboSmartDelayMemory *memory) {
    if (memory) {
        sd_memory = *memory;
    } else {
        memset(&sd_memory, 0, sizeof(sd_memory));
    }
}

void exmbo_smart_delay_set_event_sink(ExmboSmartDelayEventSink sink) { sd_sink = sink; }

void exmbo_smart_delay_configure(void) {
    if (atomic_exchange_explicit(&sd_configured, 1, memory_order_relaxed)) return;
    const char *text = getenv("EXMBO_SMART_DELAY");
    /* rc13: the connection-aware delay ships ON in `auto`; unset or empty is the default.
     * Explicit 0/off/false is OFF, 1/on/true/forced is forced (never a default), and every
     * other value (a typo) is OFF, because a typo must never enable a guest store. */
    int value = EXMBO_SMART_DELAY_DEFAULT;
    if (text && *text) {
        if (!strcmp(text, "auto")) {
            value = EXMBO_SMART_DELAY_AUTO;
        } else if (!strcmp(text, "1") || !strcmp(text, "on") || !strcmp(text, "true") ||
                   !strcmp(text, "forced")) {
            value = EXMBO_SMART_DELAY_FORCED;
        } else {
            value = EXMBO_SMART_DELAY_OFF;
        }
    }
    atomic_store_explicit(&sd_mode, value, memory_order_relaxed);
}

int exmbo_smart_delay_enabled(void) {
    if (!atomic_load_explicit(&sd_configured, memory_order_relaxed)) exmbo_smart_delay_configure();
    return atomic_load_explicit(&sd_mode, memory_order_relaxed);
}

int exmbo_smart_delay_mode(void) {
    if (!atomic_load_explicit(&sd_configured, memory_order_relaxed)) exmbo_smart_delay_configure();
    return atomic_load_explicit(&sd_mode, memory_order_relaxed);
}

void exmbo_smart_delay_set_start_frames(int frames) {
    int32_t value = frames >= EXMBO_SMART_DELAY_MIN
                        ? (frames > EXMBO_SMART_DELAY_MAX ? EXMBO_SMART_DELAY_MAX : frames)
                        : 0;
    if (sd_class_applied ||
        atomic_load_explicit(&sd_class_watch, memory_order_acquire) >= SD_CLASS_WATCH_FRAMES) {
        /* The gate has begun consuming with the floor: a class now would be a mid-match jump. */
        if (value > EXMBO_SMART_DELAY_MIN &&
            !atomic_exchange_explicit(&sd_class_late_reported, 1, memory_order_relaxed)) {
            if (sd_sink) sd_sink("smart_delay", "\"state\":\"class_late\"");
        }
        return;
    }
    atomic_store_explicit(&sd_class_frames, value, memory_order_release);
}

static const char *sd_reason_name(int reason) {
    switch (reason) {
    case 1: return "no-peers";
    case 2: return "samples";
    case 3: return "relay";
    case 4: return "stale";
    case 5: return "abi";
    case 6: return "no-module";
    default: return "unknown";
    }
}

void exmbo_smart_delay_note_class_reason(int reason) {
    if (reason <= 0 || sd_class_unavailable_reported) return;
    sd_class_unavailable_reported = 1;
    if (sd_sink) {
        char fields[96];
        snprintf(fields, sizeof(fields),
                 "\"state\":\"class_unavailable\",\"reason\":\"%s\"", sd_reason_name(reason));
        sd_sink("smart_delay", fields);
    }
}

int exmbo_smart_delay_class_pending(void) {
    if (sd_disabled || sd_class_applied) return 0;
    return atomic_load_explicit(&sd_class_watch, memory_order_acquire) < SD_CLASS_WATCH_FRAMES;
}

static void sd_disable(const char *reason) {
    if (!sd_disabled) {
        sd_disabled = 1;
        snprintf(sd_reason, sizeof(sd_reason), "%s", reason ? reason : "unknown");
        if (sd_sink) {
            char fields[96];
            snprintf(fields, sizeof(fields), "\"state\":\"disabled\",\"reason\":\"%s\"",
                     sd_reason);
            sd_sink("smart_delay", fields);
        }
    }
    sd_mgr[0].bound = sd_mgr[1].bound = 0;
}

/* A new battle on the same process: forget the binding, the window and any refusal, keep the
 * class (the transport fetches it per match, and the next battle may have none). */
static void sd_new_match(void) {
    /* The class is per battle: if the previous battle used it, drop it even when no inactive
     * frame separated the two (the hook cannot fetch a fresh one in that case, but applying the
     * old measurement would be worse than running inert). */
    if (sd_class_applied) {
        atomic_store_explicit(&sd_class_frames, 0, memory_order_release);
    }
    sd_mgr[0].bound = sd_mgr[1].bound = 0;
    sd_mgr[0].impl = sd_mgr[1].impl = 0;
    sd_disabled = 0;
    sd_reason[0] = '\0';
    sd_last_gen = 0;
    sd_d = -1;
    sd_target = -1;
    sd_writes = 0;
    sd_raises = 0;
    sd_win_start_ns = 0;
    sd_win_frames = 0;
    sd_win_holds = 0;
    sd_win_rx = 0;
    sd_rx_total = 0;
    sd_have_prev_con = 0;
    sd_quiet_pos = 0;
    sd_quiet_count = 0;
    sd_pending_windows = 0;
    sd_last_raise_ns = 0;
    sd_loss_until_ns = 0;
    sd_last_hold_ns = 0;
    sd_class_applied = 0;
    sd_watch_impl = 0;
    atomic_store_explicit(&sd_class_watch, 0, memory_order_relaxed);
}

void exmbo_smart_delay_reset(void) {
    sd_new_match();
    sd_was_active = 0;
    atomic_store_explicit(&sd_class_frames, 0, memory_order_release);
    atomic_store_explicit(&sd_class_late_reported, 0, memory_order_relaxed);
}

static int sd_read_u32(uintptr_t address, uint32_t *out) {
    return sd_memory.read && sd_memory.read(address, out, sizeof(*out));
}
static int sd_read_u64(uintptr_t address, uint64_t *out) {
    return sd_memory.read && sd_memory.read(address, out, sizeof(*out));
}

/* Verify one impl → manager binding before every store. Two independent ctor relations are
 * required, and they must point at the exact objects bound at open time:
 *   impl+0x10 == serial_ptr == mgr+0x18   (the generated serial itself)
 *   impl+0x08 == *(mgr+0x10)              (the consumed pointer, a second ctor store)
 * so a retargeted impl (another mapped word holding the same serial) is refused. The manager's
 * two copies of the serial must agree with the serial this seat last saw; each slot keeps its
 * own, because two local seats advance independently. */
static int sd_verify_slot(SdManager *slot) {
    uint64_t serial_ptr = 0;
    uint64_t consumed = 0;
    uint64_t manager_consumed = 0;
    uint32_t word = 0;
    uint32_t manager_word = 0;
    uint32_t lookahead = 0;
    uint64_t lookahead_ptr = 0;
    if (!slot->impl || !slot->bound) return 0;
    if (!sd_read_u64(slot->impl + SD_IMPL_GENERATED, &serial_ptr) || !serial_ptr) return 0;
    if ((uintptr_t)serial_ptr != slot->serial_ptr) return 0;
    if ((uintptr_t)serial_ptr != slot->mgr + SD_MGR_GENERATED) return 0;
    if (sd_memory.mapped && !sd_memory.mapped((uintptr_t)serial_ptr, sizeof(uint32_t))) return 0;
    if (!sd_read_u32((uintptr_t)serial_ptr, &word)) return 0;
    /* The ctor's second store: impl+0x08 is the consumed pointer value, and the manager holds
     * the same value at +0x10. */
    if (!sd_read_u64(slot->impl + SD_IMPL_CONSUMED, &consumed) || !consumed) return 0;
    if ((uintptr_t)consumed != slot->consumed_ptr) return 0;
    if (!sd_read_u64(slot->mgr + SD_MGR_CONSUMED_PTR, &manager_consumed) ||
        manager_consumed != consumed) {
        return 0;
    }
    if (!sd_read_u32(slot->mgr + SD_MGR_GENERATED, &manager_word) || manager_word != word) {
        return 0;
    }
    if (word != slot->gen) return 0;
    /* The ctor's third store: the impl points at this manager's lookahead word. */
    if (!sd_read_u64(slot->impl + SD_IMPL_LOOKAHEAD, &lookahead_ptr) ||
        (uintptr_t)lookahead_ptr != slot->mgr + SD_MGR_LOOKAHEAD) {
        return 0;
    }
    if (!sd_read_u32(slot->mgr + SD_MGR_LOOKAHEAD, &lookahead) ||
        lookahead > SD_LOOKAHEAD_SANE_MAX) {
        return 0;
    }
    return 1;
}

static int sd_open_slot(SdManager *slot, uintptr_t impl, uint32_t generated) {
    uint64_t serial_ptr = 0;
    uint64_t consumed_ptr = 0;
    uint64_t manager_consumed = 0;
    uint64_t lookahead_ptr = 0;
    uint32_t lookahead = 0;
    if (!sd_memory.read || !sd_memory.write32) {
        sd_disable("accessors");
        return 0;
    }
    if (!sd_read_u64(impl + SD_IMPL_GENERATED, &serial_ptr) || !serial_ptr) {
        sd_disable("generated-pointer");
        return 0;
    }
    if (serial_ptr < (uint64_t)SD_MGR_GENERATED) {
        sd_disable("backpointer");
        return 0;
    }
    if ((uintptr_t)(serial_ptr - SD_MGR_GENERATED) & 3u) {
        sd_disable("mgr-align");
        return 0;
    }
    if (sd_memory.mapped && !sd_memory.mapped((uintptr_t)serial_ptr, sizeof(uint32_t))) {
        sd_disable("serial-unmapped");
        return 0;
    }
    if (!sd_read_u32((uintptr_t)serial_ptr, &lookahead) || lookahead != generated) {
        sd_disable("serial-mismatch");
        return 0;
    }
    if (!sd_read_u64(impl + SD_IMPL_CONSUMED, &consumed_ptr) || !consumed_ptr) {
        sd_disable("consumed-pointer");
        return 0;
    }
    if (!sd_read_u64((uintptr_t)(serial_ptr - SD_MGR_GENERATED + SD_MGR_CONSUMED_PTR),
                     &manager_consumed) ||
        manager_consumed != consumed_ptr) {
        sd_disable("consumed-mismatch");
        return 0;
    }
    if (sd_memory.mapped && !sd_memory.mapped((uintptr_t)consumed_ptr, 1)) {
        sd_disable("consumed-unmapped");
        return 0;
    }
    if (!sd_read_u64(impl + SD_IMPL_LOOKAHEAD, &lookahead_ptr) ||
        (uintptr_t)lookahead_ptr != (uintptr_t)(serial_ptr - SD_MGR_GENERATED + SD_MGR_LOOKAHEAD)) {
        sd_disable("lookahead-pointer");
        return 0;
    }
    memset(slot, 0, sizeof(*slot));
    slot->impl = impl;
    slot->serial_ptr = (uintptr_t)serial_ptr;
    slot->mgr = (uintptr_t)(serial_ptr - SD_MGR_GENERATED);
    slot->consumed_ptr = (uintptr_t)consumed_ptr;
    slot->gen = generated;
    slot->bound = 1;
    return 1;
}

static void sd_emit_bind(int32_t d, int32_t start) {
    if (!sd_sink) return;
    char fields[128];
    snprintf(fields, sizeof(fields),
             "\"state\":\"bind\",\"start\":%d,\"d\":%d,\"managers\":%d", (int)start, (int)d,
             sd_mgr[0].bound + sd_mgr[1].bound);
    sd_sink("smart_delay", fields);
}

/* Write one value into every bound manager. Refuses by precise reason: mapping, alignment and
 * read-back are checked here, the writer checks page write permission itself. */
static void sd_write_all(uint32_t value) {
    int wrote = 0;
    for (int i = 0; i < 2; ++i) {
        SdManager *slot = &sd_mgr[i];
        if (!slot->bound) continue;
        /* Each slot is checked against the serial its own manager showed last. */
        if (!sd_verify_slot(slot)) {
            slot->bound = 0;
            continue;
        }
        if (sd_memory.mapped && !sd_memory.mapped(slot->mgr + SD_MGR_LOOKAHEAD, sizeof(uint32_t))) {
            slot->bound = 0;
            sd_disable("store-unmapped");
            continue;
        }
        if (slot->mgr & 3u) {
            slot->bound = 0;
            sd_disable("store-align");
            continue;
        }
        switch (sd_store32(slot->mgr + SD_MGR_LOOKAHEAD, value)) {
        case SD_STORE_OK:
            ++wrote;
            break;
        case SD_STORE_NO_WRITER:
            sd_disable("store-accessors");
            return;
        case SD_STORE_WRITE:
            slot->bound = 0;
            sd_disable("store-write");
            continue;
        case SD_STORE_READBACK:
            slot->bound = 0;
            sd_disable("store-readback");
            continue;
        }
    }
    if (!wrote) {
        if (!sd_disabled) sd_disable("store");
        return;
    }
}

static void sd_apply_start(void) {
    const int32_t frames = atomic_load_explicit(&sd_class_frames, memory_order_acquire);
    if (frames <= 0) return; /* no class yet: still inside the watch window */
    if (frames <= EXMBO_SMART_DELAY_MIN) {
        sd_class_applied = 1; /* the floor: nothing to store */
        return;
    }
    if (sd_d >= 0 && frames <= sd_d) return; /* never lower, even across a reused manager */
    const int32_t old = sd_d;
    sd_write_all((uint32_t)frames);
    if (!sd_mgr[0].bound && !sd_mgr[1].bound) return;
    sd_d = frames;
    sd_class_applied = 1;
    ++sd_writes;
    if (sd_sink) {
        char fields[128];
        snprintf(fields, sizeof(fields),
                 "\"state\":\"start\",\"frame\":%u,\"old\":%d,\"new\":%d,\"class\":%d", sd_last_gen,
                 (int)old, (int)frames, (int)frames);
        sd_sink("smart_delay", fields);
    }
}

static void sd_sorted_percentile(int pct, int32_t *out) {
    if (sd_quiet_count <= 0) {
        *out = 0;
        return;
    }
    uint16_t copy[SD_RING];
    int n = 0;
    for (int i = 0; i < sd_quiet_count; ++i) {
        if (sd_quiet[i] <= SD_OUTAGE_MS) copy[n++] = sd_quiet[i];
    }
    if (n * 2 < sd_quiet_count) {
        *out = SD_OUTAGE_MS; /* mostly outage: no lookahead covers it */
        return;
    }
    if (n == 0) {
        *out = 0;
        return;
    }
    for (int i = 1; i < n; ++i) {
        const uint16_t key = copy[i];
        int j = i - 1;
        while (j >= 0 && copy[j] > key) {
            copy[j + 1] = copy[j];
            --j;
        }
        copy[j + 1] = key;
    }
    int index = (n - 1) * pct / 100;
    if (index < 0) index = 0;
    if (index >= n) index = n - 1;
    *out = copy[index];
}

static int32_t sd_target_from(int32_t p95_ms, int loss) {
    const double margin = loss ? SD_MARGIN_LOSS_MS : SD_MARGIN_MS;
    int32_t frames = (int32_t)(((double)p95_ms + margin) / SD_FRAME_MS);
    if ((double)frames * SD_FRAME_MS < (double)p95_ms + margin) ++frames;
    if (frames < EXMBO_SMART_DELAY_MIN) frames = EXMBO_SMART_DELAY_MIN;
    if (frames > EXMBO_SMART_DELAY_MAX) frames = EXMBO_SMART_DELAY_MAX;
    return frames;
}

/* In-match raises exist only in the forced mode. auto is start-only: an unclassed or changed
 * link is left to the engine's own gate, which pays exactly the frames the peer needs. */
static void sd_try_raise(uint64_t now_ns, int32_t quiet_p95_ms, int loss) {
    if (sd_disabled || !sd_mgr[0].bound) return;
    if (atomic_load_explicit(&sd_mode, memory_order_relaxed) != EXMBO_SMART_DELAY_FORCED) return;
    const int32_t d = sd_d;
    if (d < EXMBO_SMART_DELAY_MIN || d >= EXMBO_SMART_DELAY_MAX) return;
    if (sd_target <= d) return;
    const int hold = sd_last_hold_ns != 0 && now_ns - sd_last_hold_ns <= SD_HOLD_MEMORY_NS;
    if (sd_pending_windows < SD_SUSTAIN_WINDOWS) return;
    if (sd_last_raise_ns && now_ns - sd_last_raise_ns < SD_SPACING_NS) return;
    const int step = loss ? 2 : 1;
    /* The first raise is the start decision: pay the whole target in one episode. */
    int32_t next = sd_raises == 0 ? sd_target : d + step;
    if (next > sd_target) next = sd_target;
    if (next > EXMBO_SMART_DELAY_MAX) next = EXMBO_SMART_DELAY_MAX;
    if (next <= d) return;
    sd_write_all((uint32_t)next);
    if (sd_disabled || (!sd_mgr[0].bound && !sd_mgr[1].bound)) return;
    sd_d = next;
    sd_last_raise_ns = now_ns;
    sd_pending_windows = 0;
    ++sd_writes;
    ++sd_raises;
    if (sd_sink) {
        char fields[224];
        snprintf(fields, sizeof(fields),
                 "\"state\":\"raise\",\"frame\":%u,\"old\":%d,\"new\":%d,\"need\":%d,"
                 "\"reason\":\"%s\",\"quiet_p95_ms\":%d,\"loss\":%d,\"hold\":%d,\"rx\":%u,"
                 "\"frames\":%u",
                 sd_last_gen, (int)d, (int)next, (int)sd_target,
                 loss ? "loss" : (hold ? "hold" : "jitter"), (int)quiet_p95_ms, loss, hold,
                 sd_win_rx, sd_win_frames);
        sd_sink("smart_delay", fields);
    }
}

void exmbo_smart_delay_frame(uintptr_t impl, uint32_t generated, uint64_t now_ns,
                             uint64_t last_recv_ns, uint64_t rx_packets, int battle_active) {
    if (!exmbo_smart_delay_enabled() || !impl) return;
    if (!battle_active) {
        /* Between battles: forget the binding (including any refusal, so the next battle retries)
         * and the class. This runs before the next battle's hook, which fetches the class. */
        sd_was_active = 0;
        sd_new_match();
        /* Between battles the refusal is forgotten so the next battle reports its own, once. */
        sd_class_unavailable_reported = 0;
        sd_class_applied = 0;
        sd_watch_impl = 0;
        atomic_store_explicit(&sd_class_watch, 0, memory_order_relaxed);
        atomic_store_explicit(&sd_class_frames, 0, memory_order_release);
        atomic_store_explicit(&sd_class_late_reported, 0, memory_order_relaxed);
        return;
    }
    if (!sd_was_active) {
        sd_new_match(); /* a new battle: retry a refused binding, drop the windows */
        sd_was_active = 1;
    }
    if (!sd_watch_impl) sd_watch_impl = impl;
    if (impl == sd_watch_impl &&
        atomic_load_explicit(&sd_class_watch, memory_order_relaxed) < SD_CLASS_WATCH_FRAMES) {
        atomic_fetch_add_explicit(&sd_class_watch, 1, memory_order_relaxed);
    }
    /* auto without a class is free once the watch window has closed: no guest read at all. */
    if (atomic_load_explicit(&sd_mode, memory_order_relaxed) == EXMBO_SMART_DELAY_AUTO &&
        atomic_load_explicit(&sd_class_frames, memory_order_acquire) <= EXMBO_SMART_DELAY_MIN &&
        atomic_load_explicit(&sd_class_watch, memory_order_relaxed) >= SD_CLASS_WATCH_FRAMES) {
        return;
    }
    if (sd_disabled) return;

    SdManager *slot = NULL;
    if (sd_mgr[0].bound && sd_mgr[0].impl == impl) {
        slot = &sd_mgr[0];
    } else if (sd_mgr[1].bound && sd_mgr[1].impl == impl) {
        slot = &sd_mgr[1];
    } else if (!sd_mgr[0].bound) {
        slot = &sd_mgr[0];
    } else if (!sd_mgr[1].bound && sd_mgr[0].impl != impl) {
        slot = &sd_mgr[1];
    } else {
        return; /* a third local manager: the gate reads at most two */
    }
    if (slot->bound && generated + 60 < slot->gen) {
        /* This seat's serial restarted with no inactive frame between battles: forget the old
         * binding and drop the old class rather than apply a stale one (auto is inert here). */
        sd_new_match();
        atomic_store_explicit(&sd_class_frames, 0, memory_order_release);
    }
    if (!slot->bound) {
        if (!sd_open_slot(slot, impl, generated)) return;
        uint32_t lookahead = 0;
        if (!sd_read_u32(slot->mgr + SD_MGR_LOOKAHEAD, &lookahead)) {
            sd_disable("lookahead-read");
            return;
        }
        sd_last_gen = generated;
        if (slot == &sd_mgr[0]) {
            sd_d = (int32_t)lookahead;
            sd_emit_bind(sd_d, atomic_load_explicit(&sd_class_frames, memory_order_acquire));
            sd_apply_start();
        } else {
            /* A second local seat: give it the same lookahead this battle already chose. */
            if (sd_d > EXMBO_SMART_DELAY_MIN) sd_write_all((uint32_t)sd_d);
        }
    }
    sd_last_gen = generated;

    slot->gen = generated;
    if (!sd_verify_slot(slot)) {
        sd_disable(slot == &sd_mgr[0] ? "backpointer-frame" : "backpointer-seat2");
        return;
    }
    if (slot == &sd_mgr[1]) return; /* only the first manager drives the measurement */
    /* A class that converges after the first bind but inside the watch window is still applied
     * here, before this frame's readiness test. */
    if (!sd_class_applied) sd_apply_start();
    /* auto is start-only: once the class is handled there is nothing left to measure. */
    if (atomic_load_explicit(&sd_mode, memory_order_relaxed) == EXMBO_SMART_DELAY_AUTO) return;

    uint32_t lookahead = 0;
    if (!sd_read_u32(sd_mgr[0].mgr + SD_MGR_LOOKAHEAD, &lookahead)) {
        sd_disable("lookahead-read");
        return;
    }
    if ((int32_t)lookahead > SD_LOOKAHEAD_SANE_MAX) {
        sd_disable("lookahead-range");
        return;
    }
    sd_d = (int32_t)lookahead;
    uint8_t con = 0;
    if (!sd_memory.read || !sd_memory.read(sd_mgr[0].consumed_ptr, &con, sizeof(con))) {
        sd_disable("consumed-read");
        return;
    }
    const uint64_t quiet_ns = last_recv_ns && now_ns > last_recv_ns ? now_ns - last_recv_ns : 0;
    uint32_t quiet_ms = (uint32_t)(quiet_ns / 1000000ull);
    if (quiet_ms > SD_QUIET_CAP_MS) quiet_ms = SD_QUIET_CAP_MS;
    sd_quiet[sd_quiet_pos] = (uint16_t)quiet_ms;
    sd_quiet_pos = (sd_quiet_pos + 1) % SD_RING;
    if (sd_quiet_count < SD_RING) ++sd_quiet_count;

    if (sd_have_prev_con && con == sd_prev_con) ++sd_win_holds;
    sd_prev_con = con;
    sd_have_prev_con = 1;
    ++sd_win_frames;
    if (rx_packets >= sd_rx_total) sd_win_rx += (uint32_t)(rx_packets - sd_rx_total);
    sd_rx_total = rx_packets;

    if (sd_win_start_ns == 0) sd_win_start_ns = now_ns;
    if (now_ns - sd_win_start_ns < SD_WINDOW_NS) return;

    int32_t p95_ms = 0;
    sd_sorted_percentile(95, &p95_ms);
    /* Fewer than one game-vport datagram per frame: the input stream is starved. */
    const int loss = sd_win_frames > 0 && (uint64_t)sd_win_rx < (uint64_t)sd_win_frames;
    if (loss) sd_loss_until_ns = now_ns + SD_LOSS_HOLD_NS;
    const int loss_recent = sd_loss_until_ns > now_ns || loss;
    const int recent_hold =
        sd_last_hold_ns != 0 && now_ns - sd_last_hold_ns <= SD_HOLD_MEMORY_NS;
    /* The floor is the right answer only when the link has shown no need. */
    sd_target = (!loss_recent && !recent_hold && sd_win_holds == 0)
                    ? EXMBO_SMART_DELAY_MIN
                    : sd_target_from(p95_ms, loss_recent);
    if (sd_win_holds > 0) sd_last_hold_ns = now_ns;
    if (sd_target > sd_d && recent_hold) {
        ++sd_pending_windows;
    } else {
        sd_pending_windows = 0;
    }
    sd_try_raise(now_ns, p95_ms, loss_recent);
    sd_win_start_ns = now_ns;
    sd_win_frames = 0;
    sd_win_holds = 0;
    sd_win_rx = 0;
}

int32_t exmbo_smart_delay_current(void) { return sd_d; }
int32_t exmbo_smart_delay_target(void) { return sd_target; }
int exmbo_smart_delay_writes(void) { return sd_writes; }
int exmbo_smart_delay_raises(void) { return sd_raises; }
const char *exmbo_smart_delay_disable_reason(void) { return sd_reason; }

#ifdef RD_TESTING
void exmbo_smart_delay_test_set_mode(int mode) {
    atomic_store_explicit(&sd_configured, 1, memory_order_relaxed);
    atomic_store_explicit(&sd_mode, mode < 0 ? 0 : (mode > 2 ? 2 : mode), memory_order_relaxed);
}
#endif
