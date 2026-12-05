/* Fiber switching: ucontext on POSIX (behaviour unchanged) and Win32 fibers on
 * Windows. See fiber.h for the stack-size/address contract. */
#include "fiber.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32

/* ConvertThreadToFiber is once per thread; this handle belongs to the runtime
 * thread that drives guest fibers (the pad or game thread). */
static __thread void *thread_fiber;

static void CALLBACK fiber_trampoline(void *parameter) {
    SanctuaryFiber *fiber = parameter;
    fiber->entry(fiber->arg);
    SwitchToFiber(thread_fiber);
}

static int ensure_thread_fiber(void) {
    if (thread_fiber) return 0;
    void *converted = ConvertThreadToFiberEx(NULL, FIBER_FLAG_FLOAT_SWITCH);
    if (!converted) {
        if (GetLastError() == ERROR_ALREADY_FIBER) {
            converted = GetCurrentFiber();
        } else {
            return -1;
        }
    }
    thread_fiber = converted;
    return 0;
}

int sanctuary_fiber_create(SanctuaryFiber *fiber, void (*entry)(void *), void *arg,
                           void *stack, size_t stack_size) {
    (void)stack; /* Win32 fibers allocate their own stack; the size is kept. */
    if (!fiber || !entry || !stack || stack_size < 4096) return -1;
    if (ensure_thread_fiber()) return -1;
    fiber->entry = entry;
    fiber->arg = arg;
    /* Commit the guest's stack size and keep 64 KiB in reserve: the same
     * headroom the guest main stack gets in probe.c. */
    fiber->handle = CreateFiberEx(stack_size, stack_size + 64 * 1024,
                                  FIBER_FLAG_FLOAT_SWITCH, fiber_trampoline, fiber);
    return fiber->handle ? 0 : -1;
}

void sanctuary_fiber_switch(SanctuaryFiber *from, SanctuaryFiber *to) {
    (void)from; /* SwitchToFiber saves the current context in the OS fiber. */
    if (!to || !to->handle) return;
    /* A guest fiber may be created on one thread and run from another (the battle thread runs
     * fibers a loader created). SwitchToFiber needs the running thread to be a fiber too:
     * without it, it treats the TEB's version field as the current fiber and writes through it. */
    if (ensure_thread_fiber()) {
        fputs("STOP: cannot convert this thread to a fiber\n", stderr);
        exit(21);
    }
    SwitchToFiber(to->handle);
}

void sanctuary_fiber_yield(SanctuaryFiber *from) {
    (void)from;
    if (thread_fiber) SwitchToFiber(thread_fiber);
}

void sanctuary_fiber_destroy(SanctuaryFiber *fiber) {
    if (!fiber || !fiber->handle) return;
    if (fiber->handle == GetCurrentFiber()) return; /* never delete the live fiber */
    DeleteFiber(fiber->handle);
    fiber->handle = NULL;
}

#else /* POSIX: ucontext, unchanged from the original runtime_exvs.c code. */

static __thread ucontext_t thread_context;

static void fiber_trampoline(unsigned int high, unsigned int low) {
    SanctuaryFiber *fiber = (SanctuaryFiber *)(((uintptr_t)high << 32) | (uintptr_t)low);
    fiber->entry(fiber->arg);
    swapcontext(&fiber->context, &thread_context);
    for (;;) { /* a finished fiber must not be resumed */ }
}

int sanctuary_fiber_create(SanctuaryFiber *fiber, void (*entry)(void *), void *arg,
                           void *stack, size_t stack_size) {
    if (!fiber || !entry || !stack || stack_size < 4096) return -1;
    if (getcontext(&fiber->context)) return -1;
    fiber->context.uc_stack.ss_sp = stack;
    fiber->context.uc_stack.ss_size = stack_size;
    fiber->context.uc_link = NULL;
    fiber->entry = entry;
    fiber->arg = arg;
    makecontext(&fiber->context, (void (*)(void))fiber_trampoline, 2,
                (unsigned int)((uintptr_t)fiber >> 32), (unsigned int)(uintptr_t)fiber);
    return 0;
}

void sanctuary_fiber_switch(SanctuaryFiber *from, SanctuaryFiber *to) {
    swapcontext(from ? &from->context : &thread_context, &to->context);
}

void sanctuary_fiber_yield(SanctuaryFiber *from) {
    swapcontext(&from->context, &thread_context);
}

void sanctuary_fiber_destroy(SanctuaryFiber *fiber) {
    (void)fiber; /* the guest stack and the embedded context are caller-owned */
}

#endif
