// SPDX-License-Identifier: GPL-2.0-or-later
//
// Runtime-side gate for the versioned connection-class call (R3 F1). The new runtime resolves
// only exmbonet_connection_class_v3; a module without it is exactly a null query here and gets
// no call. The helper also refuses a short buffer and a mismatched ABI before trusting a class.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "runtime_net_class.h"

static int failures = 0;

static void Check(int ok, const char *what) {
    if (!ok) {
        printf("FAIL %s\n", what);
        ++failures;
    }
}

static int calls = 0;
static int next_rc = 0;
static uint32_t set_abi = SANCTUARYNET_CONNECTION_CLASS_ABI;
static uint32_t set_valid = 1;
static uint32_t set_reason = 0;
static uint32_t set_frames = 7;
static uint32_t set_loss_known = 1;

static int fake_query(SanctuaryNetConnectionClass *out, uint32_t size) {
    ++calls;
    if (size < sizeof(SanctuaryNetConnectionClass)) {
        return -1;
    }
    out->abi = set_abi;
    out->valid = set_valid;
    out->reason = set_reason;
    out->suggested_frames = set_frames;
    out->loss_known = set_loss_known;
    return next_rc;
}

int main(void) {
    SanctuaryNetConnectionClass cls;

    /* A module without the versioned entry point: no call, no class. */
    memset(&cls, 0xA5, sizeof(cls));
    SanctuaryNetConnectionClass untouched = cls;
    calls = 0;
    Check(runtime_net_class_query(NULL, &cls, (uint32_t)sizeof(cls)) == 0,
          "old module: no versioned symbol returns no class");
    Check(calls == 0, "old module: never called");
    Check(memcmp(&cls, &untouched, sizeof(cls)) == 0, "old module: buffer untouched");

    /* A short buffer is refused before the callee can write. */
    {
        unsigned char buffer[128];
        unsigned char expected[128];
        memset(buffer, 0x5A, sizeof(buffer));
        memcpy(expected, buffer, sizeof(buffer));
        calls = 0;
        Check(runtime_net_class_query(fake_query,
                                      (SanctuaryNetConnectionClass *)buffer,
                                      (uint32_t)sizeof(SanctuaryNetConnectionClass) - 4) == 0,
              "short buffer: no class");
        Check(calls == 0, "short buffer: callee not called");
        Check(memcmp(buffer, expected, sizeof(buffer)) == 0, "short buffer: untouched");
    }

    /* A valid class is passed through. */
    next_rc = 0;
    set_abi = SANCTUARYNET_CONNECTION_CLASS_ABI;
    set_valid = 1;
    set_reason = 0;
    set_frames = 7;
    set_loss_known = 1;
    Check(runtime_net_class_query(fake_query, &cls, (uint32_t)sizeof(cls)) == 7,
          "valid class: frames pass through");

    /* A valid class with no measured loss window is capped at 12, then clamped to 20. */
    set_frames = 20;
    set_loss_known = 0;
    Check(runtime_net_class_query(fake_query, &cls, (uint32_t)sizeof(cls)) == 12,
          "unknown loss: capped at 12");
    set_loss_known = 1;
    Check(runtime_net_class_query(fake_query, &cls, (uint32_t)sizeof(cls)) == 20,
          "known loss: 20 allowed");
    set_frames = 2;
    Check(runtime_net_class_query(fake_query, &cls, (uint32_t)sizeof(cls)) == 4,
          "low class: clamped to the floor");

    /* A named refusal becomes its negative reason; no guessed delay. */
    set_valid = 0;
    set_reason = SANCTUARYNET_CLASS_REASON_SAMPLES;
    Check(runtime_net_class_query(fake_query, &cls, (uint32_t)sizeof(cls)) ==
              -SANCTUARYNET_CLASS_REASON_SAMPLES,
          "named refusal: negative reason");
    set_reason = 0;
    Check(runtime_net_class_query(fake_query, &cls, (uint32_t)sizeof(cls)) ==
              -SANCTUARYNET_CLASS_REASON_SAMPLES,
          "unnamed refusal: samples reason");

    /* A callee that reports another ABI, or fails, leaves no usable class. */
    set_valid = 1;
    set_abi = 2;
    Check(runtime_net_class_query(fake_query, &cls, (uint32_t)sizeof(cls)) == 0,
          "callee ABI mismatch: no class");
    set_abi = SANCTUARYNET_CONNECTION_CLASS_ABI;
    next_rc = -1;
    Check(runtime_net_class_query(fake_query, &cls, (uint32_t)sizeof(cls)) == 0,
          "callee failure: no class");

    printf("runtime-net-class-test: %s\n", failures == 0 ? "ok" : "FAILED");
    return failures == 0 ? 0 : 1;
}
