/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Unit tests for the connection-aware input delay: pointer verification, the raise-only rule,
 * the [4,20] bounds, the sustain/step/spacing hysteresis, the LAN no-op, and every refusal. */
#include "runtime_smart_delay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MEM_SIZE 0x5000
#define IMPL 0x100u
#define MGR 0x180u
#define SERIAL 0x198u /* MGR + 0x18 */
#define CONSUMED 0x220u

static unsigned char memory[MEM_SIZE];
static int writes_to_memory;
static int reads_from_memory;
static int events;
static char last_event[256];
static int fake_write_broken;

static int fake_mapped(uintptr_t address, size_t bytes) {
    return address < MEM_SIZE && bytes <= MEM_SIZE - address;
}
static int fake_read(uintptr_t address, void *dst, size_t bytes) {
    if (!fake_mapped(address, bytes)) return 0;
    memcpy(dst, memory + address, bytes);
    ++reads_from_memory;
    return 1;
}
static int fake_write32(uintptr_t address, uint32_t value) {
    if (!fake_mapped(address, sizeof(value))) return 0;
    if (fake_write_broken) return 1; /* pretends success, leaves memory alone */
    memcpy(memory + address, &value, sizeof(value));
    ++writes_to_memory;
    return 1;
}
static void fake_event(const char *name, const char *fields) {
    ++events;
    snprintf(last_event, sizeof(last_event), "%s %s", name ? name : "", fields ? fields : "");
}

static void put32(uintptr_t at, uint32_t value) { memcpy(memory + at, &value, 4); }
static uint32_t get32(uintptr_t at) {
    uint32_t value = 0;
    memcpy(&value, memory + at, 4);
    return value;
}
static void put64(uintptr_t at, uint64_t value) { memcpy(memory + at, &value, 8); }

static void setup(uint32_t generated, uint8_t consumed, uint32_t lookahead) {
    memset(memory, 0, sizeof(memory));
    put64(IMPL + 0x10, SERIAL); /* the ctor's generated pointer: mgr+0x18 */
    put64(IMPL + 0x08, CONSUMED); /* the ctor's consumed pointer value: *(mgr+0x10) */
    put64(IMPL + 0x4048, MGR + 0x08); /* the ctor's lookahead pointer: mgr+0x08 */
    put32(SERIAL, generated);
    put32(MGR + 0x18, generated);
    put32(MGR + 0x08, lookahead);
    put64(MGR + 0x10, CONSUMED);
    memory[CONSUMED] = consumed;
    writes_to_memory = 0;
    reads_from_memory = 0;
    events = 0;
    last_event[0] = '\0';
    fake_write_broken = 0;
    ExmboSmartDelayMemory mem;
    mem.mapped = fake_mapped;
    mem.read = fake_read;
    mem.write32 = fake_write32;
    exmbo_smart_delay_set_memory(&mem);
    exmbo_smart_delay_set_event_sink(fake_event);
    exmbo_smart_delay_reset();
    exmbo_smart_delay_test_set_mode(2);
}

static int failures;
#define CHECK(condition, ...)                                                    \
    do {                                                                         \
        if (!(condition)) {                                                      \
            ++failures;                                                          \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                 \
            fprintf(stderr, __VA_ARGS__);                                        \
            fputc('\n', stderr);                                                 \
        }                                                                        \
    } while (0)

/* One frame of the real shape: gen advances, con advances unless the frame is held. */
static void frame(uint32_t *gen, uint8_t *con, int hold, uint64_t now_ns, uint64_t quiet_ms,
                  uint64_t rx, int battle) {
    ++*gen;
    put32(SERIAL, *gen);
    put32(MGR + 0x18, *gen);
    memory[CONSUMED] = *con;
    const uint64_t recv_ns = now_ns > quiet_ms * 1000000ull ? now_ns - quiet_ms * 1000000ull : 1;
    exmbo_smart_delay_frame(IMPL, *gen, now_ns, recv_ns, rx, battle);
    if (!hold) ++*con;
    /* The gate keeps generated - consumed at the value the controller last stored. */
    const uint32_t lookahead = get32(MGR + 0x08);
    put32(MGR + 0x18, *gen);
    put32(SERIAL, *gen);
    (void)lookahead;
}

static void test_lan_is_a_no_op(void) {
    setup(100, 96, 4);
    uint32_t gen = 100;
    uint8_t con = 96;
    uint64_t now = 1000000000ull;
    uint64_t rx = 0;
    for (int i = 0; i < 600; ++i) { /* 10 s at 60 Hz, clean link */
        now += 16666667ull;
        rx += 2;
        frame(&gen, &con, 0, now, 5, rx, 1);
    }
    CHECK(writes_to_memory == 0, "LAN must never write (wrote %d)", writes_to_memory);
    CHECK(get32(MGR + 0x08) == 4, "LAN D must stay 4 (is %u)", get32(MGR + 0x08));
    CHECK(exmbo_smart_delay_target() == 4, "LAN target must be 4 (is %d)",
          exmbo_smart_delay_target());
}

static void test_hotspot_raises_but_never_lowers(void) {
    setup(232, 228, 4);
    uint32_t gen = 232;
    uint8_t con = 228;
    uint64_t now = 2000000000ull;
    uint64_t rx = 0;
    int raised_high = 0;
    for (int i = 0; i < 600; ++i) {
        now += 16666667ull;
        /* Every frame waits: the peer is ~200 ms late, inside the outage bound (250 ms), so
         * this is the jitter case the controller is for. */
        rx += 1;
        frame(&gen, &con, 1, now, 200, rx, 1);
        if (get32(MGR + 0x08) > 4) raised_high = 1;
    }
    CHECK(raised_high, "a late peer must raise D at least once (%d writes)", writes_to_memory);
    CHECK(exmbo_smart_delay_writes() == writes_to_memory, "write counter must match stores (%d/%d)",
          exmbo_smart_delay_writes(), writes_to_memory);
    CHECK(get32(MGR + 0x08) <= EXMBO_SMART_DELAY_MAX, "D must stay <= %d (is %u)",
          EXMBO_SMART_DELAY_MAX, get32(MGR + 0x08));
    const uint32_t before = get32(MGR + 0x08);
    for (int i = 0; i < 600; ++i) { /* link becomes clean: delay may not fall */
        now += 16666667ull;
        rx += 2;
        frame(&gen, &con, 0, now, 5, rx, 1);
    }
    CHECK(get32(MGR + 0x08) >= before, "clean link must not lower D (%u -> %u)", before,
          get32(MGR + 0x08));
}

static void test_refuses_a_broken_backpointer(void) {
    setup(100, 96, 4);
    put32(SERIAL, 99); /* impl -> generated word no longer matches the hook's serial */
    exmbo_smart_delay_frame(IMPL, 100, 1000000000ull, 0, 1, 1);
    CHECK(writes_to_memory == 0, "a mismatched back-pointer must not write");
    CHECK(!strcmp(exmbo_smart_delay_disable_reason(), "serial-mismatch"),
          "disable reason must be named (is '%s')", exmbo_smart_delay_disable_reason());
}

static void test_refuses_an_unmapped_manager(void) {
    setup(100, 96, 4);
    put64(IMPL + 0x10, MEM_SIZE + 0x40); /* generated pointer outside the pool */
    exmbo_smart_delay_frame(IMPL, 100, 1000000000ull, 0, 1, 1);
    CHECK(writes_to_memory == 0, "an unmapped pointer must not write");
    CHECK(!strcmp(exmbo_smart_delay_disable_reason(), "serial-unmapped"),
          "disable reason must be named (is '%s')", exmbo_smart_delay_disable_reason());
}

static void test_refuses_a_failed_readback(void) {
    setup(232, 228, 4);
    fake_write_broken = 1;
    uint32_t gen = 232;
    uint8_t con = 228;
    uint64_t now = 3000000000ull;
    for (int i = 0; i < 400; ++i) {
        now += 16666667ull;
        frame(&gen, &con, (i % 60) < 20, now, 300, 1 + i, 1);
    }
    CHECK(!strcmp(exmbo_smart_delay_disable_reason(), "store-readback"),
          "a store that does not take must disable by name (is '%s')",
          exmbo_smart_delay_disable_reason());
    CHECK(get32(MGR + 0x08) == 4, "nothing may change after a failed store");
}

static void test_cap_and_above_cap(void) {
    setup(244, 240, 20);
    uint32_t gen = 244;
    uint8_t con = 240;
    uint64_t now = 4000000000ull;
    for (int i = 0; i < 240; ++i) {
        now += 16666667ull;
        frame(&gen, &con, (i % 60) < 30, now, 600, 1 + i, 1);
    }
    CHECK(writes_to_memory == 0, "D == max must never be raised (wrote %d)", writes_to_memory);
    CHECK(get32(MGR + 0x08) == 20, "D must stay at the cap");
}

static void test_ignores_a_non_battle(void) {
    setup(100, 96, 4);
    uint32_t gen = 100;
    uint8_t con = 96;
    uint64_t now = 5000000000ull;
    for (int i = 0; i < 300; ++i) {
        now += 16666667ull;
        frame(&gen, &con, (i % 60) < 30, now, 500, 1 + i, 0); /* not a live battle */
    }
    CHECK(writes_to_memory == 0, "a menu/offline battle must not write");
}

static void test_start_class_is_applied_at_the_first_frame(void) {
    setup(100, 96, 4);
    exmbo_smart_delay_set_start_frames(18);
    uint32_t gen = 100;
    uint8_t con = 96;
    uint64_t now = 7000000000ull;
    frame(&gen, &con, 0, now, 8, 2, 1); /* first frame, empty quiet ring */
    CHECK(get32(MGR + 0x08) == 18, "the pre-battle class must be stored at the first frame (is %u)",
          get32(MGR + 0x08));
    CHECK(writes_to_memory == 1, "exactly one start store (is %d)", writes_to_memory);
    CHECK(!strcmp(exmbo_smart_delay_disable_reason(), ""), "no refusal (is '%s')",
          exmbo_smart_delay_disable_reason());
    /* It is applied once; a later clean window must not lower or repeat it. */
    for (int i = 0; i < 300; ++i) {
        now += 16666667ull;
        frame(&gen, &con, 0, now, 8, 2 + i, 1);
    }
    CHECK(get32(MGR + 0x08) == 18, "the start value must not be lowered (is %u)",
          get32(MGR + 0x08));
    CHECK(writes_to_memory == 1, "no store after the start store (is %d)", writes_to_memory);
}

static void test_start_class_refuses_out_of_range(void) {
    setup(100, 96, 4);
    exmbo_smart_delay_set_start_frames(3);  /* below the floor: must not be applied */
    uint32_t gen = 100;
    uint8_t con = 96;
    frame(&gen, &con, 0, 8000000000ull, 8, 2, 1);
    CHECK(get32(MGR + 0x08) == 4, "a class below the floor must not be stored (is %u)",
          get32(MGR + 0x08));
    CHECK(writes_to_memory == 0, "no store for an out-of-range class (is %d)", writes_to_memory);
}

static void test_auto_is_inert_without_a_class(void) {
    setup(100, 96, 4);
    exmbo_smart_delay_test_set_mode(1); /* auto */
    uint32_t gen = 100;
    uint8_t con = 96;
    uint64_t now = 9000000000ull;
    int probe_reads = 0;
    for (int i = 0; i < 600; ++i) {
        now += 16666667ull;
        frame(&gen, &con, 1, now, 200, 1 + i, 1);
        if (i == 10) probe_reads = reads_from_memory;
    }
    CHECK(writes_to_memory == 0, "auto without a class must not raise (wrote %d)", writes_to_memory);
    CHECK(reads_from_memory == probe_reads,
          "auto without a class must stop reading after the watch window (%d -> %d reads)",
          probe_reads, reads_from_memory);
    CHECK(probe_reads > 0 && probe_reads < 40,
          "the watch window may probe, but only a handful of frames (%d reads)", probe_reads);
    CHECK(get32(MGR + 0x08) == 4, "auto without a class must stay at 4 (is %u)", get32(MGR + 0x08));
}

static void test_auto_with_a_floor_class_stores_nothing(void) {
    /* A LAN yields the floor class (4): auto must treat it as handled and store nothing at all.
     * This is the "on by default changes no LAN match" claim, checked at the store. */
    setup(100, 96, 4);
    exmbo_smart_delay_test_set_mode(1); /* auto */
    exmbo_smart_delay_set_start_frames(4);
    uint32_t gen = 100;
    uint8_t con = 96;
    uint64_t now = 9200000000ull;
    for (int i = 0; i < 300; ++i) {
        now += 16666667ull;
        frame(&gen, &con, 0, now, 8, 2 + i, 1);
    }
    CHECK(writes_to_memory == 0, "a floor class in auto must store nothing (wrote %d)",
          writes_to_memory);
    CHECK(get32(MGR + 0x08) == 4, "a floor class in auto must leave D at 4 (is %u)",
          get32(MGR + 0x08));
    CHECK(!strcmp(exmbo_smart_delay_disable_reason(), ""), "no refusal (is '%s')",
          exmbo_smart_delay_disable_reason());
}

static void test_a_class_inside_the_watch_window_is_applied(void) {
    setup(100, 96, 4);
    exmbo_smart_delay_test_set_mode(1); /* auto */
    uint32_t gen = 100;
    uint8_t con = 96;
    frame(&gen, &con, 0, 9050000000ull, 8, 2, 1); /* frame 1: no class yet */
    exmbo_smart_delay_set_start_frames(18);        /* converges after the first frame */
    frame(&gen, &con, 0, 9060000000ull, 8, 3, 1); /* frame 2: must apply before the gate */
    CHECK(get32(MGR + 0x08) == 18, "a class inside the watch window is applied (is %u)",
          get32(MGR + 0x08));
    CHECK(writes_to_memory == 1, "exactly one store (is %d)", writes_to_memory);
}

static void test_a_late_class_is_ignored_loudly(void) {
    setup(100, 96, 4);
    exmbo_smart_delay_test_set_mode(1); /* auto */
    uint32_t gen = 100;
    uint8_t con = 96;
    /* The watch runs through the first SD_CLASS_WATCH_FRAMES (4) frames. */
    for (int i = 0; i < 6; ++i) frame(&gen, &con, 0, 9100000000ull + i, 8, 2 + i, 1);
    exmbo_smart_delay_set_start_frames(18); /* arrives after the gate has begun consuming */
    for (int i = 0; i < 120; ++i) frame(&gen, &con, 0, 9110000000ull + i, 8, 9 + i, 1);
    CHECK(writes_to_memory == 0, "a late class must not be stored (wrote %d)", writes_to_memory);
    CHECK(get32(MGR + 0x08) == 4, "a late class must leave D alone (is %u)", get32(MGR + 0x08));
    CHECK(strstr(last_event, "class_late") != NULL, "a late class must be reported (is '%s')",
          last_event);
}

static void test_a_new_battle_retries_after_a_refusal(void) {
    setup(100, 96, 4);
    put32(SERIAL, 99); /* a mismatch refuses the binding */
    exmbo_smart_delay_frame(IMPL, 100, 9200000000ull, 0, 1, 1);
    CHECK(!strcmp(exmbo_smart_delay_disable_reason(), "serial-mismatch"),
          "first battle must refuse (is '%s')", exmbo_smart_delay_disable_reason());
    put32(SERIAL, 100); /* fixed; the next battle must retry, not stay dead */
    exmbo_smart_delay_frame(IMPL, 100, 9210000000ull, 0, 1, 0); /* battle ends */
    exmbo_smart_delay_frame(IMPL, 100, 9220000000ull, 0, 1, 1); /* new battle */
    CHECK(!strcmp(exmbo_smart_delay_disable_reason(), ""),
          "a new battle must clear the refusal (is '%s')", exmbo_smart_delay_disable_reason());
}

static void test_refuses_a_retargeted_impl(void) {
    setup(100, 96, 4);
    uint32_t gen = 100;
    uint8_t con = 96;
    frame(&gen, &con, 0, 9300000000ull, 8, 2, 1); /* binds */
    /* Another mapped word that also holds the serial: impl+0x10 is retargeted at it. */
    put32(0x800, 101);
    put32(MGR + 0x18, 101);
    put64(IMPL + 0x10, 0x800);
    put32(SERIAL, 101);
    writes_to_memory = 0;
    exmbo_smart_delay_frame(IMPL, 101, 9310000000ull, 0, 2, 1);
    CHECK(writes_to_memory == 0, "a retargeted impl must not write (%d)", writes_to_memory);
    CHECK(!strcmp(exmbo_smart_delay_disable_reason(), "backpointer-frame"),
          "the refusal must be named (is '%s')", exmbo_smart_delay_disable_reason());
}

static void test_refuses_a_wrong_lookahead_pointer(void) {
    setup(100, 96, 4);
    put64(IMPL + 0x4048, MGR + 0x10); /* the ctor would point at mgr+0x08 */
    exmbo_smart_delay_frame(IMPL, 100, 9450000000ull, 0, 1, 1);
    CHECK(writes_to_memory == 0, "a wrong lookahead pointer must not write");
    CHECK(!strcmp(exmbo_smart_delay_disable_reason(), "lookahead-pointer"),
          "the refusal must be named (is '%s')", exmbo_smart_delay_disable_reason());
}

static void test_refuses_a_consumed_mismatch(void) {
    setup(100, 96, 4);
    put64(MGR + 0x10, CONSUMED + 1); /* the manager disagrees with impl+0x08 */
    exmbo_smart_delay_frame(IMPL, 100, 9460000000ull, 0, 1, 1);
    CHECK(writes_to_memory == 0, "a consumed mismatch must not write");
    CHECK(!strcmp(exmbo_smart_delay_disable_reason(), "consumed-mismatch"),
          "the refusal must be named (is '%s')", exmbo_smart_delay_disable_reason());
}

static void test_refuses_an_unaligned_manager(void) {
    setup(100, 96, 4);
    put64(IMPL + 0x10, SERIAL + 1); /* not a 4-byte-aligned serial word */
    exmbo_smart_delay_frame(IMPL, 100, 9400000000ull, 0, 1, 1);
    CHECK(writes_to_memory == 0, "an unaligned manager must not write");
    CHECK(!strcmp(exmbo_smart_delay_disable_reason(), "mgr-align"),
          "the refusal must be named (is '%s')", exmbo_smart_delay_disable_reason());
}

static void test_auto_applies_the_class_at_the_first_frame(void) {
    setup(100, 96, 4);
    exmbo_smart_delay_test_set_mode(1); /* auto */
    exmbo_smart_delay_set_start_frames(18);
    uint32_t gen = 100;
    uint8_t con = 96;
    frame(&gen, &con, 0, 9500000000ull, 8, 2, 1);
    CHECK(get32(MGR + 0x08) == 18, "auto with a class must store it at the first frame (is %u)",
          get32(MGR + 0x08));
    CHECK(writes_to_memory == 1, "one start store (is %d)", writes_to_memory);
}

static void test_knob_off_is_inert(void) {
    setup(100, 96, 4);
    exmbo_smart_delay_test_set_mode(0);
    uint32_t gen = 100;
    uint8_t con = 96;
    uint64_t now = 6000000000ull;
    for (int i = 0; i < 240; ++i) {
        now += 16666667ull;
        frame(&gen, &con, (i % 60) < 30, now, 500, 1 + i, 1);
    }
    CHECK(writes_to_memory == 0, "the off switch must do nothing");
}

/* A split cab has two local managers with independent serials: both must receive the delay, and
 * neither may be unbound because the other seat executed in between. */
static void test_two_local_seats_share_the_delay(void) {
    setup(100, 96, 4);
    const uintptr_t impl2 = 0x300, mgr2 = 0x380, serial2 = 0x398, consumed2 = 0x240;
    put64(impl2 + 0x10, serial2);
    put64(impl2 + 0x08, consumed2);
    put64(impl2 + 0x4048, mgr2 + 0x08);
    put64(mgr2 + 0x10, consumed2);
    put32(mgr2 + 0x08, 4);
    put32(mgr2 + 0x18, 500);
    memory[consumed2] = 240; /* the consumed counter is one byte, like the gate's */
    uint32_t gen1 = 100, gen2 = 500;
    uint8_t con1 = 96, con2 = 240;
    uint64_t now = 9800000000ull;
    for (int i = 0; i < 600; ++i) {
        now += 16666667ull;
        ++gen1;
        put32(SERIAL, gen1);
        put32(MGR + 0x18, gen1);
        memory[CONSUMED] = con1;
        exmbo_smart_delay_frame(IMPL, gen1, now, now > 200000000ull ? now - 200000000ull : 1, 1 + i, 1);
        ++gen2;
        put32(serial2, gen2);
        put32(mgr2 + 0x18, gen2);
        memory[consumed2] = con2;
        exmbo_smart_delay_frame(impl2, gen2, now, now > 200000000ull ? now - 200000000ull : 1, 1 + i, 1);
    }
    CHECK(!strcmp(exmbo_smart_delay_disable_reason(), ""), "two seats must not refuse (is '%s')",
          exmbo_smart_delay_disable_reason());
    CHECK(get32(MGR + 0x08) == get32(mgr2 + 0x08), "both seats must carry the same D (%u/%u)",
          get32(MGR + 0x08), get32(mgr2 + 0x08));
    CHECK(get32(MGR + 0x08) > 4, "a late peer must raise both seats (is %u)", get32(MGR + 0x08));
}

static void test_class_is_per_battle_and_never_lowers(void) {
    setup(100, 96, 4);
    exmbo_smart_delay_test_set_mode(1); /* auto */
    exmbo_smart_delay_set_start_frames(18);
    uint32_t gen = 100;
    uint8_t con = 96;
    uint64_t now = 9700000000ull;
    frame(&gen, &con, 0, now, 8, 2, 1);
    CHECK(get32(MGR + 0x08) == 18, "battle 1 class must apply (is %u)", get32(MGR + 0x08));
    frame(&gen, &con, 0, now + 1, 8, 3, 0); /* battle ends: the class is forgotten */
    CHECK(exmbo_smart_delay_class_pending(), "a battle end must make the class pending again");
    exmbo_smart_delay_set_start_frames(9); /* a lower class for the next battle */
    writes_to_memory = 0;
    for (int i = 0; i < 60; ++i)
        frame(&gen, &con, 0, now + 100 + i, 8, 4 + i, 1);
    CHECK(writes_to_memory == 0, "a lower class must not lower D (wrote %d)", writes_to_memory);
    CHECK(get32(MGR + 0x08) == 18, "D must stay at the higher value (is %u)", get32(MGR + 0x08));
}

static void test_class_unavailable_is_reported_once_per_battle(void) {
    setup(100, 96, 4);
    exmbo_smart_delay_test_set_mode(1); /* auto */
    const int before = events;
    exmbo_smart_delay_note_class_reason(2); /* samples */
    CHECK(events == before + 1, "a refusal is reported (events %d -> %d)", before, events);
    CHECK(strstr(last_event, "class_unavailable") != NULL && strstr(last_event, "samples") != NULL,
          "the refusal is named (is '%s')", last_event);
    exmbo_smart_delay_note_class_reason(3); /* relay: must not repeat */
    CHECK(events == before + 1, "the refusal is reported once per battle (%d)", events);
    uint32_t gen = 100;
    uint8_t con = 96;
    frame(&gen, &con, 0, 9900000000ull, 8, 2, 0); /* battle ends */
    frame(&gen, &con, 0, 9910000000ull, 8, 3, 1); /* new battle */
    const int next = events;
    exmbo_smart_delay_note_class_reason(4); /* stale */
    CHECK(events == next + 1 && strstr(last_event, "stale") != NULL,
          "a new battle reports its own reason (is '%s')", last_event);
    exmbo_smart_delay_note_class_reason(6); /* no-module */
    CHECK(strstr(last_event, "stale") != NULL, "still once per battle");
}

static void test_refusal_is_reported_once_across_the_first_two_frames(void) {
    setup(100, 96, 4);
    exmbo_smart_delay_test_set_mode(1); /* auto */
    uint32_t gen = 100;
    uint8_t con = 96;
    const int before = events;
    /* The product order: the hook reports the reason, then the controller sees the frame. */
    exmbo_smart_delay_note_class_reason(2); /* samples */
    frame(&gen, &con, 0, 9950000000ull, 8, 2, 1);
    CHECK(events == before + 1, "the first frame does not repeat the refusal (%d)", events);
    exmbo_smart_delay_note_class_reason(4); /* stale */
    frame(&gen, &con, 0, 9951000000ull, 8, 3, 1);
    CHECK(events == before + 1, "the second frame does not repeat either (%d)", events);
    frame(&gen, &con, 0, 9952000000ull, 8, 4, 0); /* battle ends */
    frame(&gen, &con, 0, 9953000000ull, 8, 5, 1); /* next battle */
    const int next = events;
    exmbo_smart_delay_note_class_reason(3); /* relay */
    CHECK(events == next + 1 && strstr(last_event, "relay") != NULL,
          "the next battle reports its own reason once (is '%s')", last_event);
}

static void test_start_class_is_not_applied_by_the_off_switch(void) {
    setup(100, 96, 4);
    exmbo_smart_delay_test_set_mode(0);
    exmbo_smart_delay_set_start_frames(18);
    uint32_t gen = 100;
    uint8_t con = 96;
    for (int i = 0; i < 60; ++i) frame(&gen, &con, 0, 9600000000ull + i, 8, 2 + i, 1);
    CHECK(writes_to_memory == 0, "the off switch must ignore a class (wrote %d)", writes_to_memory);
    CHECK(get32(MGR + 0x08) == 4, "the off switch must leave D at 4 (is %u)", get32(MGR + 0x08));
}

static void test_the_shipped_default_is_auto(void) {
    /* rc13: the shipped default is `auto` (on), never `forced`, and an explicit off is a real
     * off. The knob is read once per process, so the values themselves are checked by the
     * fresh-process `smart-delay-test --knob` lines in build.sh; here the constants are pinned. */
    CHECK(EXMBO_SMART_DELAY_DEFAULT == EXMBO_SMART_DELAY_AUTO, "the shipped default must be auto");
    CHECK(EXMBO_SMART_DELAY_DEFAULT != EXMBO_SMART_DELAY_FORCED,
          "forced must never be the shipped default");
    /* The off value itself is checked by the fresh-process build.sh lines and by
     * test_knob_off_is_inert; a constant comparison here would only test the header. */
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--knob")) {
        /* A fresh process: the knob parser is read once. Prints the mode (0 off, 1 auto, 2
         * forced) so the build can check that a typo can never enable a guest store. */
        exmbo_smart_delay_configure();
        printf("%d\n", exmbo_smart_delay_mode());
        return 0;
    }
    test_lan_is_a_no_op();
    test_hotspot_raises_but_never_lowers();
    test_refuses_a_broken_backpointer();
    test_refuses_an_unmapped_manager();
    test_refuses_a_failed_readback();
    test_cap_and_above_cap();
    test_start_class_is_applied_at_the_first_frame();
    test_start_class_refuses_out_of_range();
    test_auto_is_inert_without_a_class();
    test_auto_with_a_floor_class_stores_nothing();
    test_auto_applies_the_class_at_the_first_frame();
    test_a_class_inside_the_watch_window_is_applied();
    test_a_late_class_is_ignored_loudly();
    test_a_new_battle_retries_after_a_refusal();
    test_refuses_a_retargeted_impl();
    test_refuses_an_unaligned_manager();
    test_refuses_a_wrong_lookahead_pointer();
    test_refuses_a_consumed_mismatch();
    test_two_local_seats_share_the_delay();
    test_class_is_per_battle_and_never_lowers();
    test_class_unavailable_is_reported_once_per_battle();
    test_refusal_is_reported_once_across_the_first_two_frames();
    test_start_class_is_not_applied_by_the_off_switch();
    test_the_shipped_default_is_auto();
    test_ignores_a_non_battle();
    test_knob_off_is_inert();
    if (failures) {
        fprintf(stderr, "%d smart-delay test(s) failed\n", failures);
        return 1;
    }
    puts("smart-delay-test: ok");
    return 0;
}
