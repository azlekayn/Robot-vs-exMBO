// SPDX-License-Identifier: GPL-2.0-or-later
// Windows diag bridge: the DLL resolves the diagnostics entry points from the host exe, which
// owns the JSONL writer (owner-only DACL). Missing exports make diagnostics a no-op, never a
// crash and never a second writer.
#ifdef _WIN32
#include <windows.h>

#include "sanctuary_net_diag.h"

namespace {
template <typename T>
T Resolve(const char* name) {
    static HMODULE exe = GetModuleHandleW(nullptr);
    return exe ? reinterpret_cast<T>(GetProcAddress(exe, name)) : nullptr;
}
} // namespace

extern "C" int sanctuary_net_diag_enabled(void) {
    using Fn = int (*)();
    static Fn fn = Resolve<Fn>("sanctuary_net_diag_enabled");
    return fn ? fn() : 0;
}

extern "C" const char* sanctuary_net_diag_alias(const char* kind, uint64_t value) {
    using Fn = const char* (*)(const char*, uint64_t);
    static Fn fn = Resolve<Fn>("sanctuary_net_diag_alias");
    return fn ? fn(kind, value) : "";
}

extern "C" void sanctuary_net_diag_event(const char* category, const char* name,
                                         const char* detail) {
    using Fn = void (*)(const char*, const char*, const char*);
    static Fn fn = Resolve<Fn>("sanctuary_net_diag_event");
    if (fn) {
        fn(category, name, detail);
    }
}

extern "C" void sanctuary_net_diag_peer_event(const char* category, const char* name,
                                              uint32_t addr_nbo, uint16_t port_nbo,
                                              const char* detail) {
    using Fn = void (*)(const char*, const char*, uint32_t, uint16_t, const char*);
    static Fn fn = Resolve<Fn>("sanctuary_net_diag_peer_event");
    if (fn) {
        fn(category, name, addr_nbo, port_nbo, detail);
    }
}

extern "C" void sanctuary_net_diag_peer_sample(uint32_t addr_nbo, uint16_t port_nbo,
                                               uint64_t tx_pkts, uint64_t tx_bytes,
                                               uint64_t rx_pkts, uint64_t rx_bytes,
                                               double jitter_ms, uint64_t gaps, int32_t rtt_us,
                                               uint32_t window_ms) {
    using Fn = void (*)(uint32_t, uint16_t, uint64_t, uint64_t, uint64_t, uint64_t, double,
                        uint64_t, int32_t, uint32_t);
    static Fn fn = Resolve<Fn>("sanctuary_net_diag_peer_sample");
    if (fn) {
        fn(addr_nbo, port_nbo, tx_pkts, tx_bytes, rx_pkts, rx_bytes, jitter_ms, gaps, rtt_us,
           window_ms);
    }
}

extern "C" void sanctuary_net_diag_input_net_send(uint32_t bytes) {
    using Fn = void (*)(uint32_t);
    static Fn fn = Resolve<Fn>("sanctuary_net_diag_input_net_send");
    if (fn) {
        fn(bytes);
    }
}

extern "C" void sanctuary_net_diag_input_net_recv(uint32_t bytes) {
    using Fn = void (*)(uint32_t);
    static Fn fn = Resolve<Fn>("sanctuary_net_diag_input_net_recv");
    if (fn) {
        fn(bytes);
    }
}
#endif
