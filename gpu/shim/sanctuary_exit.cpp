#include "sanctuary_exit.h"

#include <chrono>
#include <cstdlib>
#include <system_error>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace SanctuaryExit {

void Now(int code) {
#ifdef _WIN32
    ::TerminateProcess(::GetCurrentProcess(), static_cast<UINT>(code));
#endif
    std::_Exit(code);
}

void Deadline(int limit_ms, int code) {
    try {
        std::thread([limit_ms, code] {
            std::this_thread::sleep_for(std::chrono::milliseconds(limit_ms));
            // No message: a blocked stdout/stderr may be the reason the deadline was reached.
            Now(code);
        }).detach();
    } catch (const std::system_error&) {
        // No thread to be had: the exit goes on without its bound.
    }
}

} // namespace SanctuaryExit
