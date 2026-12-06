// SPDX-License-Identifier: GPL-2.0-or-later
//
// Where the P2P transport socket binds. The default is unchanged (all interfaces, INADDR_ANY);
// EXMBO_P2P_BIND=a.b.c.d lets a second instance on one PC bind its own loopback address/port so
// the instances do not share a socket. Only a canonical dotted-decimal IPv4 literal is accepted:
// no host names, no port. 0.0.0.0 is accepted because it is the same as the default
// (all interfaces); 127.0.0.1 makes the instance loopback-only.
#pragma once

#include <cstddef>

namespace P2PBindPolicy {

// Same strictness as the server's public-address parser: four 1-3 digit parts, no sign, no
// whitespace, no leading zero, each 0-255.
constexpr bool ValidIPv4(const char* text) {
    if (!text) {
        return false;
    }
    unsigned part = 0, parts = 0, digits = 0;
    for (const char* p = text; ; ++p) {
        const char ch = *p;
        if (ch >= '0' && ch <= '9') {
            if (digits == 3) {
                return false;
            }
            if (digits == 0 && ch == '0' && p[1] >= '0' && p[1] <= '9') {
                return false; // leading zero
            }
            part = part * 10 + static_cast<unsigned>(ch - '0');
            if (part > 255 || ++digits > 3) {
                return false;
            }
        } else if (ch == '.') {
            if (digits == 0 || parts == 3) {
                return false;
            }
            ++parts;
            part = 0;
            digits = 0;
        } else if (ch == '\0') {
            return parts == 3 && digits != 0;
        } else {
            return false;
        }
    }
}

} // namespace P2PBindPolicy
