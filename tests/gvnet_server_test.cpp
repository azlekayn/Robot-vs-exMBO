// SPDX-License-Identifier: GPL-2.0-or-later
// Predicate checks for gvnet-server: the security filters, code parsing, MBON regional
// grouping and STUN binding rules that have no network path.
//
// This file is not a translation unit of its own. gpu/bbnet/server/gvnet_server.cpp includes
// it from its `#ifdef GVNET_TEST` branch because the checks call that file's internal
// helpers and constants (anonymous namespace), and it defines the test binary's main().
// Built by tools/gvnet-server/CMakeLists.txt (target gvnet-server-predicate-test).

// The predicate suite builds bare clients without a sign-in. A join that the test expects to
// succeed models a real rc13 client, which advertises the ordered input plane; the compat
// refusal decision itself is covered by tests/compat_gate_test.cpp.
static Client& CompatClient(Client& client) {
    client.compat_bits = ShadNetCompat::kAll;
    return client;
}

int main() {

    std::string platform_error;
    if (!platform::Startup(&platform_error)) {
        std::printf("FAIL: platform startup: %s\n", platform_error.c_str());
        return 1;
    }
    int failures = 0;

    // Internet peers must be told the host's public IPv4 for a LAN member, because the private
    // address is not routable to them. LAN↔LAN and internet↔internet are unchanged; the port is
    // always preserved.
    {
        Member lan;
        lan.npid = "lan-host";
        lan.member_id = 1;
        lan.addr = "192.0.2.10";
        lan.port = 3658;
        lan.endpoint_seen = NowUsec();
        lan.source = SourceClass::Local;
        Member net;
        net.npid = "net-peer";
        net.member_id = 2;
        net.addr = "198.51.100.20";
        net.port = 62117;
        net.endpoint_seen = NowUsec();
        net.source = SourceClass::Internet;
        Client lan_client;
        lan_client.source = SourceClass::Local;
        Client net_client;
        net_client.source = SourceClass::Internet;

        g_public_ip = "203.0.113.10";
        const auto lan_seen_by_net = MemberData(lan, net_client);
        const auto lan_seen_by_lan = MemberData(lan, lan_client);
        const auto net_seen_by_net = MemberData(net, net_client);
        if (lan_seen_by_net.addr() != "203.0.113.10" || lan_seen_by_net.port() != 3658) {
            std::printf("FAIL LAN member not replaced with public IP for internet peer\n");
            ++failures;
        }
        if (lan_seen_by_lan.addr() != "192.0.2.10") {
            std::printf("FAIL LAN member address changed for LAN peer\n");
            ++failures;
        }
        if (net_seen_by_net.addr() != "198.51.100.20" || net_seen_by_net.port() != 62117) {
            std::printf("FAIL internet member address changed for internet peer\n");
            ++failures;
        }
        g_public_ip.clear();
        const auto redacted = MemberData(lan, net_client);
        if (!redacted.addr().empty() || redacted.port() != 0) {
            std::printf("FAIL unknown public IP must redact the LAN member for internet peers\n");
            ++failures;
        }
    }

    // A member's endpoint is captured when it joins, but the STUN ping that registers it can
    // arrive afterwards. The server must publish the live binding then (the 2026-12-06 playtest
    // handed every peer `member=<id>` with port 0 and they all stalled), and must never invent a
    // port when it has none.
    {
        Member member;
        member.npid = "late-ping";
        member.member_id = 3;
        member.addr = "198.51.100.30";
        member.port = 0; // joined before its first STUN ping
        member.source = SourceClass::Internet;
        Client reader;
        reader.source = SourceClass::Internet;
        reader.title = "CUSA18758";
        reader.lobby = "";
        const auto key = std::make_tuple(GameKey(reader.title), kServerScope, member.npid);
        g_udp.erase(key);
        // A live binding is published only when it belongs to the member's current connection.
        Client owner;
        owner.authed = true;
        owner.title = reader.title;
        owner.lobby = reader.lobby;
        owner.npid = member.npid;
        owner.fd = 9001;
        owner.peer_ip = "203.0.113.77";
        g_clients[owner.fd] = owner;

        if (MemberData(member, reader).port() != 0) {
            std::printf("FAIL member with no UDP binding must publish port 0, not a guess\n");
            ++failures;
        }
        if (MemberData(member, reader).addr() != "198.51.100.30") {
            std::printf("FAIL member without a binding must keep its join-time address\n");
            ++failures;
        }

        UdpEntry binding;
        binding.ip = "203.0.113.77";
        binding.port = 43210;
        binding.seen = NowUsec();
        binding.client_ip = "203.0.113.77"; // confirmed by a ping from this connection
        g_udp[key] = binding;
        const auto live = MemberData(member, reader);
        if (live.addr() != "203.0.113.77" || live.port() != 43210) {
            std::printf("FAIL member endpoint must come from the live UDP binding\n");
            ++failures;
        }
        // The stale join-time port must not win over the live binding, and the live binding must
        // not win once it is gone (a member that left the UDP table keeps its last room copy).
        member.addr = "198.51.100.31";
        member.port = 3658;
        member.endpoint_seen = NowUsec();
        const auto live_still = MemberData(member, reader);
        if (live_still.addr() != "203.0.113.77" || live_still.port() != 43210) {
            std::printf("FAIL live UDP binding must win over a stale room endpoint\n");
            ++failures;
        }
        // A binding older than kBindingFreshUsec is not published, even if it is still in the
        // table: the room copy follows the same freshness rule as the join path. With both the
        // live binding and the room copy stale, only the address is published.
        const uint64_t stale_seen =
            NowUsec() > kBindingFreshUsec ? NowUsec() - kBindingFreshUsec - 1 : 1;
        binding.seen = stale_seen;
        member.endpoint_seen = stale_seen;
        g_udp[key] = binding;
        const auto stale_live = MemberData(member, reader);
        if (stale_live.port() != 0) {
            std::printf("FAIL a stale live binding must publish port 0\n");
            ++failures;
        }
        g_udp.erase(key);
        member.endpoint_seen = NowUsec();
        const auto fallback = MemberData(member, reader);
        if (fallback.addr() != "198.51.100.31" || fallback.port() != 3658) {
            std::printf("FAIL join-time endpoint used when no live binding exists\n");
            ++failures;
        }
        g_clients.erase(owner.fd);
    }

    // A LOCAL member's live address must never be published to an INTERNET recipient when the
    // host has no public address (--no-upnp and no --public-ip): redact the address and the port
    // instead of leaking a current LAN-IP:port.
    {
        Member member;
        member.npid = "lan-live";
        member.member_id = 6;
        member.addr = "192.0.2.60";
        member.port = 3658;
        member.source = SourceClass::Local;
        Client reader;
        reader.source = SourceClass::Internet;
        reader.title = "CUSA18758";
        reader.lobby = "";
        const auto key = std::make_tuple(GameKey(reader.title), kServerScope, member.npid);

        UdpEntry binding;
        binding.ip = "192.0.2.61";
        binding.port = 41111;
        binding.seen = NowUsec();
        binding.client_ip = "192.0.2.61";
        g_udp[key] = binding;
        Client owner;
        owner.authed = true;
        owner.title = reader.title;
        owner.lobby = reader.lobby;
        owner.npid = member.npid;
        owner.fd = 9002;
        owner.peer_ip = "192.0.2.61";
        g_clients[owner.fd] = owner;
        g_public_ip.clear();
        const auto redacted = MemberData(member, reader);
        if (!redacted.addr().empty() || redacted.port() != 0) {
            std::printf("FAIL LAN member live endpoint leaked to internet without public IP\n");
            ++failures;
        }
        // A LAN recipient still sees the live LAN endpoint.
        Client lan_reader;
        lan_reader.source = SourceClass::Local;
        lan_reader.title = reader.title;
        lan_reader.lobby = reader.lobby;
        const auto visible = MemberData(member, lan_reader);
        if (visible.addr() != "192.0.2.61" || visible.port() != 41111) {
            std::printf("FAIL LAN recipient must keep the live LAN endpoint\n");
            ++failures;
        }
        // With a public address the internet recipient gets it, same port.
        g_public_ip = "203.0.113.10";
        const auto mapped = MemberData(member, reader);
        if (mapped.addr() != "203.0.113.10" || mapped.port() != 41111) {
            std::printf("FAIL public address must replace the LAN endpoint\n");
            ++failures;
        }
        g_public_ip.clear();
        g_udp.erase(key);
        g_clients.erase(owner.fd);
    }

    // UPnP external-address classification: a private-IP IGD (double NAT) and every non-public
    // answer are refused; a documentation address is accepted only in the test build.
    {
        struct Case {
            int valid;
            const char* text;
            bool allow_docs;
            bool want;
        };
        const Case cases[] = {
            {2, "203.0.113.10", true, false},
            {1, "", false, false},
            {1, "not-an-ip", false, false},
            {1, "127.0.0.1", false, false},
            {1, "10.1.2.3", false, false},
            {1, "100.64.0.1", false, false},
            {1, "169.254.1.1", false, false},
            {1, "224.0.0.1", false, false},
            {1, "255.255.255.255", false, false},
            {1, "203.0.113.10", false, false},
            {1, "203.0.113.10", true, true},
            {1, "1.1.1.1", false, true},
            {0, "1.1.1.1", false, false},
            {3, "1.1.1.1", false, false},
        };
        for (const auto& c : cases) {
            if (UpnpMap::ExternalAddressUsable(c.valid, c.text, c.allow_docs) != c.want) {
                std::printf("FAIL UPnP external address valid=%d text=%s allow_docs=%d\n", c.valid,
                            c.text, c.allow_docs ? 1 : 0);
                ++failures;
            }
        }
    }

    // UPnP retry policy and WAN classification. The mapper retries 5/15/60 s then every 5 min,
    // and renews before half the lease; the launcher reads both /status values.
    {
        const unsigned want[] = {5, 15, 60, 300, 300, 300};
        for (unsigned attempt = 0; attempt < sizeof(want) / sizeof(want[0]); ++attempt) {
            if (UpnpMap::RetryDelaySeconds(attempt) != want[attempt]) {
                std::printf("FAIL UPnP retry attempt %u = %u\n", attempt,
                            UpnpMap::RetryDelaySeconds(attempt));
                ++failures;
            }
        }
        if (UpnpMap::RenewIntervalSeconds(3600, 1800) != 1800 ||
            UpnpMap::RenewIntervalSeconds(60, 55) != 30 ||
            UpnpMap::RenewIntervalSeconds(1, 1) != 1) {
            std::printf("FAIL UPnP renewal interval %u/%u\n",
                        UpnpMap::RenewIntervalSeconds(60, 55),
                        UpnpMap::RenewIntervalSeconds(3600, 1800));
            ++failures;
        }
        struct WanCase {
            const char* text;
            const char* want;
        };
        const WanCase wan_cases[] = {
            {"203.0.113.10", "unknown"}, {"1.1.1.1", "public"},
            {"192.168.1.1", "private"},  {"10.0.0.1", "private"},
            {"100.64.0.1", "cgnat"},     {"100.127.255.254", "cgnat"},
            {"100.128.0.1", "public"},   {"224.0.0.1", "unknown"},
            {"198.18.0.1", "unknown"},   {"192.0.2.1", "unknown"},
            {"255.255.255.255", "unknown"}, {"not-an-ip", "unknown"},
        };
        for (const auto& c : wan_cases) {
            if (std::strcmp(UpnpMap::AddressClass(c.text), c.want) != 0) {
                std::printf("FAIL WAN class %s = %s (want %s)\n", c.text,
                            UpnpMap::AddressClass(c.text), c.want);
                ++failures;
            }
        }
    }

    // The server mapper accepts a control URL only on the description's private-LAN host:port.
    {
        const auto check_control = [&](const char* desc, const char* control, bool want) {
            if (UpnpMap::ControlUrlConfined(desc, control) != want) {
                std::printf("FAIL control URL confinement desc=%s control=%s\n", desc, control);
                ++failures;
            }
        };
        check_control("http://192.168.1.1:5000/root.xml", "http://192.168.1.1:5000/ctl/ip", true);
        check_control("http://192.168.1.1:5000/root.xml", "http://10.0.0.9:5000/ctl/ip", false);
        check_control("http://192.168.1.1:5000/root.xml", "http://192.168.1.1:5001/ctl/ip", false);
        check_control("http://8.8.8.8/root.xml", "http://8.8.8.8/ctl/ip", false);
        check_control("http://router/root.xml", "http://router/ctl/ip", false);
        check_control("https://192.168.1.1/root.xml", "https://192.168.1.1/ctl/ip", false);
        const auto check_client = [&](const char* client, const char* desc, const char* lan,
                                      bool want) {
            if (UpnpMap::ConflictMayReplace(client, desc, lan) != want) {
                std::printf("FAIL conflict client=%s desc=%s lan=%s\n",
                            client ? client : "(null)", desc ? desc : "(null)", lan);
                ++failures;
            }
        };
        check_client("192.168.1.5", "exmbo", "192.168.1.5", true);
        check_client("192.168.1.5", "other", "192.168.1.5", false);
        check_client("192.168.1.6", "exmbo", "192.168.1.5", false);
        check_client(nullptr, "exmbo", "192.168.1.5", false);
        const auto check_lan = [&](const char* text, bool want) {
            if (UpnpMap::IsPrivateLanIPv4(text) != want) {
                std::printf("FAIL private LAN %s\n", text);
                ++failures;
            }
        };
        check_lan("10.1.2.3", true);
        check_lan("172.16.0.1", true);
        check_lan("192.168.1.1", true);
        check_lan("169.254.1.1", true);
        check_lan("100.64.0.1", false);
        check_lan("8.8.8.8", false);
        check_lan("127.0.0.1", false);
        check_lan("not-an-ip", false);
    }

    // /shutdown: header parsing stops at the blank line, and Host/Origin are loopback-only.
    {
        const std::string body_token =
            "POST /shutdown HTTP/1.1\r\nHost: 127.0.0.1:31336\r\n\r\n"
            "Authorization: Bearer body-token\r\n";
        if (!HeaderValue(body_token, "authorization").empty()) {
            std::printf("FAIL HeaderValue read a body line as a header\n");
            ++failures;
        }
        const std::string header_token =
            "POST /shutdown HTTP/1.1\r\nHost: 127.0.0.1:31336\r\n"
            "Authorization: Bearer header-token\r\n\r\nbody";
        if (HeaderValue(header_token, "authorization") != "Bearer header-token") {
            std::printf("FAIL HeaderValue missed the real Authorization header\n");
            ++failures;
        }
        if (!HeaderPresent("POST /shutdown HTTP/1.1\r\nOrigin: \r\n\r\n", "origin")) {
            std::printf("FAIL an empty Origin header was not detected\n");
            ++failures;
        }
        if (HeaderPresent("POST /shutdown HTTP/1.1\r\nHost: 127.0.0.1:31336\r\n\r\n"
                          "Origin: http://evil.example\r\n",
                          "origin")) {
            std::printf("FAIL HeaderPresent read a body line as a header\n");
            ++failures;
        }
        const auto check_host = [&](const char* host, bool want) {
            if (ShutdownHostAllowed(host, 31336) != want) {
                std::printf("FAIL shutdown Host %s\n", host);
                ++failures;
            }
        };
        check_host("127.0.0.1:31336", true);
        check_host("localhost:31336", true);
        check_host("127.0.0.1", false);
        check_host("127.0.0.1:31337", false);
        check_host("evil.example:31336", false);
        check_host("", false);
    }

    // --all-peers-internet disables the rewrite; the startup warning must say so plainly.
    {
        const char* warning = AllPeersInternetWarning();
        if (warning == nullptr || std::strstr(warning, "not rewritten") == nullptr ||
            std::strstr(warning, "LAN members") == nullptr) {
            std::printf("FAIL --all-peers-internet warning does not name the disabled rewrite\n");
            ++failures;
        }
    }

#ifdef _WIN32
    {
        // A Win64 SOCKET above 31 bits must survive the HTTP helper lookup. This
        // uses the queue path only (no real send), so it runs without a socket.
        const auto high = static_cast<platform::Socket>(uintptr_t{1} << 40);
        g_http[high] = HttpConn{};
        HttpSend(high, 200, "OK", "text/plain", "x");
        const auto it = g_http.find(high);
        if (it == g_http.end() || it->second.out.empty()) {
            std::printf("FAIL high SOCKET was truncated by HttpSend\n");
            ++failures;
        }
        g_http.erase(high);
    }
#endif
    const auto check_discovery = [&](const char* text, bool want) {
        in_addr a{};
        if (!platform::ParseIPv4(text, &a)) { std::printf("FAIL parse %s\n", text); ++failures; return; }
        const bool got = DiscoverySourceAllowed(a);
        if (got != want) {
            std::printf("FAIL discovery %s -> %d (want %d)\n", text, got, want);
            ++failures;
        }
    };
    check_discovery("127.0.0.1", true);
    check_discovery("127.255.255.254", true);
    check_discovery("10.1.2.3", true);
    check_discovery("172.16.0.1", true);
    check_discovery("172.31.255.255", true);
    check_discovery("172.32.0.1", false);
    check_discovery("192.168.1.20", true);
    check_discovery("169.254.1.1", true);
    check_discovery("100.64.0.1", true);
    check_discovery("100.127.255.255", true);
    check_discovery("100.128.0.1", false);
    check_discovery("8.8.8.8", false);
    check_discovery("1.1.1.1", false);
    check_discovery("0.0.0.0", false);

    // S3 discovery reply destination: only a unicast source is answered. A subnet broadcast
    // (or its network address) must be dropped before a reply is built.
    const auto make_iface = [](const char* ip, unsigned prefix) {
        platform::InterfaceBroadcast iface;
        iface.ip = ip;
        iface.prefix = prefix;
        in_addr a{};
        if (platform::ParseIPv4(ip, &a)) {
            const uint32_t mask = prefix == 0 ? 0u
                                 : prefix >= 32 ? 0xFFFFFFFFu
                                                : (0xFFFFFFFFu << (32 - prefix));
            iface.broadcast.s_addr = htonl((ntohl(a.s_addr) & mask) | ~mask);
        }
        return iface;
    };
    const std::vector<platform::InterfaceBroadcast> local_nets = {
        make_iface("192.168.1.1", 24), make_iface("10.0.0.5", 16),
        make_iface("172.16.5.1", 28), make_iface("100.64.0.1", 10),
        make_iface("100.100.100.5", 32),
        // /31 (RFC 3021) and /30 boundaries. make_iface computes a Windows-style broadcast for
        // the /31 entries, which is exactly the case the prefix > 30 skip must handle.
        make_iface("198.18.0.0", 31), make_iface("192.168.1.2", 31),
        make_iface("172.20.0.5", 30)};
    const auto check_unicast = [&](const char* text, unsigned short port, bool want) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        if (!platform::ParseIPv4(text, &a.sin_addr)) {
            std::printf("FAIL unicast parse %s\n", text);
            ++failures;
            return;
        }
        const bool got = DiscoverySourceIsUnicast(a, local_nets);
        if (got != want) {
            std::printf("FAIL unicast %s:%u -> %d (want %d)\n", text, port, got, want);
            ++failures;
        }
    };
    check_unicast("192.168.1.2", 4000, true);
    check_unicast("192.168.1.1", 4000, true);
    check_unicast("192.168.1.255", 4000, false);
    check_unicast("192.168.1.0", 4000, false);
    check_unicast("10.0.0.5", 4000, true);
    check_unicast("10.0.255.255", 4000, false);
    check_unicast("10.0.0.0", 4000, false);
    check_unicast("172.16.5.14", 4000, true);
    check_unicast("172.16.5.15", 4000, false);
    check_unicast("172.16.5.0", 4000, false);
    check_unicast("100.64.0.255", 4000, true); // valid host in the /10
    check_unicast("100.127.255.255", 4000, false);
    check_unicast("100.64.0.0", 4000, false);
    check_unicast("100.100.100.5", 4000, true); // /32 host is not a broadcast
    check_unicast("198.18.0.0", 4000, true);    // /31 first host (also its network address)
    check_unicast("198.18.0.1", 4000, true);    // /31 peer (Windows calls this a broadcast)
    check_unicast("192.168.1.2", 4000, true);   // /31 first host
    check_unicast("192.168.1.3", 4000, true);   // /31 peer
    check_unicast("172.20.0.5", 4000, true);    // /30 host
    check_unicast("172.20.0.6", 4000, true);    // /30 other host
    check_unicast("172.20.0.4", 4000, false);   // /30 network
    check_unicast("172.20.0.7", 4000, false);   // /30 broadcast
    check_unicast("255.255.255.255", 4000, false);
    check_unicast("127.0.0.0", 4000, false);
    check_unicast("127.255.255.255", 4000, false);
    check_unicast("127.0.0.1", 4000, true);
    check_unicast("0.0.0.0", 4000, false);
    check_unicast("224.0.0.1", 4000, false);
    check_unicast("239.255.255.250", 4000, false);
    check_unicast("192.168.1.2", 0, false); // source port 0
    const auto check_code = [&](const std::string& in, bool valid, const char* want) {
        const auto got = NormalizeCode(in);
        if (got.has_value() != valid || (valid && *got != want)) {
            std::printf("FAIL code %s -> %s\n", in.c_str(), got ? got->c_str() : "(invalid)");
            ++failures;
        }
    };
    check_code("ab-12 cd", true, "AB12CD");
    check_code("", true, "");
    check_code("abc_123", false, "");
    check_code("<script>", false, "");
    check_code("%41", false, "");
    check_code(std::string(65, 'A'), false, "");
    if (!ConstantTimeEqual("secret", "secret")) { std::printf("FAIL constant-time equal\n"); ++failures; }
    if (ConstantTimeEqual("secret", "secreu")) { std::printf("FAIL constant-time different\n"); ++failures; }
    // S11: a 256-byte-multiple length difference used to vanish when the size_t XOR was
    // truncated to one byte, so trailing NULs compared equal.
    if (ConstantTimeEqual(std::string("secret") + std::string(256, '\0'), "secret")) {
        std::printf("FAIL constant-time 256-byte length difference\n");
        ++failures;
    }
    if (ConstantTimeEqual(std::string("secret") + std::string(257, '\0'), "secret")) {
        std::printf("FAIL constant-time 257-byte length difference\n");
        ++failures;
    }
    if (!ConstantTimeEqual(std::string("secret") + std::string(256, '\0'),
                           std::string("secret") + std::string(256, '\0'))) {
        std::printf("FAIL constant-time equal padded values\n");
        ++failures;
    }
    if (!ConstantTimeEqual("", "") || ConstantTimeEqual("", std::string(1, '\0'))) {
        std::printf("FAIL constant-time empty/one-NUL values\n");
        ++failures;
    }
    if (!ConstantTimeEqual("a", "a") || ConstantTimeEqual("a", "A")) {
        std::printf("FAIL constant-time one-byte values\n");
        ++failures;
    }

    // S3 source classification table. Interface subnets are injected: the host's own list is not
    // used, so the test is deterministic on a container or a developer machine.
    {
        const std::vector<SourceNet> no_nets;
        const std::vector<SourceNet> nets = {
            MakeSourceNet("203.0.113.0", 24, false),
            MakeSourceNet("198.51.100.0", 24, true),
            MakeSourceNet("100.64.0.0", 10, true),
            MakeSourceNet("fd7a:115c:a1e0::", 48, true),
            MakeSourceNet("10.10.0.0", 16, true),
        };
        const auto check_class = [&](const char* text, const std::vector<SourceNet>& use,
                                     SourceClass want) {
            const SourceClass got = ClassifyAddress(text, use);
            if (got != want) {
                std::printf("FAIL classify %s -> %s (want %s)\n", text,
                            got == SourceClass::Local ? "local" : "internet",
                            want == SourceClass::Local ? "local" : "internet");
                ++failures;
            }
        };
        check_class("127.0.0.1", no_nets, SourceClass::Local);
        check_class("127.255.255.254", no_nets, SourceClass::Local);
        check_class("10.1.2.3", no_nets, SourceClass::Local);
        check_class("172.16.0.1", no_nets, SourceClass::Local);
        check_class("172.31.255.255", no_nets, SourceClass::Local);
        check_class("172.32.0.1", no_nets, SourceClass::Internet);
        check_class("192.168.1.20", no_nets, SourceClass::Local);
        check_class("192.169.1.1", no_nets, SourceClass::Internet);
        check_class("169.254.1.1", no_nets, SourceClass::Local);
        check_class("169.253.1.1", no_nets, SourceClass::Internet);
        check_class("::1", no_nets, SourceClass::Local);
        check_class("fe80::1", no_nets, SourceClass::Local);
        check_class("fc00::1", no_nets, SourceClass::Local);
        check_class("fd12:3456::1", no_nets, SourceClass::Local);
        check_class("::ffff:10.1.2.3", no_nets, SourceClass::Local);
        check_class("::ffff:127.0.0.1", no_nets, SourceClass::Local);
        check_class("8.8.8.8", no_nets, SourceClass::Internet);
        check_class("1.1.1.1", no_nets, SourceClass::Internet);
        check_class("203.0.113.7", no_nets, SourceClass::Internet);
        check_class("::ffff:8.8.8.8", no_nets, SourceClass::Internet);
        check_class("2001:db8::1", no_nets, SourceClass::Internet);
        // Tailscale CGNAT and its IPv6 range are internet by range alone...
        check_class("100.64.0.1", no_nets, SourceClass::Internet);
        check_class("100.127.255.255", no_nets, SourceClass::Internet);
        check_class("100.128.0.1", no_nets, SourceClass::Internet);
        check_class("fd7a:115c:a1e0::1", no_nets, SourceClass::Internet);
        // ...and local only when an injected interface subnet covers them.
        check_class("100.64.0.1", nets, SourceClass::Local);
        check_class("100.64.255.254", nets, SourceClass::Local);
        check_class("100.128.0.1", nets, SourceClass::Internet);
        check_class("fd7a:115c:a1e0::1", nets, SourceClass::Local);
        check_class("fd7a:115c:a1e0:ffff::1", nets, SourceClass::Local);
        check_class("fd7a:115c:a1e1::1", no_nets, SourceClass::Local); // ordinary ULA
        // A public on-link subnet is not an implicit LAN; the same subnet on a trusted/VPN
        // interface is local.
        check_class("203.0.113.9", nets, SourceClass::Internet);
        check_class("198.51.100.9", nets, SourceClass::Local);
        check_class("203.0.113.9", {MakeSourceNet("203.0.113.0", 24, true)},
                    SourceClass::Local);
        check_class("10.10.4.4", nets, SourceClass::Local);
        check_class("10.11.4.4", nets, SourceClass::Local); // RFC1918 by range
        // SourceClassifier refreshes on a miss but keeps the injected answer when no interface
        // change is available; it must not turn a range-only CGNAT address local.
        SourceClassifier classifier;
        classifier.SetNetsForTest({MakeSourceNet("100.64.0.0", 10, true)}, 1'000'000);
        if (classifier.Classify("100.64.0.2", 1'001'000) != SourceClass::Local ||
            classifier.Classify("100.128.0.2", 1'002'000) != SourceClass::Internet) {
            std::printf("FAIL source classifier refresh/miss\n");
            ++failures;
        }
    }

    // Route rule: a Tailscale/ZeroTier/WireGuard host route is local, a default route is not,
    // even when it egresses a VPN (Tailscale exit node). A route lookup failure is internet.
    {
        const std::vector<SourceNet> no_nets;
        const auto route = [](bool found, unsigned prefix, bool on_link, bool vpn,
                              bool local_if = false) {
            platform::RouteInfo r;
            r.found = found;
            r.prefix_len = prefix;
            r.on_link = on_link;
            r.vpn_interface = vpn;
            r.local_interface = local_if;
            return r;
        };
        const auto check_route = [&](const char* ip, platform::RouteInfo r, SourceClass want) {
            const SourceClass got = ApplyRoute(ClassifyAddress(ip, no_nets), r);
            if (got != want) {
                std::printf("FAIL route %s prefix=%u on_link=%d vpn=%d -> %s\n", ip, r.prefix_len,
                            r.on_link, r.vpn_interface,
                            got == SourceClass::Local ? "local" : "internet");
                ++failures;
            }
        };
        check_route("100.78.242.66", route(true, 32, false, true, true), SourceClass::Local);
        check_route("100.78.242.66", route(true, 32, true, false, true), SourceClass::Local);
        check_route("1.1.1.1", route(true, 0, false, false), SourceClass::Internet);
        check_route("1.1.1.1", route(true, 0, false, true, true), SourceClass::Internet);
        // Public on-link is INTERNET unless the interface is private/VPN-class.
        check_route("1.1.1.1", route(true, 24, true, false, false), SourceClass::Internet);
        check_route("1.1.1.1", route(true, 24, true, false, true), SourceClass::Local);
        check_route("1.1.1.1", route(true, 24, true, true, false), SourceClass::Local);
        check_route("1.1.1.1", route(false, 0, false, false), SourceClass::Internet);
        check_route("1.1.1.1", route(true, 1, false, true), SourceClass::Internet);
        // 100.64/10 by range alone is still never local; only the route/interface rule makes it
        // local. (The route cases above prove the positive side.)
        if (ApplyRoute(ClassifyAddress("100.78.242.66", no_nets), route(true, 0, false, true)) !=
            SourceClass::Internet) {
            std::printf("FAIL CGNAT default-route guard\n");
            ++failures;
        }

        // Cached route lookups: one query per source inside the TTL, cleared by SetRouteForTest.
        SourceClassifier classifier;
        classifier.SetNetsForTest({}, 1'000'000);
        int lookups = 0;
        classifier.SetRouteForTest([&](const std::string&) {
            ++lookups;
            return route(true, 32, false, true);
        });
        if (classifier.Classify("100.78.242.66", 1'000'000) != SourceClass::Local ||
            classifier.Classify("100.78.242.66", 1'001'000) != SourceClass::Local || lookups != 1) {
            std::printf("FAIL route cache did not reuse a positive answer\n");
            ++failures;
        }
        classifier.SetRouteForTest([&](const std::string&) {
            ++lookups;
            return route(false, 0, false, false);
        });
        if (classifier.Classify("1.1.1.1", 1'002'000) != SourceClass::Internet ||
            classifier.Classify("1.1.1.1", 1'003'000) != SourceClass::Internet || lookups != 2) {
            std::printf("FAIL route cache did not reuse a negative answer\n");
            ++failures;
        }
    }

    // Mixed-address interface: trust the matched route's subnet, not any address on the NIC.
    {
        const auto v4 = [](const char* text) {
            platform::InterfaceAddress a;
            a.family = AF_INET;
            inet_pton(AF_INET, text, a.addr.data());
            return a;
        };
        // Reviewer repro: same interface has public 203.0.113.1/24 and private 192.168.50.1/24.
        const std::vector<platform::InterfaceAddress> mixed{v4("203.0.113.1"),
                                                            v4("192.168.50.1")};
        if (platform::AddressesTrustPrefix(mixed, AF_INET, "203.0.113.9", 24, false) ||
            !platform::AddressesTrustPrefix(mixed, AF_INET, "192.168.50.9", 24, false)) {
            std::printf("FAIL mixed-address on-link trust\n");
            ++failures;
        }
        // A private alias outside the matched public prefix must not re-trust it.
        if (platform::AddressesTrustPrefix({v4("192.168.50.1")}, AF_INET, "203.0.113.9", 24,
                                           false)) {
            std::printf("FAIL wrong-subnet private alias trusted\n");
            ++failures;
        }
        // VPN-class interfaces trust their matched subnets, including CGNAT.
        if (!platform::AddressesTrustPrefix({v4("100.64.0.1")}, AF_INET, "100.64.0.9", 24, true) ||
            platform::AddressesTrustPrefix({v4("100.64.0.1")}, AF_INET, "100.64.0.9", 24, false)) {
            std::printf("FAIL VPN/CGNAT prefix trust\n");
            ++failures;
        }
        // A public host route (/32) is not trusted by an unrelated private address.
        if (platform::AddressesTrustPrefix(mixed, AF_INET, "1.1.1.1", 32, false)) {
            std::printf("FAIL public host route trusted\n");
            ++failures;
        }
    }

    // Container detection markers (the probe structure is filled by InContainer() in production).
    {
        if (platform::ContainerProbeHits(platform::ContainerProbe{})) {
            std::printf("FAIL empty container probe detected\n");
            ++failures;
        }
        const auto check_marker = [&](const char* name,
                                      bool platform::ContainerProbe::*field) {
            platform::ContainerProbe probe;
            probe.*field = true;
            if (!platform::ContainerProbeHits(probe)) {
                std::printf("FAIL container marker %s\n", name);
                ++failures;
            }
        };
        check_marker("containerenv", &platform::ContainerProbe::containerenv);
        check_marker("dockerenv", &platform::ContainerProbe::dockerenv);
        check_marker("systemd-container", &platform::ContainerProbe::systemd_container);
        check_marker("proc1-container-env", &platform::ContainerProbe::proc1_container_env);
        check_marker("kubernetes-env", &platform::ContainerProbe::kubernetes_env);
        check_marker("kubernetes-secret", &platform::ContainerProbe::kubernetes_secret);
        check_marker("lxc-dev", &platform::ContainerProbe::lxc_dev);
        check_marker("wsl-osrelease", &platform::ContainerProbe::wsl_osrelease);
        check_marker("wsl-run", &platform::ContainerProbe::wsl_run);
        const auto check_cgroup = [&](const char* cgroup, bool want) {
            platform::ContainerProbe probe;
            probe.cgroup = cgroup;
            if (platform::ContainerProbeHits(probe) != want) {
                std::printf("FAIL cgroup probe %s\n", cgroup);
                ++failures;
            }
        };
        check_cgroup("0::/kubepods.slice/cri-containerd-abc.scope", true);
        check_cgroup("0::/system.slice/containerd.service", true);
        check_cgroup("0::/machine.slice/machine-nspawn.scope", true);
        check_cgroup("0::/lxc.payload.test", true);
        check_cgroup("12:pids:/docker/abcdef", true);
        check_cgroup("0::/", false);
        check_cgroup("0::/user.slice/user-1000.slice/session-2.scope", false);
    }

    // Per-source aggregation: IPv4 stays exact, IPv6 collapses to /64, mapped IPv6 becomes IPv4.
    {
        const std::string a = SourceKey("192.0.2.10");
        const std::string b = SourceKey("2001:db8:1:2::1");
        const std::string c = SourceKey("2001:db8:1:2::ffff");
        const std::string d = SourceKey("2001:db8:1:3::1");
        const std::string mapped = SourceKey("::ffff:192.0.2.10");
        if (a != "192.0.2.10" || b != c || b == d || mapped != a || b.find("/64") == std::string::npos) {
            std::printf("FAIL source-key (/64) aggregation\n");
            ++failures;
        }
        g_code_failures.clear();
        CodeFailed(b, 5'000'000);
        if (!CodeBackoffActive(b, 5'100'000) || !CodeBackoffActive(c, 5'100'000) ||
            CodeBackoffActive(d, 5'100'000)) {
            std::printf("FAIL per-/64 code back-off\n");
            ++failures;
        }
        CodeSucceeded(c);
        g_code_failures.clear();
    }

    // Room-code generation and validation: 57-bit 12-char and legacy 80-bit 16-char formats.
    {
        const std::string generated = GenerateRoomCode();
        const auto canonical = NormalizeCode(generated);
        if (!canonical || canonical->size() != kShortStrongCodeChars ||
            !IsStrongCode(*canonical)) {
            std::printf("FAIL generated room code is not strong\n");
            ++failures;
        }
        if (generated.size() != 14 || generated[4] != '-' || generated[9] != '-') {
            std::printf("FAIL generated room code grouping\n");
            ++failures;
        }
        if (IsStrongCode("ABCDEFGH") || IsStrongCode("ABCDEFGHJKLMN") ||
            IsStrongCode("ABCDEFGHJKLMNPQ") || !IsStrongCode("0BCDEFGHJKMN") ||
            !IsStrongCode("012345678901") || IsStrongCode("ABCDEFGHIJKL") ||
            IsStrongCode("ABCDEFGHJKLM") || IsStrongCode("ABCDEFGHJKLO") ||
            IsStrongCode("ABCDEFGHJKLU") || !IsStrongCode("ABCDEFGHJKLMNPQR") ||
            IsStrongCode("ABCDEFGHJKLMNPQ0") || IsStrongCode("ABCDEFGHJKLMNPQ1") ||
            IsStrongCode("000000000000") || IsStrongCode("111111111111") ||
            IsStrongCode("AAAAAAAAAAAA") || IsStrongCode("AAAAAAAAAAAAAAAA") ||
            IsStrongCode(std::string("0BCDEFGHJKL\0", 12)) ||
            IsStrongCode(std::string("ABCDEFGHJKLMNPQ\0", 16))) {
            std::printf("FAIL strong code predicate\n");
            ++failures;
        }
    }

    // Every generated /join deep link names the server; a host with no public address gets no
    // Open link rather than a code-only link that would fall back to the visitor's web_server.
    {
        const std::string link = JoinDeepLink("ABCD-EFGH", "203.0.113.10");
        const std::string expected =
            "exmbo://join/ABCD-EFGH?server=203.0.113.10:" + std::to_string(g_port);
        if (link != expected) {
            std::printf("FAIL /join link without server= or wrong address\n");
            ++failures;
        }
        if (JoinPage("ABCD-EFGH", link, true).find("?server&#x3D;") == std::string::npos) {
            std::printf("FAIL /join page did not show the server\n");
            ++failures;
        }
        if (!JoinDeepLink("ABCD-EFGH", "").empty()) {
            std::printf("FAIL /join generated a code-only link\n");
            ++failures;
        }
        if (JoinPage("ABCD-EFGH", "", false).find("id=\"open\"") != std::string::npos) {
            std::printf("FAIL /join page offered a link without a server\n");
            ++failures;
        }
    }

    // UPnP-only host: /status detail public_ip must publish the IGD result, the aggregate
    // snapshot must stay free of it, and --public-ip stays authoritative.
    {
        g_public_ip.clear();
        UpnpMap::SetExternalIpForTest("203.0.113.77");
        if (SnapshotJson(true).find("\"public_ip\":\"203.0.113.77\"") == std::string::npos) {
            std::printf("FAIL /status public_ip from UPnP\n");
            ++failures;
        }
        if (SnapshotJson(false).find("\"public_ip\"") != std::string::npos) {
            std::printf("FAIL aggregate /status leaked public_ip\n");
            ++failures;
        }
        g_public_ip = "203.0.113.10";
        if (SnapshotJson(true).find("\"public_ip\":\"203.0.113.10\"") == std::string::npos) {
            std::printf("FAIL --public-ip did not win over UPnP\n");
            ++failures;
        }
        g_public_ip.clear();
        // A bogus/private IGD result is never published, even if it was stored before the
        // mapper's own clearing (belt and braces around ExternalAddressUsable).
        UpnpMap::SetExternalIpForTest("224.0.0.1");
        if (SnapshotJson(true).find("\"public_ip\":\"\"") == std::string::npos ||
            SnapshotJson(true).find("\"public_ip_source\":\"\"") == std::string::npos) {
            std::printf("FAIL multicast IGD address was published\n");
            ++failures;
        }
        UpnpMap::SetExternalIpForTest("10.1.2.3");
        if (SnapshotJson(true).find("\"public_ip\":\"\"") == std::string::npos) {
            std::printf("FAIL private IGD address was published\n");
            ++failures;
        }
        UpnpMap::SetExternalIpForTest({});
    }

    // S3 internet room-code gate: a local host registers a strong code; internet clients need
    // exactly that code. No lobby state or user id is allocated on failure.
    {
        g_codes.clear();
        g_code_failures.clear();
        g_user_ids.clear();
        g_user_info.clear();
        g_rooms.clear();
        g_udp.clear();
        g_clients.clear();
        const std::string strong = "ABCDEFGHJKLMNPQR";
        const auto login = [&](Client& c, const std::string& token) {
            shadnet::LoginRequest req;
            req.set_compat_bits(ShadNetCompat::kAll);
            req.set_npid(c.npid);
            req.set_title_id("CUSA18758");
            req.set_token(token);
            std::string out;
            const Error err = CmdLogin(c, Blob(req), out);
            return std::make_pair(err, out);
        };

        Client local;
        local.fd = 100;
        local.peer_ip = "192.168.1.5";
        local.source = SourceClass::Local;
        local.npid = "lan-host";
        auto [err, out] = login(local, "ABCD-EFGH-JKLM-NPQR");
        if (err != NoError || !local.authed || local.lobby == strong ||
            local.lobby.rfind("code:", 0) != 0 || g_codes.size() != 1) {
            std::printf("FAIL local strong-code registration\n");
            ++failures;
        }
        const std::string lobby_key = local.lobby;

        // A pre-compat client advertises 0 bits and must be refused at sign-in. The unit gate
        // covers the decision; this asserts the server actually calls it.
        {
            Client legacy;
            legacy.fd = 199;
            legacy.peer_ip = "192.168.1.99";
            legacy.source = SourceClass::Local;
            legacy.npid = "legacy-nocompat";
            shadnet::LoginRequest legacy_req;
            legacy_req.set_npid(legacy.npid);
            legacy_req.set_title_id("CUSA18758");
            legacy_req.set_token("ABCD-EFGH-JKLM-NPQR"); // valid code, but no compat bits
            std::string legacy_out;
            if (CmdLogin(legacy, Blob(legacy_req), legacy_out) == NoError || legacy.authed) {
                std::printf("FAIL legacy login without compat bits accepted\n");
                ++failures;
            }
        }

        // An rc13 client has the ordered input plane but not the exact RCP/RSQRT rewrite (#9). It
        // must SIGN IN: the exact-FP bit is a peer capability, never a server minimum (review 5,
        // finding 1). Whether it may share a room with a build that has the bit is the players'
        // own per-member check, not this server's. The reply must publish the input plane only.
        {
            Client rc13;
            rc13.fd = 198;
            rc13.peer_ip = "192.168.1.98";
            rc13.source = SourceClass::Local;
            rc13.npid = "rc13-client";
            shadnet::LoginRequest rc13_req;
            rc13_req.set_npid(rc13.npid);
            rc13_req.set_title_id("CUSA18758");
            rc13_req.set_token("ABCD-EFGH-JKLM-NPQR");
            rc13_req.set_compat_bits(ShadNetCompat::kInputOrdinal); // no exact-FP bit
            std::string rc13_out;
            shadnet::LoginReply rc13_reply;
            if (CmdLogin(rc13, Blob(rc13_req), rc13_out) != NoError || !rc13.authed) {
                std::printf("FAIL rc13 login without the exact-FP bit refused\n");
                ++failures;
            } else if (!Decode(rc13_reply, rc13_out) ||
                       rc13_reply.min_compat() != ShadNetCompat::kInputOrdinal) {
                std::printf("FAIL rc13 login: the published minimum is not the input plane\n");
                ++failures;
            }
        }

        Client internet;
        internet.fd = 101;
        internet.peer_ip = "203.0.113.9";
        internet.source = SourceClass::Internet;
        internet.npid = "net-player";
        std::tie(err, out) = login(internet, strong);
        if (err != NoError || !internet.authed || internet.lobby != lobby_key) {
            std::printf("FAIL internet good-code login\n");
            ++failures;
        }

        // New short 57-bit code: a LAN host registers 12 characters, an internet peer joins.
        Client short_local;
        short_local.fd = 106;
        short_local.peer_ip = "192.168.1.6";
        short_local.source = SourceClass::Local;
        short_local.npid = "lan-short-host";
        std::tie(err, out) = login(short_local, "0BCD-EFGH-JKMN");
        const std::string short_key = short_local.lobby;
        Client short_internet;
        short_internet.fd = 107;
        short_internet.peer_ip = "203.0.113.11";
        short_internet.source = SourceClass::Internet;
        short_internet.npid = "net-short-player";
        std::tie(err, out) = login(short_internet, "0BCDEFGHJKMN");
        if (err != NoError || !short_local.authed || !short_internet.authed ||
            short_key.rfind("code:", 0) != 0 || short_internet.lobby != short_key ||
            g_codes.size() != 2) {
            std::printf("FAIL internet short-code login\n");
            ++failures;
        }

        const size_t ids = g_user_ids.size(), rooms = g_rooms.size(), infos = g_user_info.size(),
                     udp = g_udp.size();
        for (const std::string token : {std::string(), std::string("LAN"),
                                        std::string("ZZZZ-ZZZZ-ZZZZ-ZZZZ")}) {
            Client rejected;
            rejected.fd = 102;
            rejected.peer_ip = "198.51.100.7";
            rejected.source = SourceClass::Internet;
            rejected.npid = "net-guess";
            std::string reply;
            const Error got = CmdLogin(rejected, Blob([&] {
                                           shadnet::LoginRequest r;
                                           r.set_compat_bits(ShadNetCompat::kAll);
                                           r.set_npid("net-guess");
                                           r.set_title_id("CUSA18758");
                                           r.set_token(token);
                                           return r;
                                       }()),
                                       reply);
            if (got != InvalidInput || rejected.authed || !rejected.close_after_reply ||
                !reply.empty() || g_user_ids.size() != ids || g_rooms.size() != rooms ||
                g_user_info.size() != infos || g_udp.size() != udp) {
                std::printf("FAIL internet code rejection leaked state or changed the error\n");
                ++failures;
            }
        }
        // Back-off: bounded exponential, active for the current source, cleared on success.
        CodeSucceeded("198.51.100.7");
        const uint64_t t0 = 10'000'000;
        CodeFailed("198.51.100.7", t0);
        if (!CodeBackoffActive("198.51.100.7", t0 + 500'000) ||
            CodeBackoffActive("198.51.100.7", t0 + 2'000'000)) {
            std::printf("FAIL code back-off first delay\n");
            ++failures;
        }
        CodeFailed("198.51.100.7", t0 + 2'000'000);
        if (!CodeBackoffActive("198.51.100.7", t0 + 3'000'000) ||
            CodeBackoffActive("198.51.100.7", t0 + 6'000'000)) {
            std::printf("FAIL code back-off exponential delay\n");
            ++failures;
        }
        CodeSucceeded("198.51.100.7");
        if (CodeBackoffActive("198.51.100.7", t0)) {
            std::printf("FAIL code back-off success did not clear\n");
            ++failures;
        }

        // LAN regression: no token = public lobby, short token = that lobby, and neither is
        // registered for internet entry.
        g_codes.clear();
        Client lan_public;
        lan_public.fd = 103;
        lan_public.peer_ip = "10.0.0.5";
        lan_public.source = SourceClass::Local;
        lan_public.npid = "lan-public";
        std::tie(err, out) = login(lan_public, "");
        Client lan_short;
        lan_short.fd = 104;
        lan_short.peer_ip = "10.0.0.6";
        lan_short.source = SourceClass::Local;
        lan_short.npid = "lan-short";
        std::tie(err, out) = login(lan_short, "LAN1");
        Client net_short;
        net_short.fd = 105;
        net_short.peer_ip = "203.0.113.10";
        net_short.source = SourceClass::Internet;
        net_short.npid = "net-short";
        std::string reply;
        const Error short_err = CmdLogin(net_short, Blob([&] {
                                            shadnet::LoginRequest r;
                                            r.set_compat_bits(ShadNetCompat::kAll);
                                            r.set_npid("net-short");
                                            r.set_title_id("CUSA18758");
                                            r.set_token("LAN1");
                                            return r;
                                        }()),
                                        reply);
        if (!lan_public.authed || !lan_public.lobby.empty() || !lan_short.authed ||
            lan_short.lobby != "LAN1" || short_err != InvalidInput || net_short.authed ||
            !g_codes.empty()) {
            std::printf("FAIL LAN legacy code regression\n");
            ++failures;
        }
    }

    // S3 rate limiter: burst, then refill at the configured rate. A clock jump backwards must
    // not add tokens.
    {
        TokenBucket b;
        if (!b.Take(1'000'000, 1.0, 2.0) || !b.Take(1'100'000, 1.0, 2.0) ||
            b.Take(1'200'000, 1.0, 2.0)) {
            std::printf("FAIL token bucket burst\n");
            ++failures;
        }
        if (!b.Take(2'200'000, 1.0, 2.0) || b.Take(2'300'000, 1.0, 2.0)) {
            std::printf("FAIL token bucket refill\n");
            ++failures;
        }
        TokenBucket c;
        (void)c.Take(2'000'000, 1.0, 2.0);
        if (!c.Take(1'000'000, 1.0, 2.0) || c.Take(900'000, 1.0, 2.0)) {
            std::printf("FAIL token bucket backwards clock\n");
            ++failures;
        }
    }

    // N1: inner length-prefix arithmetic must use size_t. These payloads used to wrap
    // `4 + len` in uint32_t and call ParseFromArray with int(-1), aborting the process.
    {
        const auto payload = [](uint32_t len, size_t body, char fill) {
            std::string p;
            PutLE(p, len, 4);
            p.append(body, fill);
            return p;
        };
        shadnet::LoginRequest msg;
        msg.set_compat_bits(ShadNetCompat::kAll);
        if (Decode(msg, std::string())) { std::printf("FAIL short decode accepted\n"); ++failures; }
        if (Decode(msg, payload(0xFFFFFFFFu, 4, 0x08))) {
            std::printf("FAIL 0xFFFFFFFF length accepted\n");
            ++failures;
        }
        if (Decode(msg, payload(0x7FFFFFFFu, 4, 0x08))) {
            std::printf("FAIL 0x7FFFFFFF length accepted\n");
            ++failures;
        }
        // size-4 is the largest body that can fit an 8-byte payload; size-3 is one too many.
        (void)Decode(msg, payload(4, 4, 0x08));
        if (Decode(msg, payload(5, 4, 0x08))) {
            std::printf("FAIL size-3 decode accepted\n");
            ++failures;
        }
        for (uint32_t len : {0u, 1u, 2u, 3u}) {
            (void)Decode(msg, payload(len, len, 0x08));
        }
        // The real Handle path must answer Malformed, not abort, for the exact hostile frame.
        Client c;
        Handle(c, Login, 1, payload(0xFFFFFFFFu, 4, 0x08));
        if (c.dead) {
            std::printf("FAIL hostile Login frame killed the client\n");
            ++failures;
        }
        // Bounded random-frame loop: no crash and no length ever escapes the input.
        std::mt19937 rng(0x5eed1234);
        for (int i = 0; i < 5000; ++i) {
            const size_t length = rng() % 65;
            std::string random_payload(length, '\0');
            for (char& ch : random_payload) ch = static_cast<char>(rng() & 0xFF);
            (void)Decode(msg, random_payload);
        }
    }

    // N5: one namespace per server, so the global caps are the only bound and eviction is
    // oldest-first. Two clients that signed in with *different* codes share one name table and
    // one attribute table, and one flood cannot retain more than the caps allow.
    {
        g_user_ids.clear();
        const std::string n5_game = GameKey("T");
        const auto has_info = [&](const std::string& name) {
            return g_user_info.find(std::make_tuple(n5_game, kServerScope, name)) !=
                   g_user_info.end();
        };
        const std::string newest = "uid" + std::to_string(kMaxUserIdsGlobal + 7);
        for (size_t i = 0; i < kMaxUserIdsGlobal + 8; ++i) {
            Client c;
            c.title = "T";
            // Alternating sign-in codes: the code does not partition the table.
            c.lobby = (i % 2 == 0) ? "A" : "B";
            c.npid = "uid" + std::to_string(i);
            shadnet::LoginRequest req;
            req.set_compat_bits(ShadNetCompat::kAll);
            req.set_npid(c.npid);
            req.set_token(c.lobby);
            req.set_title_id("T");
            std::string out;
            if (CmdLogin(c, Blob(req), out) != NoError) {
                std::printf("FAIL test login %zu\n", i);
                ++failures;
                break;
            }
            // The same name signing in again keeps one row (uidB was 512 logins ago and is gone,
            // so this only proves a repeated name does not grow the table).
            if (i == kMaxUserIdsGlobal / 2) {
                Client again;
                again.title = "T";
                again.lobby = "A";
                again.npid = "uid0";
                shadnet::LoginRequest same;
                same.set_compat_bits(ShadNetCompat::kAll);
                same.set_npid(again.npid);
                same.set_token(again.lobby);
                same.set_title_id("T");
                if (CmdLogin(again, Blob(same), out) == NoError &&
                    g_user_ids.size() > kMaxUserIdsGlobal) {
                    std::printf("FAIL a repeated name grew the user-id table\n");
                    ++failures;
                }
            }
        }
        if (g_user_ids.size() != kMaxUserIdsGlobal) {
            std::printf("FAIL user-id global cap %zu (want %zu)\n", g_user_ids.size(),
                        kMaxUserIdsGlobal);
            ++failures;
        }
        if (g_user_ids.count("uid0") != 0 || g_user_ids.count(newest) == 0) {
            std::printf("FAIL user-id eviction is not oldest-first\n");
            ++failures;
        }
        // The table keeps serving after the cap: a fresh name still signs in.
        Client late;
        late.title = "T";
        late.lobby = "C";
        late.npid = "uid-after-cap";
        shadnet::LoginRequest req;
        req.set_compat_bits(ShadNetCompat::kAll);
        req.set_npid(late.npid);
        req.set_token(late.lobby);
        req.set_title_id("T");
        std::string out;
        if (CmdLogin(late, Blob(req), out) != NoError || g_user_ids.count("uid-after-cap") == 0) {
            std::printf("FAIL user-id table refused a name after the cap\n");
            ++failures;
        }

        // Attribute table: the entry-count cap first (one-byte attributes, two codes mixed).
        g_user_info.clear();
        for (size_t i = 0; i < kMaxUserInfoEntries + 8; ++i) {
            Client c;
            c.title = "T";
            c.lobby = (i % 2 == 0) ? "A" : "B";
            c.npid = "ui" + std::to_string(i);
            shadnet::SetUserInfoRequest set;
            auto* a = set.add_user_bin_attrs();
            a->set_attr_id(0x50);
            a->set_data("x");
            if (CmdSetUserInfo(c, Blob(set), out) != NoError) {
                std::printf("FAIL user-info fill %zu\n", i);
                ++failures;
                break;
            }
        }
        if (g_user_info.size() != kMaxUserInfoEntries) {
            std::printf("FAIL user-info entry cap %zu (want %zu)\n", g_user_info.size(),
                        kMaxUserInfoEntries);
            ++failures;
        }
        if (has_info("ui0") ||
            !has_info("ui" + std::to_string(kMaxUserInfoEntries + 7))) {
            std::printf("FAIL user-info eviction is not oldest-first\n");
            ++failures;
        }
        // And the aggregate byte budget: 4 x 64 KiB entries until the table is over budget. The
        // entry count stays far below its cap, so the bytes are what evicts.
        g_user_info.clear();
        constexpr size_t kLargeAttr = 64 * 1024;
        const size_t byte_entries = kMaxUserInfoBytesGlobal / (4 * kLargeAttr) + 12;
        for (size_t i = 0; i < byte_entries; ++i) {
            Client c;
            c.title = "T";
            c.lobby = (i % 2 == 0) ? "A" : "B";
            c.npid = "by" + std::to_string(i);
            shadnet::SetUserInfoRequest set;
            for (size_t a = 0; a < 4; ++a) {
                auto* attr = set.add_user_bin_attrs();
                attr->set_attr_id(static_cast<uint32_t>(0x70 + a));
                attr->set_data(std::string(kLargeAttr, 'b'));
            }
            if (CmdSetUserInfo(c, Blob(set), out) != NoError) {
                std::printf("FAIL user-info byte fill %zu\n", i);
                ++failures;
                break;
            }
        }
        size_t stored_bytes = 0;
        for (const auto& entry : g_user_info) stored_bytes += UserInfoEntryBytes(entry.second);
        if (stored_bytes > kMaxUserInfoBytesGlobal) {
            std::printf("FAIL user-info global byte cap %zu\n", stored_bytes);
            ++failures;
        }
        if (has_info("by0") || !has_info("by" + std::to_string(byte_entries - 1))) {
            std::printf("FAIL user-info byte eviction is not oldest-first\n");
            ++failures;
        }
        // A small publish still works after the byte budget has evicted.
        Client small;
        small.title = "T";
        small.lobby = "C";
        small.npid = "after-cap";
        shadnet::SetUserInfoRequest set;
        auto* a = set.add_user_bin_attrs();
        a->set_attr_id(0x51);
        a->set_data("ok");
        if (CmdSetUserInfo(small, Blob(set), out) != NoError || !has_info("after-cap")) {
            std::printf("FAIL user-info table refused a publish after the cap\n");
            ++failures;
        }
    }
    // MBON regional SKUs (JP CUSA15000, EU CUSA18683, US CUSA18758, Asia CUSA15006) share the
    // matching state. This is a server-side grouping only: the reported title stays in the
    // status/detail output, and CUSA15001 (premium JP) is not assumed to match.
    {
        const auto check_game = [&](const char* title, const char* want) {
            const std::string got = GameKey(title);
            if (got != want) {
                std::printf("FAIL game key %s -> %s (want %s)\n", title, got.c_str(), want);
                ++failures;
            }
        };
        const auto check_label = [&](const char* title, const char* want) {
            const std::string got = GameLabel(title);
            if (got != want) {
                std::printf("FAIL game label %s -> %s (want %s)\n", title, got.c_str(), want);
                ++failures;
            }
        };
        check_game("CUSA15000", "group:mbon");
        check_game("CUSA18683", "group:mbon");
        check_game("CUSA18758", "group:mbon");
        check_game("CUSA15006", "group:mbon");
        check_game("CUSA15001", "title:CUSA15001");
        check_game("CUSA99999", "title:CUSA99999");
        check_game("MBON", "title:MBON");
        check_game("group:mbon", "title:group:mbon");
        check_game("title:CUSA18758", "title:title:CUSA18758");
        check_label("CUSA15000", "MBON");
        check_label("CUSA18758", "MBON");
        check_label("CUSA15006", "MBON");
        check_label("MBON", "MBON");
        check_label("CUSA99999", "CUSA99999");
        // The namespace prefixes make every raw-title fallback disjoint from the real group.
        if (GameKey("MBON") == GameKey("CUSA18758") ||
            GameKey("group:mbon") == GameKey("CUSA18758") ||
            GameKey("title:CUSA18758") == GameKey("CUSA18758") ||
            GameKey("MBON") == GameKey("CUSA99999")) {
            std::printf("FAIL game key namespace collision\n");
            ++failures;
        }

        Client eu, us, jp, asia, premium, raw;
        eu.title = "CUSA18683"; eu.lobby = "X";
        us.title = "CUSA18758"; us.lobby = "X";
        jp.title = "CUSA15000"; jp.lobby = "X";
        asia.title = "CUSA15006"; asia.lobby = "X";
        premium.title = "CUSA15001"; premium.lobby = "X";
        raw.title = "MBON"; raw.lobby = "X";
        if (!SameServer(eu, us) || !SameServer(eu, jp) || !SameServer(us, jp) ||
            !SameServer(eu, asia) || !SameServer(us, asia) || !SameServer(jp, asia) ||
            SameServer(eu, premium) || SameServer(eu, raw)) {
            std::printf("FAIL MBON regional SameServer grouping\n");
            ++failures;
        }
        // The room code is not part of the scope any more: two clients of the same game with
        // different codes, or one with none, are the same server.
        Client code_a = eu, code_b = us, no_code = jp;
        code_a.lobby = "CODEA";
        code_b.lobby = "CODEB";
        no_code.lobby = "";
        if (!SameServer(code_a, code_b) || !SameServer(code_a, no_code) ||
            !SameServer(code_b, no_code)) {
            std::printf("FAIL a room code still partitions the server scope\n");
            ++failures;
        }
        // N2: only the bound source or the authenticated TCP peer may move a UDP binding.
        if (!UdpBindingMayMove("10.0.0.5", "10.0.0.5", "198.51.100.9") ||
            !UdpBindingMayMove("10.0.0.5", "198.51.100.9", "198.51.100.9") ||
            UdpBindingMayMove("10.0.0.5", "203.0.113.7", "198.51.100.9")) {
            std::printf("FAIL STUN binding move predicate\n");
            ++failures;
        }
        // Known same-NAT limitation: clients sharing one public IP cannot be told apart by the
        // UDP source address alone, so the predicate intentionally allows a same-IP move. Keep
        // this explicit: widening it further would let any address move a binding.
        if (!UdpBindingMayMove("203.0.113.7", "203.0.113.7", "198.51.100.9")) {
            std::printf("FAIL same-NAT STUN predicate no longer shares a source IP\n");
            ++failures;
        }

        g_rooms.clear();
        g_udp.clear();
        g_user_info.clear();
        g_clients.clear();
        const auto login = [&](Client& c, const std::string& title, const std::string& lobby,
                               const std::string& npid) {
            c = Client{};
            shadnet::LoginRequest req;
            req.set_compat_bits(ShadNetCompat::kAll);
            req.set_npid(npid);
            req.set_password("local");
            req.set_token(lobby);
            req.set_title_id(title);
            std::string out;
            return CmdLogin(c, Blob(req), out) == NoError;
        };
        const auto create = [&](Client& c, uint64_t& room_id) {
            shadnet::CreateRoomRequest req;
            req.set_max_slots(8);
            req.set_world_id(1);
            std::string out;
            if (CmdCreateRoom(c, Blob(req), out) != NoError) return false;
            room_id = c.room_id;
            return true;
        };
        const auto sees = [&](Client& c, uint64_t room_id, bool& found) {
            shadnet::SearchRoomRequest req;
            req.set_world_id(1);
            std::string out;
            if (CmdSearchRoom(c, Blob(req), out) != NoError) return false;
            shadnet::SearchRoomReply rep;
            if (!Decode(rep, out)) return false;
            found = false;
            for (const auto& r : rep.rooms())
                if (r.room_id() == room_id) found = true;
            return true;
        };
        const auto join = [&](Client& c, uint64_t room_id) {
            shadnet::JoinRoomRequest req;
            req.set_room_id(room_id);
            std::string out;
            return CmdJoinRoom(CompatClient(c), Blob(req), out) == NoError;
        };
        const auto leave = [&](Client& c, uint64_t room_id) {
            shadnet::LeaveRoomRequest req;
            req.set_room_id(room_id);
            std::string out;
            return CmdLeaveRoom(c, Blob(req), out) == NoError;
        };

        // Every regional SKU can create a room the others find and join in the same code.
        const char* regions[] = {"CUSA15000", "CUSA18683", "CUSA18758", "CUSA15006"};
        for (const char* owner_title : regions) {
            Client owner;
            if (!login(owner, owner_title, "REG", std::string("own-") + owner_title)) {
                std::printf("FAIL regional owner login %s\n", owner_title);
                ++failures;
                continue;
            }
            uint64_t room_id = 0;
            if (!create(owner, room_id)) {
                std::printf("FAIL regional create %s\n", owner_title);
                ++failures;
                continue;
            }
            for (const char* peer_title : regions) {
                if (std::string(peer_title) == owner_title) continue;
                Client peer;
                if (!login(peer, peer_title, "REG", std::string("peer-") + peer_title)) {
                    std::printf("FAIL regional peer login %s/%s\n", owner_title, peer_title);
                    ++failures;
                    continue;
                }
                bool found = false;
                if (!sees(peer, room_id, found) || !found) {
                    std::printf("FAIL regional search %s cannot see %s room\n", peer_title,
                                owner_title);
                    ++failures;
                }
                if (!join(peer, room_id)) {
                    std::printf("FAIL regional join %s -> %s\n", peer_title, owner_title);
                    ++failures;
                } else if (!leave(peer, room_id)) {
                    std::printf("FAIL regional leave %s\n", peer_title);
                    ++failures;
                }
            }
            // World counts use the canonical key too.
            Client probe;
            login(probe, std::string(owner_title) == regions[0] ? regions[1] : regions[0], "REG",
                  "world-probe");
            shadnet::GetWorldInfoListRequest worlds;
            std::string out;
            CmdWorldInfoList(probe, Blob(worlds), out);
            shadnet::GetWorldInfoListReply world_rep;
            bool counted = false;
            if (Decode(world_rep, out))
                for (const auto& w : world_rep.worlds())
                    if (w.world_id() == 1 && w.rooms_num() >= 1) counted = true;
            if (!counted) {
                std::printf("FAIL regional world count for %s\n", owner_title);
                ++failures;
            }
            leave(owner, room_id);
        }

        // One room list per server (K12, USER-DECISIONS 2026-12-04): a different room code is a
        // different sign-in credential, not a different list. A room created under one code is
        // listed, joined and signalled to a client with another code and to one with none, and
        // the UDP binding table they read is the same one. This is the 2026-12-14 10:06 incident
        // ("LAN client without code saw no rooms") as a regression test.
        {
            // A synthetic socket key is enough: these handlers never touch the descriptor.
            const platform::Socket host_fd = static_cast<platform::Socket>(6201);
            Client owner;
            login(owner, "CUSA18758", "PRIVATE", "priv-owner");
            uint64_t room_id = 0;
            create(owner, room_id);
            // The owner's live binding, as its own STUN ping left it.
            owner.fd = host_fd;
            owner.peer_ip = "198.51.100.61";
            g_clients[host_fd] = owner;
            g_udp[{GameKey(owner.title), kServerScope, owner.npid}] =
                UdpEntry{"198.51.100.61", 4123, "198.51.100.61", NowUsec(), 0};

            const struct {
                const char* title;
                const char* code;
                const char* npid;
            } peers[] = {
                {"CUSA15000", "PUBLIC", "pub-peer"},  // another regional SKU + another code
                {"CUSA18758", "", "lan-peer"},        // no code at all (the LAN client)
            };
            for (const auto& p : peers) {
                Client peer;
                if (!login(peer, p.title, p.code, p.npid)) {
                    std::printf("FAIL cross-code login %s\n", p.npid);
                    ++failures;
                    continue;
                }
                bool found = false;
                if (!sees(peer, room_id, found) || !found) {
                    std::printf("FAIL a client with code '%s' cannot see the room\n", p.code);
                    ++failures;
                }
                if (!join(peer, room_id)) {
                    std::printf("FAIL a client with code '%s' cannot join the room\n", p.code);
                    ++failures;
                }
                // P2P: the owner's endpoint resolves across codes (one binding table).
                shadnet::RequestSignalingInfosRequest sig;
                sig.set_target_npid(owner.npid);
                std::string sig_out;
                CmdSignalingInfos(peer, Blob(sig), sig_out);
                shadnet::RequestSignalingInfosReply sig_rep;
                if (!Decode(sig_rep, sig_out) || sig_rep.target_ip() != "198.51.100.61" ||
                    sig_rep.target_port() != 4123) {
                    std::printf("FAIL a client with code '%s' cannot resolve the owner\n", p.code);
                    ++failures;
                }
                leave(peer, room_id);
            }
            g_udp.clear();
            g_clients.erase(host_fd);

            // The room stays open (the owner leaves at the end of this block) so the title checks
            // below fail for the right reason. Only the canonical title separates.
            bool found = true;
            Client premium;
            login(premium, "CUSA15001", "PRIVATE", "premium-peer");
            found = true;
            sees(premium, room_id, found);
            if (found) { std::printf("FAIL CUSA15001 grouped with MBON\n"); ++failures; }
            if (join(premium, room_id)) {
                std::printf("FAIL CUSA15001 joined MBON room\n");
                ++failures;
            }
            Client unrelated;
            login(unrelated, "CUSA99999", "PRIVATE", "other-game");
            found = true;
            sees(unrelated, room_id, found);
            if (found) { std::printf("FAIL unrelated title grouped with MBON\n"); ++failures; }

            // Raw titles that look like the internal key must stay in the raw-title namespace.
            for (const char* spoof : {"MBON", "group:mbon", "title:CUSA18758"}) {
                Client fake;
                if (!login(fake, spoof, "PRIVATE", std::string("spoof-") + spoof)) {
                    std::printf("FAIL spoof login %s\n", spoof);
                    ++failures;
                    continue;
                }
                found = true;
                if (!sees(fake, room_id, found) || found) {
                    std::printf("FAIL raw title %s saw MBON room\n", spoof);
                    ++failures;
                }
                if (join(fake, room_id)) {
                    std::printf("FAIL raw title %s joined MBON room\n", spoof);
                    ++failures;
                }
            }
            g_clients[6100] = owner;
            if (ClientByNpid("MBON", "priv-owner") != nullptr ||
                ClientByNpid("group:mbon", "priv-owner") != nullptr ||
                ClientByNpid("title:CUSA18758", "priv-owner") != nullptr) {
                std::printf("FAIL raw title took over MBON name\n");
                ++failures;
            }
            if (ClientByNpid("CUSA18758", "priv-owner") == nullptr) {
                std::printf("FAIL MBON group could not find its own name\n");
                ++failures;
            }
            g_clients.erase(6100);
            leave(owner, room_id);
        }

        // Same NPID across regions: the same name is the same player in a canonical game, and
        // the same account id is stable. Other games still cannot address the name.
        {
            Client first, second;
            login(first, "CUSA15000", "NAMEA", "SharedName");
            login(second, "CUSA18758", "NAMEB", "SharedName");
            if (first.user_id != second.user_id) {
                std::printf("FAIL same NPID account id differs across regions\n");
                ++failures;
            }
            g_clients[6000] = first;
            if (ClientByNpid("CUSA18758", "SharedName") == nullptr) {
                std::printf("FAIL cross-region npid lookup\n");
                ++failures;
            }
            if (ClientByNpid("CUSA99999", "SharedName") != nullptr) {
                std::printf("FAIL unrelated title addressed cross-game npid\n");
                ++failures;
            }
            g_clients.erase(6000);
        }

        // User info, friends and signalling take the same canonical key, while an unrelated
        // title still cannot read or reach the names.
        {
            Client eu_info, us_info, other_info;
            login(eu_info, "CUSA15000", "INFO", "info-eu");
            shadnet::SetUserInfoRequest set;
            auto* attr = set.add_user_bin_attrs();
            attr->set_attr_id(0x50);
            attr->set_data("regional");
            std::string out;
            CmdSetUserInfo(eu_info, Blob(set), out);

            login(us_info, "CUSA18758", "INFO", "info-us");
            shadnet::GetUserInfoListRequest get;
            get.add_npids("info-eu");
            CmdGetUserInfoList(us_info, Blob(get), out);
            shadnet::GetUserInfoListReply reply;
            bool seen_attr = false;
            if (Decode(reply, out))
                for (const auto& u : reply.users())
                    for (const auto& a : u.user_bin_attrs())
                        if (a.attr_id() == 0x50 && a.data() == "regional") seen_attr = true;
            if (!seen_attr) {
                std::printf("FAIL cross-region user info\n");
                ++failures;
            }
            login(other_info, "CUSA99999", "INFO", "info-other");
            CmdGetUserInfoList(other_info, Blob(get), out);
            reply.Clear();
            if (!Decode(reply, out) || reply.users_size() != 0) {
                std::printf("FAIL unrelated title read user info\n");
                ++failures;
            }

            Client eu_friend;
            login(eu_friend, "CUSA18683", "FRIEND", "friend-eu");
            eu_friend.fd = 6001;
            g_clients[6001] = eu_friend;
            Client us_friend;
            us_friend = Client{};
            us_friend.fd = 6003;
            shadnet::LoginRequest login_req;
            login_req.set_compat_bits(ShadNetCompat::kAll);
            login_req.set_npid("friend-us");
            login_req.set_password("local");
            login_req.set_token("FRIEND");
            login_req.set_title_id("CUSA18758");
            CmdLogin(us_friend, Blob(login_req), out);
            shadnet::LoginReply login_reply;
            bool friend_seen = false;
            if (Decode(login_reply, out))
                for (const auto& f : login_reply.friends())
                    if (f.npid() == "friend-eu") friend_seen = true;
            if (!friend_seen) {
                std::printf("FAIL cross-region friend list\n");
                ++failures;
            }
            g_clients.erase(6001);

            Client sig_eu, sig_us;
            login(sig_eu, "CUSA18683", "SIG", "sig-eu");
            uint64_t sig_room = 0;
            create(sig_eu, sig_room);
            g_udp[{GameKey(sig_eu.title), kServerScope, "sig-eu"}] =
                UdpEntry{"10.1.2.3", 4123, "10.1.2.3", NowUsec(), 0};
            sig_eu.peer_ip = "10.1.2.3"; // the same connection the ping came from
            g_clients[6002] = sig_eu;
            login(sig_us, "CUSA18758", "SIG", "sig-us");
            if (!join(sig_us, sig_room)) {
                std::printf("FAIL signalling join\n");
                ++failures;
            }
            shadnet::RequestSignalingInfosRequest sig;
            sig.set_target_npid("sig-eu");
            CmdSignalingInfos(sig_us, Blob(sig), out);
            shadnet::RequestSignalingInfosReply sig_reply;
            if (!Decode(sig_reply, out) || sig_reply.target_ip() != "10.1.2.3" ||
                sig_reply.target_port() != 4123) {
                std::printf("FAIL cross-region signalling endpoint\n");
                ++failures;
            }
            // The same endpoint for an internet requester must be the host's public IPv4,
            // with the port preserved.
            g_public_ip = "203.0.113.10";
            sig_eu.source = SourceClass::Local;
            sig_us.source = SourceClass::Internet;
            CmdSignalingInfos(sig_us, Blob(sig), out);
            if (!Decode(sig_reply, out) || sig_reply.target_ip() != "203.0.113.10" ||
                sig_reply.target_port() != 4123) {
                std::printf("FAIL signalling endpoint not public for internet peer\n");
                ++failures;
            }
            g_public_ip.clear();
            sig_us.source = SourceClass::Local;
            g_clients.erase(6002);
            leave(sig_us, sig_room);
            leave(sig_eu, sig_room);
        }

        // A member with no published UDP endpoint must be diagnosable from the server log. The
        // gates that drop a STUN ping are silent to the client, so the owner lookup now says
        // *why* it found nobody (and the caller counts it against the right player).
        {
            g_clients.clear();
            Client signed_in;
            if (!login(signed_in, "CUSA18758", "MISS", "miss-player")) {
                std::printf("FAIL udp-miss login\n");
                ++failures;
            }
            signed_in.peer_ip = "198.51.100.7";
            signed_in.fd = 7100;
            g_clients[7100] = signed_in;

            bool ambiguous = true;
            UdpOwnerMiss missed = UdpOwnerMiss::kAmbiguous;
            Client* same_name = nullptr;
            Client* owner =
                FindUdpOwner("miss-player", "198.51.100.7", &ambiguous, &missed, &same_name);
            if (!owner || owner->npid != "miss-player" || ambiguous ||
                missed != UdpOwnerMiss::kNone) {
                std::printf("FAIL udp-owner exact source\n");
                ++failures;
            }

            // Same name, different UDP source: the ping must not bind, and the miss must name the
            // signed-in owner so its counters can explain the missing endpoint.
            same_name = nullptr;
            owner = FindUdpOwner("miss-player", "203.0.113.9", &ambiguous, &missed, &same_name);
            if (owner || ambiguous || missed != UdpOwnerMiss::kOtherSource ||
                same_name != &g_clients[7100]) {
                std::printf("FAIL udp-owner reports a different source\n");
                ++failures;
            }

            // A name that is not signed in at all: dropped, but not charged to anybody.
            same_name = nullptr;
            owner = FindUdpOwner("not-signed-in", "198.51.100.7", &ambiguous, &missed, &same_name);
            if (owner || ambiguous || missed != UdpOwnerMiss::kNoSession || same_name != nullptr) {
                std::printf("FAIL udp-owner reports no session\n");
                ++failures;
            }

            // Two signed-in owners of one name (two lobbies, one address): ambiguous, bind none.
            Client other;
            other = Client{};
            other.authed = true;
            other.npid = "miss-player";
            other.title = "CUSA18758";
            other.lobby = "OTHER";
            other.peer_ip = "198.51.100.7";
            other.fd = 7101;
            g_clients[7101] = other;
            owner = FindUdpOwner("miss-player", "198.51.100.7", &ambiguous, &missed, nullptr);
            if (owner || !ambiguous) {
                std::printf("FAIL udp-owner ambiguity\n");
                ++failures;
            }
            g_clients.erase(7101);
            g_clients.erase(7100);
            g_udp.clear();
        }

        // Duplicate sign-in must close the earlier same-NPID connection in the same
        // canonical game/lobby exactly once, including across regional SKUs, and
        // must not be spoofable with a raw title or a different code/title.
        {
            const char* regions[] = {"CUSA15000", "CUSA18683", "CUSA18758", "CUSA15006"};
            for (const char* old_title : regions) {
                for (const char* new_title : regions) {
                    if (std::strcmp(old_title, new_title) == 0) continue;
                    const auto old_fd = platform::CreateUdp();
                    const auto new_fd = platform::CreateUdp();
                    if (!platform::IsValid(old_fd) || !platform::IsValid(new_fd)) {
                        std::printf("FAIL duplicate-login test sockets\n");
                        ++failures;
                        if (platform::IsValid(old_fd)) platform::Close(old_fd);
                        if (platform::IsValid(new_fd)) platform::Close(new_fd);
                        continue;
                    }
                    Client old;
                    const std::string name = std::string("dup-") + old_title + "-" + new_title;
                    if (!login(old, old_title, "DUP", name)) {
                        std::printf("FAIL duplicate-login old %s/%s\n", old_title, new_title);
                        ++failures;
                        platform::Close(old_fd);
                        platform::Close(new_fd);
                        continue;
                    }
                    uint64_t room_id = 0;
                    if (!create(old, room_id)) {
                        std::printf("FAIL duplicate-login create %s/%s\n", old_title, new_title);
                        ++failures;
                        EndSession(old);
                        platform::Close(old_fd);
                        platform::Close(new_fd);
                        continue;
                    }
                    old.fd = old_fd;
                    g_clients[old_fd] = old;
                    Client fresh;
                    fresh.fd = new_fd;
                    shadnet::LoginRequest req;
                    req.set_compat_bits(ShadNetCompat::kAll);
                    req.set_npid(name);
                    req.set_password("local");
                    req.set_token("DUP");
                    req.set_title_id(new_title);
                    std::string out;
                    const bool logged_in = CmdLogin(fresh, Blob(req), out) == NoError;
                    auto it = g_clients.find(old_fd);
                    const bool old_closed = it != g_clients.end() && !it->second.authed &&
                                            it->second.dead && it->second.room_id == 0;
                    const bool room_gone =
                        g_rooms.find({GameKey(old_title), room_id}) == g_rooms.end();
                    if (!logged_in || !old_closed || !room_gone || !fresh.authed) {
                        std::printf(
                            "FAIL duplicate-login takeover %s -> %s (login=%d old=%d room=%d "
                            "fresh=%d)\n",
                            old_title, new_title, logged_in, old_closed, room_gone, fresh.authed);
                        ++failures;
                    }
                    // A later disconnect must not leave the room or clean it twice.
                    if (it != g_clients.end()) Disconnect(old_fd);
                    else platform::Close(old_fd);
                    EndSession(fresh);
                    platform::Close(new_fd);
                    if (g_rooms.find({GameKey(old_title), room_id}) != g_rooms.end()) {
                        std::printf("FAIL duplicate-login room resurrected %s -> %s\n", old_title,
                                    new_title);
                        ++failures;
                    }
                }
            }

            const auto expect_survives = [&](const char* old_title, const char* login_title,
                                             const std::string& old_code,
                                             const std::string& login_code,
                                             const std::string& name) {
                const auto old_fd = platform::CreateUdp();
                const auto new_fd = platform::CreateUdp();
                if (!platform::IsValid(old_fd) || !platform::IsValid(new_fd)) {
                    std::printf("FAIL duplicate-survive test sockets\n");
                    ++failures;
                    if (platform::IsValid(old_fd)) platform::Close(old_fd);
                    if (platform::IsValid(new_fd)) platform::Close(new_fd);
                    return;
                }
                Client old;
                if (!login(old, old_title, old_code, name)) {
                    std::printf("FAIL duplicate-survive old login %s\n", old_title);
                    ++failures;
                    platform::Close(old_fd);
                    platform::Close(new_fd);
                    return;
                }
                old.fd = old_fd;
                g_clients[old_fd] = old;
                Client fresh;
                fresh.fd = new_fd;
                shadnet::LoginRequest req;
                req.set_compat_bits(ShadNetCompat::kAll);
                req.set_npid(name);
                req.set_password("local");
                req.set_token(login_code);
                req.set_title_id(login_title);
                std::string out;
                const bool logged_in = CmdLogin(fresh, Blob(req), out) == NoError;
                const auto it = g_clients.find(old_fd);
                if (!logged_in || it == g_clients.end() || !it->second.authed ||
                    it->second.dead) {
                    std::printf("FAIL duplicate-survive took over (%s, %s/%s)\n", login_title,
                                old_code.c_str(), login_code.c_str());
                    ++failures;
                }
                if (it != g_clients.end()) Disconnect(old_fd);
                else platform::Close(old_fd);
                EndSession(fresh);
                platform::Close(new_fd);
            };

            expect_survives("CUSA18758", "MBON", "DUP", "DUP", "dup-spoof");
            expect_survives("CUSA18758", "CUSA15001", "DUP", "DUP", "dup-title");

            // A different room code is the same player namespace now (one room list per server):
            // a second sign-in with the same npid on the same game from another code replaces the
            // earlier session and gives its room up, exactly like the old same-code case. One
            // server = one player namespace; groups that need isolation run separate servers.
            {
                const auto old_fd = platform::CreateUdp();
                const auto new_fd = platform::CreateUdp();
                Client old;
                uint64_t room_id = 0;
                const bool valid = platform::IsValid(old_fd) && platform::IsValid(new_fd);
                const bool setup =
                    valid && login(old, "CUSA18758", "CODEA", "dup-code") && create(old, room_id);
                if (!setup) {
                    std::printf("FAIL duplicate-code takeover setup\n");
                    ++failures;
                    if (platform::IsValid(old_fd)) platform::Close(old_fd);
                    if (platform::IsValid(new_fd)) platform::Close(new_fd);
                } else {
                    old.fd = old_fd;
                    g_clients[old_fd] = old;
                    Client fresh;
                    fresh.fd = new_fd;
                    shadnet::LoginRequest req;
                    req.set_compat_bits(ShadNetCompat::kAll);
                    req.set_npid("dup-code");
                    req.set_token("CODEB");
                    req.set_title_id("CUSA18758");
                    std::string out;
                    const bool logged_in = CmdLogin(fresh, Blob(req), out) == NoError;
                    auto it = g_clients.find(old_fd);
                    const bool old_closed = it != g_clients.end() && !it->second.authed &&
                                            it->second.dead && it->second.room_id == 0;
                    const bool room_gone =
                        g_rooms.find({GameKey("CUSA18758"), room_id}) == g_rooms.end();
                    if (!logged_in || !old_closed || !room_gone || !fresh.authed) {
                        std::printf("FAIL duplicate-code takeover (login=%d old=%d room=%d "
                                    "fresh=%d)\n",
                                    logged_in, old_closed, room_gone, fresh.authed);
                        ++failures;
                    }
                    // The replaced session was already ended and killed by CmdLogin; drop the
                    // local copy of its socket without touching the new session.
                    g_clients.erase(old_fd);
                    platform::Close(old_fd);
                    EndSession(fresh);
                    platform::Close(new_fd);
                }
            }
        }

        // A second sign-in is a reconnect only if the new connection *proves* it is the same
        // running client: same address and the previous session's UDP token. A relaunched game
        // has no token and must keep the old behaviour (close the old connection, give the seat
        // up), otherwise the room keeps a member nobody is driving. The cases below pin every
        // branch, plus the resume timeout and the idempotent re-assert.
        {
            // Encode a u64 the way the client does for `resume_token`: 8 bytes, little endian.
            const auto token_bytes = [](uint64_t value) {
                std::string bytes;
                for (int i = 0; i < 8; ++i) bytes.push_back(static_cast<char>(value >> (8 * i)));
                return bytes;
            };
            // token_mode: 0 = field absent (a new process), 1 = the old session's token,
            // 2 = a wrong token. `resume` sends one room-scoped command through Handle().
            const auto dup_seat = [&](const char* old_ip, const char* new_ip, int token_mode,
                                      bool want_seat, bool resume) {
                const auto old_fd = platform::CreateUdp();
                const auto new_fd = platform::CreateUdp();
                if (!platform::IsValid(old_fd) || !platform::IsValid(new_fd)) {
                    std::printf("FAIL seat-move test sockets\n");
                    ++failures;
                    if (platform::IsValid(old_fd)) platform::Close(old_fd);
                    if (platform::IsValid(new_fd)) platform::Close(new_fd);
                    return;
                }
                Client old;
                if (!login(old, "CUSA18758", "SEAT", "seat-player")) {
                    std::printf("FAIL seat-move old login\n");
                    ++failures;
                    platform::Close(old_fd);
                    platform::Close(new_fd);
                    return;
                }
                uint64_t room_id = 0;
                if (!create(old, room_id)) {
                    std::printf("FAIL seat-move create\n");
                    ++failures;
                    EndSession(old);
                    platform::Close(old_fd);
                    platform::Close(new_fd);
                    return;
                }
                old.fd = old_fd;
                old.peer_ip = old_ip;
                old.ctx_id = 4242;
                g_clients[old_fd] = old;
                const auto member_before =
                    g_rooms[{GameKey(old.title), room_id}].ByNpid("seat-player");
                if (!member_before) {
                    std::printf("FAIL seat-move owner missing\n");
                    ++failures;
                    g_clients.erase(old_fd);
                    EndSession(old);
                    platform::Close(old_fd);
                    platform::Close(new_fd);
                    return;
                }
                const uint16_t owner_member = member_before->member_id;
                const uint64_t old_token = old.udp_token;
                if (old_token == 0) {
                    std::printf("FAIL seat-move: the old session has no token\n");
                    ++failures;
                }

                Client fresh;
                fresh.fd = new_fd;
                fresh.peer_ip = new_ip;
                shadnet::LoginRequest req;
                req.set_compat_bits(ShadNetCompat::kAll);
                req.set_npid("seat-player");
                req.set_password("local");
                req.set_token("SEAT");
                req.set_title_id("CUSA18758");
                if (token_mode == 1) req.set_resume_token(token_bytes(old_token));
                if (token_mode == 2) req.set_resume_token(token_bytes(old_token ^ 0x5a5a5a5aull));
                std::string out;
                const bool logged_in = CmdLogin(fresh, Blob(req), out) == NoError;
                const auto old_it = g_clients.find(old_fd);
                const bool old_closed = old_it != g_clients.end() && !old_it->second.authed &&
                                        old_it->second.dead && old_it->second.room_id == 0;
                const auto room_it = g_rooms.find({GameKey("CUSA18758"), room_id});
                const bool room_kept = room_it != g_rooms.end();
                const Member* seat = room_kept ? room_it->second.ByNpid("seat-player") : nullptr;
                const bool seat_kept = seat && seat->member_id == owner_member &&
                                       room_it->second.owner == owner_member &&
                                       (seat->flag_attr & kMemberFlagOwner) != 0;
                if (!logged_in || !old_closed || room_kept != want_seat ||
                    (want_seat && (!seat_kept || fresh.room_id != room_id ||
                                   fresh.seat_pending_room != room_id)) ||
                    (!want_seat && fresh.room_id != 0)) {
                    std::printf("FAIL duplicate seat old=%s new=%s token=%d want=%d (login=%d "
                                "old=%d room=%d fresh=%llu pending=%llu)\n",
                                old_ip, new_ip, token_mode, want_seat, logged_in, old_closed,
                                room_kept, static_cast<unsigned long long>(fresh.room_id),
                                static_cast<unsigned long long>(fresh.seat_pending_room));
                    ++failures;
                }
                // Dropping the replaced connection must not touch the seat either.
                if (old_it != g_clients.end()) Disconnect(old_fd);
                else platform::Close(old_fd);
                if (want_seat) {
                    const auto after = g_rooms.find({GameKey("CUSA18758"), room_id});
                    if (after == g_rooms.end() || !after->second.ByNpid("seat-player")) {
                        std::printf("FAIL seat-move lost the seat on old disconnect\n");
                        ++failures;
                    }
                }

                if (want_seat && resume) {
                    // A command for another room (which fails: the client is not in it) must not
                    // confirm the held seat (S3-3): only a successful request for that room does.
                    shadnet::SetRoomDataInternalRequest wrong;
                    wrong.set_room_id(room_id + 1);
                    Handle(fresh, SetRoomDataInternal, 7, Blob(wrong));
                    if (fresh.seat_pending_room != room_id) {
                        std::printf("FAIL a failed command for another room confirmed the seat\n");
                        ++failures;
                    }
                    // A malformed frame must not confirm either.
                    Handle(fresh, SetRoomDataInternal, 9, "not-a-request");
                    if (fresh.seat_pending_room != room_id) {
                        std::printf("FAIL a malformed command confirmed the seat\n");
                        ++failures;
                    }
                    // The list command carries room ids and is legal outside a room: only the
                    // held id confirms it.
                    shadnet::GetRoomDataExternalListRequest list;
                    list.add_room_ids(room_id + 7);
                    if (SeatCommandConfirms(fresh, GetRoomDataExternalList, Blob(list))) {
                        std::printf("FAIL another room in the list confirmed the seat\n");
                        ++failures;
                    }
                    list.add_room_ids(room_id);
                    if (!SeatCommandConfirms(fresh, GetRoomDataExternalList, Blob(list))) {
                        std::printf("FAIL the held room in the list did not confirm the seat\n");
                        ++failures;
                    }
                    // The same command for the held room succeeds and confirms it.
                    shadnet::SetRoomDataInternalRequest ok;
                    ok.set_room_id(room_id);
                    Handle(fresh, SetRoomDataInternal, 8, Blob(ok));
                    if (fresh.seat_pending_room != 0) {
                        std::printf("FAIL a room-scoped command did not confirm the seat\n");
                        ++failures;
                    }
                    // Nothing to release any more, whatever the clock says.
                    ReleaseUnresumedSeats(fresh.seat_kept_usec + kSeatResumeUsec + 1'000'000);
                    if (fresh.room_id != room_id) {
                        std::printf("FAIL a confirmed seat was released\n");
                        ++failures;
                    }
                }
                if (want_seat && !resume) {
                    // The client reconnected and never came back to the room: the seat must be
                    // given up (and the other members told) instead of staying a ghost. The sweep
                    // walks the server's client table, so publish the copy first.
                    g_clients[new_fd] = fresh;
                    ReleaseUnresumedSeats(fresh.seat_kept_usec + kSeatResumeUsec + 1);
                    const auto after_it = g_clients.find(new_fd);
                    const bool gone =
                        g_rooms.find({GameKey("CUSA18758"), room_id}) == g_rooms.end();
                    const bool cleared =
                        after_it != g_clients.end() && after_it->second.room_id == 0 &&
                        after_it->second.seat_pending_room == 0;
                    if (!cleared || !gone) {
                        std::printf("FAIL an unresumed seat was not released (present=%d "
                                    "room=%llu pending=%llu gone=%d)\n",
                                    after_it == g_clients.end() ? 0 : 1,
                                    after_it == g_clients.end()
                                        ? 0ull
                                        : static_cast<unsigned long long>(after_it->second.room_id),
                                    after_it == g_clients.end()
                                        ? 0ull
                                        : static_cast<unsigned long long>(
                                              after_it->second.seat_pending_room),
                                    gone ? 1 : 0);
                        ++failures;
                    }
                    g_clients.erase(new_fd);
                }
                EndSession(fresh);
                platform::Close(new_fd);
                g_rooms.clear();
                g_udp.clear();
            };
            dup_seat("198.51.100.7", "198.51.100.7", 1, true, true);  // same process, resumes
            dup_seat("198.51.100.7", "198.51.100.7", 1, true, false);  // same process, silent
            dup_seat("198.51.100.7", "198.51.100.7", 0, false, false); // relaunch: no token
            dup_seat("198.51.100.7", "198.51.100.7", 2, false, false); // wrong token
            dup_seat("198.51.100.7", "203.0.113.9", 1, false, false);  // other address

            // A client that keeps the seat and then re-asserts its membership gets the seat it
            // already has (same member id), never RoomAlreadyJoined.
            {
                Client old;
                const auto old_fd = platform::CreateUdp();
                const auto new_fd = platform::CreateUdp();
                uint64_t room_id = 0;
                const bool setup = platform::IsValid(old_fd) && platform::IsValid(new_fd) &&
                                   login(old, "CUSA18758", "SEAT", "seat-player") &&
                                   create(old, room_id);
                if (!setup) {
                    std::printf("FAIL seat re-assert setup\n");
                    ++failures;
                } else {
                    old.fd = old_fd;
                    old.peer_ip = "198.51.100.7";
                    g_clients[old_fd] = old;
                    const uint16_t member_id =
                        g_rooms[{GameKey(old.title), room_id}].ByNpid("seat-player")->member_id;
                    Client fresh;
                    fresh.fd = new_fd;
                    fresh.peer_ip = "198.51.100.7";
                    shadnet::LoginRequest req;
                    req.set_compat_bits(ShadNetCompat::kAll);
                    req.set_npid("seat-player");
                    req.set_password("local");
                    req.set_token("SEAT");
                    req.set_title_id("CUSA18758");
                    std::string bytes;
                    for (int i = 0; i < 8; ++i)
                        bytes.push_back(static_cast<char>(old.udp_token >> (8 * i)));
                    req.set_resume_token(bytes);
                    std::string out;
                    if (CmdLogin(fresh, Blob(req), out) != NoError) {
                        std::printf("FAIL seat re-assert login\n");
                        ++failures;
                    }
                    // The server-side copy was already ended by CmdLogin; dropping the local
                    // copy must not touch the seat it moved.
                    g_clients.erase(old_fd);
                    platform::Close(old_fd);
                    shadnet::JoinRoomRequest jreq;
                    jreq.set_room_id(room_id);
                    std::string jout;
                    const bool joined = CmdJoinRoom(CompatClient(fresh), Blob(jreq), jout) == NoError;
                    shadnet::JoinRoomReply rep;
                    if (!joined) {
                        std::printf("FAIL re-asserting the kept seat was refused\n");
                        ++failures;
                    } else if (!Decode(rep, jout) || rep.member_id() != member_id ||
                               fresh.seat_pending_room != 0) {
                        std::printf("FAIL re-assert did not return the kept seat\n");
                        ++failures;
                    }
                    EndSession(fresh);
                    platform::Close(new_fd);
                }
                g_rooms.clear();
                g_udp.clear();
                g_clients.clear();
            }

            // The UDP binding follows the seat decision: kept with the seat (the same process
            // still owns that socket), erased for every other end so a relaunch cannot leave a
            // dead endpoint published.
            {
                Client a, b;
                login(a, "CUSA18758", "SEAT", "bind-keep");
                login(b, "CUSA18758", "SEAT", "bind-drop");
                const auto key_a = std::make_tuple(GameKey(a.title), kServerScope, a.npid);
                const auto key_b = std::make_tuple(GameKey(b.title), kServerScope, b.npid);
                const auto seed = [&](const std::tuple<std::string, std::string, std::string>& key) {
                    UdpEntry entry;
                    entry.ip = "198.51.100.7";
                    entry.port = 3658;
                    entry.client_ip = "198.51.100.7";
                    entry.seen = NowUsec();
                    g_udp[key] = entry;
                };
                seed(key_a);
                seed(key_b);
                EndSession(a, EndMode::kKeepSeat);
                EndSession(b, EndMode::kLeaveRoom);
                if (g_udp.find(key_a) == g_udp.end()) {
                    std::printf("FAIL a kept seat dropped the fresh binding\n");
                    ++failures;
                }
                if (g_udp.find(key_b) != g_udp.end()) {
                    std::printf("FAIL a taken-over session kept the old binding\n");
                    ++failures;
                }
                g_udp.clear();
                g_clients.clear();
            }
        }
        g_rooms.clear();
        g_udp.clear();
        g_user_info.clear();
        g_clients.clear();
        g_user_ids.clear();
    }
    // S6: per-entry and global byte budgets, plus reply preflight. These call the command
    // handlers directly so a test request may exceed one network frame and exercise the storage
    // bounds themselves.
    {
        g_rooms.clear();
        g_user_info.clear();
        g_clients.clear();
        g_user_ids.clear();

        const std::string game = GameKey("S6");
        const std::string lobby = "ATTR";
        const auto has_info = [&](const std::string& name) {
            return g_user_info.find(std::make_tuple(game, kServerScope, name)) !=
                   g_user_info.end();
        };
        constexpr size_t kLarge = 64 * 1024;
        // 4 x 64 KiB per entry, more of them than the global byte budget holds.
        const size_t kByteFill = kMaxUserInfoBytesGlobal / (4 * kLarge) + 8;

        // One name cannot retain 32 x 64 KiB (2 MiB); the first attributes still work.
        {
            Client c;
            c.title = "S6";
            c.lobby = lobby;
            c.npid = "entry";
            shadnet::SetUserInfoRequest set;
            for (int i = 0; i < 32; ++i) {
                auto* a = set.add_user_bin_attrs();
                a->set_attr_id(static_cast<uint32_t>(0x60 + i));
                a->set_data(std::string(kLarge, 'e'));
            }
            std::string out;
            if (CmdSetUserInfo(c, Blob(set), out) != NoError) {
                std::printf("FAIL S6 large user-info set\n");
                ++failures;
            }
            const auto it = g_user_info.find({game, kServerScope, c.npid});
            if (it == g_user_info.end() ||
                UserInfoEntryBytes(it->second) > kMaxUserInfoEntryBytes) {
                std::printf("FAIL S6 user-info entry byte cap\n");
                ++failures;
            } else if (it->second.attrs.empty()) {
                std::printf("FAIL S6 user-info first attribute rejected\n");
                ++failures;
            }
        }

        // The global byte budget evicts the oldest entries instead of retaining more than its cap.
        {
            for (size_t i = 0; i < kByteFill; ++i) {
                Client c;
                c.title = "S6";
                c.lobby = lobby;
                c.npid = "bytes" + std::to_string(i);
                shadnet::SetUserInfoRequest set;
                for (size_t a = 0; a < 4; ++a) {
                    auto* attr = set.add_user_bin_attrs();
                    attr->set_attr_id(static_cast<uint32_t>(0x70 + a));
                    attr->set_data(std::string(kLarge, 'b'));
                }
                std::string out;
                if (CmdSetUserInfo(c, Blob(set), out) != NoError) {
                    std::printf("FAIL S6 user-info byte fill %zu\n", i);
                    ++failures;
                    break;
                }
            }
            size_t global_bytes = 0, entries = 0;
            for (const auto& entry : g_user_info) {
                global_bytes += UserInfoEntryBytes(entry.second);
                ++entries;
            }
            if (global_bytes > kMaxUserInfoBytesGlobal) {
                std::printf("FAIL S6 user-info global byte cap %zu\n", global_bytes);
                ++failures;
            }
            if (entries == 0 || entries > kMaxUserInfoEntries) {
                std::printf("FAIL S6 user-info global entry cap %zu\n", entries);
                ++failures;
            }
            // Oldest-first: the first names are the ones the budget evicted.
            if (has_info("bytes0") || !has_info("bytes" + std::to_string(kByteFill - 1))) {
                std::printf("FAIL S6 user-info eviction is not oldest-first\n");
                ++failures;
            }
        }

        // A large list still produces a bounded reply: early entries are served, later ones are
        // left out instead of serializing a multi-megabyte message.
        {
            Client c;
            c.title = "S6";
            c.lobby = lobby;
            c.npid = "reader";
            shadnet::GetUserInfoListRequest get;
            // Ask for the newest names: the byte budget has already evicted the first ones.
            for (size_t i = kByteFill - 40; i < kByteFill; ++i)
                get.add_npids("bytes" + std::to_string(i));
            std::string out;
            if (CmdGetUserInfoList(c, Blob(get), out) != NoError) {
                std::printf("FAIL S6 large user-info list\n");
                ++failures;
            } else if (out.size() + kHeaderSize + 1 > kMaxPacket) {
                std::printf("FAIL S6 user-info reply over frame (%zu)\n", out.size());
                ++failures;
            } else {
                shadnet::GetUserInfoListReply rep;
                size_t data = 0;
                if (!Decode(rep, out) || rep.users_size() == 0) {
                    std::printf("FAIL S6 user-info reply did not decode/keep an entry\n");
                    ++failures;
                } else {
                    for (const auto& u : rep.users())
                        for (const auto& a : u.user_bin_attrs()) data += a.data().size();
                    if (data == 0) {
                        std::printf("FAIL S6 user-info reply dropped all attributes\n");
                        ++failures;
                    }
                }
            }
        }

        // An over-long name list is also bounded by the existing list-item cap.
        {
            Client c;
            c.title = "S6";
            c.lobby = lobby;
            c.npid = "reader-long";
            shadnet::GetUserInfoListRequest get;
            for (int i = 0; i < 300; ++i) get.add_npids("none" + std::to_string(i));
            std::string out;
            if (CmdGetUserInfoList(c, Blob(get), out) != NoError) {
                std::printf("FAIL S6 over-long user list\n");
                ++failures;
            } else {
                shadnet::GetUserInfoListReply rep;
                if (!Decode(rep, out) || rep.users_size() > kMaxListItems) {
                    std::printf("FAIL S6 over-long user list count %d\n",
                                static_cast<int>(rep.users_size()));
                    ++failures;
                }
            }
        }

        // A small legitimate request is unchanged: one small attribute round-trips.
        {
            Client c;
            c.title = "S6";
            c.lobby = lobby;
            c.npid = "small";
            shadnet::SetUserInfoRequest set;
            auto* a = set.add_user_bin_attrs();
            a->set_attr_id(0x55);
            a->set_data("small-value");
            std::string out;
            if (CmdSetUserInfo(c, Blob(set), out) != NoError) {
                std::printf("FAIL S6 small user-info set\n");
                ++failures;
            }
            Client reader;
            reader.title = "S6";
            reader.lobby = lobby;
            reader.npid = "reader-small";
            shadnet::GetUserInfoListRequest get;
            get.add_npids("small");
            if (CmdGetUserInfoList(reader, Blob(get), out) != NoError) {
                std::printf("FAIL S6 small user-info list\n");
                ++failures;
            } else {
                shadnet::GetUserInfoListReply rep;
                bool seen = false;
                if (Decode(rep, out))
                    for (const auto& u : rep.users())
                        for (const auto& at : u.user_bin_attrs())
                            if (at.attr_id() == 0x55 && at.data() == "small-value") seen = true;
                if (!seen) {
                    std::printf("FAIL S6 small user-info value missing\n");
                    ++failures;
                }
            }
        }

        // Room attributes share a per-room budget; 4 x 64 KiB must be truncated to <= 128 KiB
        // while the first attributes remain usable.
        {
            g_rooms.clear();
            g_clients.clear();
            Client owner;
            owner.title = "S6";
            owner.lobby = "ROOM";
            owner.npid = "owner";
            owner.user_id = 1;
            shadnet::CreateRoomRequest req;
            req.set_max_slots(8);
            req.set_world_id(1);
            auto* mb = req.add_member_bin_attrs();
            mb->set_attr_id(0x50);
            mb->set_data(std::string(kLarge, 'm'));
            auto* ib = req.add_internal_bin_attrs();
            ib->set_attr_id(kIntBinAttr1);
            ib->set_data(std::string(kLarge, 'i'));
            auto* eb = req.add_external_bin_attrs();
            eb->set_attr_id(kExtBinAttr1);
            eb->set_data(std::string(kLarge, 'x'));
            auto* sb = req.add_external_search_bin_attrs();
            sb->set_attr_id(kSearchBinAttr);
            sb->set_data(std::string(kLarge, 's'));
            std::string out;
            if (CmdCreateRoom(owner, Blob(req), out) != NoError) {
                std::printf("FAIL S6 room attribute create\n");
                ++failures;
            } else {
                const auto it = g_rooms.find({game, owner.room_id});
                if (it == g_rooms.end() || it->second.attr_bytes > kMaxRoomAttrBytes) {
                    std::printf("FAIL S6 room attribute byte cap\n");
                    ++failures;
                } else if (it->second.attr_bytes == 0) {
                    std::printf("FAIL S6 room first attribute rejected\n");
                    ++failures;
                }
                if (out.size() + kHeaderSize + 1 > kMaxPacket) {
                    std::printf("FAIL S6 room create reply over frame (%zu)\n", out.size());
                    ++failures;
                }
            }
        }

        // Repeated replace/join/kick cycles keep the room byte accounting exact and the
        // kicked-name list bounded.
        {
            g_rooms.clear();
            g_clients.clear();
            Client owner;
            owner.title = "S6";
            owner.lobby = "CYCLE";
            owner.npid = "owner";
            owner.user_id = 1;
            owner.compat_bits = ShadNetCompat::kAll;
            shadnet::CreateRoomRequest create;
            create.set_max_slots(8);
            create.set_world_id(1);
            std::string out;
            if (CmdCreateRoom(owner, Blob(create), out) != NoError) {
                std::printf("FAIL S6 cycle create\n");
                ++failures;
            } else {
                const uint64_t room_id = owner.room_id;
                for (int i = 0; i < 100; ++i) {
                    Client c = owner;
                    shadnet::SetRoomDataInternalRequest req;
                    req.set_room_id(room_id);
                    auto* a = req.add_bin_attrs();
                    a->set_attr_id(kIntBinAttr1);
                    a->set_data(std::string(1024, 'x'));
                    if (CmdSetRoomDataInternal(c, Blob(req), out) != NoError) {
                        std::printf("FAIL S6 cycle replace %d\n", i);
                        ++failures;
                        break;
                    }
                }
                auto it = g_rooms.find({game, room_id});
                if (it == g_rooms.end() || it->second.attr_bytes != 1024) {
                    std::printf("FAIL S6 cycle replace bytes %zu\n",
                                it == g_rooms.end() ? 0 : it->second.attr_bytes);
                    ++failures;
                }
                Client peer;
                peer.title = "S6";
                peer.lobby = "CYCLE";
                peer.npid = "peer";
                shadnet::JoinRoomRequest join;
                join.set_room_id(room_id);
                auto* mb = join.add_member_bin_attrs();
                mb->set_attr_id(0x50);
                mb->set_data(std::string(2048, 'p'));
                if (CmdJoinRoom(CompatClient(peer), Blob(join), out) != NoError) {
                    std::printf("FAIL S6 cycle join\n");
                    ++failures;
                } else if ((it = g_rooms.find({game, room_id})) == g_rooms.end() ||
                           it->second.attr_bytes != 3072) {
                    std::printf("FAIL S6 cycle join bytes %zu\n",
                                it == g_rooms.end() ? 0 : it->second.attr_bytes);
                    ++failures;
                }
                if (it != g_rooms.end()) {
                    const Member* joined = it->second.ByNpid("peer");
                    if (!joined) {
                        std::printf("FAIL S6 cycle peer missing\n");
                        ++failures;
                    } else {
                        shadnet::KickoutRoomMemberRequest kick;
                        kick.set_room_id(room_id);
                        kick.set_target_member_id(joined->member_id);
                        kick.set_block_kick_flag(true);
                        if (CmdKickout(owner, Blob(kick), out) != NoError) {
                            std::printf("FAIL S6 cycle kick\n");
                            ++failures;
                        }
                    }
                    if ((it = g_rooms.find({game, room_id})) == g_rooms.end() ||
                        it->second.attr_bytes != 1024 ||
                        it->second.blocked.size() != 1) {
                        std::printf("FAIL S6 cycle kick accounting\n");
                        ++failures;
                    }
                }
                // Fill the blocked list to its cap, then kick another distinct name.
                if ((it = g_rooms.find({game, room_id})) != g_rooms.end()) {
                    while (it->second.blocked.size() < kMaxListItems)
                        it->second.blocked.push_back("filler" + std::to_string(it->second.blocked.size()));
                    Client peer2;
                    peer2.title = "S6";
                    peer2.lobby = "CYCLE";
                    peer2.npid = "peer2";
                    shadnet::JoinRoomRequest join2;
                    join2.set_room_id(room_id);
                    auto* mb2 = join2.add_member_bin_attrs();
                    mb2->set_attr_id(0x51);
                    mb2->set_data(std::string(512, 'q'));
                    if (CmdJoinRoom(CompatClient(peer2), Blob(join2), out) != NoError) {
                        std::printf("FAIL S6 cycle join2\n");
                        ++failures;
                    } else {
                        const Member* joined2 = it->second.ByNpid("peer2");
                        if (joined2) {
                            shadnet::KickoutRoomMemberRequest kick2;
                            kick2.set_room_id(room_id);
                            kick2.set_target_member_id(joined2->member_id);
                            kick2.set_block_kick_flag(true);
                            if (CmdKickout(owner, Blob(kick2), out) != NoError) {
                                std::printf("FAIL S6 cycle kick2\n");
                                ++failures;
                            }
                        }
                    }
                    if ((it = g_rooms.find({game, room_id})) == g_rooms.end() ||
                        it->second.blocked.size() > kMaxListItems ||
                        it->second.attr_bytes != 1024) {
                        std::printf("FAIL S6 cycle cap/accounting\n");
                        ++failures;
                    }
                }
                shadnet::LeaveRoomRequest leave;
                leave.set_room_id(room_id);
                if (CmdLeaveRoom(owner, Blob(leave), out) != NoError ||
                    g_rooms.find({game, room_id}) != g_rooms.end()) {
                    std::printf("FAIL S6 cycle leave\n");
                    ++failures;
                }
            }
        }

        // Searching many large rooms stops at one bounded frame. A normal room still creates,
        // searches, joins and leaves in the same lobby.
        {
            g_rooms.clear();
            g_clients.clear();
            for (int i = 0; i < 20; ++i) {
                Client owner;
                owner.title = "S6";
                owner.lobby = "SEARCH";
                owner.npid = "room" + std::to_string(i);
                owner.compat_bits = ShadNetCompat::kAll;
                shadnet::CreateRoomRequest req;
                req.set_max_slots(8);
                req.set_world_id(1);
                auto* sb = req.add_external_search_bin_attrs();
                sb->set_attr_id(kSearchBinAttr);
                sb->set_data(std::string(kLarge, 's'));
                auto* eb = req.add_external_bin_attrs();
                eb->set_attr_id(kExtBinAttr1);
                eb->set_data(std::string(kLarge, 'x'));
                std::string out;
                if (CmdCreateRoom(owner, Blob(req), out) != NoError) {
                    std::printf("FAIL S6 search room create %d\n", i);
                    ++failures;
                    break;
                }
            }
            Client searcher;
            searcher.title = "S6";
            searcher.lobby = "SEARCH";
            searcher.npid = "searcher";
            shadnet::SearchRoomRequest search;
            search.set_world_id(1);
            std::string out;
            if (CmdSearchRoom(searcher, Blob(search), out) != NoError) {
                std::printf("FAIL S6 large room search\n");
                ++failures;
            } else if (out.size() + kHeaderSize + 1 > kMaxPacket) {
                std::printf("FAIL S6 room search reply over frame (%zu)\n", out.size());
                ++failures;
            } else {
                shadnet::SearchRoomReply rep;
                if (!Decode(rep, out) || rep.rooms_size() == 0) {
                    std::printf("FAIL S6 room search reply did not keep a room\n");
                    ++failures;
                }
            }

            // One room list: the 20 page-filling rooms above are now in the same list, so the
            // newest room would fall outside the first page. Start from an empty list so this
            // case tests what it means to test (a normal room is found, joined and left).
            g_rooms.clear();
            Client owner;
            owner.title = "S6";
            owner.lobby = "LEGIT";
            owner.npid = "legit-owner";
            // A legitimate rc13 client advertises the ordered input plane; a pre-compat build
            // (0) is refused at sign-in/join by the compat gate.
            owner.compat_bits = ShadNetCompat::kAll;
            shadnet::CreateRoomRequest create;
            create.set_max_slots(8);
            create.set_world_id(1);
            auto* sb = create.add_external_search_bin_attrs();
            sb->set_attr_id(kSearchBinAttr);
            sb->set_data("visible");
            if (CmdCreateRoom(owner, Blob(create), out) != NoError) {
                std::printf("FAIL S6 legitimate room create\n");
                ++failures;
            } else {
                const uint64_t room_id = owner.room_id;
                Client peer;
                peer.title = "S6";
                peer.lobby = "LEGIT";
                peer.npid = "legit-peer";
                peer.compat_bits = ShadNetCompat::kAll;
                shadnet::SearchRoomRequest find;
                find.set_world_id(1);
                bool found = false;
                if (CmdSearchRoom(peer, Blob(find), out) == NoError) {
                    shadnet::SearchRoomReply rep;
                    if (Decode(rep, out))
                        for (const auto& r : rep.rooms())
                            if (r.room_id() == room_id) found = true;
                }
                if (!found) {
                    std::printf("FAIL S6 legitimate room search\n");
                    ++failures;
                }
                shadnet::JoinRoomRequest join;
                join.set_room_id(room_id);
                if (CmdJoinRoom(CompatClient(peer), Blob(join), out) != NoError) {
                    std::printf("FAIL S6 legitimate room join\n");
                    ++failures;
                }
                {
                    // A pre-compat joiner (0 bits) must be refused even in a valid room.
                    Client legacy_peer;
                    legacy_peer.title = "S6";
                    legacy_peer.lobby = "LEGIT";
                    legacy_peer.npid = "legacy-peer";
                    shadnet::JoinRoomRequest legacy_join;
                    legacy_join.set_room_id(room_id);
                    if (CmdJoinRoom(legacy_peer, Blob(legacy_join), out) == NoError) {
                        std::printf("FAIL legacy join without compat bits accepted\n");
                        ++failures;
                    }
                }
                {
                    // The server applies the exact-FP equality itself: an rc13 joiner (ordered
                    // input plane only) beside a creator that advertises the bit is refused, so
                    // the creator and the joiner cannot reach different decisions.
                    Client rc13_peer;
                    rc13_peer.title = "S6";
                    rc13_peer.lobby = "LEGIT";
                    rc13_peer.npid = "rc13-peer";
                    rc13_peer.compat_bits = ShadNetCompat::kInputOrdinal;
                    shadnet::JoinRoomRequest rc13_join;
                    rc13_join.set_room_id(room_id);
                    if (CmdJoinRoom(rc13_peer, Blob(rc13_join), out) == NoError) {
                        std::printf("FAIL rc13 joiner beside a +bit creator accepted\n");
                        ++failures;
                    }
                    if (Room* room = FindRoom(owner, room_id); !room || room->members.size() != 2) {
                        std::printf("FAIL refused rc13 join still seated a member\n");
                        ++failures;
                    }
                }
                // The reverse: an rc13 creator's room refuses a joiner that advertises the bit.
                {
                    Client rc13_owner;
                    rc13_owner.title = "S6";
                    rc13_owner.lobby = "LEGIT";
                    rc13_owner.npid = "rc13-owner";
                    rc13_owner.compat_bits = ShadNetCompat::kInputOrdinal;
                    std::string create_out;
                    if (CmdCreateRoom(rc13_owner, Blob(create), create_out) != NoError) {
                        std::printf("FAIL rc13 owner create\n");
                        ++failures;
                    } else {
                        Client bit_peer;
                        bit_peer.title = "S6";
                        bit_peer.lobby = "LEGIT";
                        bit_peer.npid = "bit-peer";
                        bit_peer.compat_bits = ShadNetCompat::kAll;
                        shadnet::JoinRoomRequest bit_join;
                        bit_join.set_room_id(rc13_owner.room_id);
                        if (CmdJoinRoom(bit_peer, Blob(bit_join), out) == NoError) {
                            std::printf("FAIL +bit joiner beside an rc13 creator accepted\n");
                            ++failures;
                        }
                        if (Room* room = FindRoom(rc13_owner, rc13_owner.room_id);
                            !room || room->members.size() != 1) {
                            std::printf("FAIL refused +bit join still seated a member\n");
                            ++failures;
                        }
                    }
                }
                shadnet::LeaveRoomRequest leave;
                leave.set_room_id(room_id);
                if (CmdLeaveRoom(peer, Blob(leave), out) != NoError) {
                    std::printf("FAIL S6 legitimate room leave\n");
                    ++failures;
                }
                shadnet::LeaveRoomRequest owner_leave;
                owner_leave.set_room_id(room_id);
                if (CmdLeaveRoom(owner, Blob(owner_leave), out) != NoError) {
                    std::printf("FAIL S6 legitimate owner leave\n");
                    ++failures;
                }
            }
        }
        // N-1/N-2: RPCN parity. Membership is required for internal/external writes; any
        // member may set internal bin attrs, while flags/password and external/search data are
        // owner-only. The member list is readable by any caller of the same game (one room list
        // per server), and a caller from another game gets the same answer as a missing room.
        {
            g_rooms.clear();
            g_user_info.clear();
            g_clients.clear();
            Client owner;
            owner.title = "AUTH";
            owner.lobby = "AUTH";
            owner.npid = "owner";
            owner.user_id = 1;
            // A room's members must agree about the exact-FP bit (compat_gate.h); a real owner
            // reached this point through sign-in, which requires the ordered input plane.
            owner.compat_bits = ShadNetCompat::kAll;
            shadnet::CreateRoomRequest create;
            create.set_max_slots(8);
            create.set_world_id(1);
            std::string out;
            if (CmdCreateRoom(owner, Blob(create), out) != NoError) {
                std::printf("FAIL N-1 auth create\n");
                ++failures;
            } else {
                const uint64_t room_id = owner.room_id;
                Client member;
                member.title = "AUTH";
                member.lobby = "AUTH";
                member.npid = "member";
                member.user_id = 2;
                shadnet::JoinRoomRequest join;
                join.set_room_id(room_id);
                if (CmdJoinRoom(CompatClient(member), Blob(join), out) != NoError) {
                    std::printf("FAIL N-1 auth join\n");
                    ++failures;
                }
                Client intruder;
                intruder.title = "AUTH";
                intruder.lobby = "AUTH";
                intruder.npid = "intruder";
                intruder.user_id = 3;
                // Same game, another sign-in code: same room list, so readable.
                Client outsider;
                outsider.title = "AUTH";
                outsider.lobby = "OTHER";
                outsider.npid = "outsider";
                outsider.user_id = 4;
                // Another game: the room does not exist for it.
                Client foreign_game;
                foreign_game.title = "AUTH2";
                foreign_game.lobby = "OTHER";
                foreign_game.npid = "foreign";
                foreign_game.user_id = 5;

                auto room_it = g_rooms.find({GameKey("AUTH"), room_id});
                const uint32_t flags_before = room_it == g_rooms.end() ? 0 : room_it->second.flags;
                const uint64_t mask_before =
                    room_it == g_rooms.end() ? 0 : room_it->second.passwd_mask;
                const uint16_t member_id =
                    room_it == g_rooms.end() ? 0 : room_it->second.ByNpid("member")->member_id;

                // A non-owner member may set internal bin attrs; flags/password are ignored.
                shadnet::SetRoomDataInternalRequest internal;
                internal.set_room_id(room_id);
                internal.set_flag_filter(0x1);
                internal.set_flag_attr(0x1);
                internal.set_has_passwd_mask(true);
                internal.set_passwd_slot_mask(1);
                auto* b1 = internal.add_bin_attrs();
                b1->set_attr_id(kIntBinAttr1);
                b1->set_data("guest-bin");
                if (CmdSetRoomDataInternal(member, Blob(internal), out) != NoError) {
                    std::printf("FAIL N-1 member bin write\n");
                    ++failures;
                }
                room_it = g_rooms.find({GameKey("AUTH"), room_id});
                if (room_it == g_rooms.end() ||
                    room_it->second.int_bin[0].data != "guest-bin" ||
                    room_it->second.int_bin[0].update_member != member_id ||
                    room_it->second.flags != flags_before ||
                    room_it->second.passwd_mask != mask_before) {
                    std::printf("FAIL N-1 member bin/flags split\n");
                    ++failures;
                }

                // A non-member in the same lobby is refused; the whole request is ignored.
                if (CmdSetRoomDataInternal(intruder, Blob(internal), out) != NotFound) {
                    std::printf("FAIL N-1 non-member internal write\n");
                    ++failures;
                }
                room_it = g_rooms.find({GameKey("AUTH"), room_id});
                if (room_it == g_rooms.end() || room_it->second.int_bin[0].data != "guest-bin") {
                    std::printf("FAIL N-1 non-member write leaked\n");
                    ++failures;
                }

                // The owner may change flags/password and bin attrs.
                shadnet::SetRoomDataInternalRequest owner_req;
                owner_req.set_room_id(room_id);
                owner_req.set_flag_filter(0x1);
                owner_req.set_flag_attr(0x1);
                owner_req.set_has_passwd_mask(true);
                owner_req.set_passwd_slot_mask(2);
                auto* b2 = owner_req.add_bin_attrs();
                b2->set_attr_id(kIntBinAttr2);
                b2->set_data("owner-bin");
                if (CmdSetRoomDataInternal(owner, Blob(owner_req), out) != NoError) {
                    std::printf("FAIL N-1 owner internal write\n");
                    ++failures;
                }
                room_it = g_rooms.find({GameKey("AUTH"), room_id});
                if (room_it == g_rooms.end() ||
                    room_it->second.flags == flags_before ||
                    room_it->second.passwd_mask != 2 ||
                    room_it->second.int_bin[1].data != "owner-bin") {
                    std::printf("FAIL N-1 owner internal apply\n");
                    ++failures;
                }

                // External/search data is owner-only; non-member and non-owner are refused.
                shadnet::SetRoomDataExternalRequest external;
                external.set_room_id(room_id);
                auto* ia = external.add_search_int_attrs();
                ia->set_attr_id(kIntAttr1);
                ia->set_attr_value(7);
                if (CmdSetRoomDataExternal(intruder, Blob(external), out) != NotFound) {
                    std::printf("FAIL N-1 non-member external write\n");
                    ++failures;
                }
                if (CmdSetRoomDataExternal(member, Blob(external), out) != Unauthorized) {
                    std::printf("FAIL N-1 non-owner external write\n");
                    ++failures;
                }
                if (CmdSetRoomDataExternal(owner, Blob(external), out) != NoError) {
                    std::printf("FAIL N-1 owner external write\n");
                    ++failures;
                }

                shadnet::GetRoomMemberDataExternalListRequest list;
                list.set_room_id(room_id);
                if (CmdMemberExternalList(intruder, Blob(list), out) != NoError) {
                    std::printf("FAIL N-2 same-lobby member list\n");
                    ++failures;
                } else {
                    shadnet::GetRoomMemberDataExternalListReply rep;
                    if (!Decode(rep, out) || rep.members_size() < 2) {
                        std::printf("FAIL N-2 same-lobby member list payload\n");
                        ++failures;
                    }
                }
                if (CmdMemberExternalList(outsider, Blob(list), out) != NoError) {
                    std::printf("FAIL N-2 another code lost the member list\n");
                    ++failures;
                }
                if (CmdMemberExternalList(foreign_game, Blob(list), out) != RoomMissing) {
                    std::printf("FAIL N-2 another game read the member list\n");
                    ++failures;
                }
            }
        }

        // Owner leave still passes ownership to the remaining member (RPCN succession path).
        {
            g_rooms.clear();
            g_user_info.clear();
            g_clients.clear();
            Client owner;
            owner.title = "SUCC";
            owner.lobby = "SUCC";
            owner.npid = "owner";
            owner.user_id = 1;
            owner.compat_bits = ShadNetCompat::kAll;
            shadnet::CreateRoomRequest create;
            create.set_max_slots(8);
            create.set_world_id(1);
            std::string out;
            if (CmdCreateRoom(owner, Blob(create), out) != NoError) {
                std::printf("FAIL succession create\n");
                ++failures;
            } else {
                const uint64_t room_id = owner.room_id;
                Client peer;
                peer.title = "SUCC";
                peer.lobby = "SUCC";
                peer.npid = "peer";
                peer.user_id = 2;
                shadnet::JoinRoomRequest join;
                join.set_room_id(room_id);
                if (CmdJoinRoom(CompatClient(peer), Blob(join), out) != NoError) {
                    std::printf("FAIL succession join\n");
                    ++failures;
                }
                shadnet::LeaveRoomRequest leave;
                leave.set_room_id(room_id);
                if (CmdLeaveRoom(owner, Blob(leave), out) != NoError) {
                    std::printf("FAIL succession owner leave\n");
                    ++failures;
                }
                auto it = g_rooms.find({GameKey("SUCC"), room_id});
                if (it == g_rooms.end() || it->second.ByNpid("peer") == nullptr ||
                    it->second.owner != it->second.ByNpid("peer")->member_id) {
                    std::printf("FAIL succession new owner\n");
                    ++failures;
                }
                if (CmdLeaveRoom(peer, Blob(leave), out) != NoError ||
                    g_rooms.find({GameKey("SUCC"), room_id}) != g_rooms.end()) {
                    std::printf("FAIL succession final leave\n");
                    ++failures;
                }
            }
        }

        // N-3: JoinRoom commits only after every allocation/serialization succeeds. An injected
        // failure after the map insertion leaves no ghost member and restores the byte/counter
        // accounting. Handle drops buffered frames when its boundary catches.
        {
            g_rooms.clear();
            g_user_info.clear();
            g_clients.clear();
            Client owner;
            owner.title = "TXN";
            owner.lobby = "TXN";
            owner.npid = "owner";
            owner.user_id = 1;
            owner.compat_bits = ShadNetCompat::kAll;
            shadnet::CreateRoomRequest create;
            create.set_max_slots(8);
            create.set_world_id(1);
            std::string out;
            if (CmdCreateRoom(owner, Blob(create), out) != NoError) {
                std::printf("FAIL N-3 txn create\n");
                ++failures;
            } else {
                const uint64_t room_id = owner.room_id;
                auto before = g_rooms.find({GameKey("TXN"), room_id});
                const size_t attr_before = before == g_rooms.end() ? 0 : before->second.attr_bytes;
                const uint32_t flags_before = before == g_rooms.end() ? 0 : before->second.flags;
                const uint16_t counter_before = before == g_rooms.end() ? 0 : before->second.counter;
                const size_t members_before = before == g_rooms.end() ? 0 : before->second.members.size();

                Client peer;
                peer.title = "TXN";
                peer.lobby = "TXN";
                peer.npid = "peer";
                peer.user_id = 2;
                shadnet::JoinRoomRequest join;
                join.set_room_id(room_id);
                auto* mb = join.add_member_bin_attrs();
                mb->set_attr_id(0x50);
                mb->set_data(std::string(1024, 'x'));
                g_test_fail_after_join_insert = true;
                bool threw = false;
                try {
                    CmdJoinRoom(CompatClient(peer), Blob(join), out);
                } catch (const std::exception&) {
                    threw = true;
                }
                g_test_fail_after_join_insert = false;
                auto after = g_rooms.find({GameKey("TXN"), room_id});
                if (!threw) {
                    std::printf("FAIL N-3 join failure did not propagate\n");
                    ++failures;
                }
                if (after == g_rooms.end() || after->second.ByNpid("peer") != nullptr ||
                    after->second.attr_bytes != attr_before ||
                    after->second.flags != flags_before ||
                    after->second.counter != counter_before ||
                    after->second.members.size() != members_before ||
                    peer.room_id != 0) {
                    std::printf("FAIL N-3 join rollback state\n");
                    ++failures;
                }
                if (CmdJoinRoom(CompatClient(peer), Blob(join), out) != NoError) {
                    std::printf("FAIL N-3 join retry\n");
                    ++failures;
                }
                after = g_rooms.find({GameKey("TXN"), room_id});
                if (after == g_rooms.end() || after->second.ByNpid("peer") == nullptr ||
                    after->second.attr_bytes != attr_before + 1024) {
                    std::printf("FAIL N-3 join commit accounting\n");
                    ++failures;
                }

                // ApplyBin replaces an existing slot without double-counting, and a rejected
                // oversize update leaves both the stored bytes and attr_bytes untouched.
                Client writer = owner;
                writer.room_id = room_id;
                shadnet::SetRoomDataInternalRequest set1;
                set1.set_room_id(room_id);
                auto* a1 = set1.add_bin_attrs();
                a1->set_attr_id(kIntBinAttr1);
                a1->set_data(std::string(1000, 'a'));
                if (CmdSetRoomDataInternal(writer, Blob(set1), out) != NoError) {
                    std::printf("FAIL N-3 applybin first write\n");
                    ++failures;
                }
                after = g_rooms.find({GameKey("TXN"), room_id});
                const size_t with_1000 = after == g_rooms.end() ? 0 : after->second.attr_bytes;
                shadnet::SetRoomDataInternalRequest set2;
                set2.set_room_id(room_id);
                auto* a2 = set2.add_bin_attrs();
                a2->set_attr_id(kIntBinAttr1);
                a2->set_data(std::string(500, 'b'));
                if (CmdSetRoomDataInternal(writer, Blob(set2), out) != NoError) {
                    std::printf("FAIL N-3 applybin replace\n");
                    ++failures;
                }
                after = g_rooms.find({GameKey("TXN"), room_id});
                if (after == g_rooms.end() ||
                    after->second.attr_bytes != with_1000 - 500) {
                    std::printf("FAIL N-3 applybin replace accounting\n");
                    ++failures;
                }
                const size_t stable = after == g_rooms.end() ? 0 : after->second.attr_bytes;
                shadnet::SetRoomDataInternalRequest oversize;
                oversize.set_room_id(room_id);
                auto* a3 = oversize.add_bin_attrs();
                a3->set_attr_id(kIntBinAttr1);
                a3->set_data(std::string(kMaxAttrData + 1, 'c'));
                CmdSetRoomDataInternal(writer, Blob(oversize), out);
                after = g_rooms.find({GameKey("TXN"), room_id});
                if (after == g_rooms.end() || after->second.attr_bytes != stable ||
                    after->second.int_bin[0].data.size() != 500) {
                    std::printf("FAIL N-3 applybin rejected update consistency\n");
                    ++failures;
                }
            }

            Client buffered;
            buffered.npid = "buffered";
            buffered.in.assign("two more frames", 15);
            g_test_fail_next_handle = true;
            Handle(buffered, Login, 1, "");
            if (!buffered.dead || !buffered.in.empty()) {
                std::printf("FAIL N-3 buffered frames after catch\n");
                ++failures;
            }
        }

        g_rooms.clear();
        g_user_info.clear();
        g_clients.clear();
    }
    // Join-time endpoint freshness. A room member must never inherit a UDP mapping that was not
    // confirmed by a signed-in STUN ping recently: on a rejoin (2026-12-07) the room carried a
    // 50-minute-old endpoint that no peer could reach. No fresh binding => (peer_ip, 0), so the
    // first ping publishes the real one and pushes a member update.
    {
        Client late;
        late.npid = "late-binding";
        late.title = "CUSA18758";
        late.lobby = "";
        late.peer_ip = "198.51.100.41";
        const auto key = std::make_tuple(GameKey(late.title), kServerScope, late.npid);
        g_udp.erase(key);

        std::string addr;
        uint16_t port = 65535;
        SelfAddr(late, addr, port);
        if (addr != late.peer_ip || port != 0) {
            std::printf("FAIL join without a UDP binding must publish (peer_ip, 0)\n");
            ++failures;
        }

        UdpEntry stale;
        stale.ip = "203.0.113.61";
        stale.port = 42111;
        stale.seen = NowUsec() > kBindingFreshUsec ? NowUsec() - kBindingFreshUsec - 1 : 1;
        g_udp[key] = stale;
        SelfAddr(late, addr, port);
        if (addr != late.peer_ip || port != 0) {
            std::printf("FAIL a stale UDP binding must not be reused on join\n");
            ++failures;
        }

        UdpEntry fresh;
        fresh.ip = "203.0.113.62";
        fresh.port = 42112;
        fresh.seen = NowUsec();
        fresh.client_ip = late.peer_ip; // confirmed by a ping from this connection's address
        g_udp[key] = fresh;
        SelfAddr(late, addr, port);
        if (addr != "203.0.113.62" || port != 42112) {
            std::printf("FAIL a fresh UDP binding must be adopted on join\n");
            ++failures;
        }

        // N2-1: a binding kept across a sign-in belongs to the *previous* connection. A new
        // session with the same name from another machine must not be published at it; it only
        // becomes publishable when the binding carries this session's own token.
        UdpEntry foreign;
        foreign.ip = "203.0.113.64";
        foreign.port = 42113;
        foreign.seen = NowUsec();
        foreign.client_ip = "192.0.2.99"; // the old machine's STUN source, not this peer
        g_udp[key] = foreign;
        SelfAddr(late, addr, port);
        if (addr != late.peer_ip || port != 0) {
            std::printf("FAIL another machine's kept binding was published to a new session\n");
            ++failures;
        }
        late.udp_token = 0x1234;
        foreign.bound_token = 0x1234;
        g_udp[key] = foreign;
        SelfAddr(late, addr, port);
        if (addr != "203.0.113.64" || port != 42113) {
            std::printf("FAIL a binding proven by this session's token must be adopted\n");
            ++failures;
        }
        foreign.bound_token = 0x4321;
        g_udp[key] = foreign;
        SelfAddr(late, addr, port);
        if (addr != late.peer_ip || port != 0) {
            std::printf("FAIL a binding with another session's token was published\n");
            ++failures;
        }
        late.udp_token = 0;

        UdpEntry zero_port;
        zero_port.ip = "203.0.113.63";
        zero_port.port = 0;
        zero_port.seen = NowUsec();
        g_udp[key] = zero_port;
        SelfAddr(late, addr, port);
        if (addr != late.peer_ip || port != 0) {
            std::printf("FAIL a binding without a port must not be published\n");
            ++failures;
        }
        g_udp.erase(key);

        // The push event is the matching2 member-data update the client applies to its peer
        // cache; the number is part of the API, not an internal choice.
        if (kEventMemberDataInternal != 0x1107) {
            std::printf("FAIL member-endpoint update must use event 0x1107\n");
            ++failures;
        }
    }

    // v3 finding 1/2: a token-capable session is never created, refreshed or moved by a
    // token-less ping; only a session marked legacy at login may use the legacy path. Invalid
    // pings are validated before the per-NPID bucket and charged to their source instead.
    {
        const uint64_t t0 = 20'000'000;
        UdpEntry bound{};
        bound.ip = "198.51.100.41";
        bound.port = 40000;
        bound.seen = t0;
        bound.bound_token = 0x1122334455667788ull;
        bound.last_move = 0;
        const uint64_t later = t0 + kMinRebindIntervalUsec;

        // Capable session: no token authority => no create, refresh or move.
        if (DecideUdpBinding(false, bound, /*token_present=*/false, /*token_valid=*/false,
                             /*token_capable=*/true, "198.51.100.41", 40000, t0) !=
            UdpBindAction::kIgnore) {
            std::printf("FAIL a capable session must not create with a token-less ping\n");
            ++failures;
        }
        if (DecideUdpBinding(true, bound, false, false, true, "198.51.100.41", 40000, later) !=
            UdpBindAction::kIgnore) {
            std::printf("FAIL a capable session must not refresh with a token-less ping\n");
            ++failures;
        }
        if (DecideUdpBinding(true, bound, false, false, true, "198.51.100.41", 40001, later) !=
            UdpBindAction::kIgnore) {
            std::printf("FAIL a capable session must not move with a token-less ping\n");
            ++failures;
        }
        if (DecideUdpBinding(true, bound, true, false, true, "198.51.100.41", 40001, later) !=
            UdpBindAction::kIgnore) {
            std::printf("FAIL a wrong token must not move a capable binding\n");
            ++failures;
        }
        if (DecideUdpBinding(true, bound, true, true, true, "198.51.100.41", 40001, later) !=
            UdpBindAction::kMove) {
            std::printf("FAIL a valid token may move the binding\n");
            ++failures;
        }
        bound.last_move = later;
        if (DecideUdpBinding(true, bound, true, true, true, "198.51.100.41", 40002,
                             later + kMinRebindIntervalUsec - 1) != UdpBindAction::kIgnore) {
            std::printf("FAIL rebind moves must be rate-limited per NPID\n");
            ++failures;
        }
        if (DecideUdpBinding(true, bound, true, true, true, "198.51.100.41", 40002,
                             later + kMinRebindIntervalUsec) != UdpBindAction::kMove) {
            std::printf("FAIL a move must be accepted after the rebind interval\n");
            ++failures;
        }

        // A valid token preempts an unbound (legacy-created) entry immediately, so a legitimate
        // re-login can reclaim a binding without waiting for the 2 s interval.
        UdpEntry unbound{};
        unbound.ip = "198.51.100.41";
        unbound.port = 40000;
        unbound.seen = t0;
        unbound.last_move = t0;
        if (DecideUdpBinding(true, unbound, true, true, true, "198.51.100.41", 40001,
                             t0 + 1) != UdpBindAction::kMove) {
            std::printf("FAIL a valid token must preempt an unbound entry\n");
            ++failures;
        }

        // A legacy session (declared at login) keeps the compatibility path: create, refresh the
        // same endpoint, and move only a stale unbound binding.
        UdpEntry legacy{};
        legacy.ip = "198.51.100.41";
        legacy.port = 40000;
        legacy.seen = t0;
        legacy.last_move = 0;
        if (DecideUdpBinding(true, legacy, false, false, false, "198.51.100.41", 40001,
                             t0 + kMinRebindIntervalUsec) != UdpBindAction::kIgnore) {
            std::printf("FAIL a legacy ping must not move a fresh binding\n");
            ++failures;
        }
        if (DecideUdpBinding(true, legacy, false, false, false, "198.51.100.41", 40000,
                             t0) != UdpBindAction::kRefresh) {
            std::printf("FAIL a legacy ping may refresh the same endpoint\n");
            ++failures;
        }
        legacy.seen = t0 > kBindingFreshUsec ? t0 - kBindingFreshUsec - 1 : 1;
        if (DecideUdpBinding(true, legacy, false, false, false, "198.51.100.41", 40001,
                             t0 + kMinRebindIntervalUsec) != UdpBindAction::kMove) {
            std::printf("FAIL a legacy ping may move a stale binding\n");
            ++failures;
        }
        UdpEntry legacy_bound = legacy;
        legacy_bound.bound_token = 0x99;
        legacy_bound.seen = t0;
        if (DecideUdpBinding(true, legacy_bound, false, false, false, "198.51.100.41", 40001,
                             t0 + kMinRebindIntervalUsec) != UdpBindAction::kIgnore) {
            std::printf("FAIL a legacy ping must not move a token-bound binding\n");
            ++failures;
        }

        UdpEntry none_entry{};
        if (DecideUdpBinding(false, none_entry, false, false, false, "198.51.100.41", 40000,
                             t0) != UdpBindAction::kBind) {
            std::printf("FAIL a legacy ping may create the first binding\n");
            ++failures;
        }
        if (DecideUdpBinding(false, none_entry, true, false, true, "198.51.100.41", 40000,
                             t0) != UdpBindAction::kIgnore) {
            std::printf("FAIL an invalid token must not create a capable binding\n");
            ++failures;
        }
        if (DecideUdpBinding(false, none_entry, true, true, true, "198.51.100.41", 40000,
                             t0) != UdpBindAction::kBind) {
            std::printf("FAIL a valid token may create a binding\n");
            ++failures;
        }

        if (!ConstantTimeEqualU64(0x1122334455667788ull, 0x1122334455667788ull) ||
            ConstantTimeEqualU64(0x1122334455667788ull, 0x1122334455667789ull) ||
            ConstantTimeEqualU64(0, 1)) {
            std::printf("FAIL the session-token comparison\n");
            ++failures;
        }

        // v4-1: the downgrade is a login-time fallback. A capable session inside its login
        // window with no token-bound binding is accepted and can then bind legacy.
        const std::string legacy_npid = "legacy-downgrade-test";
        Client downgraded;
        downgraded.npid = legacy_npid;
        downgraded.title = "CUSA18758";
        downgraded.login_usec = NowUsec();
        downgraded.udp_token = 0x1234;
        downgraded.udp_token_capable = true;
        ApplyUdpLegacyDowngrade(downgraded);
        if (downgraded.udp_token_capable || downgraded.udp_token != 0) {
            std::printf("FAIL an in-window explicit legacy downgrade must clear the token\n");
            ++failures;
        }
        if (DecideUdpBinding(false, none_entry, false, false, downgraded.udp_token_capable,
                             "198.51.100.41", 40000, t0) != UdpBindAction::kBind) {
            std::printf("FAIL a downgraded session must be allowed to create a binding\n");
            ++failures;
        }
        // Mid-session: ignored, the session keeps its token.
        Client late = downgraded;
        late.login_usec = NowUsec() > kUdpLegacyWindowUsec + 1
                              ? NowUsec() - kUdpLegacyWindowUsec - 1
                              : 1;
        late.udp_token = 0x1234;
        late.udp_token_capable = true;
        ApplyUdpLegacyDowngrade(late);
        if (!late.udp_token_capable || late.udp_token != 0x1234) {
            std::printf("FAIL a mid-session legacy downgrade must be ignored\n");
            ++failures;
        }
        // Token-bound: ignored even inside the window.
        Client token_bound_client = downgraded;
        token_bound_client.login_usec = NowUsec();
        token_bound_client.udp_token = 0x1234;
        token_bound_client.udp_token_capable = true;
        UdpEntry token_bound_entry{};
        token_bound_entry.ip = "198.51.100.41";
        token_bound_entry.port = 40000;
        token_bound_entry.seen = NowUsec();
        token_bound_entry.bound_token = 0x1234;
        g_udp[{GameKey(token_bound_client.title), kServerScope, token_bound_client.npid}] =
            token_bound_entry;
        ApplyUdpLegacyDowngrade(token_bound_client);
        if (!token_bound_client.udp_token_capable || token_bound_client.udp_token != 0x1234) {
            std::printf("FAIL a token-bound session must not be downgraded\n");
            ++failures;
        }
        g_udp.erase(
            std::make_tuple(GameKey(token_bound_client.title), kServerScope, token_bound_client.npid));
        // Already legacy: ignored, no change.
        Client legacy_client = downgraded;
        legacy_client.login_usec = NowUsec();
        legacy_client.udp_token_capable = false;
        legacy_client.udp_token = 0;
        ApplyUdpLegacyDowngrade(legacy_client);
        if (legacy_client.udp_token_capable || legacy_client.udp_token != 0) {
            std::printf("FAIL a non-capable session's downgrade must be a no-op\n");
            ++failures;
        }
        // n5-3: a connection repeating the refused command logs once per 10 s, not once per
        // packet.
        Client repeated_refusal;
        repeated_refusal.npid = "legacy-log-flood";
        repeated_refusal.udp_token_capable = false;
        const uint64_t flood_now = NowUsec();
        int refusal_logs = 0;
        for (int i = 0; i < 1000; ++i) {
            if (ShouldLogLegacyRefusal(repeated_refusal, flood_now + static_cast<uint64_t>(i))) {
                ++refusal_logs;
            }
        }
        if (refusal_logs != 1 ||
            !ShouldLogLegacyRefusal(repeated_refusal,
                                    flood_now + kLegacyRefusalLogIntervalUsec)) {
            std::printf("FAIL the refused legacy-downgrade log must be rate-limited\n");
            ++failures;
        }
    }

    // v3-4: the per-source ignored-ping bucket enforces its burst and never touches the
    // victim's per-NPID bucket or binding.
    {
        const std::string source = "203.0.113.250";
        const uint64_t now = NowUsec();
        g_invalid_ping_sources.clear();
        g_invalid_ping_calls = 0;
        int accepted = 0;
        for (int i = 0; i < 100; ++i) {
            if (ChargeInvalidPingSource(source, now + static_cast<uint64_t>(i))) ++accepted;
        }
        if (accepted < 30 || accepted > static_cast<int>(kInvalidPingBurst) ||
            ChargeInvalidPingSource(source, now + 1000)) {
            std::printf("FAIL the per-source invalid-ping limit is not enforced\n");
            ++failures;
        }
        // v4-3: the budget is diagnostic — the over-budget source is reported over budget, a
        // fresh source is still admitted and the victim's binding survives. The invalid
        // datagram is dropped by the caller either way (n5-2).
        if (AdmitInvalidPingSource(source, now + 2000) ||
            !AdmitInvalidPingSource("203.0.113.251", now + 2000)) {
            std::printf("FAIL the per-source budget must refuse only the over-limit diagnostic\n");
            ++failures;
        }
        UdpEntry victim{};
        victim.ip = "198.51.100.41";
        victim.port = 40000;
        victim.seen = now;
        victim.bound_token = 0x1122334455667788ull;
        victim.last_move = 0;
        UdpBindAction action = UdpBindAction::kIgnore;
        if (ClassifyUdpPing(victim, true, true, true, true, "198.51.100.41", 40001,
                            now + kMinRebindIntervalUsec, &action) !=
                UdpPingVerdict::kAdmitted ||
            action != UdpBindAction::kMove) {
            std::printf("FAIL the victim binding must survive a source-bucket flood\n");
            ++failures;
        }
        g_invalid_ping_sources.clear();
        g_invalid_ping_calls = 0;
    }

    // v3 finding 2: an invalid-ping flood never consumes the victim's per-NPID bucket.
    {
        const uint64_t t0 = 30'000'000;
        UdpEntry victim{};
        victim.ip = "198.51.100.41";
        victim.port = 40000;
        victim.seen = t0;
        victim.bound_token = 0x1122334455667788ull;
        victim.last_move = 0;
        bool invalid_ok = true;
        for (int i = 0; i < 1000; ++i) {
            UdpBindAction action = UdpBindAction::kIgnore;
            if (ClassifyUdpPing(victim, /*have_entry=*/true, /*token_present=*/false,
                                /*token_valid=*/false, /*token_capable=*/true,
                                "198.51.100.47", static_cast<uint16_t>(41000 + (i % 1000)),
                                t0 + static_cast<uint64_t>(i), &action) !=
                UdpPingVerdict::kIgnored) {
                invalid_ok = false;
                break;
            }
        }
        if (!invalid_ok) {
            std::printf("FAIL an invalid ping flood was not classified as ignored\n");
            ++failures;
        }
        UdpBindAction action = UdpBindAction::kIgnore;
        const UdpPingVerdict admitted =
            ClassifyUdpPing(victim, true, /*token_present=*/true, /*token_valid=*/true,
                            /*token_capable=*/true, "198.51.100.41", 40001, t0 + 1001,
                            &action);
        if (admitted != UdpPingVerdict::kAdmitted || action != UdpBindAction::kMove) {
            std::printf("FAIL the victim's valid ping must survive an invalid-ping flood\n");
            ++failures;
        }
    }

    // Review finding 2: the member update fan-out is coalesced (at most one per member per
    // kPushIntervalUsec), and a binding is publishable only while it is fresh.
    {
        if (PushDue(0, 1000) != true || PushDue(1000, 1000 + kPushIntervalUsec - 1) != false ||
            PushDue(1000, 1000 + kPushIntervalUsec) != true) {
            std::printf("FAIL the push coalescing window\n");
            ++failures;
        }
        if (!ShouldPushMemberUpdate(true, false, 1000, 1000 + kPushIntervalUsec) ||
            ShouldPushMemberUpdate(true, false, 1000, 1000 + kPushIntervalUsec - 1) ||
            !ShouldPushMemberUpdate(false, true, 1000, 1000 + kPushIntervalUsec) ||
            ShouldPushMemberUpdate(false, false, 0, 1000)) {
            std::printf("FAIL the coalesced member-update decision\n");
            ++failures;
        }
        const uint64_t now = NowUsec();
        UdpEntry entry{};
        entry.ip = "198.51.100.41";
        entry.port = 40000;
        if (FreshBinding(entry, now)) {
            std::printf("FAIL an unseen binding is not fresh\n");
            ++failures;
        }
        entry.seen = now;
        if (!FreshBinding(entry, now)) {
            std::printf("FAIL a current binding is fresh\n");
            ++failures;
        }
        entry.seen = now > kBindingFreshUsec ? now - kBindingFreshUsec - 1 : 1;
        if (FreshBinding(entry, now)) {
            std::printf("FAIL a stale binding is not fresh\n");
            ++failures;
        }
        entry.seen = now;
        entry.port = 0;
        if (FreshBinding(entry, now)) {
            std::printf("FAIL a binding with port 0 is not publishable\n");
            ++failures;
        }
    }

    if (failures) { platform::Cleanup(); std::printf("%d predicate check(s) failed\n", failures); return 1; }
    platform::Cleanup();
    std::printf("OK: discovery source, room code, MBON regional grouping and constant-time "
                "predicates\n");
    return 0;
}
