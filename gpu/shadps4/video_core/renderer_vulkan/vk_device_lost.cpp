// SPDX-License-Identifier: GPL-2.0-or-later
// sanctuary: the device-lost ring and its log lines (vk_device_lost.h). The ring is written by the
// GPU command thread (and the draw-pipe thread) and read only when the device is already gone, so
// it is a seqlock per slot: no lock on the draw path, and a reader skips a slot caught mid-write.
// No Vulkan here: the report that needs the device is vk_device_lost_report.cpp.

#include <array>
#include <atomic>
#include <algorithm>
#include <fmt/format.h>

#include "sanctuary_toggles.h"
#include "video_core/renderer_vulkan/vk_device_lost.h"

namespace Vulkan {
namespace {

struct Slot {
    std::atomic<u32> seq{0};
    DeviceLostRecord record{};
};

struct FrameSlot {
    std::atomic<u32> seq{0};
    DeviceLostFrame frame{};
};

std::array<Slot, DEVICE_LOST_RECORDS> ring{};
std::atomic<u64> recorded{0};

std::array<FrameSlot, DEVICE_LOST_FRAMES> frame_ring{};
std::atomic<u64> frames_recorded{0};

/* Counters of the frame in progress. Relaxed atomics: a report reads them only after the driver
 * said the device is gone, and a torn count is not worse than the missing report it replaces. */
std::atomic<u32> frame_passes{0};
std::atomic<u32> frame_draws{0};
std::atomic<u32> frame_dispatches{0};
std::atomic<u32> last_pass_width{0};
std::atomic<u32> last_pass_height{0};
std::atomic<u64> last_pass_vertex{0};
std::atomic<u64> last_pass_pixel{0};
std::atomic<u32> last_pass_depth{0};

std::atomic<u32> submit_seq{0};
DeviceLostSubmit submit{};

void Store(DeviceLostRecord record) {
    // The frame the GPU command thread is on, so a report says how early the device went.
    record.frame = SanctuaryStats::gpu_frames.load(std::memory_order_relaxed);
    if (record.kind == DeviceLostKind::Pass) {
        frame_passes.fetch_add(1, std::memory_order_relaxed);
        last_pass_width.store(record.width, std::memory_order_relaxed);
        last_pass_height.store(record.height, std::memory_order_relaxed);
        last_pass_vertex.store(record.vertex_shader, std::memory_order_relaxed);
        last_pass_pixel.store(record.pixel_shader, std::memory_order_relaxed);
        last_pass_depth.store((record.flags & DEVICE_LOST_FLAG_DEPTH) ? 1u : 0u,
                              std::memory_order_relaxed);
    } else if (record.kind == DeviceLostKind::Draw ||
               record.kind == DeviceLostKind::IndirectDraw) {
        frame_draws.fetch_add(1, std::memory_order_relaxed);
    } else {
        frame_dispatches.fetch_add(1, std::memory_order_relaxed);
    }
    // fetch_add, not load: the draw-pipe thread records too.
    const u64 index = recorded.fetch_add(1, std::memory_order_relaxed);
    Slot& slot = ring[index % DEVICE_LOST_RECORDS];
    const u32 seq = slot.seq.load(std::memory_order_relaxed);
    slot.seq.store(seq + 1, std::memory_order_relaxed); // odd: being written
    slot.record = record;
    slot.seq.store(seq + 2, std::memory_order_release); // even: complete
}

} // namespace

void NotePass(u32 width, u32 height, u64 vertex_shader, u64 pixel_shader, bool depth) {
    DeviceLostRecord record{};
    record.kind = DeviceLostKind::Pass;
    record.width = width;
    record.height = height;
    record.vertex_shader = vertex_shader;
    record.pixel_shader = pixel_shader;
    record.flags = depth ? DEVICE_LOST_FLAG_DEPTH : u8{0};
    Store(record);
}

void NoteDraw(bool indirect, bool indexed, u64 vertex_shader, u64 pixel_shader, u32 count,
              u32 instances) {
    DeviceLostRecord record{};
    record.kind = indirect ? DeviceLostKind::IndirectDraw : DeviceLostKind::Draw;
    record.width = count;
    record.height = instances;
    record.vertex_shader = vertex_shader;
    record.pixel_shader = pixel_shader;
    record.flags = u8((indirect ? DEVICE_LOST_FLAG_INDIRECT : 0) |
                      (indexed ? DEVICE_LOST_FLAG_INDEXED : 0));
    Store(record);
}

void NoteDispatch(bool indirect, u64 shader, u32 groups_x, u32 groups_y, u32 groups_z) {
    DeviceLostRecord record{};
    record.kind = indirect ? DeviceLostKind::IndirectDispatch : DeviceLostKind::Dispatch;
    record.width = groups_x;
    record.height = groups_y;
    record.count = groups_z;
    record.vertex_shader = shader;
    record.flags = indirect ? DEVICE_LOST_FLAG_INDIRECT : u8{0};
    Store(record);
}

void NoteFrame(u64 frame) {
    DeviceLostFrame summary{};
    summary.frame = frame > 0 ? frame - 1 : 0;
    summary.passes = frame_passes.exchange(0, std::memory_order_relaxed);
    summary.draws = frame_draws.exchange(0, std::memory_order_relaxed);
    summary.dispatches = frame_dispatches.exchange(0, std::memory_order_relaxed);
    summary.last_width = last_pass_width.load(std::memory_order_relaxed);
    summary.last_height = last_pass_height.load(std::memory_order_relaxed);
    summary.last_vertex_shader = last_pass_vertex.load(std::memory_order_relaxed);
    summary.last_pixel_shader = last_pass_pixel.load(std::memory_order_relaxed);
    summary.last_depth = u8(last_pass_depth.load(std::memory_order_relaxed));
    const u64 index = frames_recorded.fetch_add(1, std::memory_order_relaxed);
    FrameSlot& slot = frame_ring[index % DEVICE_LOST_FRAMES];
    const u32 seq = slot.seq.load(std::memory_order_relaxed);
    slot.seq.store(seq + 1, std::memory_order_relaxed);
    slot.frame = summary;
    slot.seq.store(seq + 2, std::memory_order_release);
}

void NoteSubmit(u64 tick, u64 command_buffer, u32 waits, u32 signals) {
    submit_seq.fetch_add(1, std::memory_order_relaxed); // odd: being written
    submit.tick = tick;
    submit.command_buffer = command_buffer;
    submit.waits = waits;
    submit.signals = signals;
    submit.valid = 1;
    submit_seq.fetch_add(1, std::memory_order_release);
}

u32 SnapshotDeviceLostRecords(DeviceLostRecord* out, u32 capacity) {
    const u64 count = recorded.load(std::memory_order_acquire);
    const u64 keep = std::min<u64>(count, DEVICE_LOST_RECORDS);
    const u64 first = count - keep;
    u32 copied = 0;
    for (u64 i = first; i < count && copied < capacity; ++i) {
        const Slot& slot = ring[i % DEVICE_LOST_RECORDS];
        const u32 before = slot.seq.load(std::memory_order_acquire);
        if (before & 1) {
            continue; // caught mid-write
        }
        const DeviceLostRecord record = slot.record;
        if (slot.seq.load(std::memory_order_acquire) != before) {
            continue; // written while it was read
        }
        out[copied++] = record;
    }
    return copied;
}

u32 SnapshotDeviceLostFrames(DeviceLostFrame* out, u32 capacity) {
    const u64 count = frames_recorded.load(std::memory_order_acquire);
    const u64 keep = std::min<u64>(count, DEVICE_LOST_FRAMES);
    const u64 first = count - keep;
    u32 copied = 0;
    for (u64 i = first; i < count && copied < capacity; ++i) {
        const FrameSlot& slot = frame_ring[i % DEVICE_LOST_FRAMES];
        const u32 before = slot.seq.load(std::memory_order_acquire);
        if (before & 1) {
            continue;
        }
        const DeviceLostFrame frame = slot.frame;
        if (slot.seq.load(std::memory_order_acquire) != before) {
            continue;
        }
        out[copied++] = frame;
    }
    return copied;
}

DeviceLostSubmit SnapshotDeviceLostSubmit() {
    DeviceLostSubmit copy{};
    const u32 before = submit_seq.load(std::memory_order_acquire);
    if (before & 1) {
        return copy; // being written: the fields are not from one submission
    }
    copy = submit;
    if (submit_seq.load(std::memory_order_acquire) != before) {
        copy = DeviceLostSubmit{};
    }
    return copy;
}

std::string DescribeDeviceLostRecord(const DeviceLostRecord& record) {
    switch (record.kind) {
    case DeviceLostKind::Pass:
        return fmt::format("frame {} pass {}x{}{} vs {:016x} ps {:016x}", record.frame,
                           record.width, record.height,
                           (record.flags & DEVICE_LOST_FLAG_DEPTH) ? " depth" : "",
                           record.vertex_shader, record.pixel_shader);
    case DeviceLostKind::Draw:
    case DeviceLostKind::IndirectDraw: {
        std::string text = (record.kind == DeviceLostKind::IndirectDraw) ? "indirect draw"
                                                                        : "draw";
        if (record.flags & DEVICE_LOST_FLAG_INDEXED) {
            text += " indexed";
        }
        // An indirect draw's count lives in guest memory: this is the maximum it may draw.
        text += (record.kind == DeviceLostKind::IndirectDraw)
                    ? fmt::format(", up to {}", record.width)
                    : fmt::format(", {}x{}", record.width, record.height);
        return fmt::format("frame {} {} vs {:016x} ps {:016x}", record.frame, text,
                           record.vertex_shader, record.pixel_shader);
    }
    case DeviceLostKind::Dispatch:
    case DeviceLostKind::IndirectDispatch:
        if (record.kind == DeviceLostKind::IndirectDispatch) {
            return fmt::format("frame {} indirect dispatch (workgroup counts in guest memory) cs {:016x}",
                               record.frame, record.vertex_shader);
        }
        return fmt::format("frame {} direct dispatch {}x{}x{} groups cs {:016x}", record.frame,
                           record.width, record.height, record.count, record.vertex_shader);
    }
    return fmt::format("frame {} unknown record", record.frame);
}

std::string DescribeDeviceLostFrame(const DeviceLostFrame& frame) {
    std::string text = fmt::format("frame {}: {} pass, {} draw, {} dispatch", frame.frame,
                                   frame.passes, frame.draws, frame.dispatches);
    if (frame.passes != 0) {
        text += fmt::format("; last pass {}x{}{} vs {:016x} ps {:016x}", frame.last_width,
                            frame.last_height, frame.last_depth ? " depth" : "",
                            frame.last_vertex_shader, frame.last_pixel_shader);
    }
    return text;
}

} // namespace Vulkan
