// SPDX-License-Identifier: GPL-2.0-or-later
// Loopback exercise of the relay over real UDP sockets in one process. Every routing decision is
// P2PRelayPolicy::DecideRoute() with the same per-node snapshot the transport builds; the test
// only shuttles bytes between four loopback sockets. Covers A->C->B, the stable endpoint B hands
// its game, and the injection cases from the security review (forged control destination, spoofed
// source, wrong relay, non-member).
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "p2p_relay_core.h"
#include "p2p_relay_policy.h"

namespace {

using namespace P2PRelayPolicy;

int failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("FAIL %s\n", what);
        ++failures;
    }
}

struct Endpoint {
    std::uint32_t addr = 0;
    std::uint16_t port = 0;
};

int MakeSocket(Endpoint* out) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return -1;
    }
    out->addr = addr.sin_addr.s_addr;
    out->port = addr.sin_port;
    timeval timeout{};
    timeout.tv_usec = 200'000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    return fd;
}

// Every relayed body is one framed input message ([u16 ordinal][u16 flags][payload]), exactly
// what the transport's relay send path produces: the relay plane has no raw body.
constexpr std::size_t kFrameBody = 2 * sizeof(std::uint16_t);

std::vector<std::uint8_t> Wrap(const Header& header, std::uint16_t dest_vport, const void* data,
                               std::size_t size) {
    std::vector<std::uint8_t> frame(2 * sizeof(std::uint16_t) + sizeof(header) + kFrameBody +
                                    size);
    const std::uint16_t vport = kRelayVPort;
    std::memcpy(frame.data(), &vport, sizeof(vport));
    std::memcpy(frame.data() + sizeof(vport), &dest_vport, sizeof(dest_vport));
    std::memcpy(frame.data() + 2 * sizeof(std::uint16_t), &header, sizeof(header));
    const std::uint16_t ordinal = 0; // any ordinal: the identity checks do not read it
    const std::uint16_t flags = 0;   // ordered game data
    std::memcpy(frame.data() + 2 * sizeof(std::uint16_t) + sizeof(header), &ordinal,
                sizeof(ordinal));
    std::memcpy(frame.data() + 2 * sizeof(std::uint16_t) + sizeof(header) + sizeof(ordinal),
                &flags, sizeof(flags));
    if (size != 0) {
        std::memcpy(frame.data() + 2 * sizeof(std::uint16_t) + sizeof(header) + kFrameBody, data,
                    size);
    }
    return frame;
}

struct Parsed {
    std::uint16_t dest_vport = 0;
    Header header{};
    const std::uint8_t* payload = nullptr;
    std::size_t payload_size = 0;
};

bool Parse(const std::uint8_t* frame, std::size_t size, Parsed* out) {
    if (size < 2 * sizeof(std::uint16_t) + sizeof(Header)) {
        return false;
    }
    std::memcpy(&out->dest_vport, frame + sizeof(std::uint16_t), sizeof(out->dest_vport));
    std::memcpy(&out->header, frame + 2 * sizeof(std::uint16_t), sizeof(out->header));
    out->payload = frame + 2 * sizeof(std::uint16_t) + sizeof(Header);
    out->payload_size = size - 2 * sizeof(std::uint16_t) - sizeof(Header);
    return true;
}

int Send(int fd, const Endpoint& to, const std::vector<std::uint8_t>& frame) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = to.addr;
    addr.sin_port = to.port;
    return static_cast<int>(::sendto(fd, frame.data(), frame.size(), 0,
                                     reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)));
}

int Receive(int fd, std::vector<std::uint8_t>* frame, Endpoint* from) {
    std::vector<std::uint8_t> buffer(512);
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    const int rc = static_cast<int>(::recvfrom(fd, buffer.data(), buffer.size(), 0,
                                               reinterpret_cast<sockaddr*>(&addr), &len));
    if (rc <= 0) {
        return rc;
    }
    buffer.resize(static_cast<std::size_t>(rc));
    *frame = std::move(buffer);
    from->addr = addr.sin_addr.s_addr;
    from->port = addr.sin_port;
    return rc;
}

constexpr std::uint16_t kA = 3;
constexpr std::uint16_t kC = 1;
constexpr std::uint16_t kD = 2;
constexpr std::uint16_t kB = 5;
constexpr std::uint16_t kGameVPort = 0x0030;

} // namespace

int main() {
    Endpoint a{}, c{}, d{}, b{};
    const int fd_a = MakeSocket(&a);
    const int fd_c = MakeSocket(&c);
    const int fd_d = MakeSocket(&d);
    const int fd_b = MakeSocket(&b);
    if (fd_a < 0 || fd_c < 0 || fd_d < 0 || fd_b < 0) {
        std::printf("FAIL could not open loopback sockets\n");
        return 1;
    }
    // A's server-reported endpoint (what the game is told); not the socket's real source port.
    const Endpoint advertised{a.addr, htons(40001)};

    // C's view: A and B are established; the endpoint it knows for A is the real UDP source it
    // receives from. Only the source member's id is authenticated on the relay leg.
    const MemberEntry members_c[] = {
        {kA, a.addr, a.port, true},
        {kC, c.addr, c.port, true},
        {kB, b.addr, b.port, true},
    };
    // B's view: it cannot reach A, but it has C and D, and it knows A's advertised endpoint.
    const MemberEntry members_b[] = {
        {kA, advertised.addr, advertised.port, false},
        {kC, c.addr, c.port, true},
        {kD, d.addr, d.port, true},
        {kB, b.addr, b.port, true},
    };
    const GrantEntry relay_grant[] = {{kA, kB, kC}};
    Snapshot at_c{};
    at_c.self_member = kC;
    at_c.members = members_c;
    at_c.member_count = 3;
    at_c.grants = relay_grant;
    at_c.grant_count = 1;
    Snapshot at_b{};
    at_b.self_member = kB;
    at_b.members = members_b;
    at_b.member_count = 4;
    at_b.grants = relay_grant;
    at_b.grant_count = 1;

    // ---- A -> C -> B -------------------------------------------------------------------
    constexpr int kFrames = 10;
    int delivered = 0;
    bool payload_intact = true;
    bool endpoint_stable = true;
    for (int i = 0; i < kFrames; ++i) {
        Header header{};
        header.src_member = kA;
        header.dst_member = kB;
        header.relay_member = kC;
        header.src_addr_nbo = advertised.addr;
        header.src_port_nbo = advertised.port;
        header.src_vport = 0x1234;
        std::uint32_t payload = 0xB0000000u | static_cast<std::uint32_t>(i);
        const auto frame = Wrap(header, kGameVPort, &payload, sizeof(payload));
        Send(fd_a, c, frame);

        std::vector<std::uint8_t> wire;
        Endpoint from{};
        Parsed parsed{};
        if (Receive(fd_c, &wire, &from) <= 0 || !Parse(wire.data(), wire.size(), &parsed) ||
            from.addr != a.addr || from.port != a.port) {
            std::printf("FAIL C did not receive A's frame\n");
            ++failures;
            break;
        }
        const auto route_c = DecideRoute(at_c, parsed.header, parsed.dest_vport,
                                          parsed.header.src_vport, from.addr, from.port, true);
        Check(route_c == Route::kForward, "loopback: C forwards A's frame");
        if (route_c != Route::kForward) {
            break;
        }
        Send(fd_c, b, wire);

        if (Receive(fd_b, &wire, &from) <= 0 || !Parse(wire.data(), wire.size(), &parsed)) {
            std::printf("FAIL B did not receive the relayed frame\n");
            ++failures;
            break;
        }
        Check(from.addr == c.addr && from.port == c.port, "loopback: B received it from C");
        const auto route_b = DecideRoute(at_b, parsed.header, parsed.dest_vport,
                                          parsed.header.src_vport, from.addr, from.port, false);
        Check(route_b == Route::kDeliver, "loopback: B delivers the relayed frame");
        if (route_b != Route::kDeliver) {
            break;
        }
        std::uint32_t seen = 0;
        std::memcpy(&seen, parsed.payload + kFrameBody, sizeof(seen));
        payload_intact = payload_intact && seen == payload && parsed.dest_vport == kGameVPort;
        endpoint_stable = endpoint_stable && parsed.header.src_addr_nbo == advertised.addr &&
                          parsed.header.src_port_nbo == advertised.port &&
                          parsed.header.src_vport == 0x1234;
        ++delivered;
    }
    Check(delivered == kFrames, "loopback: every A->C->B frame arrived");
    Check(payload_intact, "loopback: payload and destination vport unchanged");
    Check(endpoint_stable, "loopback: game sees A's advertised endpoint and vport");

    // ---- forged control destination ---------------------------------------------------
    {
        Header header{};
        header.src_member = kA;
        header.dst_member = kB;
        header.relay_member = kC;
        header.src_addr_nbo = advertised.addr;
        header.src_port_nbo = advertised.port;
        const auto frame = Wrap(header, 0xFFFF, nullptr, 0); // signaling vport
        Send(fd_a, c, frame);
        std::vector<std::uint8_t> wire;
        Endpoint from{};
        Parsed parsed{};
        const bool got = Receive(fd_c, &wire, &from) > 0 &&
                         Parse(wire.data(), wire.size(), &parsed);
        Check(got, "loopback: C received the control-vport frame");
        if (got) {
            Check(DecideRoute(at_c, parsed.header, parsed.dest_vport, parsed.header.src_vport,
                              from.addr, from.port, true) == Route::kDrop,
                  "loopback: C drops a relay frame aimed at the signaling vport");
        }
    }

    // ---- symmetric NAT: header endpoint differs from the learned endpoint ------------
    {
        Header header{};
        header.src_member = kA;
        header.dst_member = kB;
        header.relay_member = kC;
        header.src_addr_nbo = advertised.addr; // A's advertised endpoint
        header.src_port_nbo = advertised.port;
        header.src_vport = 0x1234;
        const auto frame = Wrap(header, kGameVPort, nullptr, 0);
        Send(fd_c, b, frame);
        std::vector<std::uint8_t> wire;
        Endpoint from{};
        Parsed parsed{};
        const bool got = Receive(fd_b, &wire, &from) > 0 &&
                         Parse(wire.data(), wire.size(), &parsed);
        Check(got, "loopback: B received the symmetrically-mapped frame");
        if (got) {
            Check(DecideRoute(at_b, parsed.header, parsed.dest_vport, parsed.header.src_vport,
                              from.addr, from.port, false) == Route::kDeliver,
                  "loopback: delivery works when header and learned endpoints differ");
            Delivery delivery{};
            Check(PlanDelivery(at_b, parsed.header, parsed.dest_vport, wire.data(), wire.size(),
                               &delivery) &&
                      delivery.src_addr_nbo == advertised.addr &&
                      delivery.src_port_nbo == advertised.port,
                  "loopback: delivery presents the snapshot endpoint");
        }
    }

    // ---- wrong relay ------------------------------------------------------------------
    {
        Header header{};
        header.src_member = kA;
        header.dst_member = kB;
        header.relay_member = kA; // A names itself
        header.src_addr_nbo = advertised.addr;
        header.src_port_nbo = advertised.port;
        const auto frame = Wrap(header, kGameVPort, nullptr, 0);
        Send(fd_d, b, frame); // arrives from D, not the granted C
        std::vector<std::uint8_t> wire;
        Endpoint from{};
        Parsed parsed{};
        const bool got = Receive(fd_b, &wire, &from) > 0 &&
                         Parse(wire.data(), wire.size(), &parsed);
        Check(got, "loopback: B received the wrong-relay frame");
        if (got) {
            Check(DecideRoute(at_b, parsed.header, parsed.dest_vport, parsed.header.src_vport,
                              from.addr, from.port, false) == Route::kDrop,
                  "loopback: B drops a frame from a member that is not the granted relay");
        }
    }

    // ---- non-member -------------------------------------------------------------------
    {
        Header header{};
        header.src_member = 99;
        header.dst_member = kB;
        header.relay_member = kC;
        header.src_addr_nbo = advertised.addr;
        header.src_port_nbo = advertised.port;
        const auto frame = Wrap(header, kGameVPort, nullptr, 0);
        Send(fd_c, b, frame);
        std::vector<std::uint8_t> wire;
        Endpoint from{};
        Parsed parsed{};
        const bool got = Receive(fd_b, &wire, &from) > 0 &&
                         Parse(wire.data(), wire.size(), &parsed);
        Check(got, "loopback: B received the non-member frame");
        if (got) {
            Check(DecideRoute(at_b, parsed.header, parsed.dest_vport, parsed.header.src_vport,
                              from.addr, from.port, false) == Route::kDrop,
                  "loopback: B drops a frame whose source member is not in the room");
        }
    }

    // ---- the transport core over the same sockets -------------------------------------
    // This is the code ConfigureRelay/ClearRelay/PrepareSend/HandleRelayFrame run: the relay
    // node forwards to the address the core returns, and the destination node turns the same
    // datagram into the Delivery PlanDelivery produces (what DeliverLocal receives).
    {
        P2PRelayTransport::Core core_c;
        Check(core_c.Configure(kC, 11, core_c.Epoch(), members_c, 3, nullptr, 0, relay_grant, 1),
              "loopback: relay core configures");
        Header h{};
        h.src_member = kA;
        h.dst_member = kB;
        h.relay_member = kC;
        h.src_addr_nbo = advertised.addr;
        h.src_port_nbo = advertised.port;
        h.src_vport = 0x1234;
        std::uint32_t payload = 0xC0FFEE;
        Send(fd_a, c, Wrap(h, kGameVPort, &payload, sizeof(payload)));
        std::vector<std::uint8_t> wire;
        Endpoint from{};
        Parsed parsed{};
        Check(Receive(fd_c, &wire, &from) > 0, "loopback: C received A's frame");
        Check(Parse(wire.data(), wire.size(), &parsed), "loopback: frame parses");
        const auto r = core_c.Handle(parsed.header, parsed.dest_vport, wire.data(), wire.size(),
                                     from.addr, from.port, 1000);
        Check(r.kind == P2PRelayTransport::Result::Kind::kForward,
              "loopback: relay core forwards");
        Check(r.addr_nbo == b.addr && r.port_nbo == b.port,
              "loopback: forward target is the destination member");
        const Endpoint target{r.addr_nbo, r.port_nbo};
        Send(fd_c, target, wire);

        P2PRelayTransport::Core core_b;
        Check(core_b.Configure(kB, 11, core_b.Epoch(), members_b, 4, nullptr, 0, relay_grant, 1),
              "loopback: destination core configures");
        Check(Receive(fd_b, &wire, &from) > 0 && Parse(wire.data(), wire.size(), &parsed),
              "loopback: B received the forwarded frame");
        const auto dr = core_b.Handle(parsed.header, parsed.dest_vport, wire.data(), wire.size(),
                                      from.addr, from.port, 1100);
        Check(dr.kind == P2PRelayTransport::Result::Kind::kDeliver,
              "loopback: destination core delivers");
        Check(dr.delivery.src_addr_nbo == advertised.addr &&
                  dr.delivery.src_port_nbo == advertised.port &&
                  dr.delivery.dest_vport == kGameVPort,
              "loopback: delivery plan names A and the game vport");
        std::uint32_t seen = 0;
        std::memcpy(&seen, dr.delivery.payload + kFrameBody, sizeof(seen));
        Check(seen == payload, "loopback: delivered payload is intact");

        // Clear() is what ClearRelay/Start/Stop do; the same datagram is then dropped.
        core_b.Clear();
        const auto after = core_b.Handle(parsed.header, parsed.dest_vport, wire.data(),
                                         wire.size(), from.addr, from.port, 1200);
        Check(after.kind == P2PRelayTransport::Result::Kind::kDrop,
              "loopback: after ClearRelay the frame is dropped");

        // Direct link completes: A's send path prefers it over the still-installed rule (no 30 s
        // black hole). The rule exists before and after; only B's link state changes.
        const MemberEntry blocked_src[] = {
            {kA, a.addr, a.port, false},
            {kC, c.addr, c.port, true},
            {kB, b.addr, b.port, false},
        };
        const MemberEntry direct_src[] = {
            {kA, a.addr, a.port, false},
            {kC, c.addr, c.port, true},
            {kB, b.addr, b.port, true},
        };
        P2PRelayTransport::Core core_a;
        const RuleEntry rule_ab[] = {{kB, kC}};
        Check(core_a.Configure(kA, 11, core_a.Epoch(), blocked_src, 3, rule_ab, 1, nullptr, 0),
              "loopback: source core configures");
        P2PRelayTransport::SendPlan plan{};
        Check(core_a.PrepareSend(b.addr, b.port, 5000, &plan) && plan.relay_member == kC,
              "loopback: the relay rule is used while the pair is blocked");
        Check(core_a.Configure(kA, 11, core_a.Epoch(), direct_src, 3, rule_ab, 1, nullptr, 0),
              "loopback: source core sees the completed link");
        Check(!core_a.PrepareSend(b.addr, b.port, 6000, &plan),
              "loopback: an active direct link bypasses the relay rule");
    }

    // ---- a port-0 destination carried through the host --------------------------------
    // B joined before its first STUN ping, so everyone was published (B_ip, 0) for it. A has an
    // installed rule for B through C and the game addresses B at port 0; C has an authenticated
    // link to B and therefore its real endpoint. The frame must arrive over that link, and B's
    // game must see the same source endpoint as a direct packet.
    {
        // Loopback gives every socket the same address, so the advertised member endpoints use
        // distinct documentation addresses (the real NAT case in which the port is unknown).
        const MemberEntry members_a_zero[] = {
            {kA, 0xCB007103, 40001, false},
            {kC, c.addr, c.port, true},
            {kB, 0xCB007105, 0, false}, // advertised before the first STUN ping
        };
        const RuleEntry rule_zero[] = {{kB, kC}};
        P2PRelayTransport::Core core_a;
        Check(core_a.Configure(kA, 13, core_a.Epoch(), members_a_zero, 3, rule_zero, 1, nullptr,
                               0),
              "loopback: port-0 source core configures");
        P2PRelayTransport::SendPlan plan{};
        Check(core_a.PrepareSend(0xCB007105, 0, 5000, &plan) && plan.relay_member == kC &&
                  plan.dst_member == kB,
              "loopback: a port-0 destination is sent to the relay");

        Header h{};
        h.src_member = kA;
        h.dst_member = kB;
        h.relay_member = kC;
        h.src_addr_nbo = advertised.addr;
        h.src_port_nbo = advertised.port;
        h.src_vport = 0x1234;
        std::uint32_t payload = 0x0BADF00D;
        const auto frame = Wrap(h, kGameVPort, &payload, sizeof(payload));
        const Endpoint relay_target{plan.addr_nbo, plan.port_nbo};
        Check(Send(fd_a, relay_target, frame) > 0, "loopback: A sent the relayed frame to C");

        std::vector<std::uint8_t> wire;
        Endpoint from{};
        Parsed parsed{};
        Check(Receive(fd_c, &wire, &from) > 0 && Parse(wire.data(), wire.size(), &parsed),
              "loopback: C received A's frame for the port-0 destination");
        P2PRelayTransport::Core core_c;
        Check(core_c.Configure(kC, 13, core_c.Epoch(), members_c, 3, nullptr, 0, relay_grant, 1),
              "loopback: relay core configures for the port-0 destination");
        const auto forwarded = core_c.Handle(parsed.header, parsed.dest_vport, wire.data(),
                                             wire.size(), from.addr, from.port, 5001);
        Check(forwarded.kind == P2PRelayTransport::Result::Kind::kForward &&
                  forwarded.addr_nbo == b.addr && forwarded.port_nbo == b.port,
              "loopback: C forwards to the endpoint its link to B proved, not port 0");
        const Endpoint forward_target{forwarded.addr_nbo, forwarded.port_nbo};
        Check(Send(fd_c, forward_target, wire) > 0, "loopback: C forwarded the frame to B");

        P2PRelayTransport::Core core_b;
        Check(core_b.Configure(kB, 13, core_b.Epoch(), members_b, 4, nullptr, 0, relay_grant, 1),
              "loopback: destination core configures");
        Check(Receive(fd_b, &wire, &from) > 0 && Parse(wire.data(), wire.size(), &parsed),
              "loopback: B received the frame relayed for its port-0 advertisement");
        const auto delivered = core_b.Handle(parsed.header, parsed.dest_vport, wire.data(),
                                             wire.size(), from.addr, from.port, 5002);
        Check(delivered.kind == P2PRelayTransport::Result::Kind::kDeliver,
              "loopback: B delivers the relayed frame");
        Check(delivered.delivery.src_addr_nbo == advertised.addr &&
                  delivered.delivery.src_port_nbo == advertised.port,
              "loopback: B's game sees A's stable endpoint, not port 0");
        std::uint32_t seen = 0;
        std::memcpy(&seen, delivered.delivery.payload + kFrameBody, sizeof(seen));
        Check(seen == payload, "loopback: port-0 relayed payload is intact");

        // A day later the server publishes B's port: the same rule still matches. This is the
        // stale-endpoint-replaced-on-rejoin case at the transport level.
        const MemberEntry members_a_known[] = {
            {kA, 0xCB007103, 40001, false},
            {kC, c.addr, c.port, true},
            {kB, 0xCB007105, 40005, false},
        };
        Check(core_a.Configure(kA, 13, core_a.Epoch(), members_a_known, 3, rule_zero, 1, nullptr,
                               0),
              "loopback: known-endpoint source core configures");
        P2PRelayTransport::SendPlan known{};
        Check(core_a.PrepareSend(0xCB007105, 40005, 5003, &known) && known.relay_member == kC,
              "loopback: the rule still matches after the endpoint is published");
    }

    ::close(fd_a);
    ::close(fd_c);
    ::close(fd_d);
    ::close(fd_b);
    if (failures == 0) {
        std::printf("p2p-relay-loopback: OK\n");
    }
    return failures == 0 ? 0 : 1;
}
