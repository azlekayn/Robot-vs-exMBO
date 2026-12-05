// SPDX-License-Identifier: GPL-2.0-or-later
// Minimal kernel shims the network DLL needs on Windows. On Linux these come from the loaded
// libexmbogpu.so; the DLL cannot resolve that shared library's symbols, so the three tiny
// functions used by the NP code live here.
#ifdef _WIN32
#include <chrono>
#include <thread>
#include <cstdint>

#include "common/types.h"

namespace Libraries::Kernel {
namespace {
thread_local int g_errno = 0;
}

int* PS4_SYSV_ABI __Error() {
    return &g_errno;
}

u64 PS4_SYSV_ABI sceKernelGetProcessTime() {
    using namespace std::chrono;
    return static_cast<u64>(
        duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

s32 PS4_SYSV_ABI sceKernelUsleep(u32 microseconds) {
    std::this_thread::sleep_for(std::chrono::microseconds(microseconds));
    return 0;
}

s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersion(s32* version) {
    if (version) {
        *version = 0x04500000;
    }
    return 0;
}
} // namespace Libraries::Kernel
#endif
