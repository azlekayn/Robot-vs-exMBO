// SPDX-License-Identifier: GPL-2.0-or-later
// sanctuary: the report printed when the graphics device is lost (vk_device_lost.h). It is its own
// file so the ring and the log lines (vk_device_lost.cpp) build and test without Vulkan.
//
// The report answers the questions a tester's bundle has to answer without a debugger:
//   - which card and driver (always, even without VK_EXT_memory_budget or device fault),
//   - which submission failed,
//   - what the driver itself said (VK_EXT_device_fault) and where it was when it stopped
//     (VK_NV_device_diagnostic_checkpoints, EXMBO_PERF_DIAG=1),
//   - what the last several frames submitted, then the individual passes/draws/dispatches.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <fmt/format.h>

#include "video_core/renderer_vulkan/vk_device_lost.h"
#include "video_core/renderer_vulkan/vk_instance.h"

namespace Vulkan {
namespace {

/// A driver-supplied fixed-size description field, read only up to its NUL. A non-conforming
/// driver must not make the report read past the array.
std::string BoundedDescription(const char* text, size_t size) {
    size_t length = 0;
    while (length < size && text[length] != '\0') {
        ++length;
    }
    return std::string(text, length);
}

/// A loss query may answer VK_INCOMPLETE when the driver has more records than it reported; the
/// counts it returned are still usable.
bool FaultQueryOk(vk::Result result) {
    return result == vk::Result::eSuccess || result == vk::Result::eIncomplete;
}

std::string FaultAddressType(VkDeviceFaultAddressTypeEXT type) {
    switch (type) {
    case VK_DEVICE_FAULT_ADDRESS_TYPE_NONE_EXT:
        return "none";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT:
        return "read of an invalid address";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT:
        return "write to an invalid address";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_EXECUTE_INVALID_EXT:
        return "execute at an invalid address";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_UNKNOWN_EXT:
        return "instruction pointer unknown";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_INVALID_EXT:
        return "instruction pointer invalid";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_EXT:
        return "instruction pointer fault";
    default:
        // A newer/unknown address type still tells the tester which value the driver reported.
        return fmt::format("unknown ({})", static_cast<int>(type));
    }
}

/// VK_EXT_device_fault: the driver's own fault record. Empty when the extension is not enabled.
std::string DescribeDeviceFault(const Instance& instance) {
    if (!instance.HasDeviceFault()) {
        return {};
    }
    vk::Device device = instance.GetDevice();
    vk::DeviceFaultCountsEXT counts{};
    if (!FaultQueryOk(device.getFaultInfoEXT(&counts, nullptr))) {
        return "GPU: VK_EXT_device_fault: the driver could not report a fault\n";
    }
    // Cap a buggy driver's counts before allocating: the report is diagnostic, not exhaustive.
    counts.addressInfoCount = std::min<u32>(counts.addressInfoCount, 64);
    counts.vendorInfoCount = std::min<u32>(counts.vendorInfoCount, 64);
    counts.vendorBinarySize = std::min<u32>(counts.vendorBinarySize, 1u << 20);
    std::vector<vk::DeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
    std::vector<vk::DeviceFaultVendorInfoEXT> vendors(counts.vendorInfoCount);
    std::vector<uint8_t> binary(counts.vendorBinarySize);
    vk::DeviceFaultInfoEXT info{};
    info.pAddressInfos = addresses.empty() ? nullptr : addresses.data();
    info.pVendorInfos = vendors.empty() ? nullptr : vendors.data();
    info.pVendorBinaryData = binary.empty() ? nullptr : binary.data();
    if (!FaultQueryOk(device.getFaultInfoEXT(&counts, &info))) {
        return "GPU: VK_EXT_device_fault: the driver could not report a fault\n";
    }
    std::string text;
    if (info.description[0] != '\0') {
        text += fmt::format("GPU: driver fault: {}\n", BoundedDescription(info.description.data(), info.description.size()));
    }
    for (u32 i = 0; i < counts.addressInfoCount && i < addresses.size(); ++i) {
        text += fmt::format("GPU: driver fault address {}: {} at 0x{:016x} (precision {} bytes)\n",
                            i, FaultAddressType(static_cast<VkDeviceFaultAddressTypeEXT>(
                                   addresses[i].addressType)),
                            addresses[i].reportedAddress, addresses[i].addressPrecision);
    }
    for (u32 i = 0; i < counts.vendorInfoCount && i < vendors.size(); ++i) {
        text += fmt::format("GPU: driver fault vendor {}: {} (code 0x{:08x}, data 0x{:08x})\n",
                            i, BoundedDescription(vendors[i].description.data(), vendors[i].description.size()),
                            vendors[i].vendorFaultCode, vendors[i].vendorFaultData);
    }
    if (text.empty()) {
        text = "GPU: VK_EXT_device_fault: the driver reported no fault details\n";
    }
    return text;
}

/// VK_NV_device_diagnostic_checkpoints (EXMBO_PERF_DIAG=1): the last markers the queue reached.
std::string DescribeCheckpoints(const Instance& instance) {
    if (!instance.HasDiagnosticCheckpoints()) {
        return {};
    }
    const std::vector<vk::CheckpointDataNV> points =
        instance.GetGraphicsQueue().getCheckpointDataNV();
    if (points.empty()) {
        return "GPU: diagnostic checkpoints: none recorded\n";
    }
    std::string text = fmt::format("GPU: diagnostic checkpoints ({} reached, oldest first):\n",
                                   points.size());
    for (size_t i = 0; i < points.size(); ++i) {
        const auto marker = reinterpret_cast<uintptr_t>(points[i].pCheckpointMarker);
        text += fmt::format("GPU:   {} at stage {} tick {}\n", i,
                            static_cast<int>(points[i].stage), marker);
    }
    return text;
}

} // namespace

void ReportDeviceLost(const Instance& instance, const char* where) {
    DeviceLostRecord records[DEVICE_LOST_RECORDS]{};
    const u32 count = SnapshotDeviceLostRecords(records, DEVICE_LOST_RECORDS);
    DeviceLostFrame frames[DEVICE_LOST_FRAMES]{};
    const u32 frame_count = SnapshotDeviceLostFrames(frames, DEVICE_LOST_FRAMES);
    const DeviceLostSubmit submit = SnapshotDeviceLostSubmit();

    std::string report = fmt::format(
        "\nGPU: device lost in {}: the driver returned VK_ERROR_DEVICE_LOST\n"
        "GPU: {}\n",
        where, instance.DescribeDevice());
    if (submit.valid) {
        report += fmt::format(
            "GPU: the failed submission: timeline tick {}, command buffer 0x{:x}, waits {}, "
            "signals {}\n",
            submit.tick, submit.command_buffer, submit.waits, submit.signals);
    } else {
        report += "GPU: the failed submission was not recorded (loss outside vkQueueSubmit)\n";
    }
    report += DescribeDeviceFault(instance);
    report += DescribeCheckpoints(instance);

    if (frame_count == 0) {
        report += "GPU: no frame boundary had been recorded yet\n";
    } else {
        report += fmt::format(
            "GPU: the last {} frames (oldest first):\n", frame_count);
        for (u32 i = 0; i < frame_count; ++i) {
            report += fmt::format("GPU:   {}. {}\n", i + 1, DescribeDeviceLostFrame(frames[i]));
        }
    }
    if (count == 0) {
        report += "GPU: no pass, draw or dispatch had been submitted yet\n";
    } else {
        report += fmt::format(
            "GPU: the last {} recorded passes, draws and dispatches (oldest first; the device was "
            "lost in or after the last one):\n",
            count);
        for (u32 i = 0; i < count; ++i) {
            report += fmt::format("GPU:   {}. {}\n", i + 1, DescribeDeviceLostRecord(records[i]));
        }
    }
    report +=
        "STOP: GPU device lost: the graphics driver reset the card, so the game has to stop (update "
        "the driver; the launcher's log page has the rest)\n";

    std::fputs(report.c_str(), stdout);
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(DEVICE_LOST_EXIT_CODE);
}

} // namespace Vulkan
