/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Unit tests for the log-only desync check v1 (src/runtime_desync_check.c).
 *
 * Covers the checks the design requires without a game run plus the round-2 review conditions:
 * the linear consumed frame across wraps and a whole match population (R3 C1), pointer
 * normalisation (§2.4), the forced-mismatch seam, the receive rules (match/dup/mismatch/
 * config cap/late/replay/wrong size/non-member/tail/stale) and the session reset.
 */
#define _GNU_SOURCE
#include "runtime_desync_check.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- replacements for the exe services ------------------------------------------------ */

static int g_rows_event;
static int g_rows_peer;
static int g_saw_lag;
static int g_summaries;
static int g_refused_rows;
static char g_last_fields[512];
static char g_last_summary[640];

int sanctuary_net_diag_enabled(void) { return 1; }

void sanctuary_net_diag_event(const char *category, const char *name, const char *fields_json) {
    (void)category;
    ++g_rows_event;
    if (name && strcmp(name, "summary") == 0) {
        ++g_summaries;
        if (fields_json) snprintf(g_last_summary, sizeof(g_last_summary), "%s", fields_json);
    }
    if (name && strcmp(name, "refused") == 0) ++g_refused_rows;
    if (fields_json) {
        snprintf(g_last_fields, sizeof(g_last_fields), "%s", fields_json);
        if (strstr(fields_json, "\"lag\"")) g_saw_lag = 1;
    }
}

void sanctuary_net_diag_peer_event(const char *category, const char *name, uint32_t addr_nbo,
                                   uint16_t port_nbo, const char *fields_json) {
    (void)category;
    (void)name;
    (void)addr_nbo;
    (void)port_nbo;
    ++g_rows_peer;
    if (fields_json) snprintf(g_last_fields, sizeof(g_last_fields), "%s", fields_json);
}

/* The module reads guest memory through this weak symbol; here it is host memory. */
int64_t runtime_host_read_some(uintptr_t address, void *dst, uint64_t size) {
    memcpy(dst, (const void *)address, (size_t)size);
    return (int64_t)size;
}

static uintptr_t g_map_lo = 0x1000000000ull;
static uintptr_t g_map_hi = 0x1000000000ull;

int runtime_memory_is_mapped(uintptr_t address, uint64_t size) {
    return address >= g_map_lo && address + size <= g_map_hi;
}

/* ---- helpers ------------------------------------------------------------------------- */

static int g_failures;

static void check(int ok, const char *name) {
    if (ok) {
        printf("PASS %s\n", name);
    } else {
        printf("FAIL %s\n", name);
        ++g_failures;
    }
}

static void sleep_ms(long ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void body(uint8_t out[EXMBO_DESYNC_BODY_SIZE], uint16_t seq, uint16_t frame_lo,
                 uint16_t kind, uint8_t layout, uint8_t title, uint32_t hash32) {
    memcpy(out + 0, &seq, 2);
    memcpy(out + 2, &frame_lo, 2);
    memcpy(out + 4, &kind, 2);
    memcpy(out + 6, &layout, 1);
    memcpy(out + 7, &title, 1);
    memcpy(out + 8, &hash32, 4);
}

typedef struct {
    uint64_t tx, matched, mismatched, unpaired, late, rejects, dups, tail, shift, over, stale;
} Counts;

static Counts counters(void) {
    Counts c;
    memset(&c, 0, sizeof(c));
    runtime_desync_test_counters(&c.tx, &c.matched, &c.mismatched, &c.unpaired, &c.late,
                                 &c.rejects, &c.dups, &c.tail, &c.shift, &c.over, &c.stale);
    return c;
}

/* Drive one consumed frame: linear index and the matching ring byte. */
static void frame(int64_t index, int battle) {
    runtime_desync_check_frame((int32_t)index, (int32_t)(index & 0xff), 0, 0, battle);
}

/* ---- tests --------------------------------------------------------------------------- */

static void test_normalise(void) {
    uint64_t out = 0;
    runtime_desync_test_set_user_range(0x1000000000ull, 0xfc00000000ull);
    g_map_lo = 0;
    g_map_hi = 0;

    check(runtime_desync_test_normalise(0, &out) && out == 0, "normalise null");
    check(runtime_desync_test_normalise(0x02000000ull, &out) && out == 0,
          "normalise direct-pool offset");
    check(runtime_desync_test_normalise(0x100001000ull, &out) && out == 0,
          "normalise aligned guest pointer");
    check(runtime_desync_test_normalise(0x100001004ull, &out) && out == 0,
          "normalise interior +4 pointer");

    /* Clause (d) on its own: hi is chosen so the word is exactly outside the user range while
     * word-4 is inside it and mapped. */
    const uint64_t base = 0x1000000100ull;
    runtime_desync_test_set_user_range(0x1000000000ull, base + 4);
    g_map_lo = 0x1000000000ull;
    g_map_hi = base + 0x10; /* the base resolves; the word itself is outside the range */
    check(runtime_desync_test_normalise(base + 4, &out) && out == 0,
          "normalise interior +4 outside range resolves");

    /* Same word, base not mapped: data, never normalised (the app+0x13c0 case). */
    g_map_hi = base;
    check(runtime_desync_test_normalise(base + 4, &out) && out == base + 4,
          "normalise packed pair whose base does not resolve");
    runtime_desync_test_set_user_range(0x1000000000ull, 0xfc00000000ull);
}

static void test_digest(void) {
    unsigned char buf[512];
    for (size_t i = 0; i < sizeof(buf); ++i) buf[i] = (unsigned char)(i + 1);
    const uint64_t a = runtime_desync_test_digest(buf, sizeof(buf));
    const uint64_t b = runtime_desync_test_digest(buf, sizeof(buf));
    check(a && a == b, "digest deterministic");
    buf[64] ^= 0x01;
    const uint64_t c = runtime_desync_test_digest(buf, sizeof(buf));
    check(c != a, "digest moves on a written word");
}

/* R3 C1: the linear consumed frame, across the 255->0 wrap and a whole match length. */
static void test_linear_keying(void) {
    runtime_desync_test_reset();
    runtime_desync_test_enable();

    /* The population: a 12 000-frame match (3 min 20 s) must produce exactly the samples the
     * cadence promises, i.e. 200 and not four. */
    for (int64_t i = 0; i <= 12000; ++i) frame(i, 1);
    Counts c = counters();
    check(c.tx == 200, "a whole match yields every 60-frame sample (200 of 12000)");

    /* Across the 255->0 wrap the cadence does not stop: the sample at 300 exists. */
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    for (int64_t i = 250; i <= 300; ++i) frame(i, 1);
    c = counters();
    check(c.tx == 1, "a sample after the 255->0 wrap (index 300)");
    ExmboDesyncSample s = {0};
    check(runtime_desync_tx_next(&s) && s.frame_lo == 300, "the wrapped sample carries 300");

    /* Several wraps: 10 000 frames is 39 wraps of the ring byte. */
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    for (int64_t i = 0; i <= 10000; ++i) frame(i, 1);
    c = counters();
    check(c.tx == 166, "10 000 frames (39 byte wraps) keep sampling every 60");

    /* Held frames repeat the same consumed frame: no duplicate label, no sample. */
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    for (int64_t i = 0; i <= 60; ++i) frame(i, 1);
    for (int k = 0; k < 10; ++k) frame(60, 1);
    c = counters();
    check(c.tx == 1, "ten held frames at a sample frame yield no second sample");
}

/* The wrap-aware fallback when the generate leg is unavailable (byte-only). */
static void test_byte_fallback(void) {
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    for (int i = 0; i < 1000; ++i) {
        const int32_t byte = (int32_t)(i & 0xff);
        runtime_desync_check_frame(-1, byte, 0, 0, 1);
    }
    Counts c = counters();
    check(c.tx == 16, "byte-only fallback keeps sampling across 3+ wraps (16 samples)");

    /* A held frame repeats the byte. */
    runtime_desync_check_frame(-1, (int32_t)(999 & 0xff), 0, 0, 1);
    c = counters();
    check(c.tx == 16, "byte-only fallback ignores a held frame");
}

static void test_session_reset(void) {
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    for (int64_t i = 0; i <= 120; ++i) frame(i, 1);
    Counts before = counters(), c;
    check(before.tx == 2, "two samples in the first session");
    frame(130, 0); /* battle flag drops: summary + reset */
    c = counters();
    check(c.tx == 2, "counters reset with the session");
    for (int64_t i = 181; i <= 240; ++i) frame(i, 1);
    c = counters();
    check(c.tx == 1, "the next session samples again (index 240)");
}

static void test_receive(void) {
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    runtime_desync_test_add_sample(120, 0x11223344u);
    g_map_lo = g_map_hi = 0;
    uint8_t msg[EXMBO_DESYNC_BODY_SIZE];
    const uint8_t layout = EXMBO_DESYNC_LAYOUT_VER, title = 0;
    const uint16_t kinds = EXMBO_DESYNC_KIND_V1;

    body(msg, 1, 120, kinds, layout, title, 0x11223344u);
    check(runtime_desync_rx(5, 0x0100007f, 0x1234, msg, sizeof(msg)) == 1, "match accepted");
    Counts c = counters();
    check(c.matched == 1, "same hash counts matched");

    runtime_desync_rx(5, 0x0100007f, 0x1234, msg, sizeof(msg));
    c = counters();
    check(c.dups == 1 && c.matched == 1, "duplicate counts as dup, not a verdict");

    const int rows_before = g_rows_peer;
    body(msg, 2, 120, kinds, layout, title, 0x11223345u);
    runtime_desync_rx(5, 0x0100007f, 0x1234, msg, sizeof(msg));
    c = counters();
    check(c.mismatched == 1, "different hash counts mismatched");
    check(g_rows_peer - rows_before == 1, "exactly one mismatch row");
    check(strstr(g_last_fields, "\"frame\":120") != NULL, "mismatch row names the frame");

    body(msg, 3, 120, kinds, layout, title, 0x11223346u);
    runtime_desync_rx(5, 0x0100007f, 0x1234, msg, sizeof(msg));
    check(g_rows_peer - rows_before == 1, "mismatch rows are rate-limited");

    /* No local sample at this label: unpaired, and the row is emitted (R2 C4). */
    const int event_before = g_rows_peer;
    body(msg, 4, 60, kinds, layout, title, 0x11223344u);
    runtime_desync_rx(5, 0x0100007f, 0x1234, msg, sizeof(msg));
    c = counters();
    check(c.unpaired >= 1, "no local sample is unpaired");
    check(g_rows_peer - event_before == 1 && strstr(g_last_fields, "\"unpaired\"") != NULL,
          "unpaired row is emitted");

    body(msg, 2, 120, kinds, layout, title, 0x11223344u);
    runtime_desync_rx(5, 0x0100007f, 0x1234, msg, sizeof(msg));
    c = counters();
    check(c.late >= 1, "older sequence is late");

    /* A different kinds mask is configuration, once per distinct value and at most 4 rows per
     * peer; a mismatch on another peer still gets its row (R2 C3). */
    const int cfg_before = g_rows_peer;
    for (uint16_t k = 1; k <= 6; ++k) {
        body(msg, (uint16_t)(10 + k), 120, (uint16_t)(kinds ^ k), layout, title, 0x11223344u);
        runtime_desync_rx(5, 0x0100007f, 0x1234, msg, sizeof(msg));
    }
    check(g_rows_peer - cfg_before <= 4, "config rows are capped per peer (<= 4)");
    const int cfg_rows = g_rows_peer - cfg_before;
    check(cfg_rows >= 1, "config rows are emitted");

    runtime_desync_test_add_sample(240, 0x55667788u);
    body(msg, 1, 240, kinds, layout, title, 0x55667789u);
    const int before_mismatch = g_rows_peer;
    runtime_desync_rx(6, 0x0200007f, 0x2345, msg, sizeof(msg));
    check(g_rows_peer - before_mismatch == 1, "a real mismatch still gets a row after config rows");

    /* Wrong size and a non-member source are rejected and counted. */
    body(msg, 7, 240, kinds, layout, title, 0x55667788u);
    runtime_desync_rx(6, 0x0200007f, 0x2345, msg, EXMBO_DESYNC_BODY_SIZE - 1);
    runtime_desync_rx(0, 0x0200007f, 0x2345, msg, EXMBO_DESYNC_BODY_SIZE);
    runtime_desync_note_drop(3);
    c = counters();
    check(c.rejects >= 2, "wrong size and non-member are rejected");
    check(c.over == 1, "over-rate is counted separately");
    check(runtime_desync_test_rows() <= 200, "row cap holds");
}

/* R3 C7: a sample from the previous battle is ignored at the start of a session. */
static void test_session_grace(void) {
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    runtime_desync_test_set_grace(200ull * 1000000ull);
    frame(60, 1); /* opens a session and starts the grace window */
    uint8_t msg[EXMBO_DESYNC_BODY_SIZE];
    body(msg, 1, 60, EXMBO_DESYNC_KIND_V1, EXMBO_DESYNC_LAYOUT_VER, 0, 60u);
    runtime_desync_rx(9, 0x0400007f, 0x4567, msg, sizeof(msg));
    Counts c = counters();
    check(c.stale == 1 && c.matched == 0, "a sample inside the session grace is stale");
    sleep_ms(250);
    /* The grace has passed; the same sample is compared and matches. */
    runtime_desync_rx(9, 0x0400007f, 0x4567, msg, sizeof(msg));
    c = counters();
    check(c.matched == 1, "after the grace the sample is compared");
}

/* R3 N2: a mismatch inside the last 30 samples is a tail difference at session end, not a
 * verdict; one outside the tail stays a mismatch. */
static void test_tail_reclassification(void) {
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    runtime_desync_test_add_sample(1000, 0xaaaa0001u);
    runtime_desync_test_add_sample(2900, 0xaaaa0002u);
    uint8_t msg[EXMBO_DESYNC_BODY_SIZE];
    body(msg, 1, (uint16_t)(1000 & 0xffff), EXMBO_DESYNC_KIND_V1, EXMBO_DESYNC_LAYOUT_VER, 0,
         0xbbbb0001u);
    runtime_desync_rx(11, 0x0500007f, 0x5678, msg, sizeof(msg));
    body(msg, 2, (uint16_t)(2900 & 0xffff), EXMBO_DESYNC_KIND_V1, EXMBO_DESYNC_LAYOUT_VER, 0,
         0xbbbb0002u);
    runtime_desync_rx(11, 0x0500007f, 0x5678, msg, sizeof(msg));
    Counts c = counters();
    check(c.mismatched == 2, "two mismatches before the session ends");
    frame(3000, 0); /* flag drops: tail_from = 2900 - 1800 */
    c = counters();
    check(c.mismatched == 1, "the last-30-sample mismatch is not a verdict");
    check(c.tail == 1, "the last-30-sample mismatch is tail_diff");
}

/* R3 N4: a label jump that means the lag exceeded the 8-bit ring is refused, not mislabelled. */
static void test_lag_guard(void) {
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    g_saw_lag = 0;
    frame(120, 1);
    Counts c = counters();
    check(c.tx == 1, "one sample before the lag break");
    for (int64_t i = 500; i <= 540; ++i) frame(i, 1);
    c = counters();
    check(c.tx == 2, "sampling resumes after the re-sync (index 540)");
    check(g_saw_lag, "the lag break is a named refusal");
}

/* R2 round 2: a flapping battle flag must not write a summary per flap. */
static void test_flapping_battle(void) {
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    g_summaries = 0;
    for (int flap = 0; flap < 5; ++flap) {
        frame(1000 + flap * 100, 1);
        frame(1005 + flap * 100, 1);
        frame(1010 + flap * 100, 0); /* flag drops: one summary, then quiet */
    }
    check(g_summaries == 1, "five battle-flag flaps write one summary");
    check(g_last_summary[0] && strstr(g_last_summary, "\"frames\":2") != NULL,
          "the summary is the first flap's");
}

/* R3 D3-C2 / R4 D4-C1: a flap-suppressed session's counters are carried into the next written
 * summary, including tail_diff. `frames` after the base decides whether the mismatch at base is
 * a verdict (long session: outside the last-1800-frame tail) or a tail difference (short one). */
static void flap_session_mismatch(int64_t base, int64_t frames) {
    frame(base, 1);
    runtime_desync_test_add_sample(base, 0xaaaa0001u);
    uint8_t msg[EXMBO_DESYNC_BODY_SIZE];
    body(msg, 1, (uint16_t)(base & 0xffff), EXMBO_DESYNC_KIND_V1, EXMBO_DESYNC_LAYOUT_VER, 0,
         0xbbbb0001u);
    runtime_desync_rx(11, 0x0500007f, 0x5678, msg, sizeof(msg));
    for (int64_t i = base + 1; i <= base + frames; ++i) frame(i, 1);
    frame(base + frames + 1, 0);
}

static void test_flap_counts_carried(void) {
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    g_summaries = 0;
    g_last_summary[0] = 0;
    runtime_desync_test_set_summary_interval(50ull * 1000000ull);
    flap_session_mismatch(1000, 2000);  /* writes summary 1 (mismatch outside the tail) */
    flap_session_mismatch(5000, 2000);  /* in the budget: suppressed, counters stashed */
    flap_session_mismatch(9000, 2000);
    /* R4 D4-C1: this suppressed flap's mismatch is inside its own tail (2 frames), so it is a
     * tail_diff, and the merged summary must carry that too. */
    flap_session_mismatch(13000, 1);
    flap_session_mismatch(17000, 2000);
    check(g_summaries == 1, "the flap chain writes one summary");
    sleep_ms(60);
    flap_session_mismatch(21000, 2000); /* outside the budget: writes summary 2 */
    check(g_summaries == 2, "a later session writes the next summary");
    check(strstr(g_last_summary, "\"frames\":8006") != NULL,
          "the next summary carries the suppressed frames (3 x 2001 + 2 + 2001)");
    check(strstr(g_last_summary, "\"mismatched\":4") != NULL,
          "the next summary carries the suppressed mismatches (3 + 1)");
    check(strstr(g_last_summary, "\"tail_diff\":1") != NULL,
          "the next summary carries the suppressed flap's tail_diff");
}

/* R2 nit 2: one refusal reason must not hide a later, different reason. */
static void test_refusal_reasons(void) {
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    g_refused_rows = 0;
    runtime_desync_test_refuse("image");
    runtime_desync_test_refuse("depot_slot");
    runtime_desync_test_refuse("image");
    check(g_refused_rows == 2, "first of each refusal reason is logged, repeats are not");
}

/* v1 send path: with no room-member roster (relay disabled, matching2 pass not run yet) nothing
 * can be sent. That must be one named refusal row, not a match with zero samples and no reason. */
static void test_no_roster(void) {
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    g_refused_rows = 0;
    runtime_desync_note_no_roster();
    runtime_desync_note_no_roster();
    check(g_refused_rows == 1, "no roster logs one refusal row");
    check(strstr(g_last_fields, "\"reason\":\"roster\"") != NULL,
          "the refusal names the roster");
}

/* v3: two peers with a different input delay (generated serial) at the same consumed frame agree. */
static uint32_t object_digest(uint32_t generated, uint8_t consumed) {
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    const uint64_t impl[4] = {0, (uint64_t)(uintptr_t)&consumed, (uint64_t)(uintptr_t)&generated, 0};
    runtime_desync_check_frame(120, 120, (uintptr_t)impl, 0, 1);
    ExmboDesyncSample s = {0};
    check(runtime_desync_tx_next(&s) && s.frame_lo == 120, "a sample with an input object is sent");
    return s.hash32;
}

static void test_input_delay_not_hashed(void) {
    const uint32_t digest = object_digest(125, 120);
    check(digest == object_digest(126, 120), "a different input delay is not a mismatch");
    check(digest != object_digest(125, 121), "a different consumed frame is one");
}

/* R2 round 2: the title tags the field's stability claim is based on. */
static void test_title_tags(void) {
    check(runtime_desync_test_title_tag("CUSA18683") == 0x47, "title tag CUSA18683 = 0x47");
    check(runtime_desync_test_title_tag("CUSA18758") == 0xc8, "title tag CUSA18758 = 0xc8");
    check(runtime_desync_test_title_tag("CUSA15006") == 0x7b, "title tag CUSA15006 = 0x7b");
}

static int test_forced_mismatch(void) {
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    runtime_desync_test_set_poke(120);

    frame(120, 1);
    ExmboDesyncSample s = {0};
    check(runtime_desync_tx_next(&s) && s.frame_lo == 120, "poke frame sample sent");
    check(s.hash32 == (120u ^ 1u), "poke flips exactly one bit of the sent digest");
    check(!runtime_desync_tx_next(&s), "second copy is not due immediately");
    sleep_ms(45);
    check(runtime_desync_tx_next(&s) && s.frame_lo == 120 && s.hash32 == (120u ^ 1u),
          "second copy repeats the flipped digest");
    check(!runtime_desync_tx_next(&s), "ring drains after the duplicate");

    const int rows_before = g_rows_peer;
    uint8_t msg[EXMBO_DESYNC_BODY_SIZE];
    body(msg, 1, 120, EXMBO_DESYNC_KIND_V1, EXMBO_DESYNC_LAYOUT_VER, 0, 120u ^ 1u);
    runtime_desync_rx(7, 0x0300007f, 0x3456, msg, sizeof(msg));
    Counts c = counters();
    check(c.mismatched == 1, "forced mismatch counts once");
    check(g_rows_peer - rows_before == 1, "forced mismatch writes exactly one row");

    for (int64_t i = 121; i <= 180; ++i) frame(i, 1); /* a real match advances one frame per hook */
    check(runtime_desync_tx_next(&s) && s.frame_lo == 180, "next sample is unflipped");
    check(s.hash32 == 180u, "poke did not repeat");
    body(msg, 2, 180, EXMBO_DESYNC_KIND_V1, EXMBO_DESYNC_LAYOUT_VER, 0, 180u);
    runtime_desync_rx(7, 0x0300007f, 0x3456, msg, sizeof(msg));
    c = counters();
    check(c.matched == 1 && c.mismatched == 1, "the next sample matches again");
    printf("forced-mismatch-ok\n");
    return 0;
}

int main(void) {
    test_normalise();
    test_digest();
    test_linear_keying();
    test_byte_fallback();
    test_session_reset();
    test_receive();
    test_session_grace();
    test_tail_reclassification();
    test_lag_guard();
    test_flapping_battle();
    test_flap_counts_carried();
    test_refusal_reasons();
    test_no_roster();
    test_title_tags();
    test_input_delay_not_hashed();
    test_forced_mismatch();
    if (g_failures) {
        printf("desync-check-test: FAIL (%d)\n", g_failures);
        return 1;
    }
    printf("desync-check-test: PASS\n");
    return 0;
}
