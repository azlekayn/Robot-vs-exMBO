/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Phase 2 input-timing instrumentation (see runtime_rollback_diag.h).
 *
 * The guest calls these functions through its own vtables. Each hook runs on the game thread,
 * timestamps the call, calls the original guest function unchanged, and enqueues a small
 * numeric record. No input block, button value or packet byte is read or logged. */
#define _GNU_SOURCE
#include "runtime_rollback_diag.h"
#include "../gpu/shim/sanctuary_net_diag.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#endif

#ifndef ABI
#define ABI __attribute__((sysv_abi))
#endif

/* Guest image offsets for the EU/US/Asia 1.15 build (verified against the real EU, US and Asia images).
 *
 * The small prefixes pin the hooked entry bytes. The whole-function digests cover every
 * input-object offset the hooks read (+0x08, +0x10, +0x18, +0x1c, +0x800, +0x401c, +0x4024,
 * +0x4028, +0x4030). RD_TICK_REF is the instruction that loads RD_TICK, so hashing it proves
 * the tick address too. .text has no relocations (all 332,177 target data), so these windows
 * are stable at install time. */
enum {
    RD_EXECUTE = 0x381ed0,
    RD_UPDATE = 0x381b40,
    RD_SLOT_A = 0x381a20,
    RD_SLOT_B = 0x381e30,
    RD_EXECUTE_BYTES = 0x150,   /* Execute, including its handlers */
    RD_UPDATE_BYTES = 0x200,    /* Update, including its handlers */
    RD_TICK_REF = 0x19e1c1,     /* loads the counter at RD_TICK */
    RD_TICK_REF_BYTES = 0x20,
    RD_VT_EXECUTE = 0x122df88,
    RD_VT_UPDATE = 0x122de18,
    RD_VT_SLOT_A = 0x122dd60,
    RD_VT_SLOT_B = 0x122df38,
    RD_TICK = 0x24a9b08,
    RD_IMAGE_SIZE = 0x271c5bc,
    RD_MAX_PLAYERS = 8
};

/* Exact SHA-256 values. Bytes are never stored here, only their digest, so the patch stays
 * free of game code while still checking every hooked byte and layout offset exactly. */
typedef struct {
    const char *serial;
    const char *label;
    uint64_t image_size; /* prepared eboot extent; the linked container may be larger */
    uint8_t execute_hash[32];
    uint8_t update_hash[32];
    uint8_t slot_hash[32];
    uint8_t execute_body_hash[32];
    uint8_t update_body_hash[32];
    uint8_t tick_ref_hash[32];
} RdTitleSignature;

static const RdTitleSignature rd_titles[] = {
    /* CUSA18683 (EU 01.15), CUSA18758 (US 01.15) and CUSA15006 (Asia 01.15) were extracted from
     * their own eboots with scripts/prepare.py. Their .text and .rodata are byte-identical, and
     * every window below matches; the layout offsets and RD_TICK reference are therefore
     * verified on all three real images. A different executable still installs no hooks. */
    {"CUSA18683", "EU 01.15", 0x271c5bc,
     {0xbb, 0xa7, 0x6e, 0x42, 0xea, 0x08, 0x96, 0x9f, 0x73, 0x4e, 0x8c, 0x4a,
      0xb5, 0x1d, 0x6c, 0x55, 0x5a, 0xc8, 0x5e, 0xc1, 0x2b, 0x14, 0x85, 0x2d,
      0x79, 0xba, 0xe9, 0xc6, 0x63, 0xc0, 0x24, 0xaf},
     {0xc9, 0xff, 0x79, 0x64, 0xcc, 0xc5, 0x0f, 0xbe, 0x15, 0x99, 0xb7, 0x7b,
      0xc6, 0x23, 0xed, 0x08, 0xf2, 0x7a, 0x23, 0x5b, 0x3a, 0x6b, 0x68, 0x91,
      0xd9, 0x5d, 0x86, 0x3f, 0x05, 0xcd, 0x57, 0x33},
     {0x81, 0x52, 0x01, 0x58, 0x37, 0xf1, 0x2a, 0x64, 0x48, 0x10, 0x07, 0x62,
      0x2f, 0x34, 0xa5, 0x1a, 0xd5, 0x1c, 0xdd, 0xdc, 0x5a, 0x43, 0xb0, 0x6e,
      0x44, 0x65, 0xe0, 0xa8, 0x1f, 0x84, 0x39, 0x38},
     {0x06, 0xef, 0x7a, 0xd0, 0x49, 0x80, 0x2e, 0x17, 0xa3, 0xdc, 0xc3, 0x42,
      0xea, 0xd3, 0x2f, 0xea, 0x80, 0x05, 0x03, 0x10, 0x6b, 0x76, 0x02, 0xe3,
      0x17, 0xc6, 0x75, 0x7d, 0xf3, 0xf3, 0x20, 0xb5},
     {0x3e, 0xd9, 0x03, 0xb5, 0x0f, 0x49, 0x10, 0x37, 0x22, 0x28, 0x3a, 0x6c,
      0x23, 0x12, 0x4a, 0xd4, 0xac, 0x25, 0x40, 0xa5, 0x40, 0x0d, 0x07, 0x55,
      0x9f, 0x30, 0xe6, 0x02, 0x98, 0x38, 0x22, 0xd8},
     {0x26, 0xe5, 0xb9, 0x6c, 0xcb, 0xe5, 0x4c, 0xe0, 0xb7, 0x25, 0xd0, 0x17,
      0xee, 0x23, 0xee, 0xf3, 0xcf, 0x66, 0xe8, 0xbf, 0xc0, 0x88, 0x7d, 0x95,
      0xec, 0x4a, 0xba, 0x1d, 0x61, 0xd4, 0x64, 0xa8}},
    {"CUSA18758", "US 01.15", 0x271c5bc,
     {0xbb, 0xa7, 0x6e, 0x42, 0xea, 0x08, 0x96, 0x9f, 0x73, 0x4e, 0x8c, 0x4a,
      0xb5, 0x1d, 0x6c, 0x55, 0x5a, 0xc8, 0x5e, 0xc1, 0x2b, 0x14, 0x85, 0x2d,
      0x79, 0xba, 0xe9, 0xc6, 0x63, 0xc0, 0x24, 0xaf},
     {0xc9, 0xff, 0x79, 0x64, 0xcc, 0xc5, 0x0f, 0xbe, 0x15, 0x99, 0xb7, 0x7b,
      0xc6, 0x23, 0xed, 0x08, 0xf2, 0x7a, 0x23, 0x5b, 0x3a, 0x6b, 0x68, 0x91,
      0xd9, 0x5d, 0x86, 0x3f, 0x05, 0xcd, 0x57, 0x33},
     {0x81, 0x52, 0x01, 0x58, 0x37, 0xf1, 0x2a, 0x64, 0x48, 0x10, 0x07, 0x62,
      0x2f, 0x34, 0xa5, 0x1a, 0xd5, 0x1c, 0xdd, 0xdc, 0x5a, 0x43, 0xb0, 0x6e,
      0x44, 0x65, 0xe0, 0xa8, 0x1f, 0x84, 0x39, 0x38},
     {0x06, 0xef, 0x7a, 0xd0, 0x49, 0x80, 0x2e, 0x17, 0xa3, 0xdc, 0xc3, 0x42,
      0xea, 0xd3, 0x2f, 0xea, 0x80, 0x05, 0x03, 0x10, 0x6b, 0x76, 0x02, 0xe3,
      0x17, 0xc6, 0x75, 0x7d, 0xf3, 0xf3, 0x20, 0xb5},
     {0x3e, 0xd9, 0x03, 0xb5, 0x0f, 0x49, 0x10, 0x37, 0x22, 0x28, 0x3a, 0x6c,
      0x23, 0x12, 0x4a, 0xd4, 0xac, 0x25, 0x40, 0xa5, 0x40, 0x0d, 0x07, 0x55,
      0x9f, 0x30, 0xe6, 0x02, 0x98, 0x38, 0x22, 0xd8},
     {0x26, 0xe5, 0xb9, 0x6c, 0xcb, 0xe5, 0x4c, 0xe0, 0xb7, 0x25, 0xd0, 0x17,
      0xee, 0x23, 0xee, 0xf3, 0xcf, 0x66, 0xe8, 0xbf, 0xc0, 0x88, 0x7d, 0x95,
      0xec, 0x4a, 0xba, 0x1d, 0x61, 0xd4, 0x64, 0xa8}},
    {"CUSA15006", "Asia 01.15", 0x271c5bc,
     {0xbb, 0xa7, 0x6e, 0x42, 0xea, 0x08, 0x96, 0x9f, 0x73, 0x4e, 0x8c, 0x4a,
      0xb5, 0x1d, 0x6c, 0x55, 0x5a, 0xc8, 0x5e, 0xc1, 0x2b, 0x14, 0x85, 0x2d,
      0x79, 0xba, 0xe9, 0xc6, 0x63, 0xc0, 0x24, 0xaf},
     {0xc9, 0xff, 0x79, 0x64, 0xcc, 0xc5, 0x0f, 0xbe, 0x15, 0x99, 0xb7, 0x7b,
      0xc6, 0x23, 0xed, 0x08, 0xf2, 0x7a, 0x23, 0x5b, 0x3a, 0x6b, 0x68, 0x91,
      0xd9, 0x5d, 0x86, 0x3f, 0x05, 0xcd, 0x57, 0x33},
     {0x81, 0x52, 0x01, 0x58, 0x37, 0xf1, 0x2a, 0x64, 0x48, 0x10, 0x07, 0x62,
      0x2f, 0x34, 0xa5, 0x1a, 0xd5, 0x1c, 0xdd, 0xdc, 0x5a, 0x43, 0xb0, 0x6e,
      0x44, 0x65, 0xe0, 0xa8, 0x1f, 0x84, 0x39, 0x38},
     {0x06, 0xef, 0x7a, 0xd0, 0x49, 0x80, 0x2e, 0x17, 0xa3, 0xdc, 0xc3, 0x42,
      0xea, 0xd3, 0x2f, 0xea, 0x80, 0x05, 0x03, 0x10, 0x6b, 0x76, 0x02, 0xe3,
      0x17, 0xc6, 0x75, 0x7d, 0xf3, 0xf3, 0x20, 0xb5},
     {0x3e, 0xd9, 0x03, 0xb5, 0x0f, 0x49, 0x10, 0x37, 0x22, 0x28, 0x3a, 0x6c,
      0x23, 0x12, 0x4a, 0xd4, 0xac, 0x25, 0x40, 0xa5, 0x40, 0x0d, 0x07, 0x55,
      0x9f, 0x30, 0xe6, 0x02, 0x98, 0x38, 0x22, 0xd8},
     {0x26, 0xe5, 0xb9, 0x6c, 0xcb, 0xe5, 0x4c, 0xe0, 0xb7, 0x25, 0xd0, 0x17,
      0xee, 0x23, 0xee, 0xf3, 0xcf, 0x66, 0xe8, 0xbf, 0xc0, 0x88, 0x7d, 0x95,
      0xec, 0x4a, 0xba, 0x1d, 0x61, 0xd4, 0x64, 0xa8}},
};
#ifdef RD_TESTING
/* Test-only table override; compiled only into the shipped net-diag test object. */
static RdTitleSignature rd_test_title;
static int rd_have_test_title;
#endif

/* ---- SHA-256 (FIPS 180-4), used only for exact byte checks ---- */

static uint32_t rd_ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void rd_sha256_block(uint32_t h[8], const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
        0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
        0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
        0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
        0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
        0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
    }
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rd_ror(w[i - 15], 7) ^ rd_ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rd_ror(w[i - 2], 17) ^ rd_ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t s1 = rd_ror(e, 6) ^ rd_ror(e, 11) ^ rd_ror(e, 25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t t1 = hh + s1 + ch + k[i] + w[i];
        const uint32_t s0 = rd_ror(a, 2) ^ rd_ror(a, 13) ^ rd_ror(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = s0 + maj;
        hh = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
}

static void rd_sha256(const uint8_t *data, size_t size, uint8_t out[32]) {
    uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    size_t done = 0;
    for (; size - done >= 64; done += 64) rd_sha256_block(h, data + done);
    uint8_t tail[128];
    memset(tail, 0, sizeof(tail));
    const size_t rest = size - done;
    memcpy(tail, data + done, rest);
    tail[rest] = 0x80;
    const size_t padded = rest + 1 + 8 <= 64 ? 64 : 128;
    const uint64_t bits = (uint64_t)size * 8;
    for (int i = 0; i < 8; ++i) tail[padded - 1 - i] = (uint8_t)(bits >> (i * 8));
    rd_sha256_block(h, tail);
    if (padded == 128) rd_sha256_block(h, tail + 64);
    for (int i = 0; i < 8; ++i) {
        out[i * 4] = (uint8_t)(h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)h[i];
    }
}

/* ---- guest memory helpers ---- */

static uint64_t rd_load64(const void *p) {
    uint64_t value = 0;
    memcpy(&value, p, sizeof(value));
    return value;
}
static uint32_t rd_load32(const void *p) {
    uint32_t value = 0;
    memcpy(&value, p, sizeof(value));
    return value;
}
static uint8_t rd_load8(const void *p) {
    uint8_t value = 0;
    memcpy(&value, p, sizeof(value));
    return value;
}
static void rd_store64(void *p, uint64_t value) { memcpy(p, &value, sizeof(value)); }

#ifdef _WIN32
static INIT_ONCE rd_qpc_once = INIT_ONCE_STATIC_INIT;
static LARGE_INTEGER rd_qpc_frequency;
static BOOL CALLBACK rd_qpc_init(PINIT_ONCE once, PVOID parameter, PVOID *context) {
    (void)once;
    (void)parameter;
    (void)context;
    if (!QueryPerformanceFrequency(&rd_qpc_frequency)) rd_qpc_frequency.QuadPart = 0;
    return TRUE;
}
#endif

static uint64_t rd_now_ns(void) {
#ifdef _WIN32
    InitOnceExecuteOnce(&rd_qpc_once, rd_qpc_init, NULL, NULL);
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return rd_qpc_frequency.QuadPart > 0
               ? (uint64_t)((double)counter.QuadPart * 1000000000.0 /
                            (double)rd_qpc_frequency.QuadPart)
               : 0;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

static int32_t rd_us_since(uint64_t then, uint64_t now) {
    if (then == 0 || now < then) return -1;
    const uint64_t delta = now - then;
    return delta / 1000u > (uint64_t)INT_MAX ? INT_MAX : (int32_t)(delta / 1000u);
}

/* ---- hook state ---- */

typedef void (ABI *RdExecute)(void *self);
typedef void (ABI *RdUpdate)(void *self, void *a, void *b);
typedef void *(ABI *RdSlot)(void *self, uint32_t player);

static unsigned char *rd_image;
static size_t rd_image_size;
static _Atomic int rd_installed;
static _Atomic int rd_shutdown_registered;

static RdExecute rd_execute_orig;
static RdUpdate rd_update_orig;
static RdSlot rd_slot_a_orig;
static RdSlot rd_slot_b_orig;

static uint64_t rd_orig_vt_execute;
static uint64_t rd_orig_vt_update;
static uint64_t rd_orig_vt_slot_a;
static uint64_t rd_orig_vt_slot_b;

static _Atomic uint64_t rd_pad_ns[RD_MAX_PLAYERS];
static _Atomic int rd_pad_seen[RD_MAX_PLAYERS];

static _Atomic uint64_t rd_gen_ns;
static _Atomic int32_t rd_gen_serial;
static _Atomic int32_t rd_gen_players;
static _Atomic int32_t rd_gen_cost_us;
static _Atomic int rd_have_gen;

static _Atomic uint64_t rd_recv_ns;
static _Atomic int32_t rd_recv_serial;
static _Atomic int32_t rd_recv_players;
static _Atomic int32_t rd_recv_delta;
static _Atomic int rd_have_recv;

/* One dedup slot per local player plus one for an unknown player. Two local players can
 * consume the same serial; keying by serial alone would drop the second player's record. */
enum { RD_DEDUP_SLOTS = RD_MAX_PLAYERS + 1 };
static _Atomic int32_t rd_last_con_serial[RD_DEDUP_SLOTS];
static _Atomic uint64_t rd_last_con_tick[RD_DEDUP_SLOTS];
static _Atomic uint64_t rd_last_con_ns[RD_DEDUP_SLOTS];
static _Atomic int rd_have_last_con[RD_DEDUP_SLOTS];

/* ---- exact signature checks ---- */

static const RdTitleSignature *rd_find_title(const char *serial) {
    if (!serial) return NULL;
#ifdef RD_TESTING
    if (rd_have_test_title && strcmp(serial, rd_test_title.serial) == 0) return &rd_test_title;
#endif
    for (size_t i = 0; i < sizeof(rd_titles) / sizeof(rd_titles[0]); ++i) {
        if (strcmp(serial, rd_titles[i].serial) == 0) return &rd_titles[i];
    }
    return NULL;
}

static int rd_hash_matches(const unsigned char *image, size_t size, uint64_t offset,
                           const uint8_t expected[32], size_t length) {
    if (offset + length > size) return 0;
    uint8_t digest[32];
    rd_sha256(image + offset, length, digest);
    return memcmp(digest, expected, sizeof(digest)) == 0;
}

static int rd_vtable_matches(const unsigned char *image, size_t size, uint64_t vtable,
                             uint64_t expected_function, uint64_t *actual_offset) {
    *actual_offset = 0;
    if (vtable + sizeof(uint64_t) > size) return 0;
    const uint64_t actual = rd_load64(image + vtable);
    const uint64_t expected = (uint64_t)(uintptr_t)image + expected_function;
    if (actual >= (uint64_t)(uintptr_t)image &&
        actual - (uint64_t)(uintptr_t)image < size) {
        *actual_offset = actual - (uint64_t)(uintptr_t)image;
    }
    return actual == expected;
}

static void rd_report(int ok, int hook, int reason, uint64_t entry, uint64_t vtable,
                      uint64_t expected, uint64_t actual, int hooks) {
    SanctuaryNetDiagInputHookEvent event;
    memset(&event, 0, sizeof(event));
    event.ts_ns = rd_now_ns();
    event.entry = entry;
    event.vtable = vtable;
    event.expected = expected;
    event.actual = actual;
    event.hook = hook;
    event.reason = reason;
    event.ok = ok;
    event.hooks = hooks;
    sanctuary_net_diag_input_hook(&event);
}

static void rd_refuse(int hook, int reason, uint64_t entry, uint64_t vtable,
                      uint64_t expected, uint64_t actual) {
    rd_report(0, hook, reason, entry, vtable, expected, actual, 0);
    fprintf(stderr,
            "Input diag: hooks off (%s at entry 0x%llx/vtable 0x%llx; expected 0x%llx, "
            "got 0x%llx)\n",
            reason == SANCTUARY_NET_DIAG_REASON_TITLE ? "title"
            : reason == SANCTUARY_NET_DIAG_REASON_BYTES ? "bytes"
            : reason == SANCTUARY_NET_DIAG_REASON_LAYOUT ? "layout"
                                                         : "vtable",
            (unsigned long long)entry, (unsigned long long)vtable,
            (unsigned long long)expected, (unsigned long long)actual);
}

/* ---- hooks ---- */

static void rd_emit_frame(uint64_t consume_ns, int32_t serial, int32_t player, int32_t impl,
                          int32_t observed_players) {
    if (!atomic_load_explicit(&rd_installed, memory_order_acquire)) return;

    int32_t players = atomic_load(&rd_gen_players);
    if (players < 0) players = atomic_load(&rd_recv_players);
    if (players < 0) players = observed_players;
    /* Menus also sample pads and run input code. The battle flag is now keyed to real match
     * traffic, so it is the menu gate. The old players >= 2 gate was wrong live: the list at
     * self+0x4028 holds the local player set (one on each machine), not the online pair, so
     * it is reported but not used to suppress a real match. */
    if (!sanctuary_net_diag_battle_active()) {
        sanctuary_net_diag_note_hook_gate(1);
        return;
    }
    if (players < 2) sanctuary_net_diag_note_hook_gate(2);

    const uint64_t tick = (rd_image && RD_TICK + sizeof(uint64_t) <= rd_image_size)
                              ? rd_load64(rd_image + RD_TICK)
                              : 0;
    /* Drop only the same-frame duplicate from the two GetKeyBlockSlot implementations. A
     * repeated serial across frames is the stall signal, so the dedup key includes the tick
     * and a short time window; if the tick is unavailable/constant, the window still keeps
     * per-frame repeats. */
    const int dedup = (player >= 0 && player < RD_MAX_PLAYERS) ? player : RD_MAX_PLAYERS;
    const uint64_t last_ns = atomic_load(&rd_last_con_ns[dedup]);
    const int same_tick =
        tick != 0 && atomic_load(&rd_last_con_tick[dedup]) == tick;
    /* With a live tick, a same-tick repeat is the duplicate call from the two slot
     * implementations. With no tick (synthetic image or unreadable counter), a 1 ms window
     * separates the duplicate from a real next-frame repeat. */
    const int same_window = tick == 0 && last_ns != 0 && consume_ns >= last_ns &&
                             consume_ns - last_ns < 1000000ull;
    if (atomic_load(&rd_have_last_con[dedup]) &&
        atomic_load(&rd_last_con_serial[dedup]) == serial &&
        (same_tick || same_window)) {
        return;
    }
    atomic_store(&rd_last_con_serial[dedup], serial);
    atomic_store(&rd_last_con_tick[dedup], tick);
    atomic_store(&rd_last_con_ns[dedup], consume_ns);
    atomic_store(&rd_have_last_con[dedup], 1);

    SanctuaryNetDiagInputFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.ts_ns = consume_ns;
    frame.tick = tick;

    const int have_gen = atomic_load(&rd_have_gen);
    const int have_recv = atomic_load(&rd_have_recv);
    const int32_t gen_serial = have_gen ? atomic_load(&rd_gen_serial) : -1;
    frame.serial_gen = gen_serial;
    frame.serial_recv = have_recv ? atomic_load(&rd_recv_serial) : -1;
    frame.serial_con = serial;
    frame.d_frames = gen_serial >= 0 && serial >= 0
                         ? (int32_t)((gen_serial - serial) & 0xff)
                         : -1;
    frame.players = players;
    frame.impl = impl;
    frame.player = player;
    frame.status = gen_serial >= 0 && have_recv ? 0 : 1;
    frame.gen_us = have_gen ? atomic_load(&rd_gen_cost_us) : -1;
    frame.recv_delta = have_recv ? atomic_load(&rd_recv_delta) : -1;

    const int pad_player = player >= 0 && player < RD_MAX_PLAYERS ? player : 0;
    if (have_gen && atomic_load(&rd_pad_seen[pad_player])) {
        frame.pad_us = rd_us_since(atomic_load(&rd_pad_ns[pad_player]),
                                   atomic_load(&rd_gen_ns));
    } else {
        frame.pad_us = -1;
    }

    uint64_t send_ns = 0, recv_ns = 0;
    if (sanctuary_net_diag_input_ages(&send_ns, &recv_ns, NULL, NULL)) {
        frame.send_age_us = rd_us_since(send_ns, consume_ns);
        frame.recv_age_us = rd_us_since(recv_ns, consume_ns);
    } else {
        frame.send_age_us = -1;
        frame.recv_age_us = -1;
    }
    frame.consume_us = have_recv ? rd_us_since(atomic_load(&rd_recv_ns), consume_ns) : -1;
    if (sanctuary_net_diag_battle_active()) {
        frame.recv_stall =
            (!have_recv || (frame.recv_age_us >= 0 && frame.recv_age_us > 50000)) ? 1 : 0;
    } else {
        frame.recv_stall = -1;
    }

    sanctuary_net_diag_input_frame(&frame);
}

static ABI void rd_execute_hook(void *self) {
    const uint64_t started = rd_now_ns();
    rd_execute_orig(self);
    const uint64_t finished = rd_now_ns();
    if (!atomic_load_explicit(&rd_installed, memory_order_acquire)) return;

    int32_t serial = -1;
    int32_t players = -1;
    if (self) {
        const uint64_t serial_pointer = rd_load64((const char *)self + 0x10);
        if (serial_pointer) {
            serial = (int32_t)rd_load32((const void *)(uintptr_t)serial_pointer);
        }
        const uint64_t begin = rd_load64((const char *)self + 0x4028);
        const uint64_t end = rd_load64((const char *)self + 0x4030);
        if (end >= begin && (end - begin) % 4 == 0 && (end - begin) / 4 <= RD_MAX_PLAYERS) {
            players = (int32_t)((end - begin) / 4);
        }
    }
    sanctuary_net_diag_note_hook_call(0, players, -1);
    atomic_store(&rd_gen_ns, started);
    atomic_store(&rd_gen_serial, serial);
    atomic_store(&rd_gen_players, players);
    const uint64_t cost = finished - started;
    atomic_store(&rd_gen_cost_us,
                 cost / 1000u > (uint64_t)INT_MAX ? INT_MAX : (int32_t)(cost / 1000u));
    atomic_store(&rd_have_gen, 1);
}

static ABI void rd_update_hook(void *self, void *a, void *b) {
    const uint64_t started = rd_now_ns();
    const uint64_t destination_before =
        self ? rd_load64((const char *)self + 0x10) : 0;
    uint32_t before = 0;
    if (destination_before) {
        before = rd_load32((const void *)(uintptr_t)destination_before + 0x4024);
    }
    rd_update_orig(self, a, b);
    if (!atomic_load_explicit(&rd_installed, memory_order_acquire)) return;

    /* Re-read the pointer from self: the original may replace (and free) the old destination.
     * Reading through destination_before here would be a use-after-free. If the pointer moved,
     * the before/after delta is not meaningful and is reported as unknown. */
    const uint64_t destination_after =
        self ? rd_load64((const char *)self + 0x10) : 0;
    int32_t players = -1;
    uint32_t after = 0;
    int32_t delta = -1;
    if (destination_after) {
        after = rd_load32((const void *)(uintptr_t)destination_after + 0x4024);
        if (destination_after == destination_before) {
            delta = (int32_t)(after - before);
        }
        const uint64_t begin = rd_load64((const void *)(uintptr_t)destination_after + 0x4028);
        const uint64_t end = rd_load64((const void *)(uintptr_t)destination_after + 0x4030);
        if (end >= begin && (end - begin) % 4 == 0 && (end - begin) / 4 <= RD_MAX_PLAYERS) {
            players = (int32_t)((end - begin) / 4);
        }
    }
    sanctuary_net_diag_note_hook_call(1, players, -1);
    atomic_store(&rd_recv_ns, started);
    atomic_store(&rd_recv_serial, (int32_t)after);
    atomic_store(&rd_recv_players, players);
    atomic_store(&rd_recv_delta, delta);
    atomic_store(&rd_have_recv, 1);
}

static ABI void *rd_slot_hook(void *self, uint32_t player, int impl, RdSlot original) {
    const uint64_t started = rd_now_ns();
    int32_t serial = -1;
    int32_t players = -1;
    if (self) {
        /* GetKeyBlockSlot: [self+0x08] is the input object, [input+0x08] the consumed cursor.
         * Do not read input+0x4028 here: that is past this object's allocation. The player
         * list lives on the other input object and is already sampled by Execute/Update. */
        const uint64_t input = rd_load64((const char *)self + 0x08);
        if (input) {
            const uint64_t cursor = rd_load64((const void *)(uintptr_t)input + 0x08);
            if (cursor) serial = (int32_t)rd_load8((const void *)(uintptr_t)cursor);
        }
    }
    sanctuary_net_diag_note_hook_call(impl == 0 ? 2 : 3, players, (int32_t)player);
    void *result = original(self, player);
    rd_emit_frame(started, serial, (int32_t)player, impl, players);
    return result;
}

static ABI void *rd_slot_a_hook(void *self, uint32_t player) {
    return rd_slot_hook(self, player, 0, rd_slot_a_orig);
}

static ABI void *rd_slot_b_hook(void *self, uint32_t player) {
    return rd_slot_hook(self, player, 1, rd_slot_b_orig);
}

/* ---- install / restore ---- */

static size_t rd_page_size(void) {
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize ? (size_t)info.dwPageSize : 4096;
#else
    const long page = sysconf(_SC_PAGESIZE);
    return page > 0 ? (size_t)page : 4096;
#endif
}

#ifndef _WIN32
/* Reads the current protection of the mapping that contains address. Falls back to RW if
 * /proc/self/maps is unavailable. */
static int rd_page_protection(uintptr_t address) {
    FILE *maps = fopen("/proc/self/maps", "re");
    if (!maps) return PROT_READ | PROT_WRITE;
    int prot = PROT_READ | PROT_WRITE;
    char line[512];
    while (fgets(line, sizeof(line), maps)) {
        unsigned long long start = 0, end = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &start, &end, perms) == 3 && address >= start &&
            address < end) {
            prot = 0;
            if (perms[0] == 'r') prot |= PROT_READ;
            if (perms[1] == 'w') prot |= PROT_WRITE;
            if (perms[2] == 'x') prot |= PROT_EXEC;
            break;
        }
    }
    fclose(maps);
    return prot;
}
#endif

static void rd_write_qword(void *address, uint64_t value) {
    const size_t page = rd_page_size();
    const uintptr_t base = (uintptr_t)address & ~(uintptr_t)(page - 1);
#ifdef _WIN32
    DWORD old = 0;
    if (!VirtualProtect((void *)base, page, PAGE_READWRITE, &old)) return;
    rd_store64(address, value);
    VirtualProtect((void *)base, page, old, &old);
#else
    const int original = rd_page_protection(base);
    /* Drop PROT_EXEC while writing to stay within W^X on hardened hosts. */
    const int writable = (original & ~PROT_EXEC) | PROT_READ | PROT_WRITE;
    if (mprotect((void *)base, page, writable) != 0) return;
    rd_store64(address, value);
    mprotect((void *)base, page, original);
#endif
}

void runtime_rollback_diag_pad_sample(int player, int connected) {
    if (!atomic_load_explicit(&rd_installed, memory_order_relaxed)) return;
    if (player < 0 || player >= RD_MAX_PLAYERS) return;
    (void)connected; /* a keyboard or gamepad sample both establish the sample time */
    atomic_store(&rd_pad_ns[player], rd_now_ns());
    atomic_store(&rd_pad_seen[player], 1);
}

int runtime_rollback_diag_install(unsigned char *image, size_t size, const char *serial) {
    if (!image || !size || !sanctuary_net_diag_enabled()) return 0;
    if (atomic_load(&rd_installed)) return 1;

    const RdTitleSignature *title = rd_find_title(serial);
    if (!title) {
        rd_refuse(SANCTUARY_NET_DIAG_HOOK_TITLE, SANCTUARY_NET_DIAG_REASON_TITLE, 0, 0, 0, 0);
        return 0;
    }
    /* `image_size` is the prepared eboot's loadable extent (max PT_LOAD vaddr+memsz). The
     * portable launcher runs the probe on out/boot-linked.bin, a G3PROBE5/6 container that
     * embeds those same segments at the same virtual addresses and appends the libc/system
     * modules after it. Its header `size` (what probe.c passes here) is therefore a superset
     * of the executable extent. Requiring at least the eboot extent keeps every byte,
     * whole-function, RD_TICK and vtable check below exact; a truncated or different layout
     * still fails those checks. */
    if (size < title->image_size) {
        rd_refuse(SANCTUARY_NET_DIAG_HOOK_LAYOUT, SANCTUARY_NET_DIAG_REASON_LAYOUT, 0, 0,
                  title->image_size, size);
        return 0;
    }

    uint64_t actual = 0;
    if (!rd_hash_matches(image, size, RD_EXECUTE, title->execute_hash, 64)) {
        rd_refuse(SANCTUARY_NET_DIAG_HOOK_EXECUTE, SANCTUARY_NET_DIAG_REASON_BYTES, RD_EXECUTE,
                  0, RD_EXECUTE, 0);
        return 0;
    }
    if (!rd_hash_matches(image, size, RD_UPDATE, title->update_hash, 64)) {
        rd_refuse(SANCTUARY_NET_DIAG_HOOK_UPDATE, SANCTUARY_NET_DIAG_REASON_BYTES, RD_UPDATE, 0,
                  RD_UPDATE, 0);
        return 0;
    }
    if (!rd_hash_matches(image, size, RD_SLOT_A, title->slot_hash, 32)) {
        rd_refuse(SANCTUARY_NET_DIAG_HOOK_SLOT_A, SANCTUARY_NET_DIAG_REASON_BYTES, RD_SLOT_A, 0,
                  RD_SLOT_A, 0);
        return 0;
    }
    if (!rd_hash_matches(image, size, RD_SLOT_B, title->slot_hash, 32)) {
        rd_refuse(SANCTUARY_NET_DIAG_HOOK_SLOT_B, SANCTUARY_NET_DIAG_REASON_BYTES, RD_SLOT_B, 0,
                  RD_SLOT_B, 0);
        return 0;
    }

    /* Whole-function and layout windows: the object offsets and RD_TICK reference are part of
     * these bytes, so a build with a different layout cannot install even if the entry prefixes
     * happen to match. */
    if (!rd_hash_matches(image, size, RD_EXECUTE, title->execute_body_hash, RD_EXECUTE_BYTES)) {
        rd_refuse(SANCTUARY_NET_DIAG_HOOK_LAYOUT, SANCTUARY_NET_DIAG_REASON_LAYOUT, RD_EXECUTE, 0,
                  0, 0);
        return 0;
    }
    if (!rd_hash_matches(image, size, RD_UPDATE, title->update_body_hash, RD_UPDATE_BYTES)) {
        rd_refuse(SANCTUARY_NET_DIAG_HOOK_LAYOUT, SANCTUARY_NET_DIAG_REASON_LAYOUT, RD_UPDATE, 0,
                  0, 0);
        return 0;
    }
    if (!rd_hash_matches(image, size, RD_TICK_REF, title->tick_ref_hash, RD_TICK_REF_BYTES)) {
        rd_refuse(SANCTUARY_NET_DIAG_HOOK_LAYOUT, SANCTUARY_NET_DIAG_REASON_LAYOUT, RD_TICK_REF, 0,
                  0, 0);
        return 0;
    }

    if (!rd_vtable_matches(image, size, RD_VT_EXECUTE, RD_EXECUTE, &actual)) {
        rd_refuse(SANCTUARY_NET_DIAG_HOOK_EXECUTE, SANCTUARY_NET_DIAG_REASON_VTABLE,
                  RD_EXECUTE, RD_VT_EXECUTE, RD_EXECUTE, actual);
        return 0;
    }
    if (!rd_vtable_matches(image, size, RD_VT_UPDATE, RD_UPDATE, &actual)) {
        rd_refuse(SANCTUARY_NET_DIAG_HOOK_UPDATE, SANCTUARY_NET_DIAG_REASON_VTABLE, RD_UPDATE,
                  RD_VT_UPDATE, RD_UPDATE, actual);
        return 0;
    }
    if (!rd_vtable_matches(image, size, RD_VT_SLOT_A, RD_SLOT_A, &actual)) {
        rd_refuse(SANCTUARY_NET_DIAG_HOOK_SLOT_A, SANCTUARY_NET_DIAG_REASON_VTABLE, RD_SLOT_A,
                  RD_VT_SLOT_A, RD_SLOT_A, actual);
        return 0;
    }
    if (!rd_vtable_matches(image, size, RD_VT_SLOT_B, RD_SLOT_B, &actual)) {
        rd_refuse(SANCTUARY_NET_DIAG_HOOK_SLOT_B, SANCTUARY_NET_DIAG_REASON_VTABLE, RD_SLOT_B,
                  RD_VT_SLOT_B, RD_SLOT_B, actual);
        return 0;
    }

    rd_image = image;
    rd_image_size = size;
    rd_execute_orig = (RdExecute)(void *)(image + RD_EXECUTE);
    rd_update_orig = (RdUpdate)(void *)(image + RD_UPDATE);
    rd_slot_a_orig = (RdSlot)(void *)(image + RD_SLOT_A);
    rd_slot_b_orig = (RdSlot)(void *)(image + RD_SLOT_B);

    rd_orig_vt_execute = rd_load64(image + RD_VT_EXECUTE);
    rd_orig_vt_update = rd_load64(image + RD_VT_UPDATE);
    rd_orig_vt_slot_a = rd_load64(image + RD_VT_SLOT_A);
    rd_orig_vt_slot_b = rd_load64(image + RD_VT_SLOT_B);

    rd_store64(image + RD_VT_EXECUTE, (uint64_t)(uintptr_t)&rd_execute_hook);
    rd_store64(image + RD_VT_UPDATE, (uint64_t)(uintptr_t)&rd_update_hook);
    rd_store64(image + RD_VT_SLOT_A, (uint64_t)(uintptr_t)&rd_slot_a_hook);
    rd_store64(image + RD_VT_SLOT_B, (uint64_t)(uintptr_t)&rd_slot_b_hook);

    for (int i = 0; i < RD_MAX_PLAYERS; ++i) atomic_store(&rd_pad_seen[i], 0);
    atomic_store(&rd_gen_players, -1);
    atomic_store(&rd_recv_players, -1);
    atomic_store(&rd_have_gen, 0);
    atomic_store(&rd_have_recv, 0);
    for (int i = 0; i < RD_DEDUP_SLOTS; ++i) {
        atomic_store(&rd_have_last_con[i], 0);
        atomic_store(&rd_last_con_tick[i], 0);
        atomic_store(&rd_last_con_ns[i], 0);
    }
    atomic_store_explicit(&rd_installed, 1, memory_order_release);

    if (!atomic_exchange(&rd_shutdown_registered, 1)) atexit(runtime_rollback_diag_shutdown);

    rd_report(1, SANCTUARY_NET_DIAG_HOOK_INSTALL, SANCTUARY_NET_DIAG_REASON_NONE, 0, 0, 0, 0, 4);
    printf("Input diag: hooks installed (%s, 4 vtable sites)\n", title->label);
    return 1;
}

void runtime_rollback_diag_shutdown(void) {
    if (!atomic_exchange_explicit(&rd_installed, 0, memory_order_acq_rel)) return;
    if (rd_image) {
        rd_write_qword(rd_image + RD_VT_EXECUTE, rd_orig_vt_execute);
        rd_write_qword(rd_image + RD_VT_UPDATE, rd_orig_vt_update);
        rd_write_qword(rd_image + RD_VT_SLOT_A, rd_orig_vt_slot_a);
        rd_write_qword(rd_image + RD_VT_SLOT_B, rd_orig_vt_slot_b);
    }
}

#ifdef RD_TESTING
/* Shipped-test support. Only the test object is compiled with RD_TESTING, so the production
 * binary has no way to inject a title or digest. */
void runtime_rollback_diag_test_sha256(const void *data, size_t size, uint8_t out[32]) {
    rd_sha256((const uint8_t *)data, size, out);
}

void runtime_rollback_diag_test_add_title(
    const char *serial, const char *label, uint64_t image_size,
    const uint8_t execute_hash[32], const uint8_t update_hash[32],
    const uint8_t slot_hash[32], const uint8_t execute_body_hash[32],
    const uint8_t update_body_hash[32], const uint8_t tick_ref_hash[32]) {
    memset(&rd_test_title, 0, sizeof(rd_test_title));
    rd_test_title.serial = serial;
    rd_test_title.label = label;
    rd_test_title.image_size = image_size;
    memcpy(rd_test_title.execute_hash, execute_hash, sizeof(rd_test_title.execute_hash));
    memcpy(rd_test_title.update_hash, update_hash, sizeof(rd_test_title.update_hash));
    memcpy(rd_test_title.slot_hash, slot_hash, sizeof(rd_test_title.slot_hash));
    memcpy(rd_test_title.execute_body_hash, execute_body_hash,
           sizeof(rd_test_title.execute_body_hash));
    memcpy(rd_test_title.update_body_hash, update_body_hash,
           sizeof(rd_test_title.update_body_hash));
    memcpy(rd_test_title.tick_ref_hash, tick_ref_hash, sizeof(rd_test_title.tick_ref_hash));
    rd_have_test_title = 1;
}
#endif
