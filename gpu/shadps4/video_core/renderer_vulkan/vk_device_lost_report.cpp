// SPDX-License-Identifier: GPL-2.0-or-later
// sanctuary: the report printed when the graphics device is lost (vk_device_lost.h). It is its own
// file so the ring and the log lines (vk_device_lost.cpp) build and test without Vulkan.

#include <cstdio>
#include <cstdlib>
#include <string>
#include <fmt/format.h>

#include "video_core/renderer_vulkan/vk_device_lost.h"
#include "video_core/renderer_vulkan/vk_instance.h"

namespace Vulkan {

void ReportDeviceLost(const Instance& instance, const char* where) {
    DeviceLostRecord records[DEVICE_LOST_RECORDS]{};
    const u32 count = SnapshotDeviceLostRecords(records, DEVICE_LOST_RECORDS);

    std::string report = fmt::format(
        "\nGPU: device lost in {}: the driver returned VK_ERROR_DEVICE_LOST\n"
        "GPU: {}\n",
        where, instance.DescribeDevice());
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
