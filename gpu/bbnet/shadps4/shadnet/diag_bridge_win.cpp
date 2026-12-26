// SPDX-License-Identifier: GPL-2.0-or-later
// Windows diag bridge: the DLL resolves the diagnostics entry points from the host exe, which
// owns the JSONL writer (owner-only DACL). Missing exports make diagnostics a no-op, never a
// crash and never a second writer.
#ifdef _WIN32
#include <windows.h>

#include "runtime_desync_check.h"
#include "runtime_host_api.h"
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

// Battle frame for the split/route rows. A missing export means "unknown" (-1), never a number
// from another clock.
extern "C" int64_t sanctuary_net_diag_battle_frame(void) {
    using Fn = int64_t (*)();
    static Fn fn = Resolve<Fn>("sanctuary_net_diag_battle_frame");
    return fn ? fn() : -1;
}

extern "C" int sanctuary_net_diag_local_seat(void) {
    using Fn = int (*)();
    static Fn fn = Resolve<Fn>("sanctuary_net_diag_local_seat");
    return fn ? fn() : -1;
}

// Battle-active flag for the split/route rows. A missing export means "not active" (0), never
// a stale battle from another process.
extern "C" int sanctuary_net_diag_battle_active(void) {
    using Fn = int (*)();
    static Fn fn = Resolve<Fn>("sanctuary_net_diag_battle_active");
    return fn ? fn() : 0;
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

// Exact FP (#9): only the loader in the exe knows whether the RCP/RSQRT rewrite ran. A missing export
// must not claim it, and says so in the peer-gate refusal.
extern "C" int runtime_deterministic_fp(void) {
    using Fn = int (*)();
    static Fn fn = Resolve<Fn>("runtime_deterministic_fp");
    return fn ? fn() : 0;
}

extern "C" const char* runtime_deterministic_fp_reason(void) {
    using Fn = const char* (*)();
    static Fn fn = Resolve<Fn>("runtime_deterministic_fp_reason");
    return fn ? fn() : "exmbo.exe does not match this online module";
}

// Log-only desync check: the DLL asks the host exe (which owns the game image, the sampler and
// the net-diag writer). A missing export disables the check, never crashes.
extern "C" int runtime_desync_check_enabled(void) {
    using Fn = int (*)();
    static Fn fn = Resolve<Fn>("runtime_desync_check_enabled");
    return fn ? fn() : 0;
}

extern "C" int runtime_desync_tx_next(ExmboDesyncSample* out) {
    using Fn = int (*)(ExmboDesyncSample*);
    static Fn fn = Resolve<Fn>("runtime_desync_tx_next");
    return fn ? fn(out) : 0;
}

extern "C" int runtime_desync_rx(uint16_t member, uint32_t addr_nbo, uint16_t port_nbo,
                                 const uint8_t* body, size_t size) {
    using Fn = int (*)(uint16_t, uint32_t, uint16_t, const uint8_t*, size_t);
    static Fn fn = Resolve<Fn>("runtime_desync_rx");
    return fn ? fn(member, addr_nbo, port_nbo, body, size) : 0;
}

extern "C" void runtime_desync_note_drop(int reason) {
    using Fn = void (*)(int);
    static Fn fn = Resolve<Fn>("runtime_desync_note_drop");
    if (fn) {
        fn(reason);
    }
}

extern "C" void runtime_desync_note_unchecked(uint16_t member, uint32_t addr_nbo,
                                              uint16_t port_nbo) {
    using Fn = void (*)(uint16_t, uint32_t, uint16_t);
    static Fn fn = Resolve<Fn>("runtime_desync_note_unchecked");
    if (fn) {
        fn(member, addr_nbo, port_nbo);
    }
}

extern "C" void runtime_desync_note_no_roster(void) {
    using Fn = void (*)();
    static Fn fn = Resolve<Fn>("runtime_desync_note_no_roster");
    if (fn) {
        fn();
    }
}
#endif
