/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef EXMBO_RUNTIME_ROLLBACK_DIAG_H
#define EXMBO_RUNTIME_ROLLBACK_DIAG_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Phase 2 input-timing instrumentation. Installs read-only vtable hooks for the local input
 * generate step, the remote input receive step and both GetKeyBlockSlot implementations, but
 * only when the existing net diagnostics are on, the title is in the per-title signature
 * table, the image size matches, every hooked byte matches, every whole-function/layout
 * window matches, and every vtable slot matches exactly. This verifies the object offsets the
 * hooks read and the RD_TICK reference on the real EU and US images. Any mismatch installs no
 * hooks: the game runs normally and one input/hook_unavailable record explains why.
 *
 * The hooks call the game's original functions unchanged and enqueue only small numeric
 * records through the lock-free ring in sanctuary_net_diag.cpp. They never take a lock,
 * allocate, or do file I/O on the game thread. */
int runtime_rollback_diag_install(unsigned char *image, size_t size, const char *serial);

/* Second stage, after the ISA rewrite: the receive adapter calls Update directly at
 * 0x3804af, so the 0x122de18 vtable slot alone never fires.  Redirects that call to a stub in
 * the probe's executable hook page (16 bytes).  No-op unless the title/vtable install succeeded
 * and the call-site bytes still target Update. */
int runtime_rollback_diag_install_site(unsigned char *image, size_t size,
                                       unsigned char *stub, size_t stub_size);

/* One controller sample. Called from the pad read path; no work unless hooks are installed. */
void runtime_rollback_diag_pad_sample(int player, int connected);

/* Restores the original vtable slots and their page protection. Safe to call twice; also
 * registered with atexit. */
void runtime_rollback_diag_shutdown(void);

#ifdef RD_TESTING
/* Shipped-test support: only the net-diag test object compiles with RD_TESTING, so the
 * production binary has no way to inject a title or digest. */
void runtime_rollback_diag_test_sha256(const void *data, size_t size, uint8_t out[32]);
void runtime_rollback_diag_test_add_title(
    const char *serial, const char *label, uint64_t image_size,
    const uint8_t execute_hash[32], const uint8_t update_hash[32],
    const uint8_t slot_hash[32], const uint8_t execute_body_hash[32],
    const uint8_t update_body_hash[32], const uint8_t tick_ref_hash[32]);
void runtime_rollback_diag_test_set_mapped(int (*fn)(uintptr_t, uint64_t));
int64_t runtime_rollback_diag_test_state_hash(const void *flow, size_t flow_size,
                                              const void *app, size_t app_size);
uint32_t runtime_rollback_diag_test_update_site(void);
uint32_t runtime_rollback_diag_test_read_chunk(void);
void runtime_rollback_diag_test_set_state_every(uint32_t every);
/* Derivation used for the desync check's label: gen - ((gen - cursor) & 0xff), -1 when the
 * generate leg is unavailable. */
int32_t runtime_rollback_diag_test_con_linear(int32_t gen_serial, int32_t serial);
/* How many times the state_hash sampler fired (tests the state_hash cadence). */
uint32_t runtime_rollback_diag_test_state_samples(void);
/* The label the state_hash sampler last fired on (the linear consumed serial). */
int32_t runtime_rollback_diag_test_last_state_serial(void);
void runtime_rollback_diag_test_set_reader(int64_t (*fn)(uintptr_t, void *, uint64_t));
#ifndef _WIN32
void runtime_rollback_diag_test_set_page_protection(int (*fn)(uintptr_t));
#endif
#endif

#ifdef __cplusplus
}
#endif

#endif
