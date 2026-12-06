// SPDX-License-Identifier: GPL-2.0-or-later
// Unit gate for EXMBO_P2P_BIND. A bad value must be refused before bind(), never guessed: a
// mistyped address that silently fell back to INADDR_ANY would expose a supposedly loopback
// instance on every interface.
#include <cstdio>
#include <cstring>

#include "p2p_bind_policy.h"

int main() {
    using P2PBindPolicy::ValidIPv4;
    int failures = 0;
    const auto check = [&](bool ok, const char* what) {
        if (!ok) {
            std::printf("FAIL %s\n", what);
            ++failures;
        }
    };

    check(ValidIPv4("127.0.0.1"), "loopback accepted");
    check(ValidIPv4("127.0.0.2"), "second loopback accepted");
    check(ValidIPv4("0.0.0.0"), "wildcard literal accepted");
    check(ValidIPv4("192.168.1.20"), "RFC1918 address accepted");
    check(ValidIPv4("255.255.255.255"), "all-ones accepted");
    check(ValidIPv4("1.2.3.4"), "short public address accepted");

    check(!ValidIPv4(nullptr), "null refused");
    check(!ValidIPv4(""), "empty refused");
    check(!ValidIPv4("localhost"), "host name refused");
    check(!ValidIPv4("127.0.0"), "three parts refused");
    check(!ValidIPv4("127.0.0.1.5"), "five parts refused");
    check(!ValidIPv4("127.0.0."), "trailing dot refused");
    check(!ValidIPv4(".127.0.0.1"), "leading dot refused");
    check(!ValidIPv4("127..0.1"), "empty part refused");
    check(!ValidIPv4("127.0.0.256"), "out-of-range part refused");
    check(!ValidIPv4("127.0.0.1:3658"), "port refused");
    check(!ValidIPv4(" 127.0.0.1"), "leading space refused");
    check(!ValidIPv4("127.0.0.1\n"), "trailing newline refused");
    check(!ValidIPv4("127.00.0.1"), "leading zero refused");
    check(!ValidIPv4("0x7f.0.0.1"), "hex refused");

    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("p2p bind policy: ok\n");
    return 0;
}
