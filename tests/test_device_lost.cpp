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

    // The ring keeps the newest DEVICE_LOST_RECORDS: with 6 older records and 10 new ones, all
    // 16 still fit, and the oldest record is a draw from this frame.
    SanctuaryStats::gpu_frames.store(6);
    for (u32 i = 0; i < 10; ++i) {
        NoteDraw(false, false, u64(i), 0, 3, 1);
    }
    count = SnapshotDeviceLostRecords(Records, DEVICE_LOST_RECORDS);
    assert(count == 16);
    assert(Records[0].vertex_shader == 0x1234); // the first pass is still there
    assert(Records[6].vertex_shader == 0);
    assert(Records[15].vertex_shader == 9);
    assert(Records[15].frame == 6);

    // Fill past the ring: only the newest 64 records remain.
    SanctuaryStats::gpu_frames.store(7);
    for (u32 i = 0; i < 70; ++i) {
        NoteDraw(false, false, u64(100 + i), 0, 1, 1);
    }
    count = SnapshotDeviceLostRecords(Records, DEVICE_LOST_RECORDS);
    assert(count == DEVICE_LOST_RECORDS);
    assert(Records[0].vertex_shader == 100 + (70 - DEVICE_LOST_RECORDS));
    assert(Records[DEVICE_LOST_RECORDS - 1].vertex_shader == 169);

    // Asking for fewer copies than the ring holds only copies that many.
    assert(SnapshotDeviceLostRecords(Records, 2) == 2);

    // Frame summaries: NoteFrame publishes the counters of the frame that ended. The earlier
    // records were all on frame 7, so a boundary at 8 reports frame 7.
    SanctuaryStats::gpu_frames.store(7);
    NoteFrame(8);
    DeviceLostFrame frames[DEVICE_LOST_FRAMES]{};
    u32 frame_count = SnapshotDeviceLostFrames(frames, DEVICE_LOST_FRAMES);
    assert(frame_count == 1);
    assert(frames[0].frame == 7);
    assert(frames[0].draws == 82); // the two early draws plus the 10 and 70 above
    assert(frames[0].passes == 2);
    assert(DescribeDeviceLostFrame(frames[0]) ==
           "frame 7: 2 pass, 82 draw, 2 dispatch; last pass 1280x720 vs "
           "0000000000000011 ps 0000000000000022");

    SanctuaryStats::gpu_frames.store(8);
    NotePass(1280, 720, 0xaa, 0xbb, true);
    NoteDispatch(false, 0xcc, 2, 3, 4);
    NoteFrame(9);
    frame_count = SnapshotDeviceLostFrames(frames, DEVICE_LOST_FRAMES);
    assert(frame_count == 2);
    assert(frames[1].frame == 8);
    assert(frames[1].passes == 1 && frames[1].draws == 0 && frames[1].dispatches == 1);
    assert(DescribeDeviceLostFrame(frames[1]) ==
           "frame 8: 1 pass, 0 draw, 1 dispatch; last pass 1280x720 depth vs "
           "00000000000000aa ps 00000000000000bb");

    // The submit record: the scheduler stores one before each vkQueueSubmit.
    NoteSubmit(77, 0x1234, 1, 2);
    const DeviceLostSubmit submit = SnapshotDeviceLostSubmit();
    assert(submit.valid == 1);
    assert(submit.tick == 77 && submit.command_buffer == 0x1234);
    assert(submit.waits == 1 && submit.signals == 2);

    std::puts("device-lost ring: ok");
    return 0;
}
