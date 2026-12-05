// SPDX-License-Identifier: GPL-2.0-or-later
//
// The address a member is advertised at. A LAN member's private address is only useful to another
// LAN peer; an internet peer needs the host's public address (same port). The server keeps the
// observed address internally and substitutes at serialization time, per recipient.
#pragma once

#include <string>

namespace PublicAddr {

// True for exactly four decimal octets (0-255) separated by dots. Rejects whitespace, a sign,
// leading zeros, empty parts, trailing text and overflow, so the original string can be used
// verbatim in a reply.
bool ValidIPv4(const std::string& text);

// True for a globally routable unicast IPv4 address. Rejects 0/8, 10/8, 100.64/10 (CGNAT),
// 127/8, 169.254/16, 172.16/12, 192.0.0/24, 192.0.2/24, 192.88.99/24, 192.168/16, 198.18/15,
// 198.51.100/24, 203.0.113/24, 224/4 (multicast) and 240/4 (reserved/broadcast). The TEST-NET
// documentation ranges (192.0.2/24, 198.51.100/24, 203.0.113/24) are accepted only when
// `allow_documentation` is set; tests use them, production callers must not.
bool PublicUnicastIPv4(const std::string& text, bool allow_documentation = false);

// The address to send to a recipient. Only a LOCAL member shown to an INTERNET recipient is
// rewritten, and only when the member address is IPv4 and `public_ip` is valid. LAN↔LAN and
// internet↔internet are never changed.
std::string ForRecipient(bool member_local, bool recipient_internet,
                         const std::string& member_addr, const std::string& public_ip);

} // namespace PublicAddr
