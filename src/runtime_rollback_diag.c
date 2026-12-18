/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Phase 2 input-timing instrumentation (see runtime_rollback_diag.h).
 *
 * The guest calls these functions through its own vtables. Each hook runs on the game thread,
 * timestamps the call, calls the original guest function unchanged, and enqueues a small
 * numeric record. No input block, button value or packet byte is read or logged. */
#define _GNU_SOURCE
#include "runtime_rollback_diag.h"
#include "runtime_smart_delay.h"
#include "runtime_desync_check.h"
#include "../gpu/shim/sanctuary_net_diag.h"

/* runtime_net_online.c: the transport's advisory pre-battle class, 0 when unavailable. Weak so
 * the standalone diag fixture (which does not link the online module layer) still builds; on
 * Windows the product always links it. */
#if defined(__GNUC__) && !defined(_WIN32)
extern int runtime_net_online_suggested_frames(void) __attribute__((weak));
#define RD_HAVE_CLASS_GETTER (runtime_net_online_suggested_frames != 0)
#else
extern int runtime_net_online_suggested_frames(void);
#define RD_HAVE_CLASS_GETTER 1
#endif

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
    /* The receive adapter calls Update *directly* (text 0x3804af -> 0x381b40).  Patching only
     * the vtable slot never fires on that path (s18-s27 hook_calls: update=0), so the call site
     * is redirected to a stub in the probe's hook page instead. */
    RD_UPDATE_SITE = 0x3804af,
    /* The rollback oracle's light battle state: CReplayManager slot, the battle-flow object and
     * the CBattleApp it points to.  1.15 offsets, identical on the EU/US images. */
    RD_MANAGER = 0x1e4cfc0,
    RD_FLOW = 0x1e4d1f8,
    RD_FLOW_APP = 0x132b0,
    RD_MANAGER_BYTES = 0x920,
    RD_FLOW_BYTES = 0x13400,
    RD_APP_BYTES = 0x40000,
    RD_APP_DEAD_LO = 0x135c,     /* never written by the CBattleApp constructor */
    RD_APP_DEAD_HI = 0x1388,
    RD_PHYS_PTR_MIN = 0x01000000,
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
/* Guest user ranges are wider than int; keep them out of the enum so its type stays int. */
#define RD_USER_MIN UINT64_C(0x1000000000)
#define RD_USER_MAX UINT64_C(0xfc00000000)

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

/* The desync check samples the input objects at their consumed serial. The objects are the ones
 * the slot hooks actually see (GetKeyBlockSlot's `self+0x08`), recorded in slot order (A local,
 * B remote), because the Update hook never fires in a real online match (measured `update: 0`,
 * R3 N1). A slot hook records its object before it emits, so a real sample always has one; with
 * none the check refuses (`input_none`) rather than hashing the wrong object. */
static _Atomic uintptr_t rd_impl_slot[2];
#ifdef RD_TESTING
static _Atomic uint32_t rd_state_samples;
#endif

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

/* 0083: the direct Update call site is patched after the ISA rewrite, into a stub the probe
 * reserved in its executable hook page.  The vtable hook above stays as a fallback. */
static int rd_site_patched;

/* State-hash sampling cadence: serial % interval == 0.  0 disables.  The light oracle hash is
 * ~335 KiB of battle objects; at the default 30 it costs ~1/30 of one hash per frame. */
static _Atomic uint32_t rd_state_every;
static _Atomic int32_t rd_last_hash_serial;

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
    /* The desync check is built on the same title/byte/layout/vtable proof: if the hooks are
     * refused, no sample is taken and one desync/refused record names why. */
    runtime_desync_check_refuse(reason == SANCTUARY_NET_DIAG_REASON_TITLE ? "title"
                                : reason == SANCTUARY_NET_DIAG_REASON_BYTES ? "bytes"
                                : reason == SANCTUARY_NET_DIAG_REASON_LAYOUT ? "layout"
                                                                            : "vtable");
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

/* 0039-style pointer-normalised object hash, ported from the rollback oracle's light state:
 * words that carry a direct-pool offset or a guest heap address are layout, not state, so they
 * hash as zero and two peers that placed the same objects at different addresses agree. */
extern int runtime_memory_is_mapped(uintptr_t address, uint64_t size)
    __attribute__((weak));
#ifdef RD_TESTING
static int (*rd_test_mapped)(uintptr_t, uint64_t);
#endif

static int rd_mapped(uintptr_t address, uint64_t size) {
#ifdef RD_TESTING
    if (rd_test_mapped) return rd_test_mapped(address, size);
#endif
    return runtime_memory_is_mapped ? runtime_memory_is_mapped(address, size) : 0;
}

/* Same direct-pool window as the rollback oracle (runtime_replay_hash.c): the low 16 MiB stays
 * out so ordinary counters are not normalised. */
static uint64_t rd_pool_size(void) {
    static uint64_t size;
    if (!size) {
        const char *env = getenv("EXMBO_DMEM_MB");
        uint64_t mb = env ? strtoull(env, NULL, 10) : 0;
        if (mb < 5056 || mb > 16384) mb = 5056;
        size = mb << 20;
    }
    return size;
}

static int rd_layout_word(uint64_t w) {
    if (!w) return 0;
    if (w >= RD_PHYS_PTR_MIN && w < rd_pool_size()) return 1;
    return w >= RD_USER_MIN && w < RD_USER_MAX;
}

static uint64_t rd_mix(uint64_t h, uint64_t w) {
    h ^= w;
    h *= UINT64_C(0x9e3779b185ebca87);
    h ^= h >> 29;
    return h;
}

/* Fault-safe guest read.  runtime_host_read_some uses process_vm_readv on ourselves (the
 * kernel checks read permission), with the pipe fallback; a page the guest mprotect(0)ed or
 * unmapped fails instead of faulting the battle thread. */
extern int64_t runtime_host_read_some(uintptr_t address, void *dst, uint64_t size)
    __attribute__((weak));
#ifdef RD_TESTING
static int64_t (*rd_test_read)(uintptr_t, void *, uint64_t);
#endif

static int rd_read(uintptr_t address, void *dst, size_t size) {
#ifdef RD_TESTING
    if (rd_test_read) return rd_test_read(address, dst, (uint64_t)size) == (int64_t)size;
#endif
    if (runtime_host_read_some)
        return runtime_host_read_some(address, dst, (uint64_t)size) == (int64_t)size;
#ifdef RD_TESTING
    /* The standalone fixture does not link runtime_memory.c; its buffers are host memory. */
    memcpy(dst, (const void *)address, size);
    return 1;
#else
    return 0;
#endif
}

/* Hash [address,address+size) through the fault-safe reader.  Chunks stay <= 4096 bytes so
 * runtime_host_read_some's pipe fallback (used when process_vm_readv is denied) still applies;
 * every size passed here is a multiple of 8, so a chunk never splits a word. */
static int rd_hash_object(uint64_t *out, uintptr_t address, size_t size,
                          uint64_t dead_lo, uint64_t dead_hi) {
    const int has_dead = dead_hi > dead_lo;
    unsigned char buf[4096];
    uint64_t h = *out;
    if (!h) h = UINT64_C(0xcbf29ce484222325);
    for (size_t base = 0; base < size; base += sizeof(buf)) {
        const size_t n = size - base < sizeof(buf) ? size - base : sizeof(buf);
        if (!rd_read(address + base, buf, n)) return 0;
        size_t i = 0;
        for (; i + 8 <= n; i += 8) {
            const uint64_t off = base + i;
            if (has_dead && off + 8 > dead_lo && off < dead_hi) continue;
            uint64_t w;
            memcpy(&w, buf + i, sizeof(w));
            if (rd_layout_word(w)) w = 0;
            h = rd_mix(h, w);
        }
        for (; i < n; ++i) {
            const uint64_t off = base + i;
            if (has_dead && off >= dead_lo && off < dead_hi) continue;
            h = rd_mix(h, buf[i]);
        }
    }
    *out = h;
    return 1;
}

/* -1 when the objects are not mapped (menu/teardown); a 32-bit fingerprint otherwise. */
static int64_t rd_state_hash(void) {
    if (!rd_image || rd_image_size < RD_IMAGE_SIZE) return -1;
    uint64_t h = 0;
    int hashed = 0;
    uintptr_t manager = 0;
    if (RD_MANAGER + sizeof(manager) <= rd_image_size) {
        /* The slots live in the image, but read them through the same checked path. */
        if (!rd_read((uintptr_t)rd_image + RD_MANAGER, &manager, sizeof(manager))) return -1;
        if (manager && rd_mapped(manager, RD_MANAGER_BYTES)) {
            if (!rd_hash_object(&h, manager, RD_MANAGER_BYTES, 0, 0)) return -1;
            hashed = 1;
        }
    }
    uintptr_t flow = 0, app = 0;
    if (RD_FLOW + sizeof(flow) <= rd_image_size) {
        if (!rd_read((uintptr_t)rd_image + RD_FLOW, &flow, sizeof(flow))) return -1;
    }
    if (flow && rd_mapped(flow + RD_FLOW_APP, sizeof(app))) {
        /* The pointer lives in guest memory: read it through the same fault-safe path. */
        if (!rd_read(flow + RD_FLOW_APP, &app, sizeof(app))) return -1;
    }
    if (flow && rd_mapped(flow, RD_FLOW_BYTES)) {
        if (!rd_hash_object(&h, flow, RD_FLOW_BYTES, 0, 0)) return -1;
        hashed = 1;
    }
    if (app && rd_mapped(app, RD_APP_BYTES)) {
        if (!rd_hash_object(&h, app, RD_APP_BYTES, RD_APP_DEAD_LO, RD_APP_DEAD_HI)) return -1;
        hashed = 1;
    }
    return hashed ? (int64_t)(uint32_t)(h ^ (h >> 32)) : -1;
}

/* ---- hooks ---- */

/* Absolute consumed serial: serial_gen is the linear generated serial and the cursor byte is
 * its ring slot, so `gen - ((gen - cursor) & 0xff)` is the shared linear consumed frame (the
 * same value cross-test compare-hash.py derives). Valid only while the true lag is < 256 frames;
 * runtime_desync_check_frame refuses a label jump that means it is not (R3 N4). */
static int32_t rd_con_linear(int32_t gen_serial, int32_t serial) {
    return gen_serial >= 0 && serial >= 0
               ? gen_serial - (int32_t)(((uint32_t)gen_serial - (uint32_t)serial) & 0xffu)
               : -1;
}

static void rd_emit_frame(uint64_t consume_ns, int32_t serial, int32_t player, int32_t impl,
                          int32_t observed_players, int32_t slot_mask) {
    if (!atomic_load_explicit(&rd_installed, memory_order_acquire)) return;

    int32_t players = atomic_load(&rd_gen_players);
    if (players < 0) players = atomic_load(&rd_recv_players);
    if (players < 0) players = observed_players;
    /* Menus also sample pads and run input code. The battle flag is now keyed to real match
     * traffic, so it is the menu gate. The old players >= 2 gate was wrong live: the list at
     * self+0x4028 holds the local player set (one on each machine), not the online pair, so
     * it is reported but not used to suppress a real match. */
    /* The generate/receive serials are read before the battle gate: the linear consumed
     * serial (R3 C1) needs serial_gen even on the frame that closes a session. */
    const int have_gen = atomic_load(&rd_have_gen);
    const int have_recv = atomic_load(&rd_have_recv);
    const int32_t gen_serial = have_gen ? atomic_load(&rd_gen_serial) : -1;
    const int battle = sanctuary_net_diag_battle_active();
    const int32_t con_linear = rd_con_linear(gen_serial, serial);
    const uintptr_t impl_a = atomic_load(&rd_impl_slot[0]);
    const uintptr_t impl_b = atomic_load(&rd_impl_slot[1]);
    if (!battle) {
        /* Closes a desync-check battle session (one summary record) and never samples. */
        runtime_desync_check_frame(con_linear, serial, impl_a, impl_b, 0);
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

    /* Log-only desync check: one sample per 60 consumed frames, keyed on the linear consumed
     * serial (not the 8-bit ring cursor and not our own counter). The module ignores a frame
     * that is not a new maximum, so a held frame never yields a duplicate label. */
    runtime_desync_check_frame(con_linear, serial, impl_a, impl_b, 1);

    SanctuaryNetDiagInputFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.ts_ns = consume_ns;
    frame.tick = tick;

    frame.serial_gen = gen_serial;
    frame.serial_recv = have_recv ? atomic_load(&rd_recv_serial) : -1;
    frame.serial_con = serial;
    frame.d_frames = gen_serial >= 0 && serial >= 0
                         ? (int32_t)((gen_serial - serial) & 0xff)
                         : -1;
    frame.players = players;
    frame.impl = impl;
    frame.player = player;
    /* 0083: no receive hook means the receive leg is unknown, not a partial sample and not a
     * stall.  A missing generate leg is a real partial row. */
    frame.status = have_recv ? (gen_serial >= 0 ? 0 : 1) : -1;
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
        frame.recv_stall = !have_recv
                               ? -1
                               : (frame.recv_age_us >= 0
                                      ? (frame.recv_age_us > 50000 ? 1 : 0)
                                      : -1);
    } else {
        frame.recv_stall = -1;
    }
    frame.slot_mask = slot_mask;
    frame.state_hash = -1;
    /* Keyed on the linear consumed serial (`serial_gen - d_frames`), the only index both peers
     * provably share (design F4/F11b). The old label was serial_gen (each peer's own counter)
     * and the cursor byte repeats every 256 frames, so neither can be the cadence. A held frame
     * repeats the label, so the last-serial check keeps one row. */
    const uint32_t state_every = atomic_load_explicit(&rd_state_every, memory_order_relaxed);
    if (state_every && con_linear >= 0 && (uint32_t)con_linear % state_every == 0 &&
        (int32_t)atomic_load_explicit(&rd_last_hash_serial, memory_order_relaxed) != con_linear) {
        atomic_store_explicit(&rd_last_hash_serial, con_linear, memory_order_relaxed);
        frame.state_hash = rd_state_hash();
#ifdef RD_TESTING
        atomic_fetch_add_explicit(&rd_state_samples, 1, memory_order_relaxed);
#endif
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
    /* Connection-aware delay: after the pack (serial is the new one), before the frame gate's
     * readiness test, on the game thread. No-op unless EXMBO_SMART_DELAY is auto/on. */
    if (serial >= 0 && exmbo_smart_delay_enabled()) {
        const int battle = sanctuary_net_diag_battle_active();
        /* The class is fetched once, at the first live frame of a battle, from the transport's
         * own RTT/lateness/loss probe; before that the controller is inert by construction. */
        if (battle && exmbo_smart_delay_class_pending()) {
            if (RD_HAVE_CLASS_GETTER) {
                const int frames = runtime_net_online_suggested_frames();
                if (frames > 0) {
                    exmbo_smart_delay_set_start_frames(frames);
                } else if (frames < 0) {
                    /* The transport refused by name (no peers, samples, relay, stale). */
                    exmbo_smart_delay_note_class_reason(-frames);
                }
            } else {
                exmbo_smart_delay_note_class_reason(6 /* no online module */);
            }
        }
        uint64_t recv_ns = 0;
        uint64_t rx_packets = 0;
        (void)sanctuary_net_diag_input_ages(NULL, &recv_ns, NULL, &rx_packets);
        exmbo_smart_delay_frame((uintptr_t)self, (uint32_t)serial, finished, recv_ns, rx_packets,
                                battle);
    }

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
    /* Update's self is not an input object for this check (see rd_impl_slot). */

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
    /* 0083: which input-ring slots the game had not filled (all-0xff) for the serial being
     * consumed.  The ring is input + player*0x800 + 0x1c + serial*8; the slot hook's object
     * ends at +0x4028, so slots 0..3 are inside the allocation. */
    int32_t slot_mask = -1;
    if (self && serial >= 0) {
        const uint64_t input = rd_load64((const char *)self + 0x08);
        if (input) {
            uint32_t mask = 0;
            for (int p = 0; p < 4; ++p) {
                const uintptr_t at = (uintptr_t)input + (uintptr_t)p * 0x800u + 0x1c +
                                     (uintptr_t)(serial & 0xff) * 8;
                uint64_t w = 0;
                memcpy(&w, (const void *)at, sizeof(w));
                if (w == UINT64_MAX) mask |= 1u << p;
            }
            slot_mask = (int32_t)mask;
        }
    }
    /* Record the object the game itself consumes through this slot hook (R3 N1). */
    if (self) {
        const uint64_t input = rd_load64((const char *)self + 0x08);
        if (input) atomic_store(&rd_impl_slot[impl == 0 ? 0 : 1], (uintptr_t)input);
    }
    sanctuary_net_diag_note_hook_call(impl == 0 ? 2 : 3, players, (int32_t)player);
    void *result = original(self, player);
    rd_emit_frame(started, serial, (int32_t)player, impl, players, slot_mask);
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

#ifdef _WIN32
/* Restore after a temporary write; never leave an executable page non-executable. */
static int rd_restore_win(uintptr_t base, size_t page, DWORD original) {
    DWORD old = 0;
    if (VirtualProtect((void *)base, page, original, &old)) return 1;
    if ((original & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                     PAGE_EXECUTE_WRITECOPY)) &&
        VirtualProtect((void *)base, page, PAGE_EXECUTE_READ, &old))
        return 1;
    return 0;
}
#else
/* Restore the real protection after a temporary write.  If the exact restore fails on an
 * executable page, fall back to read+exec so it can never be left writable/non-executable. */
static int rd_restore_protection(uintptr_t base, size_t page, int original) {
    if (mprotect((void *)base, page, original) == 0) return 1;
    if ((original & PROT_EXEC) && mprotect((void *)base, page, PROT_READ | PROT_EXEC) == 0)
        return 1;
    return 0;
}
#endif

#ifndef _WIN32
#ifdef RD_TESTING
static int (*rd_test_page_prot)(uintptr_t);
#endif
/* -1 when the mapping (or /proc/self/maps) is unavailable.  The old fallback returned RW, which
 * would have turned a text page non-executable on restore; a caller must fail the write instead
 * of guessing. */
static int rd_page_protection(uintptr_t address) {
#ifdef RD_TESTING
    if (rd_test_page_prot) return rd_test_page_prot(address);
#endif
    FILE *maps = fopen("/proc/self/maps", "re");
    if (!maps) return -1;
    int prot = -1;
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

static int rd_write_qword(void *address, uint64_t value) {
    const size_t page = rd_page_size();
    const uintptr_t base = (uintptr_t)address & ~(uintptr_t)(page - 1);
#ifdef _WIN32
    DWORD old = 0;
    if (!VirtualProtect((void *)base, page, PAGE_READWRITE, &old)) return 0;
    rd_store64(address, value);
    return rd_restore_win(base, page, old);
#else
    const int original = rd_page_protection(base);
    if (original < 0) return 0; /* unknown mapping: never write with an invented protection */
    /* Drop PROT_EXEC while writing to stay within W^X on hardened hosts. */
    const int writable = (original & ~PROT_EXEC) | PROT_READ | PROT_WRITE;
    if (mprotect((void *)base, page, writable) != 0) return 0;
    rd_store64(address, value);
    return rd_restore_protection(base, page, original);
#endif
}

/* 4-byte variant for the direct-call displacement; a qword store at site+1 would clobber the
 * next instruction. */
static int rd_write_u32(void *address, uint32_t value) {
    const size_t page = rd_page_size();
    const uintptr_t base = (uintptr_t)address & ~(uintptr_t)(page - 1);
#ifdef _WIN32
    DWORD old = 0;
    if (!VirtualProtect((void *)base, page, PAGE_READWRITE, &old)) return 0;
    memcpy(address, &value, sizeof(value));
    return rd_restore_win(base, page, old);
#else
    const int original = rd_page_protection(base);
    if (original < 0) return 0;
    const int writable = (original & ~PROT_EXEC) | PROT_READ | PROT_WRITE;
    if (mprotect((void *)base, page, writable) != 0) return 0;
    memcpy(address, &value, sizeof(value));
    return rd_restore_protection(base, page, original);
#endif
}

/* Whether the host pages backing [address,address+size) are writable. rd_mapped answers only
 * "is it mapped"; a guest page the guest itself mprotect(0)ed is still mapped and a plain store
 * would fault the game thread. Checked on the rare store path (a raise, not every frame). */
static int rd_writable(uintptr_t address, uint64_t size) {
#ifdef _WIN32
    if (!rd_mapped(address, size)) return 0;
    const unsigned char *base = (const unsigned char *)(address & ~(uintptr_t)0xfff);
    const unsigned char *last = (const unsigned char *)((address + size - 1) & ~(uintptr_t)0xfff);
    for (const unsigned char *page = base; page <= last; page += 0x1000) {
        MEMORY_BASIC_INFORMATION info;
        if (!VirtualQuery(page, &info, sizeof(info))) return 0;
        if (info.State != MEM_COMMIT) return 0;
        if (info.Protect & PAGE_GUARD) return 0;
        const DWORD prot = info.Protect & 0xff;
        if (prot != PAGE_READWRITE && prot != PAGE_WRITECOPY && prot != PAGE_EXECUTE_READWRITE &&
            prot != PAGE_EXECUTE_WRITECOPY) {
            return 0;
        }
    }
    return 1;
#else
    if (!rd_mapped(address, size)) return 0;
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps) return 0;
    char line[256];
    uintptr_t end = address + size;
    int ok = 0;
    while (fgets(line, sizeof(line), maps)) {
        unsigned long long lo = 0, hi = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) != 3) continue;
        if ((uintptr_t)lo <= address && (uintptr_t)hi >= end) {
            ok = perms[1] == 'w';
            break;
        }
    }
    fclose(maps);
    return ok;
#endif
}

/* Smart delay: one aligned 4-byte guest store and the net-diag event sink. The mapped *and
 * writable* checks run before every store, so this is a plain volatile 32-bit store (no
 * page-protection churn and no SIGSEGV on the game thread). */
static int rd_write_guest32(uintptr_t address, uint32_t value) {
    if (!rd_writable(address, sizeof(value))) return 0;
    if (address & (sizeof(value) - 1)) return 0;
    *(volatile uint32_t *)address = value;
    return 1;
}

#ifdef RD_TESTING
/* Used by the net-diag fixture: exercise the write-permission parser on real host pages. */
int runtime_rollback_diag_test_writable(uintptr_t address, uint64_t size) {
    return rd_writable(address, size);
}
#endif

static void rd_smart_delay_event(const char *name, const char *fields_json) {
    if (sanctuary_net_diag_enabled()) {
        sanctuary_net_diag_event("input", name, fields_json);
    }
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

    int wrote = 0;
    if (rd_write_qword(image + RD_VT_EXECUTE, (uint64_t)(uintptr_t)&rd_execute_hook)) wrote |= 1;
    if (rd_write_qword(image + RD_VT_UPDATE, (uint64_t)(uintptr_t)&rd_update_hook)) wrote |= 2;
    if (rd_write_qword(image + RD_VT_SLOT_A, (uint64_t)(uintptr_t)&rd_slot_a_hook)) wrote |= 4;
    if (rd_write_qword(image + RD_VT_SLOT_B, (uint64_t)(uintptr_t)&rd_slot_b_hook)) wrote |= 8;
    if (wrote != 0xf) {
        /* Do not claim a vtable hook whose write did not survive its protection restore. */
        if (wrote & 1) rd_write_qword(image + RD_VT_EXECUTE, rd_orig_vt_execute);
        if (wrote & 2) rd_write_qword(image + RD_VT_UPDATE, rd_orig_vt_update);
        if (wrote & 4) rd_write_qword(image + RD_VT_SLOT_A, rd_orig_vt_slot_a);
        if (wrote & 8) rd_write_qword(image + RD_VT_SLOT_B, rd_orig_vt_slot_b);
        rd_image = NULL;
        rd_image_size = 0;
        rd_refuse(SANCTUARY_NET_DIAG_HOOK_INSTALL, SANCTUARY_NET_DIAG_REASON_VTABLE, 0, 0, 0, 0);
        return 0;
    }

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
    {
        uint32_t every = 60;
        const char *sh = getenv("EXMBO_NET_DIAG_STATE_HASH_EVERY");
        if (sh && *sh) {
            const long v = atol(sh);
            every = v <= 0 ? 0 : (uint32_t)(v > 600 ? 600 : v);
        }
        atomic_store_explicit(&rd_state_every, every, memory_order_relaxed);
        atomic_store_explicit(&rd_last_hash_serial, -1, memory_order_relaxed);
    }
    /* Arm the connection-aware delay before the hooks are published: a hook that runs in the
     * window below must never see a null accessor (that would disable it for the session). */
    /* Connection-aware input delay rides these hooks. The shipped default is `auto`: only a
     * transport-supplied start class is applied (nothing is stored without one). The in-match
     * fallback is off unless `EXMBO_SMART_DELAY=on/forced`; an explicit off/0/false turns the
     * whole controller off. The memory accessors are the checked ones above and the sink is the
     * net-diag event writer (no key bits). */
    exmbo_smart_delay_configure();
    {
        ExmboSmartDelayMemory memory;
        memory.mapped = rd_mapped;
        memory.read = rd_read;
        memory.write32 = rd_write_guest32;
        exmbo_smart_delay_set_memory(&memory);
        exmbo_smart_delay_set_event_sink(rd_smart_delay_event);
        if (exmbo_smart_delay_enabled()) {
            printf("Smart delay: armed (%s, raises only, [%d,%d], counters in net-diag)\n",
                   exmbo_smart_delay_mode() == EXMBO_SMART_DELAY_AUTO
                       ? "start class only; inert until the transport supplies one"
                       : "start class + in-match fallback",
                   EXMBO_SMART_DELAY_MIN, EXMBO_SMART_DELAY_MAX);
        }
    }

    atomic_store_explicit(&rd_installed, 1, memory_order_release);

    /* Log-only desync check: same verified image, same title serial. Off unless enabled. */
    runtime_desync_check_init(image, size, serial);

    if (!atomic_exchange(&rd_shutdown_registered, 1)) atexit(runtime_rollback_diag_shutdown);

    rd_report(1, SANCTUARY_NET_DIAG_HOOK_INSTALL, SANCTUARY_NET_DIAG_REASON_NONE, 0, 0, 0, 0, 4);
    printf("Input diag: hooks installed (%s, 4 vtable sites)\n", title->label);
    return 1;
}

int runtime_rollback_diag_install_site(unsigned char *image, size_t size,
                                       unsigned char *stub, size_t stub_size) {
    if (!atomic_load_explicit(&rd_installed, memory_order_acquire)) return 0;
    if (!image || image != rd_image || !stub || stub_size < 16) return 0;
    if (rd_site_patched) return 1;
    if ((uint64_t)RD_UPDATE_SITE + 5 > size || image[RD_UPDATE_SITE] != 0xe8) return 0;
    int32_t rel = 0;
    memcpy(&rel, image + RD_UPDATE_SITE + 1, sizeof(rel));
    const int64_t target = (int64_t)RD_UPDATE_SITE + 5 + rel;
    if (target == (int64_t)(uintptr_t)stub) {
        /* N1 leaves the live site patched at shutdown; reprobing the same hook page must not
         * mistake our own stub for a foreign call target. */
        rd_site_patched = 1;
        rd_report(1, SANCTUARY_NET_DIAG_HOOK_UPDATE, SANCTUARY_NET_DIAG_REASON_NONE, RD_UPDATE,
                  RD_UPDATE_SITE, RD_UPDATE, RD_UPDATE, 0);
        return 1;
    }
    if (target != (int64_t)RD_UPDATE) {
        rd_report(0, SANCTUARY_NET_DIAG_HOOK_UPDATE, SANCTUARY_NET_DIAG_REASON_BYTES,
                  RD_UPDATE, RD_UPDATE_SITE, RD_UPDATE, (uint64_t)target, 0);
        fprintf(stderr, "Input diag: update call-site hook off (0x%llx -> 0x%llx)\n",
                (unsigned long long)RD_UPDATE_SITE, (unsigned long long)target);
        return 0;
    }
    /* movabs rax, rd_update_hook; jmp rax.  The site call pushes its return address, so the
     * hook and the original below it see exactly the caller's stack and arguments. */
    stub[0] = 0x48;
    stub[1] = 0xb8;
    const uint64_t hook = (uint64_t)(uintptr_t)&rd_update_hook;
    memcpy(stub + 2, &hook, sizeof(hook));
    stub[10] = 0xff;
    stub[11] = 0xe0;
#ifdef _WIN32
    FlushInstructionCache(GetCurrentProcess(), stub, 16);
#endif
    const int64_t to =
        (int64_t)(intptr_t)stub - (int64_t)(intptr_t)(image + RD_UPDATE_SITE + 5);
    if (to != (int32_t)to) return 0;
    if (!rd_write_u32(image + RD_UPDATE_SITE + 1, (uint32_t)(int32_t)to)) {
        rd_report(0, SANCTUARY_NET_DIAG_HOOK_UPDATE, SANCTUARY_NET_DIAG_REASON_VTABLE,
                  RD_UPDATE, RD_UPDATE_SITE, RD_UPDATE, RD_UPDATE, 0);
        fprintf(stderr, "Input diag: update call-site patch failed; hook off\n");
        return 0;
    }
    int32_t verify = 0;
    memcpy(&verify, image + RD_UPDATE_SITE + 1, sizeof(verify));
    if (verify != (int32_t)to) {
        /* Undo the write; rd_write_u32 restores the real (RX) protection, so a mismatched
         * patch never leaves text writable or pointing at a half-installed site. */
        (void)rd_write_u32(image + RD_UPDATE_SITE + 1, (uint32_t)rel);
        rd_report(0, SANCTUARY_NET_DIAG_HOOK_UPDATE, SANCTUARY_NET_DIAG_REASON_VTABLE,
                  RD_UPDATE, RD_UPDATE_SITE, RD_UPDATE, RD_UPDATE, 0);
        return 0;
    }
#ifdef _WIN32
    FlushInstructionCache(GetCurrentProcess(), image + RD_UPDATE_SITE, 5);
#endif
    rd_site_patched = 1;
    rd_report(1, SANCTUARY_NET_DIAG_HOOK_UPDATE, SANCTUARY_NET_DIAG_REASON_NONE, RD_UPDATE,
              RD_UPDATE_SITE, RD_UPDATE, RD_UPDATE, 0);
    return 1;
}

void runtime_rollback_diag_shutdown(void) {
    if (!atomic_exchange_explicit(&rd_installed, 0, memory_order_acq_rel)) return;
    if (rd_image) {
        /* N1: do NOT restore the text call site here.  This runs from atexit while guest/GPU
         * threads may still execute that page; mprotect would drop PROT_EXEC for the write.
         * The stub stays valid: with rd_installed=0 the hook calls Update and returns, and the
         * image dies with the process.  Only the data vtable slots are restored. */
        rd_site_patched = 0;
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

void runtime_rollback_diag_test_set_mapped(int (*fn)(uintptr_t, uint64_t)) {
    rd_test_mapped = fn;
}

int64_t runtime_rollback_diag_test_state_hash(const void *flow, size_t flow_size,
                                              const void *app, size_t app_size) {
    uint64_t h = 0;
    if (!rd_hash_object(&h, (uintptr_t)flow, flow_size, 0, 0)) return -1;
    if (!rd_hash_object(&h, (uintptr_t)app, app_size, RD_APP_DEAD_LO, RD_APP_DEAD_HI))
        return -1;
    return (int64_t)(uint32_t)(h ^ (h >> 32));
}

void runtime_rollback_diag_test_set_reader(int64_t (*fn)(uintptr_t, void *, uint64_t)) {
    rd_test_read = fn;
}

#ifndef _WIN32
void runtime_rollback_diag_test_set_page_protection(int (*fn)(uintptr_t)) {
    rd_test_page_prot = fn;
}
#endif

uint32_t runtime_rollback_diag_test_update_site(void) { return RD_UPDATE_SITE; }

uint32_t runtime_rollback_diag_test_read_chunk(void) { return 4096; }

void runtime_rollback_diag_test_set_state_every(uint32_t every) {
    atomic_store_explicit(&rd_state_every, every, memory_order_relaxed);
    atomic_store_explicit(&rd_last_hash_serial, -1, memory_order_relaxed);
}

int32_t runtime_rollback_diag_test_con_linear(int32_t gen_serial, int32_t serial) {
    return rd_con_linear(gen_serial, serial);
}

uint32_t runtime_rollback_diag_test_state_samples(void) {
    return atomic_load_explicit(&rd_state_samples, memory_order_relaxed);
}

int32_t runtime_rollback_diag_test_last_state_serial(void) {
    return atomic_load_explicit(&rd_last_hash_serial, memory_order_relaxed);
}
#endif
