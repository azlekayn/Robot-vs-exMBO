/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The C runtime's entry points for the GPU and network layers (gpu/shim, gpu/bbnet,
 * gpu/shadps4).
 *
 * Those layers used to repeat an ad-hoc `extern "C"` block in every translation unit that
 * needed one of these; a signature change could therefore go unnoticed until link time. The
 * definitions live in src/runtime*.c and src/probe.c (the prototypes are also in
 * src/runtime.h, which is the whole C runtime's header and pulls in the guest ABI types these
 * layers do not want). Include from C: the declarations are plain C.
 */
#ifndef EXMBO_RUNTIME_HOST_API_H
#define EXMBO_RUNTIME_HOST_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* src/runtime_memory.c: a GPU map/unmap/invalidate callback (the runtime's GpuRange). */
typedef void (*RuntimeGpuRange)(uintptr_t address, uint64_t size);

int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
int runtime_memory_write_backing(uintptr_t address, const void *data, uint64_t size);
uint64_t runtime_memory_clamp(uintptr_t address, uint64_t size);
int runtime_memory_region(uintptr_t address, uintptr_t *start, uintptr_t *end, int *mapped);
void runtime_memory_gpu_protect(uintptr_t address, uint64_t size, int read, int write);
void runtime_memory_set_gpu_hooks(RuntimeGpuRange map, RuntimeGpuRange unmap,
                                  RuntimeGpuRange invalidate);

/* src/runtime_kernel.c: one clock for guest and GPU timestamps, and the guest errno slot. */
int32_t *runtime_errno(void);
uint64_t runtime_process_time_us(void);
uint64_t runtime_process_time_counter(void);
uint64_t runtime_tsc_frequency(void);
uint64_t runtime_read_tsc(void);

/* src/runtime_thread.c: attaches the calling host thread to the guest (GS base, TLS). */
void runtime_thread_attach_host(const char *name);

/* src/runtime_file.c: a guest path to the host path the file APIs open. */
int runtime_file_translate(const char *guest, char *out, size_t size);

/* src/runtime.c: the exit counters (and the ISA site report), as on the guest's own exit. */
void runtime_report(void);

/* src/probe.c: starts run.py again and ends this process (the in-game settings menu). */
void runtime_restart(void);

#ifdef __cplusplus
}
#endif
#endif /* EXMBO_RUNTIME_HOST_API_H */
