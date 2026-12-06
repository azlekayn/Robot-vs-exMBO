// SPDX-License-Identifier: GPL-2.0-or-later
// Unit gate for the per-recipient member address. The server keeps every member's observed
// address; only a LAN member shown to an internet recipient is rewritten to the host's public
// IPv4, and the port is never part of this decision.
#include <cstdio>
#include <string>

#include "public_addr.h"

int main() {
    using PublicAddr::ForRecipient;
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        if (!ok) {
            std::printf("FAIL %s\n", what);
            ++failures;
        }
    };

    // LAN host + internet joiner: the joiner sees the public IP, same 3658 port.
    check(ForRecipient(true, true, "192.0.2.10", "203.0.113.10") == "203.0.113.10",
          "LAN member shown to internet peer");
    // LAN + LAN: unchanged.
    check(ForRecipient(true, false, "192.0.2.10", "203.0.113.10") == "192.0.2.10",
          "LAN member shown to LAN peer");
    // Internet + internet: unchanged.
    check(ForRecipient(false, true, "198.51.100.20", "203.0.113.10") == "198.51.100.20",
          "internet member shown to internet peer");
    check(ForRecipient(false, false, "198.51.100.20", "203.0.113.10") == "198.51.100.20",
          "internet member shown to LAN peer");
    // No known public address: redact. The LAN address is current but only usable inside the
    // LAN, and publishing it to an INTERNET recipient discloses it (the caller warns once).
    check(ForRecipient(true, true, "192.0.2.10", "").empty(),
          "unknown public IP redacts the LAN address");
    check(ForRecipient(true, true, "192.0.2.10", "not-an-ip").empty(),
          "invalid public IP redacts the LAN address");
    // A non-IPv4 LOCAL member cannot be substituted either; it is redacted for the same reason.
    check(ForRecipient(true, true, "2001:db8::1", "").empty(),
          "LAN IPv6 member redacted without a public address");
    // IPv6 members are not represented by an IPv4 public address.
    check(ForRecipient(true, true, "2001:db8::1", "203.0.113.10") == "2001:db8::1",
          "IPv6 member unchanged");
    // A malformed member address is never rewritten.
    check(ForRecipient(true, true, "192.0.2.999", "203.0.113.10") == "192.0.2.999",
          "malformed member address unchanged");

    using PublicAddr::PublicUnicastIPv4;
    using PublicAddr::ValidIPv4;

    // Strict parser: no whitespace, sign, overflow, empty part, trailing text or leading zero.
    for (const char* ok : {"0.0.0.0", "1.2.3.4", "255.255.255.255", "203.0.113.10"}) {
        check(ValidIPv4(ok), ok);
    }
    for (const char* bad : {" 203.0.113.10", "203.0.113.10 ", "+203.0.113.10",
                            "4294967296.0.0.0", "256.1.1.1", "1.2.3", "1.2.3.4.5", "1..3.4",
                            "1.2.3.", ".1.2.3", "01.2.3.4", "1.2.3.04", "1.2.3.-4",
                            "1.2.3.4x", "", "1.2.3.4\n"}) {
        check(!ValidIPv4(bad), bad);
    }

    // Public unicast: the refusals the review named, plus the documentation ranges only in tests.
    for (const char* bad : {"0.0.0.0", "0.1.2.3", "10.1.2.3", "100.64.0.1", "100.127.255.254",
                            "127.0.0.1", "169.254.1.1", "172.16.0.1", "172.31.255.255",
                            "192.0.0.1", "192.168.1.1", "198.18.0.1", "198.19.255.255",
                            "224.0.0.1", "239.1.2.3", "240.0.0.1", "255.255.255.255"}) {
        check(!PublicUnicastIPv4(bad), bad);
    }
    for (const char* doc : {"192.0.2.1", "198.51.100.7", "203.0.113.10"}) {
        check(!PublicUnicastIPv4(doc), doc);
        check(PublicUnicastIPv4(doc, true), doc);
    }
    for (const char* good : {"1.1.1.1", "8.8.8.8", "100.63.255.255", "100.128.0.0",
                             "172.15.255.255", "172.32.0.0", "192.0.1.1", "198.17.255.255",
                             "198.20.0.0", "223.255.255.255"}) {
        check(PublicUnicastIPv4(good), good);
    }

    if (failures != 0) {
        std::printf("%d public-addr check(s) failed\n", failures);
        return 1;
    }
    std::printf("public-addr: LAN->internet rewritten, LAN->LAN and internet->internet unchanged\n");
    return 0;
}
