// SPDX-License-Identifier: GPL-2.0-or-later
// sanctuary: what the GPU was doing when the driver took it away. A lost device is a driver reset
// (a Windows TDR, an Xid on Linux), not a library bug, but vk_scheduler/vk_presenter answered it
// with one assert line ("Device lost during submit") and exit code 23. Now the port prints the
// card, its driver, the memory and the last submitted passes/draws/dispatches, then stops with
// its own exit code; the launcher explains it (ExitHint::GpuDeviceLost).
//
// Recording is a store into an 8-entry ring (no allocation, no lock): vk_rasterizer calls NotePass
// once per pass boundary and NoteDraw/NoteDispatch per draw or dispatch, so a report after the
// fact names the pass and the work that was submitted last, not just the vkQueueSubmit.

#pragma once

#include <cstdint>
#include <string>

#include "common/types.h"

namespace Vulkan {

class Instance;

/// Exit code of a start that stopped because the graphics device was lost. 23 is the GPU library
/// assertion (gpu/shim/common/assert.cpp); both are failed starts, so the launcher keeps the log.
constexpr int DEVICE_LOST_EXIT_CODE = 24;

/// Records the ring holds, and the most a report prints.
constexpr u32 DEVICE_LOST_RECORDS = 8;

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

/// Copies the ring, oldest first; returns how many records were copied. For the report and tests.
u32 SnapshotDeviceLostRecords(DeviceLostRecord* out, u32 capacity);

/// One record as a log line ("frame 12 pass 1920x1080 depth vs 0000… ps 0000…"), for the report.
std::string DescribeDeviceLostRecord(const DeviceLostRecord& record);

/// Prints the GPU, its driver, the memory and the last records, flushes, then exits with
/// DEVICE_LOST_EXIT_CODE. `where` names the call that returned VK_ERROR_DEVICE_LOST.
[[noreturn]] void ReportDeviceLost(const Instance& instance, const char* where);

} // namespace Vulkan
