// SPDX-License-Identifier: GPL-2.0-or-later
//
// ABI gate for the connection class (R3 F1). Proves the write/no-write contract that the
// runtime relies on:
//   - a full, matching buffer is filled;
//   - a short buffer is refused before any byte is written (canaries);
//   - an older ABI-2 caller's buffer is refused and untouched (the old struct had a different
//     layout, so this is the direction the old versioned entry point cannot protect);
//   - a null buffer is refused.
// The other mixed direction (new runtime + module without the versioned entry point) is tested
// in runtime_net_class_test.c with a null query, and the export list is checked in build.sh.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "p2p_probe.h"
#include "p2p_probe_class.h"

namespace {

int failures = 0;

void Check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

struct OldClassAbi2 {
    std::uint32_t abi;
    std::uint32_t size;
    std::uint32_t valid;
    std::uint32_t reason;
    std::uint32_t samples;
    std::uint32_t peers;
    std::uint32_t peers_missing;
    std::uint32_t rtt_p50_us;
    std::uint32_t rtt_p95_us;
    std::uint32_t lateness_p95_us;
    std::uint32_t loss_permille_5s;
    std::uint32_t loss_known;
    std::uint32_t lan;
    std::uint32_t suggested_frames;
    std::uint32_t max_age_ms;
};
static_assert(sizeof(OldClassAbi2) == 60, "the ABI-2 layout had 15 words");

bool Same(const std::uint8_t* a, const std::uint8_t* b, std::size_t n) {
    return std::memcmp(a, b, n) == 0;
}

void Fill(std::uint8_t* p, std::size_t n, std::uint8_t value) {
    std::memset(p, value, n);
}

} // namespace

int main() {
    using P2PProbe::FillClass;

    // 1. A full matching buffer is filled and names "no peers" without inventing a delay.
    {
        SanctuaryNetConnectionClass cls{};
        cls.abi = SANCTUARYNET_CONNECTION_CLASS_ABI;
        const int rc = FillClass(P2PProbe::Host{}, &cls, sizeof(cls), 0);
        Check(rc == 0, "full buffer: accepted");
        Check(cls.abi == SANCTUARYNET_CONNECTION_CLASS_ABI, "full buffer: ABI echoed");
        Check(cls.valid == 0 && cls.reason == SANCTUARYNET_CLASS_REASON_NO_PEERS,
              "full buffer: no-peers refusal");
    }

    // 2. Short buffers: refused and not one byte written, including the tail canary.
    {
        const std::size_t sizes[] = {0, 4, 8, sizeof(SanctuaryNetConnectionClass) - 4};
        for (std::size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
            alignas(8) std::uint8_t buffer[128];
            Fill(buffer, sizeof(buffer), 0xA5);
            const int rc = FillClass(P2PProbe::Host{},
                                     reinterpret_cast<SanctuaryNetConnectionClass*>(buffer),
                                     static_cast<std::uint32_t>(sizes[i]), 0);
            std::uint8_t expected[128];
            Fill(expected, sizeof(expected), 0xA5);
            Check(rc == -1, "short buffer: refused");
            Check(Same(buffer, expected, sizeof(buffer)), "short buffer: untouched");
        }
    }

    // 3. An older ABI-2 caller (old layout, its own size) is refused and untouched.
    {
        alignas(8) std::uint8_t buffer[128];
        Fill(buffer, sizeof(buffer), 0x5A);
        auto* old = reinterpret_cast<OldClassAbi2*>(buffer + 16);
        old->abi = 2;
        old->size = sizeof(OldClassAbi2);
        old->valid = 1; // deliberately looks valid: a layout mismatch must still be refused
        old->reason = 0;
        old->suggested_frames = 20;
        std::uint8_t expected[128];
        std::memcpy(expected, buffer, sizeof(buffer));
        const int rc = FillClass(P2PProbe::Host{},
                                 reinterpret_cast<SanctuaryNetConnectionClass*>(old),
                                 static_cast<std::uint32_t>(sizeof(OldClassAbi2)), 0);
        Check(rc == -1, "old ABI-2 caller: refused");
        Check(Same(buffer, expected, sizeof(buffer)), "old ABI-2 caller: untouched");
    }

    // 4. A same-size but different ABI is refused before writing.
    {
        SanctuaryNetConnectionClass cls{};
        Fill(reinterpret_cast<std::uint8_t*>(&cls), sizeof(cls), 0x33);
        cls.abi = 99;
        std::uint8_t expected[sizeof(cls)];
        std::memcpy(expected, &cls, sizeof(cls));
        const int rc = FillClass(P2PProbe::Host{}, &cls, sizeof(cls), 0);
        Check(rc == -1, "wrong ABI: refused");
        Check(Same(reinterpret_cast<std::uint8_t*>(&cls), expected, sizeof(cls)),
              "wrong ABI: untouched");
    }

    // 5. Null is refused, and a successful full write leaves the bytes after the struct alone.
    {
        Check(FillClass(P2PProbe::Host{}, nullptr, sizeof(SanctuaryNetConnectionClass), 0) == -1,
              "null buffer: refused");
        struct Guarded {
            std::uint8_t pre[16];
            SanctuaryNetConnectionClass cls;
            std::uint8_t post[16];
        } guarded{};
        Fill(reinterpret_cast<std::uint8_t*>(&guarded), sizeof(guarded), 0xC7);
        guarded.cls.abi = SANCTUARYNET_CONNECTION_CLASS_ABI;
        std::uint8_t pre[16], post[16];
        std::memcpy(pre, guarded.pre, sizeof(pre));
        std::memcpy(post, guarded.post, sizeof(post));
        const int rc = FillClass(P2PProbe::Host{}, &guarded.cls, sizeof(guarded.cls), 0);
        Check(rc == 0, "guarded full buffer: accepted");
        Check(Same(guarded.pre, pre, sizeof(pre)) && Same(guarded.post, post, sizeof(post)),
              "guarded full buffer: canaries intact");
    }

    // 6. Eight fresh samples produce a valid LAN class through the real fill path.
    {
        P2PProbe::Host host{};
        const std::uint32_t addr = 0x0a000001;
        const std::uint16_t port = 40000;
        host.AddMember(addr, port);
        for (std::uint32_t i = 0; i < 8; ++i) {
            host.AddSample(addr, port, 1500, i * 1000);
        }
        SanctuaryNetConnectionClass cls{};
        cls.abi = SANCTUARYNET_CONNECTION_CLASS_ABI;
        const int rc = FillClass(host, &cls, sizeof(cls), 8000);
        Check(rc == 0, "samples: fill accepted");
        Check(cls.valid == 1 && cls.reason == SANCTUARYNET_CLASS_REASON_NONE,
              "samples: valid class");
        Check(cls.samples == 8 && cls.peers == 1, "samples: eight samples, one peer");
        Check(cls.suggested_frames == 4, "samples: LAN stays at the floor");
    }

    std::printf("p2p-class-abi-test: %s\n", failures == 0 ? "ok" : "FAILED");
    return failures == 0 ? 0 : 1;
}
