/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Installed add-on ownership check (see runtime_dlc_probe.h).
 *
 * The comparator hook is call-through and changes exactly one result: an original -1 whose
 * record is a host-installed add-on with a non-matching (zero) key becomes 2, the comparator's
 * own "status 4, owned" class. Everything else is forwarded unchanged; no bytes, strings,
 * addresses or paths are printed.
 *
 * Installation is fail-closed. The title, prepared image size, three code-window SHA-256 values
 * and the comparator vtable value must match the verified EU/US/Asia 01.15 image. In verbose probe
 * mode the Toolkit2 pointer slot must also be relocated into a linked module. Any mismatch
 * installs nothing and prints one refusal line. EXMBO_DLC_STRICT=1 opts out before any check. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "runtime_dlc_probe.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#ifndef ABI
#define ABI __attribute__((sysv_abi))
#endif

enum {
    DP_CALLBACK = 0xd10d0,
    DP_CALLBACK_BYTES = 0x2e0,
    DP_CALLSITE = 0xd12d0,
    DP_CALLSITE_BYTES = 0x50,
    DP_COMPARATOR = 0x32e150,
    DP_COMPARATOR_BYTES = 0x150,
    /* 0x32e150: mov 0x30(%rdi),%r15 (cache object), then mov 0xec0(%r15),%rdi (map root). */
    DP_CACHE_PTR_OFFSET = 0x30,
    DP_MAP_PTR_OFFSET = 0xec0,
    DP_TREE_NODE_BYTES = 0x38,
    DP_TREE_DEPTH_MAX = 64,
    DP_NODE_KEY_OFFSET = 0x10,
    DP_RECORD_BYTES = 20,
    DP_LABEL_MAX = 64,
    DP_VTABLE = 0x122a9d0,
    DP_STUB = 0xb8fbd0,
    DP_IMAGE_SIZE = 0x271c5bc
};

typedef int32_t(ABI *DpToolkit)(const void *, void *);
typedef int32_t(ABI *DpCompare)(void *, const char *, const void *);

/* The tree node's key string, as read by the guest lookup 0x32e3d0: the string object is at
 * node+0x10, with data/inline at +0x08 (node+0x18), size at +0x18 (node+0x28) and capacity at
 * +0x20 (node+0x30). capacity <= 0xf selects the inline form. The host walk copies this
 * 0x28-byte object only after the node window is validated. */
typedef struct {
    uint64_t unused;
    union {
        const char *data;
        char inline_data[16];
    } storage;
    uint64_t size;
    uint64_t capacity;
} DpStringView;

_Static_assert(offsetof(DpStringView, storage) == 0x08, "std::string data offset");
_Static_assert(offsetof(DpStringView, size) == 0x18, "std::string size offset");
_Static_assert(offsetof(DpStringView, capacity) == 0x20, "std::string capacity offset");

typedef struct {
    const char *serial;
    uint64_t image_size;
    uint8_t callback_hash[32];
    uint8_t callsite_hash[32];
    uint8_t comparator_hash[32];
} DpSignature;

static const DpSignature dp_signatures[] = {
    {"CUSA18683", DP_IMAGE_SIZE,
     {0xe9, 0x30, 0xb1, 0xe9, 0xc3, 0x43, 0x19, 0xab, 0x4a, 0x5b, 0xde, 0xaf, 0x0d, 0x3c,
      0x95, 0x9b, 0x87, 0x33, 0xc5, 0x8d, 0x1d, 0xe9, 0x14, 0x00, 0xeb, 0x59, 0x7d, 0xbb,
      0xbc, 0xe9, 0xc5, 0x71},
     {0xac, 0x21, 0x21, 0x40, 0x01, 0x6e, 0x45, 0xaa, 0x3f, 0xd3, 0xef, 0xfe, 0xca, 0x3b,
      0x96, 0x78, 0x59, 0x55, 0x35, 0x85, 0xf4, 0x52, 0x61, 0x8f, 0x19, 0x0b, 0x43, 0xa3,
      0x0c, 0x68, 0x9f, 0x2f},
     {0xc8, 0xc7, 0x0f, 0x43, 0xad, 0xc9, 0x36, 0x5f, 0xbb, 0x2b, 0xb4, 0xae, 0x08, 0x35,
      0xf2, 0x4e, 0x0f, 0x7f, 0x83, 0x04, 0x3e, 0x52, 0x0f, 0xe2, 0xa6, 0x50, 0x2a, 0x05,
      0x29, 0xb3, 0x9b, 0xd8}},
    {"CUSA18758", DP_IMAGE_SIZE,
     {0xe9, 0x30, 0xb1, 0xe9, 0xc3, 0x43, 0x19, 0xab, 0x4a, 0x5b, 0xde, 0xaf, 0x0d, 0x3c,
      0x95, 0x9b, 0x87, 0x33, 0xc5, 0x8d, 0x1d, 0xe9, 0x14, 0x00, 0xeb, 0x59, 0x7d, 0xbb,
      0xbc, 0xe9, 0xc5, 0x71},
     {0xac, 0x21, 0x21, 0x40, 0x01, 0x6e, 0x45, 0xaa, 0x3f, 0xd3, 0xef, 0xfe, 0xca, 0x3b,
      0x96, 0x78, 0x59, 0x55, 0x35, 0x85, 0xf4, 0x52, 0x61, 0x8f, 0x19, 0x0b, 0x43, 0xa3,
      0x0c, 0x68, 0x9f, 0x2f},
     {0xc8, 0xc7, 0x0f, 0x43, 0xad, 0xc9, 0x36, 0x5f, 0xbb, 0x2b, 0xb4, 0xae, 0x08, 0x35,
      0xf2, 0x4e, 0x0f, 0x7f, 0x83, 0x04, 0x3e, 0x52, 0x0f, 0xe2, 0xa6, 0x50, 0x2a, 0x05,
      0x29, 0xb3, 0x9b, 0xd8}},
    /* The Asia release shares the same 1.15 code windows and layout. */
    {"CUSA15006", DP_IMAGE_SIZE,
     {0xe9, 0x30, 0xb1, 0xe9, 0xc3, 0x43, 0x19, 0xab, 0x4a, 0x5b, 0xde, 0xaf, 0x0d, 0x3c,
      0x95, 0x9b, 0x87, 0x33, 0xc5, 0x8d, 0x1d, 0xe9, 0x14, 0x00, 0xeb, 0x59, 0x7d, 0xbb,
      0xbc, 0xe9, 0xc5, 0x71},
     {0xac, 0x21, 0x21, 0x40, 0x01, 0x6e, 0x45, 0xaa, 0x3f, 0xd3, 0xef, 0xfe, 0xca, 0x3b,
      0x96, 0x78, 0x59, 0x55, 0x35, 0x85, 0xf4, 0x52, 0x61, 0x8f, 0x19, 0x0b, 0x43, 0xa3,
      0x0c, 0x68, 0x9f, 0x2f},
     {0xc8, 0xc7, 0x0f, 0x43, 0xad, 0xc9, 0x36, 0x5f, 0xbb, 0x2b, 0xb4, 0xae, 0x08, 0x35,
      0xf2, 0x4e, 0x0f, 0x7f, 0x83, 0x04, 0x3e, 0x52, 0x0f, 0xe2, 0xa6, 0x50, 0x2a, 0x05,
      0x29, 0xb3, 0x9b, 0xd8}},
};

#ifdef DLC_PROBE_TESTING
static DpSignature dp_test_signature;
static int dp_have_test;
static int dp_test_protection_fail;
static unsigned dp_test_mprotect_fail_mask;
static int dp_test_mprotect_calls;
#endif

/* Pointer-sized guest slots are 8-byte aligned. x86-64 provides single-copy atomic
 * loads/stores for that shape; `__atomic_*` documents the requirement and keeps a
 * concurrently executing guest from observing a torn pointer. The original addresses are
 * written once before the slots and are never cleared, so an in-flight wrapper at exit
 * still has a valid target. */
typedef enum {
    DP_WRITE_PROTECTION_UNKNOWN = 0, /* original protection not determinable; nothing written */
    DP_WRITE_REFUSED = 1,            /* bounds/alignment/protect-before-write failed */
    DP_WRITE_OK = 2,                 /* written; protection restored */
    DP_WRITE_RESTORE_FAILED = 3      /* written; protection restore failed */
} DpWriteResult;

enum { DP_SLOT_VTABLE = 1, DP_SLOT_TOOLKIT = 2 };

static atomic_int dp_installed;
static atomic_int dp_atexit;
static atomic_int dp_enabled;
static atomic_int dp_verbose;
static atomic_int dp_slot_mask;
static atomic_int dp_cleanup;
static atomic_int dp_protection_dirty;
static unsigned char *dp_image;
static size_t dp_image_size;
static uint64_t dp_orig_vtable;
static uint64_t dp_orig_toolkit;
static _Atomic(uint64_t) dp_compare_orig_addr;
static _Atomic(uint64_t) dp_toolkit_orig_addr;
static RuntimeDlcProbeReader dp_reader;
static RuntimeDlcProbeAddonInstalled dp_addon_installed;
#ifdef DLC_PROBE_TESTING
static RuntimeDlcProbeFlags dp_last_flags;
#endif

_Static_assert(sizeof(DpCompare) == sizeof(uint64_t),
               "function pointer must fit the atomic slot");
_Static_assert(sizeof(DpToolkit) == sizeof(uint64_t),
               "function pointer must fit the atomic slot");
_Static_assert(__atomic_always_lock_free(sizeof(uint64_t), 0),
               "8-byte pointer slots must be lock-free");

/* ---- SHA-256 (FIPS 180-4), only for the exact code-window checks ---- */

static uint32_t dp_ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void dp_sha256_block(uint32_t h[8], const uint8_t block[64]) {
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
        const uint32_t s0 = dp_ror(w[i - 15], 7) ^ dp_ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = dp_ror(w[i - 2], 17) ^ dp_ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t s1 = dp_ror(e, 6) ^ dp_ror(e, 11) ^ dp_ror(e, 25);
        const uint32_t ch = (e & f) ^ (~e & g);
        const uint32_t t1 = hh + s1 + ch + k[i] + w[i];
        const uint32_t s0 = dp_ror(a, 2) ^ dp_ror(a, 13) ^ dp_ror(a, 22);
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

static void dp_sha256(const uint8_t *data, size_t size, uint8_t out[32]) {
    uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    size_t done = 0;
    for (; size - done >= 64; done += 64) dp_sha256_block(h, data + done);
    uint8_t tail[128];
    memset(tail, 0, sizeof tail);
    const size_t rest = size - done;
    memcpy(tail, data + done, rest);
    tail[rest] = 0x80;
    const size_t padded = rest + 1 + 8 <= 64 ? 64 : 128;
    const uint64_t bits = (uint64_t)size * 8;
    for (int i = 0; i < 8; ++i) tail[padded - 1 - i] = (uint8_t)(bits >> (i * 8));
    dp_sha256_block(h, tail);
    if (padded == 128) dp_sha256_block(h, tail + 64);
    for (int i = 0; i < 8; ++i) {
        out[i * 4] = (uint8_t)(h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)h[i];
    }
}

/* ---- small helpers ---- */

/* Aligned, single-copy atomic load used for the two guest pointer slots. Returns 0 for a
 * bounds/alignment failure, in which case the caller refuses to install. */
static int dp_load64_atomic(const unsigned char *image, size_t size, uint64_t offset,
                            uint64_t *out) {
    if (!out || offset > size || sizeof *out > size - offset) return 0;
    const void *address = image + offset;
    if ((uintptr_t)address & (sizeof *out - 1)) return 0;
    *out = __atomic_load_n((const uint64_t *)address, __ATOMIC_ACQUIRE);
    return 1;
}

static uint64_t dp_now_ns(void) {
#ifdef _WIN32
    LARGE_INTEGER freq, counter;
    if (!QueryPerformanceFrequency(&freq) || !freq.QuadPart) return 0;
    if (!QueryPerformanceCounter(&counter)) return 0;
    return (uint64_t)((double)counter.QuadPart * 1000000000.0 / (double)freq.QuadPart);
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

static void dp_emit(const char *fmt, ...) {
    char text[192];
    int used = snprintf(text, sizeof text, "DLC-PROBE: t=%llu ",
                        (unsigned long long)dp_now_ns());
    if (used < 0 || (size_t)used >= sizeof text) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text + used, sizeof text - (size_t)used, fmt, ap);
    va_end(ap);
    size_t length = strlen(text);
    if (length && text[length - 1] != '\n') {
        if (length + 1 < sizeof text) {
            text[length++] = '\n';
            text[length] = 0;
        }
    }
#ifdef _WIN32
    fwrite(text, 1, length, stdout);
    fflush(stdout);
#else
    const ssize_t ignored = write(STDOUT_FILENO, text, length);
    (void)ignored;
#endif
}

static int dp_env_on(void); /* verbose probe mode; defined with the env helpers below */

/* Default-level one-line note ("DLC: ..."): the ownership decision is part of normal play,
 * not of the opt-in probe. Only called from enabled/override/refusal paths. */
static void dp_note(const char *fmt, ...) {
    char text[160];
    int used = snprintf(text, sizeof text, "DLC: ");
    if (used < 0 || (size_t)used >= sizeof text) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text + used, sizeof text - (size_t)used, fmt, ap);
    va_end(ap);
    size_t length = strlen(text);
    if (length && text[length - 1] != '\n' && length + 1 < sizeof text) {
        text[length++] = '\n';
        text[length] = 0;
    }
#ifdef _WIN32
    fwrite(text, 1, length, stdout);
    fflush(stdout);
#else
    const ssize_t ignored = write(STDOUT_FILENO, text, length);
    (void)ignored;
#endif
}

/* A refusal is one line at either level: verbose keeps the probe prefix/timestamp. */
static void dp_refuse(const char *fmt, ...) {
    char reason[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(reason, sizeof reason, fmt, ap);
    va_end(ap);
    if (dp_env_on()) dp_emit("disabled %s", reason);
    else dp_note("disabled %s", reason);
}

static int dp_env_flag(const char *name) {
    const char *value = getenv(name);
    return value && value[0] == '1' && value[1] == 0;
}

/* Verbose per-call diagnostics (and the Toolkit2 hook). */
static int dp_env_on(void) { return dp_env_flag("EXMBO_DLC_PROBE"); }

/* Opt-out: install nothing and leave the game exactly as it was. */
static int dp_strict(void) { return dp_env_flag("EXMBO_DLC_STRICT"); }

static int dp_hash_matches(const unsigned char *image, size_t size, uint64_t offset,
                           const uint8_t expected[32], size_t length) {
    if (offset > size || length > size - offset) return 0;
    uint8_t digest[32];
    dp_sha256(image + offset, length, digest);
    return memcmp(digest, expected, sizeof digest) == 0;
}

static const DpSignature *dp_find_signature(const char *serial) {
#ifdef DLC_PROBE_TESTING
    if (dp_have_test && !strcmp(serial, dp_test_signature.serial)) return &dp_test_signature;
#endif
    for (size_t i = 0; i < sizeof dp_signatures / sizeof dp_signatures[0]; ++i)
        if (!strcmp(serial, dp_signatures[i].serial)) return &dp_signatures[i];
    return NULL;
}

#ifndef _WIN32
/* Current protection of the mapping that contains address. Returns -1 when the mapping
 * cannot be determined; there is deliberately no RW fallback, because writing under an
 * unknown protection would make the restore inexact. */
static int dp_page_protection(uintptr_t address) {
#ifdef DLC_PROBE_TESTING
    if (dp_test_protection_fail) return -1;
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

static int dp_mprotect(void *address, size_t length, int prot) {
#ifdef DLC_PROBE_TESTING
    ++dp_test_mprotect_calls;
    if (dp_test_mprotect_calls < 32 &&
        (dp_test_mprotect_fail_mask & (1u << (dp_test_mprotect_calls - 1))))
        return -1;
#endif
    return mprotect(address, length, prot);
}
#endif

/* Writes one aligned 8-byte pointer slot and reports the write and the protection restore
 * separately. A protection-unknown result means nothing was written. */
static DpWriteResult dp_write64(unsigned char *image, size_t size, uint64_t offset,
                                uint64_t value) {
    if (offset > size || sizeof value > size - offset) return DP_WRITE_REFUSED;
    void *address = image + offset;
    if ((uintptr_t)address & (sizeof value - 1)) return DP_WRITE_REFUSED;
#ifdef _WIN32
    DWORD old = 0;
    if (!VirtualProtect(address, sizeof value, PAGE_READWRITE, &old)) return DP_WRITE_REFUSED;
    __atomic_store_n((uint64_t *)address, value, __ATOMIC_RELEASE);
    DWORD ignored = 0;
    if (!VirtualProtect(address, sizeof value, old, &ignored)) return DP_WRITE_RESTORE_FAILED;
    return DP_WRITE_OK;
#else
    const long page = sysconf(_SC_PAGESIZE);
    const size_t page_size = page > 0 ? (size_t)page : 4096;
    const uintptr_t start = (uintptr_t)address & ~(uintptr_t)(page_size - 1);
    /* The current slots are aligned and do not cross a page; refuse rather than guess if a
     * future one would. */
    if ((uintptr_t)address + sizeof value > start + page_size) return DP_WRITE_REFUSED;
    const int original = dp_page_protection(start);
    if (original < 0) return DP_WRITE_PROTECTION_UNKNOWN;
    const int writable = (original & ~PROT_EXEC) | PROT_READ | PROT_WRITE;
    if (dp_mprotect((void *)start, page_size, writable) != 0) return DP_WRITE_REFUSED;
    __atomic_store_n((uint64_t *)address, value, __ATOMIC_RELEASE);
    if (dp_mprotect((void *)start, page_size, original) != 0) return DP_WRITE_RESTORE_FAILED;
    return DP_WRITE_OK;
#endif
}

/* ---- hooks ---- */

void runtime_dlc_probe_set_reader(RuntimeDlcProbeReader reader) { dp_reader = reader; }

void runtime_dlc_probe_set_addon_check(RuntimeDlcProbeAddonInstalled check) {
    dp_addon_installed = check;
}

/* Fail closed: a zero-size or wrapped range is never accepted, even if the loader's
 * validator would walk it as an empty range and say yes. */
/* Every guest read goes through the injected fault-free reader; a wrapped range or a failed
 * copy fails closed. Nothing in the comparator flags path dereferences a guest pointer. */
static int dp_read(uintptr_t address, void *dst, uint64_t size) {
    if (!dp_reader || !dst || !size) return -1;
    if (size > (uint64_t)UINTPTR_MAX - (uint64_t)address) return -1;
    return dp_reader(address, dst, (size_t)size);
}

static int dp_read_at(uintptr_t base, uint64_t offset, void *dst, uint64_t size) {
    if (offset > (uint64_t)UINTPTR_MAX) return -1;
    if ((uint64_t)base > (uint64_t)UINTPTR_MAX - offset) return -1;
    return dp_read(base + (uintptr_t)offset, dst, size);
}

/* The label is a plain NUL-terminated string in guest memory (the comparator does strlen). It
 * may end exactly at a page boundary, so a failed 64-byte copy falls back to 17 (16 characters
 * plus terminator) and then 16 bytes. */
static int dp_read_label(uintptr_t address, unsigned char text[DP_LABEL_MAX], uint64_t *have) {
    if (dp_read(address, text, DP_LABEL_MAX) == 0) { *have = DP_LABEL_MAX; return 0; }
    if (dp_read(address, text, 17) == 0) { *have = 17; return 0; }
    if (dp_read(address, text, 16) == 0) { *have = 16; return 0; }
    return -1;
}

/* Read-only host-side walk of the cached-key tree, mirroring the guest lookup at 0x32e3d0
 * without executing any guest code. Node layout, re-derived from 0x32e3d0/0x32e150:
 *   +0x00 right link, +0x08 left link,
 *   +0x10 key string (data/inline +0x18, size +0x28, capacity +0x30),
 *   +0x38 the record (status +0, 16-byte key +4).
 * Every node and every long-key data pointer is copied through the reader before use, the walk
 * is depth-bounded, and any failed copy fails closed. Returns 1 found (record copied), 0 for a
 * miss (including a null root), -1 for an invalid node, key or record, or depth. */
static int dp_tree_find(uintptr_t root, const unsigned char *label, size_t length,
                        unsigned char record[DP_RECORD_BYTES]) {
    uintptr_t node = root;
    for (int depth = 0; node; ++depth) {
        if (depth >= DP_TREE_DEPTH_MAX) return -1;
        unsigned char raw[DP_TREE_NODE_BYTES];
        if (dp_read(node, raw, sizeof raw) < 0) return -1;
        uint64_t right = 0, left = 0, key_size = 0, capacity = 0;
        memcpy(&right, raw + 0x00, sizeof right);
        memcpy(&left, raw + 0x08, sizeof left);
        memcpy(&key_size, raw + 0x28, sizeof key_size);
        memcpy(&capacity, raw + 0x30, sizeof capacity);

        const uint64_t compared = length < key_size ? length : key_size;
        int order = 0;
        if (compared) {
            unsigned char text[DP_LABEL_MAX];
            if (compared > sizeof text) return -1;
            if (capacity <= 0xf) {
                if (key_size > 0xf) return -1; /* the short form holds at most 15 bytes */
                memcpy(text, raw + 0x18, (size_t)compared);
            } else {
                uint64_t data = 0;
                memcpy(&data, raw + 0x18, sizeof data);
                if (!data || dp_read((uintptr_t)data, text, compared) < 0) return -1;
            }
            order = memcmp(label, text, (size_t)compared);
        }
        if (order < 0 || (order == 0 && length < key_size)) {
            node = (uintptr_t)left; /* query sorts before this key */
            continue;
        }
        if (order > 0 || length > key_size) {
            node = (uintptr_t)right; /* query sorts after this key */
            continue;
        }
        if (dp_read_at(node, DP_TREE_NODE_BYTES, record, DP_RECORD_BYTES) < 0) return -1;
        return 1;
    }
    return 0;
}

static void dp_compare_flags(void *self, const char *label, const void *key,
                             RuntimeDlcProbeFlags *flags) {
    memset(flags, 0, sizeof *flags);
    flags->label_is_rex = -1;
    flags->found = -1;
    flags->key_equal = 0;
    flags->label_null = label == NULL;
    if (!label) return;

    unsigned char text[DP_LABEL_MAX];
    uint64_t have = 0;
    if (dp_read_label((uintptr_t)label, text, &have) < 0) return;

    /* Bounded scan over the readable window. A Rex match requires exactly 16 characters and a
     * terminator at byte 16; an unterminated window is skipped, never truncated. */
    size_t length = 0;
    while (length < have && text[length]) ++length;
    if (length == have) return;

    static const char rex[] = "GUNDAMVSMBDLC001";
    flags->label_is_rex = length == 16 && memcmp(text, rex, 16) == 0;
    /* The host's own addcont scan: only such a label may be accepted. */
    if (length == 16 && dp_addon_installed)
        flags->label_installed = dp_addon_installed((const char *)text) ? 1 : 0;

    unsigned char pointer[sizeof(uintptr_t)];
    if (!self || dp_read_at((uintptr_t)self, DP_CACHE_PTR_OFFSET, pointer, sizeof pointer) < 0)
        return;
    uintptr_t cache = 0;
    memcpy(&cache, pointer, sizeof cache);
    if (!cache) {
        /* The comparator returns 0 before any lookup when the cache is absent. */
        flags->found = 0;
        return;
    }
    if (dp_read_at(cache, DP_MAP_PTR_OFFSET, pointer, sizeof pointer) < 0) return;
    uintptr_t map = 0;
    memcpy(&map, pointer, sizeof map);

    unsigned char record[DP_RECORD_BYTES];
    const int found = dp_tree_find(map, text, length, record);
    if (found < 0) return; /* flags stay found=-1; nothing further is read */
    if (!found) {
        /* A null root and a tree miss are both the comparator's -2 path. */
        flags->found = 0;
        return;
    }
    flags->found = 1;
    memcpy(&flags->record_status, record, sizeof flags->record_status);
    unsigned char key_copy[16];
    if (key && dp_read((uintptr_t)key, key_copy, sizeof key_copy) == 0)
        flags->key_equal = memcmp(record + 4, key_copy, 16) == 0;
    else
        flags->key_equal = -1;
}

static ABI int32_t dp_toolkit_hook(const void *request, void *response) {
    const int on = atomic_load_explicit(&dp_enabled, memory_order_acquire);
    if (on) dp_emit("toolkit enter");
    const uint64_t address = atomic_load_explicit(&dp_toolkit_orig_addr, memory_order_acquire);
    const DpToolkit original = (DpToolkit)(uintptr_t)address;
    const int32_t result = original ? original(request, response) : 0;
    if (on) dp_emit("toolkit return ret=%d", (int)result);
    return result;
}

static ABI int32_t dp_compare_hook(void *self, const char *label, const void *key) {
    const int on = atomic_load_explicit(&dp_enabled, memory_order_acquire);
    const int verbose = atomic_load_explicit(&dp_verbose, memory_order_acquire);
    RuntimeDlcProbeFlags flags;
    memset(&flags, 0, sizeof flags);
    if (on) {
        if (verbose) dp_emit("compare enter");
        dp_compare_flags(self, label, key, &flags);
    }
    const uint64_t address = atomic_load_explicit(&dp_compare_orig_addr, memory_order_acquire);
    const DpCompare original = (DpCompare)(uintptr_t)address;
    int32_t result = original ? original(self, label, key) : 0;

    /* The only changed result: a host-installed add-on whose key this port cannot verify is
     * accepted as the game's own status-4 class. Every -1 flag means "unknown", so no
     * override; a miss (-2) and any other return are forwarded unchanged. */
    int override = 0;
    if (on && result == -1 && flags.found == 1 && flags.record_status == 4 &&
        flags.key_equal == 0 && flags.label_installed == 1)
        override = 1;
    flags.override = override;
    if (override) {
        result = 2;
        dp_note("installed add-on accepted (key not verifiable) ret=-1->2");
    }
    flags.ret = result;
    if (verbose)
        dp_emit("compare return ret=%d label_is_rex=%d label_null=%d found=%d "
                "record_status=%u key_equal=%d override=%d",
                (int)result, flags.label_is_rex, flags.label_null, flags.found,
                (unsigned)flags.record_status, flags.key_equal, override);
#ifdef DLC_PROBE_TESTING
    dp_last_flags = flags;
#endif
    return result;
}

/* ---- install / restore ---- */

static const char *dp_write_reason(DpWriteResult result) {
    switch (result) {
    case DP_WRITE_PROTECTION_UNKNOWN:
        return "protect-unknown";
    case DP_WRITE_REFUSED:
        return "write";
    case DP_WRITE_RESTORE_FAILED:
        return "protect";
    case DP_WRITE_OK:
        break;
    }
    return "write";
}

/* Restores every slot marked as written. Returns the mask that still holds a wrapper. A
 * restore that writes the original but cannot restore protection clears the slot bit and
 * records the dirty protection: the hook is gone, but the page is left more permissive. */
static int dp_restore_slots(void) {
    if (!dp_image) return atomic_load_explicit(&dp_slot_mask, memory_order_acquire);
    int left = 0;
    const int mask = atomic_load_explicit(&dp_slot_mask, memory_order_acquire);
    if (mask & DP_SLOT_VTABLE) {
        const DpWriteResult result =
            dp_write64(dp_image, dp_image_size, DP_VTABLE, dp_orig_vtable);
        if (result == DP_WRITE_OK || result == DP_WRITE_RESTORE_FAILED) {
            atomic_fetch_and_explicit(&dp_slot_mask, ~DP_SLOT_VTABLE, memory_order_acq_rel);
            if (result == DP_WRITE_RESTORE_FAILED)
                atomic_store_explicit(&dp_protection_dirty, 1, memory_order_release);
        } else {
            left |= DP_SLOT_VTABLE;
        }
    }
    if (mask & DP_SLOT_TOOLKIT) {
        const DpWriteResult result = dp_write64(
            dp_image, dp_image_size, RUNTIME_DLC_PROBE_TOOLKIT_SLOT, dp_orig_toolkit);
        if (result == DP_WRITE_OK || result == DP_WRITE_RESTORE_FAILED) {
            atomic_fetch_and_explicit(&dp_slot_mask, ~DP_SLOT_TOOLKIT, memory_order_acq_rel);
            if (result == DP_WRITE_RESTORE_FAILED)
                atomic_store_explicit(&dp_protection_dirty, 1, memory_order_release);
        } else {
            left |= DP_SLOT_TOOLKIT;
        }
    }
    return left;
}

static void dp_fail_install(const char *reason) {
    atomic_store_explicit(&dp_enabled, 0, memory_order_release);
    const int left = dp_restore_slots();
    const int dirty = atomic_load_explicit(&dp_protection_dirty, memory_order_acquire);
    if (!left) {
        atomic_store_explicit(&dp_cleanup, 0, memory_order_release);
        if (dirty) dp_refuse("reason=%s protection=dirty", reason);
        else dp_refuse("reason=%s", reason);
        return;
    }
    atomic_store_explicit(&dp_cleanup, 1, memory_order_release);
    int registered = 0;
    if (!atomic_exchange_explicit(&dp_atexit, 1, memory_order_acq_rel))
        registered = atexit(runtime_dlc_probe_shutdown) == 0;
    else
        registered = 1;
    dp_refuse("reason=%s cleanup=%s%s", reason,
              registered ? "retained" : "unregistered", dirty ? " protection=dirty" : "");
}

int runtime_dlc_probe_install(unsigned char *image, size_t size, const char *serial,
                              uintptr_t toolkit_lo, uintptr_t toolkit_hi) {
    if (dp_strict()) return 0; /* opt-out: nothing installed, no line */
    const int verbose = dp_env_on();
    if (atomic_load_explicit(&dp_installed, memory_order_acquire)) return 1;
    if (atomic_load_explicit(&dp_cleanup, memory_order_acquire)) {
        dp_refuse("reason=cleanup-pending");
        return 0;
    }
    if (!image || !serial || !*serial) {
        dp_refuse("reason=image");
        return 0;
    }

    const DpSignature *signature = dp_find_signature(serial);
    if (!signature) {
        dp_refuse("reason=title");
        return 0;
    }
    /* `size` is the prepared image extent (max PT_LOAD vaddr+memsz) for a raw eboot, or the
     * larger G3PROBE5/6 linked container that embeds those same segments and appends the
     * system modules after them. Require at least the verified extent; every window, slot
     * and vtable check below is still exact, and a truncated/different layout fails them. */
    if (size < signature->image_size) {
        dp_refuse("reason=size");
        return 0;
    }
    if (!dp_hash_matches(image, size, DP_CALLBACK, signature->callback_hash,
                         DP_CALLBACK_BYTES)) {
        dp_refuse("reason=callback");
        return 0;
    }
    if (!dp_hash_matches(image, size, DP_CALLSITE, signature->callsite_hash,
                         DP_CALLSITE_BYTES)) {
        dp_refuse("reason=callsite");
        return 0;
    }
    if (!dp_hash_matches(image, size, DP_COMPARATOR, signature->comparator_hash,
                         DP_COMPARATOR_BYTES)) {
        dp_refuse("reason=comparator");
        return 0;
    }

    uint64_t vtable = 0;
    if (!dp_load64_atomic(image, size, DP_VTABLE, &vtable)) {
        dp_refuse("reason=vtable-read");
        return 0;
    }
    if (vtable != (uint64_t)(uintptr_t)image + DP_COMPARATOR) {
        dp_refuse("reason=vtable");
        return 0;
    }
    /* The Toolkit2 hook is verbose-probe only: the ownership check needs the comparator. */
    uint64_t toolkit = 0;
    if (verbose) {
        if (!dp_load64_atomic(image, size, RUNTIME_DLC_PROBE_TOOLKIT_SLOT, &toolkit)) {
            dp_refuse("reason=toolkit-read");
            return 0;
        }
        if (!toolkit || toolkit == (uint64_t)(uintptr_t)image + DP_STUB ||
            toolkit < toolkit_lo || toolkit >= toolkit_hi) {
            dp_refuse("reason=toolkit");
            return 0;
        }
    }

    dp_image = image;
    dp_image_size = size;
    dp_orig_vtable = vtable;
    dp_orig_toolkit = toolkit;
    atomic_store_explicit(&dp_compare_orig_addr, (uint64_t)(uintptr_t)vtable,
                          memory_order_release);
    atomic_store_explicit(&dp_toolkit_orig_addr, (uint64_t)(uintptr_t)toolkit,
                          memory_order_release);
    atomic_store_explicit(&dp_slot_mask, 0, memory_order_release);
    atomic_store_explicit(&dp_cleanup, 0, memory_order_release);
    atomic_store_explicit(&dp_protection_dirty, 0, memory_order_release);

    DpWriteResult result =
        dp_write64(image, size, DP_VTABLE, (uint64_t)(uintptr_t)&dp_compare_hook);
    if (result != DP_WRITE_OK) {
        if (result == DP_WRITE_RESTORE_FAILED) {
            atomic_fetch_or_explicit(&dp_slot_mask, DP_SLOT_VTABLE, memory_order_acq_rel);
            atomic_store_explicit(&dp_protection_dirty, 1, memory_order_release);
        }
        char reason[32];
        snprintf(reason, sizeof reason, "vtable-%s", dp_write_reason(result));
        dp_fail_install(reason);
        return 0;
    }
    atomic_fetch_or_explicit(&dp_slot_mask, DP_SLOT_VTABLE, memory_order_acq_rel);

    if (verbose) {
        result = dp_write64(image, size, RUNTIME_DLC_PROBE_TOOLKIT_SLOT,
                            (uint64_t)(uintptr_t)&dp_toolkit_hook);
        if (result != DP_WRITE_OK) {
            if (result == DP_WRITE_RESTORE_FAILED) {
                atomic_fetch_or_explicit(&dp_slot_mask, DP_SLOT_TOOLKIT, memory_order_acq_rel);
                atomic_store_explicit(&dp_protection_dirty, 1, memory_order_release);
            }
            char reason[32];
            snprintf(reason, sizeof reason, "toolkit-%s", dp_write_reason(result));
            dp_fail_install(reason);
            return 0;
        }
        atomic_fetch_or_explicit(&dp_slot_mask, DP_SLOT_TOOLKIT, memory_order_acq_rel);
    }
    atomic_store_explicit(&dp_cleanup, 1, memory_order_release);

    if (!atomic_exchange_explicit(&dp_atexit, 1, memory_order_acq_rel)) {
        if (atexit(runtime_dlc_probe_shutdown) != 0) {
            atomic_store_explicit(&dp_atexit, 0, memory_order_release);
            dp_fail_install("atexit");
            return 0;
        }
    }
    atomic_store_explicit(&dp_verbose, verbose, memory_order_release);
    atomic_store_explicit(&dp_enabled, 1, memory_order_release);
    atomic_store_explicit(&dp_installed, 1, memory_order_release);
    if (verbose) dp_emit("enabled");
    else dp_note("installed add-on ownership override active");
    return 1;
}

void runtime_dlc_probe_shutdown(void) {
    const int installed = atomic_exchange_explicit(&dp_installed, 0, memory_order_acq_rel);
    if (!installed && !atomic_load_explicit(&dp_cleanup, memory_order_acquire)) return;
    atomic_store_explicit(&dp_enabled, 0, memory_order_release);
    const int left = dp_restore_slots();
    atomic_store_explicit(&dp_cleanup, left ? 1 : 0, memory_order_release);
    /* Keep dp_image/dp_image_size and both original addresses immutable for the process
     * lifetime. An in-flight wrapper may still be executing at exit and must keep forwarding
     * to a valid original; a failed restore can also be retried while the originals survive. */
}

#ifdef DLC_PROBE_TESTING
void runtime_dlc_probe_test_sha256(const void *data, size_t size, uint8_t out[32]) {
    dp_sha256((const uint8_t *)data, size, out);
}

int runtime_dlc_probe_test_add_signature(const char *serial, uint64_t image_size,
                                         const uint8_t callback_hash[32],
                                         const uint8_t callsite_hash[32],
                                         const uint8_t comparator_hash[32]) {
    if (!serial || !*serial) return 0;
    memset(&dp_test_signature, 0, sizeof dp_test_signature);
    dp_test_signature.serial = serial;
    dp_test_signature.image_size = image_size;
    memcpy(dp_test_signature.callback_hash, callback_hash, 32);
    memcpy(dp_test_signature.callsite_hash, callsite_hash, 32);
    memcpy(dp_test_signature.comparator_hash, comparator_hash, 32);
    dp_have_test = 1;
    return 1;
}

void runtime_dlc_probe_test_fail_protection(int on) { dp_test_protection_fail = on != 0; }

void runtime_dlc_probe_test_fail_mprotect(int call) {
    dp_test_mprotect_fail_mask = call > 0 && call < 32 ? 1u << (call - 1) : 0;
    dp_test_mprotect_calls = 0;
}

void runtime_dlc_probe_test_fail_mprotect_mask(unsigned mask) {
    dp_test_mprotect_fail_mask = mask;
    dp_test_mprotect_calls = 0;
}

void runtime_dlc_probe_test_clear_failures(void) {
    dp_test_protection_fail = 0;
    dp_test_mprotect_fail_mask = 0;
    dp_test_mprotect_calls = 0;
}

const RuntimeDlcProbeFlags *runtime_dlc_probe_test_flags(void) { return &dp_last_flags; }

void runtime_dlc_probe_test_set_original_addresses(uintptr_t compare, uintptr_t toolkit) {
    atomic_store_explicit(&dp_compare_orig_addr, (uint64_t)compare, memory_order_release);
    atomic_store_explicit(&dp_toolkit_orig_addr, (uint64_t)toolkit, memory_order_release);
}

int runtime_dlc_probe_test_slot_mask(void) {
    return atomic_load_explicit(&dp_slot_mask, memory_order_acquire);
}

int runtime_dlc_probe_test_cleanup(void) {
    return atomic_load_explicit(&dp_cleanup, memory_order_acquire);
}

int runtime_dlc_probe_test_protection_dirty(void) {
    return atomic_load_explicit(&dp_protection_dirty, memory_order_acquire);
}

void runtime_dlc_probe_test_reset(void) {
    runtime_dlc_probe_test_clear_failures();
    runtime_dlc_probe_shutdown();
    dp_have_test = 0;
    memset(&dp_test_signature, 0, sizeof dp_test_signature);
    memset(&dp_last_flags, 0, sizeof dp_last_flags);
    dp_addon_installed = NULL;
    /* Test-only isolation: the harness remaps/reuses its synthetic image and must not carry
     * a failed case into the next one. Production shutdown never forces these. */
    atomic_store_explicit(&dp_installed, 0, memory_order_release);
    atomic_store_explicit(&dp_cleanup, 0, memory_order_release);
    atomic_store_explicit(&dp_slot_mask, 0, memory_order_release);
    atomic_store_explicit(&dp_protection_dirty, 0, memory_order_release);
}
#endif
