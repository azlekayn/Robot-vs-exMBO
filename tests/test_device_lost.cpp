// SPDX-License-Identifier: GPL-2.0-or-later
// The device-lost ring and its log lines (vk_device_lost.h): the report a tester's bundle carries
// names the last 8 submitted passes, draws and dispatches, so this checks the order, the wrap and
// the wording. No game, Vulkan device or window required.

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "sanctuary_toggles.h"
#include "video_core/renderer_vulkan/vk_device_lost.h"

using namespace Vulkan;

namespace {
DeviceLostRecord Records[DEVICE_LOST_RECORDS];

/// Fails with both strings, so a wording change shows what it became.
void ExpectLine(const DeviceLostRecord& record, const char* want) {
    const std::string got = DescribeDeviceLostRecord(record);
    if (got != want) {
        std::printf("device-lost line:\n  want %s\n  got  %s\n", want, got.c_str());
        std::fflush(stdout);
        std::abort();
    }
}
}

int main() {
#ifdef _WIN32
    _set_error_mode(_OUT_TO_STDERR);
#endif
    SanctuaryStats::gpu_frames.store(5);

    NotePass(1920, 1080, 0x1234, 0x5678, true);
    NoteDraw(false, true, 0x1234, 0x5678, 6, 1);
    NoteDispatch(false, 0x9abc, 120, 68, 1);
    NoteDispatch(true, 0x9abc, 0, 0, 0);
    NoteDraw(true, false, 0x1234, 0, 4096, 0);

    // Oldest first, and every record carries the frame the GPU command thread was on.
    u32 count = SnapshotDeviceLostRecords(Records, DEVICE_LOST_RECORDS);
    assert(count == 5);
    for (u32 i = 0; i < count; ++i) {
        assert(Records[i].frame == 5);
    }
    assert(Records[0].kind == DeviceLostKind::Pass);
    assert(Records[0].width == 1920 && Records[0].height == 1080);
    assert(Records[2].kind == DeviceLostKind::Dispatch);
    assert(Records[3].kind == DeviceLostKind::IndirectDispatch);
    assert(Records[4].kind == DeviceLostKind::IndirectDraw);

    // The wording the report prints: one line per record, hashes in hex, no trailing noise.
    ExpectLine(Records[0], "frame 5 pass 1920x1080 depth vs 0000000000001234 ps 0000000000005678");
    ExpectLine(Records[1], "frame 5 draw indexed, 6x1 vs 0000000000001234 ps 0000000000005678");
    ExpectLine(Records[2], "frame 5 direct dispatch 120x68x1 groups cs 0000000000009abc");
    ExpectLine(Records[3],
               "frame 5 indirect dispatch (workgroup counts in guest memory) cs 0000000000009abc");
    ExpectLine(Records[4], "frame 5 indirect draw, up to 4096 vs 0000000000001234 ps 0000000000000000");

    // A pass without depth says so; MSAA and depth are what the report uses to spot the pass.
    NotePass(1280, 720, 0x11, 0x22, false);
    count = SnapshotDeviceLostRecords(Records, DEVICE_LOST_RECORDS);
    assert(count == 6);
    ExpectLine(Records[5], "frame 5 pass 1280x720 vs 0000000000000011 ps 0000000000000022");

    // The ring keeps the newest 8: with 6 older records and 10 new ones, the first 8 fall out.
    SanctuaryStats::gpu_frames.store(6);
    for (u32 i = 0; i < 10; ++i) {
        NoteDraw(false, false, u64(i), 0, 3, 1);
    }
    count = SnapshotDeviceLostRecords(Records, DEVICE_LOST_RECORDS);
    assert(count == 8);
    assert(Records[0].vertex_shader == 2); // draws 0 and 1, and the six earlier records, are gone
    assert(Records[7].vertex_shader == 9);
    assert(Records[7].frame == 6);

    // Asking for fewer copies than the ring holds only copies that many.
    assert(SnapshotDeviceLostRecords(Records, 2) == 2);

    std::puts("device-lost ring: ok");
    return 0;
}
