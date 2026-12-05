/* Minimal cooperative fiber switching for the HLE runtime: ucontext on POSIX,
 * Win32 fibers on Windows. The guest (PS4 code) allocates the fiber stack and
 * calls SceFiber; this layer only needs "run entry(arg) on a stack, switch in
 * and out". Linux keeps the ucontext path unchanged.
 *
 * Windows note: CreateFiberEx owns the stack, so the guest-provided `stack`
 * pointer cannot be used as the fiber stack. The same stack_size is committed
 * (plus 64 KiB of reserve, the headroom the main-stack entry also relies on)
 * and the address is not preserved; no guest code has been observed to depend
 * on the SceFiber stack address. */
#ifndef EXMBO_FIBER_H
#define EXMBO_FIBER_H

#include <stddef.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <ucontext.h>
#endif

typedef struct SanctuaryFiber {
#ifdef _WIN32
    void *handle;
#else
    ucontext_t context;
#endif
    void (*entry)(void *);
    void *arg;
} SanctuaryFiber;

/* Returns 0 on success, -1 if the fiber cannot be created. `entry` is host
 * code (it may call guest code); `stack`/`stack_size` is the guest stack. */
int sanctuary_fiber_create(SanctuaryFiber *fiber, void (*entry)(void *), void *arg,
                           void *stack, size_t stack_size);

/* Saves the current context in `from` (NULL: the calling thread) and resumes
 * `to`. */
void sanctuary_fiber_switch(SanctuaryFiber *from, SanctuaryFiber *to);

/* Resumes the calling thread from `from`; used when a fiber finishes. */
void sanctuary_fiber_yield(SanctuaryFiber *from);

/* Releases the fiber. Must not be called on the currently running fiber. */
void sanctuary_fiber_destroy(SanctuaryFiber *fiber);

#endif
