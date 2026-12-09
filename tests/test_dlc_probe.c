/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Shipped-test harness for runtime_dlc_probe.c (DLC_PROBE_TESTING only). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "runtime.h"
#include "runtime_dlc_probe.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef ABI
#define ABI __attribute__((sysv_abi))
#endif

#define IMAGE_SIZE 0x271c5bcu

/* runtime_memory.c (the production validator) is linked in; only these are unresolved. */
unsigned char *runtime_image_base(void) { return NULL; }
int32_t *runtime_errno(void) { static int32_t value; return &value; }
uintptr_t runtime_lookup(const RuntimeExport *table, size_t count, const char *nid) {
    (void)table;
    (void)count;
    (void)nid;
    return 0;
}

static int failures;

#define CHECK(condition, message)                                                             \
    do {                                                                                      \
        if (!(condition)) {                                                                   \
            printf("FAIL: %s\n", message);                                                    \
            ++failures;                                                                       \
        }                                                                                     \
    } while (0)

static int32_t ABI fake_toolkit(const void *request, void *response) {
    (void)request;
    (void)response;
    return 7;
}

static void *sentinel_self;
static const char *sentinel_label;
static const void *sentinel_key;
static const void *sentinel_request;
static void *sentinel_response;

static int32_t ABI sentinel_compare(void *self, const char *label, const void *key) {
    sentinel_self = self;
    sentinel_label = label;
    sentinel_key = key;
    return -0x12345;
}

static int32_t fake_compare_ret;

static int32_t ABI fake_compare(void *self, const char *label, const void *key) {
    (void)self;
    (void)label;
    (void)key;
    return fake_compare_ret;
}

static int32_t ABI sentinel_toolkit(const void *request, void *response) {
    sentinel_request = request;
    sentinel_response = response;
    return 0x23456;
}

static unsigned char *image;
static unsigned char *guest;
#define GUEST_SIZE 0x6000u
static uintptr_t toolkit_lo;
static uintptr_t toolkit_hi;

/* Fake reader for the synthetic image/guest (plain host memory in the test). */
static int test_read(uintptr_t address, void *dst, size_t size) {
    if (!size) return -1;
    const uint64_t end = (uint64_t)address + size;
    if (end < address) return -1;
    const uint64_t image_start = (uintptr_t)image, image_end = image_start + IMAGE_SIZE;
    const uint64_t guest_start = (uintptr_t)guest, guest_end = guest_start + GUEST_SIZE;
    if (address >= image_start && end <= image_end) {
        memcpy(dst, (const void *)address, size);
        return 0;
    }
    if (address >= guest_start && end <= guest_end) {
        memcpy(dst, (const void *)address, size);
        return 0;
    }
    return -1;
}

/* Never fails and never dereferences: proves that dp_read rejects a wrap before the reader,
 * while still serving the synthetic guest for the valid label/self/tree reads. */
static int guard_calls;
static int guard_read(uintptr_t address, void *dst, size_t size) {
    ++guard_calls;
    const uint64_t end = (uint64_t)address + size;
    const uint64_t image_start = (uintptr_t)image, image_end = image_start + IMAGE_SIZE;
    const uint64_t guest_start = (uintptr_t)guest, guest_end = guest_start + GUEST_SIZE;
    if (end >= address &&
        ((address >= image_start && end <= image_end) ||
         (address >= guest_start && end <= guest_end))) {
        memcpy(dst, (const void *)address, size);
    } else {
        memset(dst, 0, size);
    }
    return 0;
}


static uint64_t load64(uint64_t offset) {
    uint64_t value;
    memcpy(&value, image + offset, sizeof value);
    return value;
}

static void store64(uint64_t offset, uint64_t value) {
    memcpy(image + offset, &value, sizeof value);
}

static int map_image(void) {
    image = mmap(NULL, IMAGE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (image == MAP_FAILED) {
        image = NULL;
        return 0;
    }
    memset(image + 0xd10d0, 0x11, 0x2e0);
    memset(image + 0xd12d0, 0x22, 0x50);
    memset(image + 0x32e150, 0x33, 0x150);
    /* mov eax, 2; ret, then padding inside the comparator window. */
    image[0x32e150] = 0xb8;
    const int32_t two = 2;
    memcpy(image + 0x32e151, &two, sizeof two);
    image[0x32e155] = 0xc3;
    memset(image + 0x32e156, 0x90, 0x150 - 6);
    store64(0x122a9d0, (uint64_t)(uintptr_t)image + 0x32e150);
    store64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT, (uint64_t)(uintptr_t)&fake_toolkit);
    toolkit_lo = (uintptr_t)&fake_toolkit;
    toolkit_hi = toolkit_lo + 1;

    guest = mmap(NULL, GUEST_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (guest == MAP_FAILED) {
        guest = NULL;
        return 0;
    }
    memset(guest, 0, GUEST_SIZE);
    void *self = guest + 0x100;
    void *cache = guest + 0x180;
    /* 0x32e150 reads the cache from self+0x30, and the map root from cache+0xec0. */
    memcpy((unsigned char *)self + 0x30, &cache, sizeof cache);
    void *no_root = NULL;
    memcpy((unsigned char *)cache + 0xec0, &no_root, sizeof no_root);
    memcpy(guest + 0x400, "GUNDAMVSMBDLC001", 16);
    memset(guest + 0x420, 0x5a, 16); /* caller key */
    return 1;
}

static void unmap_image(void) {
    if (image) munmap(image, IMAGE_SIZE);
    image = NULL;
    if (guest) munmap(guest, GUEST_SIZE);
    guest = NULL;
}

static void make_writable(void) {
    mprotect(image, IMAGE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC);
}

static int add_signature(void) {
    uint8_t callback[32], callsite[32], comparator[32];
    runtime_dlc_probe_test_sha256(image + 0xd10d0, 0x2e0, callback);
    runtime_dlc_probe_test_sha256(image + 0xd12d0, 0x50, callsite);
    runtime_dlc_probe_test_sha256(image + 0x32e150, 0x150, comparator);
    return runtime_dlc_probe_test_add_signature("TESTPROBE", IMAGE_SIZE, callback, callsite,
                                                comparator);
}

static void reset_image(void) {
    runtime_dlc_probe_test_reset();
    make_writable();
}

/* What the host's addcont scan "found": Rex and one unrelated label. */
static int installed_addon(const char *label) {
    static const char rex[] = "GUNDAMVSMBDLC001";
    static const char other[] = "OTHERINSTALLED00";
    return memcmp(label, rex, 16) == 0 || memcmp(label, other, 16) == 0;
}

static void prepare_install(void) {
    reset_image();
    runtime_dlc_probe_set_reader(test_read);
    runtime_dlc_probe_set_addon_check(installed_addon);
    setenv("EXMBO_DLC_PROBE", "1", 1);
    unsetenv("EXMBO_DLC_STRICT");
    add_signature();
}

static void gate_case(void) {
    const uint64_t vtable = load64(0x122a9d0);
    const uint64_t toolkit = load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT);

    /* Default: the comparator hook installs by itself; the Toolkit2 probe stays opt-in. */
    reset_image();
    runtime_dlc_probe_set_reader(test_read);
    runtime_dlc_probe_set_addon_check(installed_addon);
    unsetenv("EXMBO_DLC_PROBE");
    unsetenv("EXMBO_DLC_STRICT");
    add_signature();
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 1,
          "default ownership check did not install");
    CHECK(load64(0x122a9d0) != vtable, "default install left the comparator unchanged");
    CHECK(load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT) == toolkit,
          "default install wrote the toolkit slot");
    CHECK(runtime_dlc_probe_test_slot_mask() == 1,
          "default install marked slots beyond the comparator");
    runtime_dlc_probe_shutdown();

    /* EXMBO_DLC_STRICT=1 opts out entirely; other values do not. */
    static const char *const not_strict[] = {"", "0", "false", "1x"};
    for (size_t i = 0; i < sizeof not_strict / sizeof not_strict[0]; ++i) {
        reset_image();
        setenv("EXMBO_DLC_STRICT", not_strict[i], 1);
        add_signature();
        CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo,
                                       toolkit_hi) == 1,
              "non-strict value refused the install");
        runtime_dlc_probe_shutdown();
    }
    reset_image();
    runtime_dlc_probe_set_addon_check(installed_addon);
    setenv("EXMBO_DLC_STRICT", "1", 1);
    add_signature();
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 0,
          "strict install did not refuse");
    CHECK(load64(0x122a9d0) == vtable, "strict install changed the comparator");
    CHECK(load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT) == toolkit, "strict install changed the toolkit");
    CHECK(runtime_dlc_probe_test_slot_mask() == 0, "strict install marked a slot");
    unsetenv("EXMBO_DLC_STRICT");
    unsetenv("EXMBO_DLC_PROBE");
}

static void refusal_cases(void) {
    setenv("EXMBO_DLC_PROBE", "1", 1);
    add_signature();
    const uint64_t vtable = load64(0x122a9d0);
    const uint64_t toolkit = load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT);

    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "UNKNOWN0", toolkit_lo, toolkit_hi) == 0,
          "unknown title installed");
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE - 1, "TESTPROBE", toolkit_lo, toolkit_hi) ==
              0,
          "wrong size installed");

    image[0xd10d0] ^= 0xff;
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 0,
          "callback mismatch installed");
    image[0xd10d0] ^= 0xff;

    {
        uint8_t callback[32], callsite[32], comparator[32];
        runtime_dlc_probe_test_sha256(image + 0xd10d0, 0x2e0, callback);
        runtime_dlc_probe_test_sha256(image + 0xd12d0, 0x50, callsite);
        runtime_dlc_probe_test_sha256(image + 0x32e150, 0x150, comparator);
        callsite[0] ^= 0xff;
        CHECK(runtime_dlc_probe_test_add_signature("TESTPROBE", IMAGE_SIZE, callback, callsite,
                                                   comparator),
              "cannot add the bad-callsite signature");
        CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) ==
                  0,
              "callsite mismatch installed");
        add_signature();
    }

    image[0x32e151] ^= 0x01;
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 0,
          "comparator mismatch installed");
    image[0x32e151] ^= 0x01;
    add_signature();

    store64(0x122a9d0, 0);
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 0,
          "vtable mismatch installed");
    store64(0x122a9d0, vtable);

    store64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT, (uint64_t)(uintptr_t)image + 0xb8fbd0);
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 0,
          "stub toolkit slot installed");
    store64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT, toolkit);

    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", 0, 0) == 0,
          "unbound toolkit slot installed");
    CHECK(load64(0x122a9d0) == vtable, "refusal changed vtable");
    CHECK(load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT) == toolkit, "refusal changed toolkit");
}

static void page_perms(uintptr_t address, char out[5]) {
    out[0] = 0;
    FILE *maps = fopen("/proc/self/maps", "re");
    if (!maps) return;
    char line[512];
    while (fgets(line, sizeof line, maps)) {
        unsigned long long start = 0, end = 0;
        char perms[8] = {0};
        if (sscanf(line, "%llx-%llx %7s", &start, &end, perms) == 3 && address >= start &&
            address < end) {
            snprintf(out, 5, "%s", perms);
            break;
        }
    }
    fclose(maps);
}

static void positive_case(void) {
    setenv("EXMBO_DLC_PROBE", "1", 1);
    add_signature();
    const uint64_t vtable = load64(0x122a9d0);
    const uint64_t toolkit = load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT);
    char before_vt[5], before_tk[5];
    char after_vt[5], after_tk[5];
    page_perms((uintptr_t)image + 0x122a9d0, before_vt);
    page_perms((uintptr_t)image + RUNTIME_DLC_PROBE_TOOLKIT_SLOT, before_tk);
    const int installed =
        runtime_dlc_probe_install(image, IMAGE_SIZE + 0x2000, "TESTPROBE", toolkit_lo, toolkit_hi);
    CHECK(installed == 1, "positive install failed (linked-container superset)");
    CHECK(load64(0x122a9d0) != vtable, "positive install left vtable unchanged");
    CHECK(load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT) != toolkit,
          "positive install left toolkit unchanged");
    char during_vt[5], during_tk[5];
    page_perms((uintptr_t)image + 0x122a9d0, during_vt);
    page_perms((uintptr_t)image + RUNTIME_DLC_PROBE_TOOLKIT_SLOT, during_tk);
    CHECK(strcmp(before_vt, during_vt) == 0, "install changed the vtable page protection");
    CHECK(strcmp(before_tk, during_tk) == 0, "install changed the toolkit page protection");

    typedef int32_t(ABI * Compare)(void *, const char *, const void *);
    typedef int32_t(ABI * Toolkit)(const void *, void *);
    Compare compare = (Compare)(uintptr_t)load64(0x122a9d0);
    Toolkit tool = (Toolkit)(uintptr_t)load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT);
    CHECK(compare(NULL, NULL, NULL) == 2, "comparator call-through did not return 2");
    CHECK(tool(NULL, NULL) == 7, "toolkit call-through did not return 7");

    /* Sentinel argument forwarding: the hook must pass rdi/rsi/rdx and rdi/rsi through
     * unchanged, not just the null values used above. */
    runtime_dlc_probe_test_set_original_addresses((uintptr_t)&sentinel_compare,
                                                  (uintptr_t)&sentinel_toolkit);
    int self_marker = 0x5a5a;
    const char label[] = "sentinel-label";
    int key_marker = 0xa5a5;
    CHECK(compare(&self_marker, label, &key_marker) == -0x12345,
          "comparator sentinel return not forwarded");
    CHECK(sentinel_self == &self_marker && sentinel_label == label &&
              sentinel_key == &key_marker,
          "comparator sentinel arguments not forwarded");
    CHECK(tool(&self_marker, &key_marker) == 0x23456,
          "toolkit sentinel return not forwarded");
    CHECK(sentinel_request == &self_marker && sentinel_response == &key_marker,
          "toolkit sentinel arguments not forwarded");

    runtime_dlc_probe_shutdown();
    CHECK(load64(0x122a9d0) == vtable, "shutdown did not restore vtable");
    CHECK(load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT) == toolkit,
          "shutdown did not restore toolkit");
    page_perms((uintptr_t)image + 0x122a9d0, after_vt);
    page_perms((uintptr_t)image + RUNTIME_DLC_PROBE_TOOLKIT_SLOT, after_tk);
    CHECK(strcmp(before_vt, after_vt) == 0, "shutdown did not restore vtable page protection");
    CHECK(strcmp(before_tk, after_tk) == 0, "shutdown did not restore toolkit page protection");
}

static void failure_protection_unknown(void) {
    prepare_install();
    const uint64_t vtable = load64(0x122a9d0);
    const uint64_t toolkit = load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT);
    runtime_dlc_probe_test_fail_protection(1);
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 0,
          "unknown protection installed");
    CHECK(load64(0x122a9d0) == vtable, "unknown protection changed vtable");
    CHECK(load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT) == toolkit,
          "unknown protection changed toolkit");
    CHECK(runtime_dlc_probe_test_slot_mask() == 0, "unknown protection left a slot marked");
    CHECK(runtime_dlc_probe_test_cleanup() == 0, "unknown protection armed cleanup");
    runtime_dlc_probe_test_clear_failures();
}

static void failure_write_before_store(void) {
    prepare_install();
    const uint64_t vtable = load64(0x122a9d0);
    const uint64_t toolkit = load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT);
    runtime_dlc_probe_test_fail_mprotect(1);
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 0,
          "write failure installed");
    CHECK(load64(0x122a9d0) == vtable, "write failure changed vtable");
    CHECK(load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT) == toolkit, "write failure changed toolkit");
    CHECK(runtime_dlc_probe_test_slot_mask() == 0, "write failure left a slot marked");
    runtime_dlc_probe_test_clear_failures();
}

static void failure_vtable_restore(void) {
    prepare_install();
    const uint64_t vtable = load64(0x122a9d0);
    const uint64_t toolkit = load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT);
    runtime_dlc_probe_test_fail_mprotect(2);
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 0,
          "vtable restore failure installed");
    CHECK(load64(0x122a9d0) == vtable, "vtable restore failure left the wrapper");
    CHECK(load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT) == toolkit,
          "vtable restore failure changed toolkit");
    CHECK(runtime_dlc_probe_test_slot_mask() == 0, "vtable restore failure left a slot marked");
    CHECK(runtime_dlc_probe_test_cleanup() == 0, "vtable restore failure armed cleanup");
    CHECK(runtime_dlc_probe_test_protection_dirty() == 1,
          "vtable restore failure did not record dirty protection");
    runtime_dlc_probe_test_clear_failures();
}

static void failure_toolkit_write_rollback_ok(void) {
    prepare_install();
    const uint64_t vtable = load64(0x122a9d0);
    const uint64_t toolkit = load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT);
    runtime_dlc_probe_test_fail_mprotect(3);
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 0,
          "toolkit write failure installed");
    CHECK(load64(0x122a9d0) == vtable, "toolkit write failure left the vtable wrapper");
    CHECK(load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT) == toolkit,
          "toolkit write failure changed toolkit");
    CHECK(runtime_dlc_probe_test_slot_mask() == 0, "toolkit write failure left a slot marked");
    CHECK(runtime_dlc_probe_test_cleanup() == 0, "toolkit write failure armed cleanup");
    runtime_dlc_probe_test_clear_failures();
}

static void failure_toolkit_restore(void) {
    prepare_install();
    const uint64_t vtable = load64(0x122a9d0);
    const uint64_t toolkit = load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT);
    runtime_dlc_probe_test_fail_mprotect(4);
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 0,
          "toolkit restore failure installed");
    CHECK(load64(0x122a9d0) == vtable, "toolkit restore failure left the vtable wrapper");
    CHECK(load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT) == toolkit,
          "toolkit restore failure left the toolkit wrapper");
    CHECK(runtime_dlc_probe_test_slot_mask() == 0, "toolkit restore failure left a slot marked");
    CHECK(runtime_dlc_probe_test_cleanup() == 0, "toolkit restore failure armed cleanup");
    CHECK(runtime_dlc_probe_test_protection_dirty() == 1,
          "toolkit restore failure did not record dirty protection");
    runtime_dlc_probe_test_clear_failures();
}

static void failure_rollback_retained(void) {
    prepare_install();
    const uint64_t vtable = load64(0x122a9d0);
    const uint64_t toolkit = load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT);
    /* vtable write calls 1-2 succeed; toolkit make-writable (call 3) and the vtable rollback
     * make-writable (call 4) fail, so the vtable wrapper remains installed with cleanup
     * armed and the originals still valid. */
    runtime_dlc_probe_test_fail_mprotect_mask((1u << 2) | (1u << 3));
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 0,
          "retained rollback installed");
    CHECK((runtime_dlc_probe_test_slot_mask() & 1) != 0,
          "retained rollback did not leave the vtable slot marked");
    CHECK(runtime_dlc_probe_test_cleanup() == 1, "retained rollback did not arm cleanup");
    CHECK(load64(RUNTIME_DLC_PROBE_TOOLKIT_SLOT) == toolkit,
          "retained rollback changed toolkit");
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 0,
          "retained cleanup allowed a reinstall");

    /* The original addresses must remain valid and the disabled wrapper must still forward. */
    runtime_dlc_probe_test_set_original_addresses((uintptr_t)&sentinel_compare,
                                                  (uintptr_t)&sentinel_toolkit);
    typedef int32_t(ABI * Compare)(void *, const char *, const void *);
    Compare hooked = (Compare)(uintptr_t)load64(0x122a9d0);
    int self_marker = 0x1111;
    const char label[] = "retained";
    int key_marker = 0x2222;
    CHECK(hooked(&self_marker, label, &key_marker) == -0x12345,
          "retained wrapper did not forward the original return");
    CHECK(sentinel_self == &self_marker && sentinel_label == label &&
              sentinel_key == &key_marker,
          "retained wrapper did not forward the original arguments");

    runtime_dlc_probe_test_clear_failures();
    runtime_dlc_probe_shutdown();
    CHECK(load64(0x122a9d0) == vtable, "retained wrapper was not restored on shutdown");
    CHECK(runtime_dlc_probe_test_slot_mask() == 0, "retained wrapper remained after shutdown");
    CHECK(runtime_dlc_probe_test_cleanup() == 0, "retained cleanup remained after shutdown");
}

static void readonly_shutdown_case(void) {
    prepare_install();
    const uint64_t vtable = load64(0x122a9d0);
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 1,
          "read-only case install failed");
    const long page = sysconf(_SC_PAGESIZE);
    const size_t page_size = page > 0 ? (size_t)page : 4096;
    void *vtable_page =
        (void *)((uintptr_t)(image + 0x122a9d0) & ~(uintptr_t)(page_size - 1));
    CHECK(mprotect(vtable_page, page_size, PROT_READ) == 0,
          "cannot make the vtable page read-only");
    char perms[5];
    page_perms((uintptr_t)image + 0x122a9d0, perms);
    CHECK(strncmp(perms, "r--", 3) == 0, "vtable page is not read-only");
    runtime_dlc_probe_shutdown();
    CHECK(load64(0x122a9d0) == vtable, "read-only shutdown did not restore the vtable");
    page_perms((uintptr_t)image + 0x122a9d0, perms);
    CHECK(strncmp(perms, "r--", 3) == 0, "read-only shutdown did not restore protection");
    mprotect(vtable_page, page_size, PROT_READ | PROT_WRITE | PROT_EXEC);
}

/* ---- synthetic cached-key tree (exercises the host walk, not guest code) ---- */

#define NODE_BASE 0x1200u
#define NODE_STRIDE 0x60u
#define NODE_STRING_BASE 0x3000u
#define NODE_STRING_STRIDE 0x40u

static unsigned char *node_at(int index) {
    return guest + NODE_BASE + (size_t)index * NODE_STRIDE;
}

/* The node layout the walk validates: right +0x00, left +0x08, key string at +0x10
 * (data/inline +0x18, size +0x28, capacity +0x30), record at +0x38. */
static void node_init(int index, const char *key, uint32_t status) {
    unsigned char *node = node_at(index);
    const size_t length = strlen(key);
    memset(node, 0, NODE_STRIDE);
    if (length <= 15) {
        memcpy(node + 0x18, key, length);
        const uint64_t capacity = 15;
        memcpy(node + 0x30, &capacity, sizeof capacity);
    } else {
        unsigned char *data = guest + NODE_STRING_BASE + (size_t)index * NODE_STRING_STRIDE;
        memcpy(data, key, length);
        const uint64_t pointer = (uintptr_t)data;
        memcpy(node + 0x18, &pointer, sizeof pointer);
        const uint64_t capacity = length;
        memcpy(node + 0x30, &capacity, sizeof capacity);
    }
    const uint64_t size = length;
    memcpy(node + 0x28, &size, sizeof size);
    memcpy(node + 0x38, &status, sizeof status);
    memset(node + 0x3C, 0x5a, 16); /* record key: matches the 0x5a caller key */
}

static void node_link(int parent, int side, int child) {
    const uint64_t value = child < 0 ? 0 : (uintptr_t)node_at(child);
    memcpy(node_at(parent) + (side ? 0x08 : 0x00), &value, sizeof value);
}

static void map_root(unsigned char *root) {
    memcpy(guest + 0x180 + 0xec0, &root, sizeof root);
}

static void set_record_status(int index, uint32_t status) {
    memcpy(node_at(index) + 0x38, &status, sizeof status);
}

static void set_record_key(int index, int byte) {
    memset(node_at(index) + 0x3C, byte, 16);
}

typedef int32_t(ABI * Compare)(void *, const char *, const void *);

static Compare installed_compare(void) {
    return (Compare)(uintptr_t)load64(0x122a9d0);
}

static void set_label(const char *text) {
    memset(guest + 0x400, 0, 0x20); /* label window; the caller key at 0x420 is separate */
    memcpy(guest + 0x400, text, strlen(text));
    memset(guest + 0x420, 0x5a, 16);
}

static void flags_case(void) {
    prepare_install();
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 1,
          "flags case install failed");
    const Compare compare = installed_compare();
    runtime_dlc_probe_test_set_original_addresses((uintptr_t)&fake_compare,
                                                  (uintptr_t)&sentinel_toolkit);
    fake_compare_ret = -1;

    void *self = guest + 0x100;
    void *cache = guest + 0x180;
    const char *label = (const char *)(guest + 0x400);
    const void *key = guest + 0x420;

    /* The real 16-character Rex label is a long inline string (capacity > 15). */
    node_init(0, "GUNDAMVSMBDLC001", 4);
    map_root(node_at(0));
    CHECK(compare(self, label, key) == -1, "flags original return not forwarded");
    const RuntimeDlcProbeFlags *flags = runtime_dlc_probe_test_flags();
    CHECK(flags->ret == -1, "flags ret mismatch");
    CHECK(flags->label_is_rex == 1, "Rex label not recognized");
    CHECK(flags->label_null == 0, "Rex label reported null");
    CHECK(flags->found == 1, "record not found");
    CHECK(flags->record_status == 4, "status 4 not reported");
    CHECK(flags->key_equal == 1, "matching key not reported equal");

    set_record_status(0, 1);
    CHECK(compare(self, label, key) == -1, "status 1 sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == 1 && flags->record_status == 1 && flags->key_equal == 1,
          "status 1/key match flags wrong");

    set_record_key(0, 0xa5);
    CHECK(compare(self, label, key) == -1, "key mismatch sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == 1 && flags->record_status == 1 && flags->key_equal == 0,
          "key mismatch flags wrong");

    /* Short inline key: found, and not the Rex label. */
    node_init(0, "AB", 4);
    set_label("AB");
    CHECK(compare(self, label, key) == -1, "short key sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->label_is_rex == 0 && flags->found == 1 && flags->record_status == 4 &&
              flags->key_equal == 1,
          "short key flags wrong");

    /* Long key through the node's data pointer. */
    node_init(0, "ABCDEFGHIJKLMNOPQRST", 4);
    set_label("ABCDEFGHIJKLMNOPQRST");
    CHECK(compare(self, label, key) == -1, "long key sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == 1 && flags->record_status == 4 && flags->key_equal == 1,
          "long key flags wrong");

    /* Tree miss: the label sorts after the only node, whose right link is null. */
    node_init(0, "AAAAAAAAAAAAAAAAAAAA", 4);
    set_label("ZZZZZZZZZZZZZZZZZZZZ");
    CHECK(compare(self, label, key) == -1, "missing key sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == 0 && flags->record_status == 0 && flags->key_equal == 0,
          "missing key flags wrong");

    set_label("GUNDAMVSMBDLC001");
    node_init(0, "GUNDAMVSMBDLC001", 4);
    map_root(node_at(0));

    CHECK(compare(self, NULL, NULL) == -1, "null label sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->label_null == 1 && flags->label_is_rex == -1 && flags->found == -1,
          "null label flags wrong");

    CHECK(compare(self, (const char *)0x1, key) == -1, "invalid label sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->label_is_rex == -1 && flags->found == -1, "invalid label flags wrong");

    CHECK(compare((void *)0x1, label, key) == -1, "invalid self sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->label_is_rex == 1 && flags->found == -1, "invalid self flags wrong");

    void *bad = (void *)0x1;
    map_root(bad);
    CHECK(compare(self, label, key) == -1, "invalid map sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == -1, "invalid map flags wrong");

    map_root(NULL);
    CHECK(compare(self, label, key) == -1, "absent map sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->label_is_rex == 1 && flags->found == 0 && flags->record_status == 0,
          "absent map flags wrong");
    map_root(node_at(0));

    memcpy((unsigned char *)self + 0x30, &bad, sizeof bad);
    CHECK(compare(self, label, key) == -1, "invalid cache sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->label_is_rex == 1 && flags->found == -1, "invalid cache flags wrong");
    memcpy((unsigned char *)self + 0x30, &cache, sizeof cache);

    void *absent = NULL;
    memcpy((unsigned char *)self + 0x30, &absent, sizeof absent);
    CHECK(compare(self, label, key) == -1, "absent cache sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == 0, "absent cache flags wrong");
    memcpy((unsigned char *)self + 0x30, &cache, sizeof cache);

    CHECK(compare(self, label, (const void *)0x1) == -1, "invalid key sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == 1 && flags->key_equal == -1, "invalid key flags wrong");

    /* A 16-byte prefix without the terminator at byte 16 is not the Rex label. */
    set_label("GUNDAMVSMBDLC001X");
    CHECK(compare(self, label, key) == -1, "long label sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->label_is_rex == 0 && flags->found == 0, "long label flags wrong");

    /* Unterminated inside the bounded window: no read, no verdict. */
    memset(guest + 0x400, 'A', 64);
    CHECK(compare(self, label, key) == -1, "unterminated label sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->label_is_rex == -1 && flags->found == -1, "unterminated label flags wrong");

    set_label("GUNDAMVSMBDLC001");
    runtime_dlc_probe_shutdown();
}

/* Deep-but-valid chain, cycle, depth cap and invalid links/data all fail closed. */
static void deep_tree_case(void) {
    prepare_install();
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 1,
          "deep tree install failed");
    const Compare compare = installed_compare();
    runtime_dlc_probe_test_set_original_addresses((uintptr_t)&fake_compare,
                                                  (uintptr_t)&sentinel_toolkit);
    fake_compare_ret = -1;
    void *self = guest + 0x100;
    const char *label = (const char *)(guest + 0x400);
    const void *key = guest + 0x420;
    char text[8];

    /* Descending left chain: querying the smallest key walks every node (depth 40 < 64). */
    for (int i = 0; i < 40; ++i) {
        snprintf(text, sizeof text, "k%03d", 999 - i);
        node_init(i, text, 4);
        node_link(i, 1, i + 1 < 40 ? i + 1 : -1);
    }
    map_root(node_at(0));
    set_label("k960");
    CHECK(compare(self, label, key) == -1, "deep chain sentinel failed");
    const RuntimeDlcProbeFlags *flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == 1 && flags->record_status == 4 && flags->key_equal == 1,
          "deep chain flags wrong");

    /* A 70-node chain exceeds the depth cap: fail closed. */
    for (int i = 0; i < 70; ++i) {
        snprintf(text, sizeof text, "k%03d", 999 - i);
        node_init(i, text, 4);
        node_link(i, 1, i + 1 < 70 ? i + 1 : -1);
    }
    map_root(node_at(0));
    set_label("k000");
    CHECK(compare(self, label, key) == -1, "depth cap sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == -1, "depth cap did not fail closed");

    /* A cycle is caught by the same depth bound. */
    node_init(0, "M", 4);
    node_link(0, 1, 0);
    map_root(node_at(0));
    set_label("A");
    CHECK(compare(self, label, key) == -1, "cycle sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == -1, "cycle did not fail closed");

    /* An unmapped left child fails closed. */
    node_init(0, "Z", 4);
    node_link(0, 1, -1);
    {
        const uint64_t invalid = 0x1;
        memcpy(node_at(0) + 0x08, &invalid, sizeof invalid);
    }
    map_root(node_at(0));
    set_label("A");
    CHECK(compare(self, label, key) == -1, "invalid child sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == -1, "invalid child did not fail closed");

    /* A long key whose data pointer is unmapped fails closed. */
    node_init(0, "ABCDEFGHIJKLMNOPQRST", 4);
    {
        const uint64_t invalid = 0x1;
        memcpy(node_at(0) + 0x18, &invalid, sizeof invalid);
    }
    map_root(node_at(0));
    set_label("ABCDEFGHIJKLMNOPQRST");
    CHECK(compare(self, label, key) == -1, "invalid key data sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == -1, "invalid key data did not fail closed");

    runtime_dlc_probe_shutdown();
}

/* A permissive validator must not be enough: dp_guest_ok itself rejects wrap-around. */
static void overflow_case(void) {
    prepare_install();
    runtime_dlc_probe_set_reader(guard_read);
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 1,
          "overflow install failed");
    const Compare compare = installed_compare();
    runtime_dlc_probe_test_set_original_addresses((uintptr_t)&fake_compare,
                                                  (uintptr_t)&sentinel_toolkit);
    fake_compare_ret = -1;

    void *self = guest + 0x100;
    const void *key = guest + 0x420;
    node_init(0, "GUNDAMVSMBDLC001", 4);
    map_root(node_at(0));
    set_label("GUNDAMVSMBDLC001");
    const char *label = (const char *)(guest + 0x400);

    /* label + 16 wraps: rejected before the reader is called. */
    guard_calls = 0;
    CHECK(compare(self, (const char *)(UINTPTR_MAX - 3), key) == -1, "label wrap sentinel failed");
    const RuntimeDlcProbeFlags *flags = runtime_dlc_probe_test_flags();
    CHECK(flags->label_is_rex == -1 && flags->found == -1, "label wrap not rejected");
    CHECK(guard_calls == 0, "wrapped label reached the reader");

    /* self + 0x30 wraps: rejected before the reader. */
    CHECK(compare((void *)(UINTPTR_MAX - 8), label, key) == -1, "self wrap sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->label_is_rex == 1 && flags->found == -1, "self wrap not rejected");

    /* key + 16 wraps: no key read, key_equal is unknown. */
    CHECK(compare(self, label, (const void *)(UINTPTR_MAX - 3)) == -1, "key wrap sentinel failed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == 1 && flags->key_equal == -1, "key wrap not rejected");

    runtime_dlc_probe_shutdown();
    runtime_dlc_probe_set_reader(test_read);
}

/* The production reader against real host memory, including memory the VMA tracker does not
 * know: stack, heap, private mmap, PROT_NONE, unmapped, straddling and near-top ranges. */
static void production_reader_case(void) {
    unsigned char out[64];
    const long page = sysconf(_SC_PAGESIZE);
    CHECK(page > 0, "page size");

    char stack_label[32] = "GUNDAMVSMBDLC001";
    memset(out, 0, sizeof out);
    CHECK(runtime_host_read((uintptr_t)stack_label, out, 17) == 0 &&
              !memcmp(out, stack_label, 17),
          "stack read failed");

    char *heap = malloc(64);
    CHECK(heap != NULL, "heap allocation failed");
    if (heap) {
        memcpy(heap, "GUNDAMVSMBDLC001X", 18);
        CHECK(runtime_host_read((uintptr_t)heap, out, 18) == 0 && !memcmp(out, heap, 18),
              "heap read failed");
        free(heap);
    }

    unsigned char *map = mmap(NULL, (size_t)page * 3, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(map != MAP_FAILED, "mmap failed");
    if (map != MAP_FAILED) {
        memset(map, 0x5a, (size_t)page * 3);
        CHECK(runtime_host_read((uintptr_t)map, out, 16) == 0 && out[0] == 0x5a,
              "mmap read failed");
        CHECK(mprotect(map + page, (size_t)page, PROT_NONE) == 0, "mprotect failed");
        CHECK(runtime_host_read((uintptr_t)(map + page), out, 1) == -1,
              "PROT_NONE page was read");
        CHECK(runtime_host_read((uintptr_t)(map + page - 8), out, 16) == -1,
              "straddling read was accepted");
        CHECK(munmap(map + page, (size_t)page) == 0, "munmap failed");
        CHECK(runtime_host_read((uintptr_t)(map + page), out, 1) == -1, "unmapped page was read");
        munmap(map, (size_t)page);
        munmap(map + (size_t)page * 2, (size_t)page);
    }

    CHECK(runtime_host_read(UINTPTR_MAX - 7, out, 16) == -1, "wrap near the top accepted");
    CHECK(runtime_host_read(UINTPTR_MAX, out, 1) == -1, "top-of-space read accepted");
    CHECK(runtime_host_read(UINTPTR_MAX - 15, out, UINTPTR_MAX) == -1, "huge wrap accepted");
    CHECK(runtime_host_read(0, out, 0) == -1, "zero-size read accepted");
}

/* The rc11-test6 failure replayed: the label is on the stack and the cached-key map is plain
 * malloc memory (both outside the guest VMA tracker). Production reader only. */
static void real_memory_override_case(void) {
    prepare_install();
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 1,
          "real-memory install failed");
    runtime_dlc_probe_set_reader(runtime_host_read);
    const Compare compare = installed_compare();
    runtime_dlc_probe_test_set_original_addresses((uintptr_t)&fake_compare,
                                                  (uintptr_t)&sentinel_toolkit);
    fake_compare_ret = -1;

    /* 0x38-byte node + 20-byte record + key bytes, one malloc block. */
    unsigned char *node = calloc(1, 0x38 + 20 + 64);
    CHECK(node != NULL, "node allocation failed");
    if (!node) {
        runtime_dlc_probe_shutdown();
        runtime_dlc_probe_set_reader(test_read);
        return;
    }
    char *key_data = (char *)(node + 0x38 + 20);
    memcpy(key_data, "GUNDAMVSMBDLC001", 16);
    const uint64_t data_pointer = (uintptr_t)key_data;
    const uint64_t key_size = 16;
    const uint64_t key_capacity = 16;
    const uint32_t status = 4;
    memcpy(node + 0x18, &data_pointer, sizeof data_pointer);
    memcpy(node + 0x28, &key_size, sizeof key_size);
    memcpy(node + 0x30, &key_capacity, sizeof key_capacity);
    memcpy(node + 0x38, &status, sizeof status);
    memset(node + 0x3C, 0xa5, 16); /* record key differs from the caller's */

    map_root(node);
    char stack_label[32];
    memcpy(stack_label, "GUNDAMVSMBDLC001", 17);
    /* Neither the stack label nor the malloc'd node is in the guest VMA tracker: this is the
     * rc11-test6 failure condition, and the reason the reader must not gate on it. */
    CHECK(runtime_memory_is_mapped((uintptr_t)stack_label, 17) == 0,
          "stack label unexpectedly tracked by the VMA validator");
    CHECK(runtime_memory_is_mapped((uintptr_t)node, 0x38) == 0,
          "malloc'd map unexpectedly tracked by the VMA validator");
    unsigned char caller_key[16];
    memset(caller_key, 0x5a, sizeof caller_key);

    CHECK(compare(guest + 0x100, stack_label, caller_key) == 2,
          "stack label/malloc map was not accepted");
    const RuntimeDlcProbeFlags *flags = runtime_dlc_probe_test_flags();
    CHECK(flags->label_is_rex == 1 && flags->found == 1 && flags->record_status == 4 &&
              flags->key_equal == 0 && flags->label_installed == 1 && flags->override == 1,
          "real-memory override flags wrong");

    /* The label ends exactly at a page boundary: the 64-byte copy straddles PROT_NONE, the
     * 17-byte fallback succeeds. */
    const long page = sysconf(_SC_PAGESIZE);
    unsigned char *pages = mmap(NULL, (size_t)page * 2, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(pages != MAP_FAILED, "edge mmap failed");
    if (pages != MAP_FAILED) {
        CHECK(mprotect(pages + page, (size_t)page, PROT_NONE) == 0, "edge mprotect failed");
        char *edge = (char *)(pages + page - 17);
        memcpy(edge, "GUNDAMVSMBDLC001", 17);
        CHECK(compare(guest + 0x100, edge, caller_key) == 2,
              "page-edge label was not accepted");
        flags = runtime_dlc_probe_test_flags();
        CHECK(flags->label_is_rex == 1 && flags->found == 1 && flags->override == 1,
              "page-edge flags wrong");
        munmap(pages, (size_t)page * 2);
    }

    free(node);
    runtime_dlc_probe_shutdown();
    runtime_dlc_probe_set_reader(test_read);
}

/* The one changed result: host-installed add-on, status 4, unverifiable key. */
static void override_case(void) {
    prepare_install();
    CHECK(runtime_dlc_probe_install(image, IMAGE_SIZE, "TESTPROBE", toolkit_lo, toolkit_hi) == 1,
          "override install failed");
    const Compare compare = installed_compare();
    runtime_dlc_probe_test_set_original_addresses((uintptr_t)&fake_compare,
                                                  (uintptr_t)&sentinel_toolkit);
    void *self = guest + 0x100;
    const char *label = (const char *)(guest + 0x400);
    const void *key = guest + 0x420;

    /* Installed, status 4, key mismatch, original -1 -> the status-4 class. */
    node_init(0, "GUNDAMVSMBDLC001", 4);
    set_record_key(0, 0xa5);
    map_root(node_at(0));
    set_label("GUNDAMVSMBDLC001");
    fake_compare_ret = -1;
    CHECK(compare(self, label, key) == 2, "installed add-on was not accepted");
    const RuntimeDlcProbeFlags *flags = runtime_dlc_probe_test_flags();
    CHECK(flags->ret == 2 && flags->found == 1 && flags->record_status == 4 &&
              flags->key_equal == 0 && flags->label_installed == 1 && flags->override == 1,
          "override flags wrong");

    /* Not an installed label: the original -1 is forwarded. */
    node_init(0, "NOTINSTALLED0000", 4);
    set_record_key(0, 0xa5);
    map_root(node_at(0));
    set_label("NOTINSTALLED0000");
    CHECK(compare(self, label, key) == -1, "non-installed add-on was accepted");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == 1 && flags->label_installed == 0 && flags->override == 0,
          "non-installed label flags wrong");

    /* Installed label but the record is not status 4. */
    node_init(0, "GUNDAMVSMBDLC001", 3);
    set_record_key(0, 0xa5);
    map_root(node_at(0));
    set_label("GUNDAMVSMBDLC001");
    CHECK(compare(self, label, key) == -1, "non-status-4 record was accepted");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->record_status == 3 && flags->override == 0, "status-3 override flags wrong");

    /* A miss stays the comparator's -2, including a null map root. */
    fake_compare_ret = -2;
    node_init(0, "GUNDAMVSMBDLC001", 4);
    map_root(node_at(0));
    set_label("ZZZ");
    CHECK(compare(self, label, key) == -2, "tree miss was not forwarded as -2");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == 0 && flags->override == 0, "tree miss override flags wrong");
    map_root(NULL);
    set_label("GUNDAMVSMBDLC001");
    CHECK(compare(self, label, key) == -2, "null map root was not forwarded as -2");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == 0 && flags->override == 0, "null root override flags wrong");

    /* An already-satisfied comparator (status 4, matching key) is not touched. */
    fake_compare_ret = 2;
    node_init(0, "GUNDAMVSMBDLC001", 4);
    map_root(node_at(0));
    set_label("GUNDAMVSMBDLC001");
    CHECK(compare(self, label, key) == 2, "satisfied comparator return changed");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == 1 && flags->key_equal == 1 && flags->override == 0,
          "satisfied comparator override flags wrong");

    /* Any other installed label is accepted too (not hardcoded to Rex). */
    fake_compare_ret = -1;
    node_init(0, "OTHERINSTALLED00", 4);
    set_record_key(0, 0xa5);
    map_root(node_at(0));
    set_label("OTHERINSTALLED00");
    CHECK(compare(self, label, key) == 2, "second installed add-on was not accepted");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->label_installed == 1 && flags->override == 1,
          "second installed add-on flags wrong");

    /* An unknown flag (-1) must never override: matching key with original -1. */
    fake_compare_ret = -1;
    node_init(0, "GUNDAMVSMBDLC001", 4);
    map_root(node_at(0));
    set_label("GUNDAMVSMBDLC001");
    CHECK(compare(self, label, key) == -1, "matching-key -1 was overridden");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->key_equal == 1 && flags->override == 0, "matching-key -1 flags wrong");

    /* An invalid record walk (found=-1) must never override. */
    map_root((unsigned char *)0x1);
    CHECK(compare(self, label, key) == -1, "invalid walk was overridden");
    flags = runtime_dlc_probe_test_flags();
    CHECK(flags->found == -1 && flags->override == 0, "invalid walk override flags wrong");

    runtime_dlc_probe_shutdown();
}

static void sha_kat(void) {
    static const uint8_t expected[32] = {
        0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae,
        0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61,
        0xf2, 0x00, 0x15, 0xad};
    uint8_t digest[32];
    runtime_dlc_probe_test_sha256("abc", 3, digest);
    CHECK(memcmp(digest, expected, sizeof digest) == 0, "SHA-256 known-answer test failed");
}

int main(void) {
    sha_kat();
    if (!map_image()) {
        printf("FAIL: cannot map the test image\n");
        return 1;
    }
    gate_case();
    reset_image();
    refusal_cases();
    reset_image();
    failure_protection_unknown();
    failure_write_before_store();
    failure_vtable_restore();
    failure_toolkit_write_rollback_ok();
    failure_toolkit_restore();
    failure_rollback_retained();
    reset_image();
    flags_case();
    reset_image();
    deep_tree_case();
    reset_image();
    overflow_case();
    reset_image();
    production_reader_case();
    reset_image();
    real_memory_override_case();
    reset_image();
    override_case();
    reset_image();
    positive_case();
    reset_image();
    readonly_shutdown_case();
    unmap_image();
    unsetenv("EXMBO_DLC_PROBE");
    if (failures) {
        printf("dlc-probe-test: %d failure(s)\n", failures);
        return 1;
    }
    printf("dlc-probe-test: ok\n");
    return 0;
}
