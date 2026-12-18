/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Runtime side of the connection-class call. Kept as a small pure function so the mixed-version
 * and refusal decisions are unit-tested without loading a module:
 *   - a module without the versioned entry point is exactly `query == NULL` (return 0, no call);
 *   - a short or mismatched buffer is refused before any write (return 0);
 *   - a named transport refusal becomes its negative reason;
 *   - a valid class is clamped and capped. */
#ifndef RUNTIME_NET_CLASS_H
#define RUNTIME_NET_CLASS_H
#include <stdint.h>
#include <string.h>
#include "gpu/bbnet/bbnet.h"
#include "runtime_smart_delay.h"

static inline int runtime_net_class_query(SanctuaryNetConnectionClassFn query,
                                          SanctuaryNetConnectionClass *out, uint32_t size) {
    if (query == NULL || out == NULL || size < sizeof(SanctuaryNetConnectionClass)) return 0;
    memset(out, 0, size);
    out->abi = SANCTUARYNET_CONNECTION_CLASS_ABI;
    if (query(out, size) != 0) return 0;
    if (out->abi != SANCTUARYNET_CONNECTION_CLASS_ABI) return 0;
    if (!out->valid) {
        const int reason = (int)out->reason;
        return reason > 0 ? -reason : -SANCTUARYNET_CLASS_REASON_SAMPLES;
    }
    int frames = (int)out->suggested_frames;
    if (!out->loss_known && frames > EXMBO_SMART_DELAY_CLASS_CAP_NO_LOSS)
        frames = EXMBO_SMART_DELAY_CLASS_CAP_NO_LOSS;
    if (frames < EXMBO_SMART_DELAY_MIN) frames = EXMBO_SMART_DELAY_MIN;
    if (frames > EXMBO_SMART_DELAY_MAX) frames = EXMBO_SMART_DELAY_MAX;
    return frames;
}
#endif
