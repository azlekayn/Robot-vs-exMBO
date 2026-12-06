// SPDX-License-Identifier: GPL-2.0-or-later

#include "public_addr.h"

namespace PublicAddr {
namespace {

// Strict dotted-decimal parser: four parts, each 1-3 ASCII digits, no sign, whitespace, leading
// zero or value above 255. Returns the octets in order. The original text is what gets written,
// so accepting only the canonical form keeps the reply unambiguous.
bool ParseIPv4(const std::string& text, unsigned* a, unsigned* b, unsigned* c, unsigned* d) {
    unsigned* parts[4] = {a, b, c, d};
    size_t index = 0;
    size_t start = 0;
    while (index < text.size()) {
        const size_t dot = text.find('.', start);
        const size_t end = dot == std::string::npos ? text.size() : dot;
        const size_t length = end - start;
        if (length == 0 || length > 3) return false;
        if (length > 1 && text[start] == '0') return false; // no leading-zero forms
        unsigned value = 0;
        for (size_t i = start; i < end; ++i) {
            const char ch = text[i];
            if (ch < '0' || ch > '9') return false;
            value = value * 10 + static_cast<unsigned>(ch - '0');
        }
        if (value > 255) return false;
        if (index >= 4) return false;
        *parts[index++] = value;
        if (dot == std::string::npos) break;
        start = end + 1;
    }
    return index == 4;
}

bool InRange(unsigned value, unsigned low, unsigned high) {
    return value >= low && value <= high;
}

} // namespace

bool ValidIPv4(const std::string& text) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    return ParseIPv4(text, &a, &b, &c, &d);
}

bool PublicUnicastIPv4(const std::string& text, bool allow_documentation) {
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (!ParseIPv4(text, &a, &b, &c, &d)) return false;

    if (a == 0 || a == 10 || a == 127) return false;             // 0/8, 10/8, 127/8
    if (a == 100 && InRange(b, 64, 127)) return false;           // 100.64/10 CGNAT
    if (a == 169 && b == 254) return false;                      // 169.254/16 link-local
    if (a == 172 && InRange(b, 16, 31)) return false;            // 172.16/12
    if (a == 192 && b == 0 && c == 0) return false;              // 192.0.0/24 IETF
    if (a == 192 && b == 88 && c == 99) return false;            // 192.88.99/24 6to4 relay
    if (a == 192 && b == 168) return false;                      // 192.168/16
    if (a == 198 && InRange(b, 18, 19)) return false;            // 198.18/15 benchmarking
    if (a >= 224) return false;                                  // multicast (224/4), reserved, broadcast

    const bool documentation = (a == 192 && b == 0 && c == 2) ||
                               (a == 198 && b == 51 && c == 100) ||
                               (a == 203 && b == 0 && c == 113);
    if (documentation) return allow_documentation;

    return true;
}

std::string ForRecipient(bool member_local, bool recipient_internet,
                         const std::string& member_addr, const std::string& public_ip) {
    if (!member_local || !recipient_internet) return member_addr;
    // An INTERNET recipient can only use a public address for a LOCAL member. With no public
    // address (--no-upnp and no --public-ip) the private LAN address would be current, usable
    // only inside the LAN, and a disclosure; publish nothing instead and keep the warning.
    if (!ValidIPv4(public_ip)) return {};
    if (!ValidIPv4(member_addr)) return member_addr;
    return public_ip;
}

} // namespace PublicAddr
