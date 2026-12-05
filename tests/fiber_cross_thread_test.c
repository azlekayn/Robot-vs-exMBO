/* A fiber created on one thread and run from another (sceFiberRun allows it). On Windows the
 * running thread was never converted to a fiber, so SwitchToFiber read the TEB's version field as
 * the current fiber and wrote through it (the rc8 battle-load crash, KERNELBASE 0xc0000005).
 * Build: cc -I src tests/fiber_cross_thread_test.c src/runtime_fiber.c -lpthread */
#include "fiber.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

static SanctuaryFiber fiber;
static char stack[256 * 1024];
static int steps;

static void body(void *arg) {
    (void)arg;
    steps = 1;
    sanctuary_fiber_yield(&fiber); /* back to whichever thread ran it */
    steps = 2;
    sanctuary_fiber_yield(&fiber);
    for (;;) {}
}

static void *creator(void *arg) {
    (void)arg;
    if (sanctuary_fiber_create(&fiber, body, NULL, stack, sizeof(stack))) {
        fputs("FAIL: fiber create\n", stderr);
        exit(1);
    }
    return NULL;
}

static void *runner(void *arg) {
    (void)arg;
    sanctuary_fiber_switch(NULL, &fiber); /* this thread never created a fiber */
    if (steps != 1) { fputs("FAIL: first run\n", stderr); exit(1); }
    sanctuary_fiber_switch(NULL, &fiber);
    if (steps != 2) { fputs("FAIL: second run\n", stderr); exit(1); }
    return NULL;
}

int main(void) {
    pthread_t a, b;
    if (pthread_create(&a, NULL, creator, NULL) || pthread_join(a, NULL)) return 1;
    if (pthread_create(&b, NULL, runner, NULL) || pthread_join(b, NULL)) return 1;
    puts("fiber-cross-thread-ok");
    return 0;
}
