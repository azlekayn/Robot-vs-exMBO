// SPDX-License-Identifier: GPL-2.0-or-later
//
// Unit gate for the product's gated wire format (p2p_input_wire.h): the same PrepareFrames() that
// p2p_sockets.cpp calls, plus the NACK/retransmit frame layout. This is the product glue that used
// to be code-read only (R3 pass-2 must-fix 1/2): 87/88 B are ordered whatever the size, only the
// documented 0x144 mirror is unordered, each send carries the two previous messages with their own
// ordinals, and a NACK is the 8-byte request the sender answers.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "p2p_input_channel.h"
#include "p2p_input_wire.h"

namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using namespace P2PInputWire;

int failures = 0;
void Check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

std::vector<u8> Body(std::size_t n, u8 seed) {
    std::vector<u8> b(n);
    for (std::size_t i = 0; i < n; ++i) {
        b[i] = static_cast<u8>(seed + i);
    }
    return b;
}

u16 Ord(const std::vector<u8>& f) {
    return static_cast<u16>(f[0] | (f[1] << 8));
}
u16 Flags(const std::vector<u8>& f) {
    return static_cast<u16>(f[2] | (f[3] << 8));
}

} // namespace

int main() {
    constexpr std::size_t kMirror = 0x144;

    // 1. the measured guest message (87 B / 88 B) is ordered: no size cutoff, only the mirror is
    //    unordered (the old 64 B rule would have marked both unordered and made the fix inert).
    for (std::size_t len : {87u, 88u, 52u}) {
        Check(!IsUnordered(len, kMirror), std::to_string(len) + " B is ordered");
    }
    Check(IsUnordered(324, kMirror), "the 0x144 mirror is the unordered stream");
    Check(!IsUnordered(323, kMirror) && !IsUnordered(325, kMirror),
          "only the exact mirror length is unordered");

    // 2. one send = the current message plus the two previous, each with its ordinal and body.
    {
        const auto current = Body(87, 0x10);
        const auto prev0 = Body(87, 0x20);
        const auto prev1 = Body(87, 0x30);
        std::array<std::vector<u8>, 2> previous{prev0, prev1};
        std::array<u16, 2> previous_ordinal{41, 42};
        std::vector<std::vector<u8>> frames;
        PrepareFrames(43, 0, current.data(), current.size(), kMirror, previous, previous_ordinal,
                      2, frames);
        Check(frames.size() == 3, "a send carries the current and two previous messages");
        Check(Ord(frames[0]) == 43 && Flags(frames[0]) == 0, "current frame: ordinal 43, flags 0");
        Check(Ord(frames[1]) == 41 && Ord(frames[2]) == 42,
              "previous frames keep their own ordinals (41, 42)");
        Check(frames[0].size() == 4 + 87 && frames[1].size() == 4 + 87,
              "each ordered frame is [ordinal][flags] + the 87 B body");
        Check(std::equal(current.begin(), current.end(), frames[0].begin() + 4),
              "the current body is copied verbatim");
        Check(std::equal(prev0.begin(), prev0.end(), frames[1].begin() + 4) &&
                  std::equal(prev1.begin(), prev1.end(), frames[2].begin() + 4),
              "the previous bodies are copied verbatim");
    }

    // 3. the first send has no previous copies.
    {
        const auto current = Body(88, 0x40);
        std::vector<std::vector<u8>> frames;
        PrepareFrames(0, 0, current.data(), current.size(), kMirror,
                      std::array<std::vector<u8>, 2>{}, std::array<u16, 2>{}, 0, frames);
        Check(frames.size() == 1, "the first send carries only the current message");
        Check(Ord(frames[0]) == 0 && frames[0].size() == 4 + 88, "first frame: ordinal 0, 88 B");
    }

    // 4. the mirror is one unordered frame and no copies, even when a previous state exists.
    {
        const auto mirror = Body(324, 0x50);
        std::array<std::vector<u8>, 2> previous{Body(87, 0x20), Body(87, 0x30)};
        std::array<u16, 2> previous_ordinal{1, 2};
        std::vector<std::vector<u8>> frames;
        PrepareFrames(99, Libraries::Net::P2PInputChannel::kFlagUnordered, mirror.data(),
                      mirror.size(), kMirror, previous, previous_ordinal, 2, frames);
        Check(frames.size() == 1, "the mirror does not carry copies");
        Check(Flags(frames[0]) == Libraries::Net::P2PInputChannel::kFlagUnordered,
              "the mirror is marked unordered");
        Check(frames[0].size() == 4 + 324 && std::equal(mirror.begin(), mirror.end(),
                                                        frames[0].begin() + 4),
              "the mirror body is delivered untouched");
    }

    // 5. the NACK request and the retransmit answer have the exact layout the product sends.
    {
        const auto nack = NackFrame(0x0102, 0x0304, 0x0506);
        Check(nack.size() == 8, "a NACK is 8 bytes");
        Check(nack[0] == 0x02 && nack[1] == 0x01 && nack[2] == 0x04 && nack[3] == 0x03,
              "NACK header carries [our vport][peer vport]");
        Check(nack[4] == 0x06 && nack[5] == 0x05 && nack[6] == 0x01 && nack[7] == 0x00,
              "NACK carries the ordinal and kFlagNack");

        const auto body = Body(87, 0x60);
        const auto answer = DataFrame(0x0102, 0x0304, 0x0506, 0, body.data(), body.size());
        Check(answer.size() == 8 + 87, "a retransmit is header + the body");
        Check(answer[4] == 0x06 && answer[5] == 0x05 && answer[6] == 0 && answer[7] == 0,
              "a retransmit carries the ordinal and flags 0");
        Check(std::equal(body.begin(), body.end(), answer.begin() + 8),
              "the retransmit body is copied verbatim");
    }

    // 6. the relay-carried reverse request: the same 4-byte body, and the strict test the relay
    //    plane and the destination both use. Length and flags are part of the shape.
    {
        const auto relay_nack = NackBody(0xBEEF);
        Check(relay_nack.size() == kHeader, "a relay NACK body is exactly 4 bytes");
        Check(relay_nack[0] == 0xEF && relay_nack[1] == 0xBE, "relay NACK carries the ordinal");
        Check(relay_nack[2] == 0x01 && relay_nack[3] == 0x00, "relay NACK carries kFlagNack only");
        Check(NackOrdinal(relay_nack.data()) == 0xBEEF, "the ordinal round-trips");
        Check(IsNackBody(relay_nack.data(), relay_nack.size()), "the product's own body is accepted");

        // ... and every deviation is refused, whether it is a length or an extra flag.
        for (std::size_t len : {0u, 1u, 2u, 3u, 5u, 8u, 87u}) {
            std::vector<u8> wrong(len, 0);
            if (len >= 4) {
                wrong[2] = 0x01;
            }
            Check(!IsNackBody(wrong.data(), wrong.size()),
                  "a " + std::to_string(len) + " B body is not a NACK");
        }
        auto flagged = relay_nack;
        flagged[2] = static_cast<u8>(0x01 | 0x04); // kFlagNack | kFlagUnordered
        Check(!IsNackBody(flagged.data(), flagged.size()),
              "kFlagNack with another flag is not a NACK");
        Check(!IsNackBody(nullptr, relay_nack.size()), "a null body is not a NACK");

        // The direct frame and the relay body are the same message apart from the vport header.
        const auto direct = NackFrame(0x0102, 0x0304, 0xBEEF);
        Check(direct.size() == 4 + relay_nack.size() &&
                  std::equal(relay_nack.begin(), relay_nack.end(), direct.begin() + 4),
              "the direct NACK carries the same 4-byte body");
    }

    std::printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
