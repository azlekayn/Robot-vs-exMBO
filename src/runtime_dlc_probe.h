/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef EXMBO_RUNTIME_DLC_PROBE_H
#define EXMBO_RUNTIME_DLC_PROBE_H
#include <stddef.h>
#include <stdint.h>

/* Installed add-on ownership check for the cached-key comparator (installed by default).
 *
 * The cached-key comparator vtable slot at 0x122a9d0 (function 0x32e150) is replaced by a
 * call-through hook when the title, image size, code windows and pointer slots match the
 * verified EU/US 01.15 image exactly. EXMBO_DLC_STRICT=1 opts out entirely: nothing is
 * installed and the game runs exactly as without this file.
 *
 * The hook calls the original comparator with the original arguments and changes only one
 * result. When the original returns -1 (the key could not be verified), the read-only host
 * walk found a record with the host's installed status (4), the cached key did not match, and
 * the label is an add-on that the host's own addcont scan listed as installed, the hook
 * returns 2 -- the comparator's own "status 4, owned" class. No key is synthesized, the
 * map/record is never written, and every other return (-2, 0, 1, 2, and any other -1) is
 * forwarded unchanged, so an add-on the host did not install is never unlocked.
 *
 * EXMBO_DLC_PROBE=1 keeps the verbose per-call diagnostics (and installs the NpToolkit2
 * call-through hook at 0x14963b0, call site 0xd1313). The comparator flags
 * label_is_rex/label_null/label_installed/found/record_status/key_equal/override are derived
 * only from bounded copies of guest memory (no direct dereference, no guest code). Nothing printed contains label or key bytes,
 * paths or addresses. Any signature mismatch installs nothing and logs one line. */
int runtime_dlc_probe_install(unsigned char *image, size_t size, const char *serial,
                              uintptr_t toolkit_lo, uintptr_t toolkit_hi);

/* Restores both slots and their page protection. Idempotent; also registered with atexit. */
void runtime_dlc_probe_shutdown(void);

/* Fault-free guest-memory reader supplied by the loader (runtime_host_read). Every label,
 * cache pointer, map node, key and record is copied through it, so guest stacks and module
 * images that the VMA tracker does not know are readable. NULL means fail closed: the flags
 * stay unknown (-1) and no guest byte is read. */
typedef int (*RuntimeDlcProbeReader)(uintptr_t address, void *dst, size_t size);
void runtime_dlc_probe_set_reader(RuntimeDlcProbeReader reader);

/* The host's installed-add-on label test (runtime_content_addon_installed). Supplied by the
 * loader; NULL means no cross-check and therefore no override. */
typedef int (*RuntimeDlcProbeAddonInstalled)(const char *label);
void runtime_dlc_probe_set_addon_check(RuntimeDlcProbeAddonInstalled check);

/* The pointer slot the game loads for getServiceEntitlements (image offset). */
#define RUNTIME_DLC_PROBE_TOOLKIT_SLOT 0x14963b0u

typedef struct {
    int32_t ret;
    int label_is_rex;
    int label_null;
    int label_installed;
    int found;
    uint32_t record_status;
    int key_equal;
    int override;
} RuntimeDlcProbeFlags;

#ifdef DLC_PROBE_TESTING
void runtime_dlc_probe_test_sha256(const void *data, size_t size, uint8_t out[32]);
int runtime_dlc_probe_test_add_signature(const char *serial, uint64_t image_size,
                                         const uint8_t callback_hash[32],
                                         const uint8_t callsite_hash[32],
                                         const uint8_t comparator_hash[32]);
void runtime_dlc_probe_test_reset(void);
void runtime_dlc_probe_test_fail_protection(int on);
void runtime_dlc_probe_test_fail_mprotect(int call);
void runtime_dlc_probe_test_fail_mprotect_mask(unsigned mask);
void runtime_dlc_probe_test_clear_failures(void);
void runtime_dlc_probe_test_set_original_addresses(uintptr_t compare, uintptr_t toolkit);
const RuntimeDlcProbeFlags *runtime_dlc_probe_test_flags(void);
int runtime_dlc_probe_test_slot_mask(void);
int runtime_dlc_probe_test_cleanup(void);
int runtime_dlc_probe_test_protection_dirty(void);
#endif

#endif
