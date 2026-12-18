// SPDX-License-Identifier: GPL-2.0-or-later
// sanctuary: what the GPU was doing when the driver took it away. A lost device is a driver reset
// (a Windows TDR, an Xid on Linux), not a library bug, but vk_scheduler/vk_presenter answered it
// with one assert line ("Device lost during submit") and exit code 23. Now the port prints the
// card, its driver, the memory and the last submitted passes/draws/dispatches, then stops with
// its own exit code; the launcher explains it (ExitHint::GpuDeviceLost).
//
// Recording is a store into a 64-entry ring (no allocation, no lock): vk_rasterizer calls NotePass
// once per pass boundary and NoteDraw/NoteDispatch per draw or dispatch, so a report after the
// fact names the pass and the work that was submitted last, not just the vkQueueSubmit. A second
// ring keeps one summary per frame (counts and the last pass), so a lost device during a busy
// frame still shows what the last several frames were doing. The scheduler stores the submission
// and (with EXMBO_PERF_DIAG=1) a VK_NV_device_diagnostic_checkpoints marker; the report also asks
// VK_EXT_device_fault for the driver's own fault address when the driver supports it.

#pragma once

#include <cstdint>
#include <string>

#include "common/types.h"

namespace Vulkan {

class Instance;

/// Exit code of a start that stopped because the graphics device was lost. 23 is the GPU library
/// assertion (gpu/shim/common/assert.cpp); both are failed starts, so the launcher keeps the log.
constexpr int DEVICE_LOST_EXIT_CODE = 24;

/// Records the ring holds, and the most a report prints. 64 records span more than the tail of
/// one busy frame, so the report names what was submitted across the last several frames.
constexpr u32 DEVICE_LOST_RECORDS = 64;

/// Frame summaries kept: one per frame, with the pass/draw/dispatch counts and the last pass.
constexpr u32 DEVICE_LOST_FRAMES = 8;

enum class DeviceLostKind : u8 {
    Pass,             ///< a new render pass: its attachments' size
    Draw,             ///< a draw with the counts in registers
    IndirectDraw,     ///< a draw whose count comes from guest memory (the maximum is recorded)
    Dispatch,         ///< a dispatch: width/height/count are the workgroup counts x/y/z
    IndirectDispatch, ///< same, with the workgroup counts read from guest memory
};

/// One recorded pass, draw or dispatch. Plain data: recording it is a copy, not a format call.
struct DeviceLostRecord {
    u64 frame{};
    /// Draw: the vertex shader's program hash. Dispatch: the compute shader's.
    u64 vertex_shader{};
    /// Draw: the pixel shader's program hash (0 when the draw has no fragment stage).
    u64 pixel_shader{};
    u32 width{};     ///< Pass: pixels. Draw: indices or vertices. Dispatch: workgroups x.
    u32 height{};    ///< Pass: pixels. Draw: instances. Dispatch: workgroups y.
    u32 count{};     ///< Dispatch: workgroups z. Unused by the rest.
    DeviceLostKind kind{DeviceLostKind::Pass};
    u8 flags{}; ///< Bit 0, per kind: a depth target (pass) or an indexed draw. Bit 1: indirect.
};

/// Bit 0 of DeviceLostRecord::flags, meaning per kind: the pass has a depth target / the draw is
/// indexed. Bit 1 says the draw or dispatch takes its counts from guest memory.
constexpr u8 DEVICE_LOST_FLAG_DEPTH = 1;
constexpr u8 DEVICE_LOST_FLAG_INDEXED = 1;
constexpr u8 DEVICE_LOST_FLAG_INDIRECT = 2;

/// A new render pass begins (vk_rasterizer MarkPass). One store.
void NotePass(u32 width, u32 height, u64 vertex_shader, u64 pixel_shader, bool depth);

/// A draw is recorded (vk_rasterizer DrawRecord/DrawIndirectRecord).
void NoteDraw(bool indirect, bool indexed, u64 vertex_shader, u64 pixel_shader, u32 count,
              u32 instances);

/// A dispatch is recorded (vk_rasterizer DispatchRecord/DispatchIndirectRecord).
void NoteDispatch(bool indirect, u64 shader, u32 groups_x, u32 groups_y, u32 groups_z);

/// A frame boundary (`SanctuaryStats::gpu_frames` was just bumped): publishes the counters of the
/// frame that ended and starts the next one. Called from the GPU command thread.
void NoteFrame(u64 frame);

/// What one frame submitted, kept for the last DEVICE_LOST_FRAMES frames. Plain data.
struct DeviceLostFrame {
    u64 frame{};
    u32 passes{};
    u32 draws{};
    u32 dispatches{};
    u32 last_width{};
    u32 last_height{};
    u64 last_vertex_shader{};
    u64 last_pixel_shader{};
    u8 last_depth{}; ///< The frame's last pass had a depth target.
};

/// The submission the scheduler was about to make when the device was lost. Plain data.
struct DeviceLostSubmit {
    u64 tick{}; ///< The timeline semaphore value the submission signalled.
    u64 command_buffer{}; ///< The VkCommandBuffer handle, as an integer.
    u32 waits{};
    u32 signals{};
    u8 valid{};
};

/// The submit that returned VK_ERROR_DEVICE_LOST (or was in flight), for the report. Recording it
/// is one seqlock store per submission; reading happens only when the device is already gone.
void NoteSubmit(u64 tick, u64 command_buffer, u32 waits, u32 signals);

/// Copies the ring, oldest first; returns how many records were copied. For the report and tests.
u32 SnapshotDeviceLostRecords(DeviceLostRecord* out, u32 capacity);

/// Copies the frame summaries, oldest first; returns how many were copied.
u32 SnapshotDeviceLostFrames(DeviceLostFrame* out, u32 capacity);

/// The most recent submission, or an invalid record when none was recorded.
DeviceLostSubmit SnapshotDeviceLostSubmit();

/// One record as a log line ("frame 12 pass 1920x1080 depth vs 0000… ps 0000…"), for the report.
std::string DescribeDeviceLostRecord(const DeviceLostRecord& record);

/// One frame summary as a log line ("frame 12: 7 pass, 42 draw, 2 dispatch; last pass 1920x1080
/// vs 0000… ps 0000…").
std::string DescribeDeviceLostFrame(const DeviceLostFrame& frame);

/// Prints the GPU, its driver, the memory, the failed submission, the driver's fault info when
/// VK_EXT_device_fault is enabled, the last frames and the last records, flushes, then exits with
/// DEVICE_LOST_EXIT_CODE. `where` names the call that returned VK_ERROR_DEVICE_LOST.
[[noreturn]] void ReportDeviceLost(const Instance& instance, const char* where);

} // namespace Vulkan
