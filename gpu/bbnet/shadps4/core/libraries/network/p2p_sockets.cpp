// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <limits>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef __linux__
#include <ifaddrs.h>
#include <sys/eventfd.h>
#endif

// clang-format off
#include "sockets.h"
// clang-format on
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/network/net_upnp.h"
#include "core/emulator_settings.h"
#include "core/libraries/network/net_util.h"
#include "net.h"
#include "net_error.h"
#include "p2p_bind_policy.h"
#include "p2p_internal_channel.h"
#include "p2p_internal_rate_limit.h"
#include "p2p_relay_core.h"
#include "p2p_relay_policy.h"
#include "p2p_rewrite_policy.h"
#include "sanctuary_net_diag.h"

namespace Libraries::Net {

namespace {

constexpr u16 kSignalingVPortNbo = 0xffff;
constexpr u16 kStandardP2PPort = P2PRewritePolicy::kStandardP2PPort;
constexpr size_t kVPortHeaderSize = 4;
constexpr size_t kMaxUdpPayload = 65507;
// Set by matching2: a locally delivered relayed game datagram is live evidence that the origin
// member's endpoint works (review v4-2).
std::atomic<void (*)(u32, u16)> g_relay_delivered_hook{nullptr};
constexpr size_t kMaxP2PPayload = kMaxUdpPayload - kVPortHeaderSize;

// Process-wide budget for all per-game virtual-socket queues; see p2p_queue.h.
P2PByteBudget g_game_socket_bytes{kP2PGameQueueBytes};

#ifdef _WIN32
constexpr net_socket kInvalidSocket = INVALID_SOCKET;
#else
constexpr net_socket kInvalidSocket = -1;
#endif

struct QueuedPacket {
    u32 source_addr{};
    u16 source_port{};
    std::vector<u8> payload;
};

int FailWith(int error) {
    *Libraries::Kernel::__Error() = error;
    return -1;
}

bool IsValidSocket(net_socket socket) {
    return socket != kInvalidSocket;
}

int LastSocketError() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

bool IsRetryableSocketError(int error) {
#ifdef _WIN32
    return error == WSAEWOULDBLOCK || error == WSAEINTR;
#else
    return error == EAGAIN || error == EWOULDBLOCK || error == EINTR;
#endif
}

void CloseSocket(net_socket& socket) {
    if (!IsValidSocket(socket)) {
        return;
    }
#ifdef _WIN32
    ::closesocket(socket);
#else
    ::close(socket);
#endif
    socket = kInvalidSocket;
}

bool SetSocketNonBlocking(net_socket socket) {
#ifdef _WIN32
    u_long enabled = 1;
    return ::ioctlsocket(socket, FIONBIO, &enabled) == 0;
#else
    int enabled = 1;
    return ::ioctl(socket, FIONBIO, &enabled) == 0;
#endif
}

#ifdef _WIN32
bool CreateReadinessPair(net_socket* read_socket, net_socket* signal_socket) {
    *read_socket = kInvalidSocket;
    *signal_socket = kInvalidSocket;

    net_socket reader = CreateSocketEx(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (!IsValidSocket(reader)) {
        return false;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    if (::bind(reader, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0) {
        CloseSocket(reader);
        return false;
    }

    socklen_t address_len = sizeof(address);
    if (::getsockname(reader, reinterpret_cast<sockaddr*>(&address), &address_len) < 0) {
        CloseSocket(reader);
        return false;
    }

    net_socket signaler = CreateSocketEx(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (!IsValidSocket(signaler) ||
        ::connect(signaler, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) < 0 ||
        !SetSocketNonBlocking(reader) || !SetSocketNonBlocking(signaler)) {
        CloseSocket(signaler);
        CloseSocket(reader);
        return false;
    }

    *read_socket = reader;
    *signal_socket = signaler;
    return true;
}
#endif

class P2PTransport {
public:
    static P2PTransport& Instance() {
        static P2PTransport transport;
        return transport;
    }

    ~P2PTransport() {
        Stop();
    }

    bool Start() {
#if !defined(__linux__) && !defined(_WIN32)
        LOG_ERROR(Lib_Net, "P2P transport is currently supported on Linux and Windows");
        return false;
#else
        std::lock_guard lock(start_mutex);
        if (running.load(std::memory_order_acquire)) {
            return true;
        }
        ClearRelay(); // a restarted transport must not inherit a previous session's grants

        host_socket = CreateSocketEx(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (!IsValidSocket(host_socket)) {
            LOG_ERROR(Lib_Net, "P2P transport socket() failed error={}", LastSocketError());
            return false;
        }

#ifdef _WIN32
        int one = 1;
        (void)::setsockopt(host_socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                           reinterpret_cast<const char*>(&one), sizeof(one));
#else
        int one = 1;
        (void)::setsockopt(host_socket, SOL_SOCKET, SO_REUSEADDR,
                           reinterpret_cast<const char*>(&one), sizeof(one));
#endif
        if (!SetSocketNonBlocking(host_socket)) {
            LOG_ERROR(Lib_Net, "P2P transport failed to make socket nonblocking error={}",
                      LastSocketError());
            CloseSocket(host_socket);
            return false;
        }

        u16 requested_port = 0;
        if (const char* env = std::getenv("SHADPS4_P2P_PORT"); env != nullptr && *env != '\0') {
            char* end = nullptr;
            const long parsed = std::strtol(env, &end, 10);
            if (end == env || *end != '\0' || parsed < 1 || parsed > 65535) {
                LOG_ERROR(Lib_Net, "Invalid SHADPS4_P2P_PORT='{}'", env);
                CloseSocket(host_socket);
                return false;
            }
            requested_port = static_cast<u16>(parsed);
        }

        sockaddr_in bind_addr{};
        bind_addr.sin_family = AF_INET;
        bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
        bind_addr.sin_port = htons(requested_port);

        // bbport (multi-instance): one PC running several games needs each P2P transport on its
        // own address/port. The default stays INADDR_ANY (LAN play, one instance per PC). A value
        // that is not a dotted-decimal IPv4 literal is refused: falling back to INADDR_ANY would
        // silently expose an instance meant to be loopback-only.
        if (const char* bind_env = std::getenv("EXMBO_P2P_BIND");
            bind_env != nullptr && *bind_env != '\0') {
            if (!P2PBindPolicy::ValidIPv4(bind_env) ||
                ::inet_pton(AF_INET, bind_env, &bind_addr.sin_addr) != 1) {
                LOG_ERROR(Lib_Net, "Invalid EXMBO_P2P_BIND='{}'", bind_env);
                std::printf("P2P: invalid EXMBO_P2P_BIND='%s' (want a dotted-decimal IPv4 "
                            "address); not binding\n",
                            bind_env);
                std::fflush(stdout);
                CloseSocket(host_socket);
                return false;
            }
            std::printf("P2P: binding to %s (EXMBO_P2P_BIND)\n", bind_env);
            std::fflush(stdout);
        }

        if (::bind(host_socket, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) < 0) {
            LOG_ERROR(Lib_Net, "P2P transport bind(port={}) failed error={}", requested_port,
                      LastSocketError());
            CloseSocket(host_socket);
            return false;
        }

        sockaddr_in actual{};
        socklen_t actual_len = sizeof(actual);
        if (::getsockname(host_socket, reinterpret_cast<sockaddr*>(&actual), &actual_len) < 0) {
            LOG_ERROR(Lib_Net, "P2P transport getsockname() failed error={}", LastSocketError());
            CloseSocket(host_socket);
            return false;
        }

        physical_port = ntohs(actual.sin_port);
        // Do not clear self_addr/self_port or peer_rewrites here: Start() runs on the first send,
        // after the join response has already recorded this client's own endpoint. Entries are
        // keyed to this process and the peer map has a TTL.
        diag_on.store(sanctuary_net_diag_enabled() != 0, std::memory_order_release);
        {
            std::lock_guard lock(diag_mutex);
            diag_peers.clear();
            diag_last_emit = std::chrono::steady_clock::now();
        }
        running.store(true, std::memory_order_release);
        receive_thread = std::thread(&P2PTransport::ReceiveMain, this);

        LOG_INFO(Lib_Net,
                 "P2P transport ready: UDP physical_port={} (set SHADPS4_P2P_PORT to pin it)",
                 physical_port);
        // bbport: open the port on the router (UPnP, EXMBO_UPNP). Discovery runs in the background,
        // so the mapping waits for it (issue #121: the port was never mapped, and summons from
        // behind a NAT without a manual forward could not reach this player).
        if (EmulatorSettings.IsUPnPEnabled()) {
            const u16 port = physical_port;
            if (upnp_thread.joinable()) {
                upnp_thread.join();
            }
            upnp_thread = std::thread([port] {
                auto& upnp = UPnPClient::Instance();
                upnp.Start();
                if (upnp.WaitReady(10000)) {
                    upnp.AddMapping(port);
                }
            });
        }
        return true;
#endif
    }

    void Stop() {
#if defined(__linux__) || defined(_WIN32)
        std::lock_guard lock(start_mutex);
        if (!running.exchange(false, std::memory_order_acq_rel)) {
            return;
        }

        if (receive_thread.joinable()) {
            receive_thread.join();
        }
        if (upnp_thread.joinable()) {
            upnp_thread.join();
        }

        CloseSocket(host_socket);
        if (EmulatorSettings.IsUPnPEnabled() && physical_port != 0) {
            UPnPClient::Instance().RemoveMapping(physical_port);
        }
        physical_port = 0;
        ClearPeerEndpoints();
        ClearRelay();
        diag_on.store(false, std::memory_order_release);
        {
            std::lock_guard lock(internal_mutex);
            internal_queues.Clear();
        }
        {
            std::lock_guard lock(diag_mutex);
            diag_peers.clear();
        }
#endif
    }

    bool IsReady() const {
        return running.load(std::memory_order_acquire);
    }

    u16 PhysicalPort() const {
        return physical_port;
    }

    // The matching2 handshake's one-shot ping_us, keyed by the same UDP endpoint the
    // transport counts. Only stored while diagnostics are on.
    void DiagSetPeerRtt(u32 addr, u16 port, s32 rtt_us);

    // A loopback address, one of this PC's interface addresses, or the address the matching
    // server saw (behind a NAT, the router's).
    static bool IsOwnAddress(u32 addr_nbo) {
        if ((ntohl(addr_nbo) >> 24) == 127) {
            return true;
        }
        if (addr_nbo == Common::Singleton<NetUtil::NetUtilInternal>::Instance()->GetExternalIp()) {
            return true;
        }
        bool own = false;
#ifdef __linux__
        ifaddrs* list = nullptr;
        if (getifaddrs(&list) == 0) {
            for (const ifaddrs* it = list; it != nullptr && !own; it = it->ifa_next) {
                if (it->ifa_addr != nullptr && it->ifa_addr->sa_family == AF_INET) {
                    own = reinterpret_cast<const sockaddr_in*>(it->ifa_addr)->sin_addr.s_addr ==
                          addr_nbo;
                }
            }
            freeifaddrs(list);
        }
#endif
        return own;
    }

    bool RegisterSocket(P2PSocket* socket, u16 requested_vport_nbo, u16* actual_vport_nbo) {
        if (socket == nullptr || actual_vport_nbo == nullptr) {
            return false;
        }

        std::lock_guard lock(registry_mutex);
        if (game_sockets.Size() >= game_sockets.Limit()) {
            LOG_WARNING(Lib_Net, "P2P virtual socket limit {} reached", game_sockets.Limit());
            return false;
        }
        u16 vport = requested_vport_nbo;

        // vport 0 acts as an ephemeral request in this PoC.
        if (vport == 0) {
            for (u32 attempt = 0; attempt < 35000; ++attempt) {
                if (next_ephemeral_vport >= 65535) {
                    next_ephemeral_vport = 30000;
                }
                const u16 candidate_host = next_ephemeral_vport++;
                const u16 candidate_nbo = htons(candidate_host);
                if (candidate_nbo == kSignalingVPortNbo ||
                    candidate_nbo == htons(P2PRelayPolicy::kRelayVPort) ||
                    game_sockets.Contains(candidate_nbo)) {
                    continue;
                }
                vport = candidate_nbo;
                break;
            }
        }

        if (vport == 0 || vport == kSignalingVPortNbo ||
            vport == htons(P2PRelayPolicy::kRelayVPort) || !game_sockets.Insert(vport, socket)) {
            return false;
        }

        *actual_vport_nbo = vport;
        return true;
    }

    void UnregisterSocket(P2PSocket* socket, u16 vport_nbo) {
        std::lock_guard lock(registry_mutex);
        game_sockets.Remove(vport_nbo, socket);
    }

    // The endpoint the server reported for this client's own member. A game that checks its own
    // address (MAXIBOOST ON does this while creating a room) must not send that packet to its
    // carrier-mapped public endpoint: CGNAT does not hairpin it back. Delivering it in process
    // to the game's virtual socket is the local equivalent.
    void SetSelfEndpoint(u32 addr_nbo, u16 port_nbo) {
        self_addr.store(addr_nbo, std::memory_order_relaxed);
        self_port.store(port_nbo, std::memory_order_relaxed);
    }

    // The room members' advertised (and, once learned, observed) endpoints. A send to one of
    // these is a peer even when it collides with our own carrier endpoint: two players behind
    // one CGNAT public address are told apart by port, except when a peer really is at 3658 or
    // at our mapped port. In that collision the known member wins, so we never loop its traffic.
    bool IsKnownPeer(u32 addr_nbo, u16 port_nbo) {
        if (addr_nbo == 0 || port_nbo == 0) {
            return false;
        }
        std::lock_guard lock(known_peer_mutex);
        return known_peers.contains(RewriteKey(addr_nbo, port_nbo));
    }

    void AddKnownPeer(u32 addr_nbo, u16 port_nbo) {
        if (addr_nbo == 0 || port_nbo == 0) {
            return;
        }
        std::lock_guard lock(known_peer_mutex);
        const u64 key = RewriteKey(addr_nbo, port_nbo);
        if (known_peers.size() >= kMaxKnownPeers && !known_peers.contains(key)) {
            return;
        }
        known_peers.insert(key);
    }

    void RemoveKnownPeer(u32 addr_nbo, u16 port_nbo) {
        if (addr_nbo == 0 || port_nbo == 0) {
            return;
        }
        std::lock_guard lock(known_peer_mutex);
        known_peers.erase(RewriteKey(addr_nbo, port_nbo));
    }

    void ClearKnownPeers() {
        std::lock_guard lock(known_peer_mutex);
        known_peers.clear();
    }

    // A peer's UDP source endpoint as actually seen on the wire, keyed by the endpoint the
    // server advertised for it. Symmetric NAT gives the peer a different mapping toward us than
    // toward the server, so replies must use the observed one. Learned only from the first
    // matching2 Offer/Accept for a member in a room, and only when the source IP equals the IP
    // the server advertised (a port-only difference); the handshake itself is unauthenticated,
    // so a same-IP attacker can still race that first packet. Never learned from ordinary game
    // traffic, Check or CheckAck.
    bool LearnPeerEndpoint(u32 signaled_addr_nbo, u16 signaled_port_nbo, u32 observed_addr_nbo,
                           u16 observed_port_nbo) {
        if (!P2PRewritePolicy::MayLearnSignaledEndpoint(signaled_addr_nbo, signaled_port_nbo) ||
            observed_addr_nbo == 0 || observed_port_nbo == 0) {
            return false;
        }
        if (!P2PRewritePolicy::SourceIpMatches(signaled_addr_nbo, observed_addr_nbo)) {
            return false;
        }
        std::lock_guard lock(rewrite_mutex);
        const u64 key = RewriteKey(signaled_addr_nbo, signaled_port_nbo);
        if (signaled_addr_nbo == observed_addr_nbo && signaled_port_nbo == observed_port_nbo) {
            // No redirect is needed; the advertised endpoint is already right.
            peer_rewrites.erase(key);
            return true;
        }
        if (peer_rewrites.find(key) == peer_rewrites.end() &&
            peer_rewrites.size() >= P2PRewritePolicy::kMaxEntries) {
            return false;
        }
        peer_rewrites[key] = {observed_addr_nbo, observed_port_nbo,
                              std::chrono::steady_clock::now()};
        return true;
    }

    // Drop one peer's rewrite when the member leaves the room. A port-0 advertisement (the
    // server had not learned the member's mapping yet) is a valid key too, so its learned
    // redirect is removed with the same call.
    void ClearPeerEndpoint(u32 signaled_addr_nbo, u16 signaled_port_nbo) {
        if (!P2PRewritePolicy::MayLearnSignaledEndpoint(signaled_addr_nbo, signaled_port_nbo)) {
            return;
        }
        u32 observed_addr_nbo = 0;
        u16 observed_port_nbo = 0;
        {
            std::lock_guard lock(rewrite_mutex);
            const u64 key = RewriteKey(signaled_addr_nbo, signaled_port_nbo);
            const auto it = peer_rewrites.find(key);
            if (it != peer_rewrites.end()) {
                observed_addr_nbo = it->second.addr;
                observed_port_nbo = it->second.port;
                peer_rewrites.erase(it);
            }
        }
        RemoveKnownPeer(signaled_addr_nbo, signaled_port_nbo);
        if (observed_addr_nbo != 0) {
            RemoveKnownPeer(observed_addr_nbo, observed_port_nbo);
        }
    }

    // Drop every rewrite on room leave or transport stop. The key has no room identity, so this
    // is the safe whole-context clear.
    void ClearPeerEndpoints() {
        {
            std::lock_guard lock(rewrite_mutex);
            peer_rewrites.clear();
        }
        ClearKnownPeers();
    }

    // Keep a learned endpoint alive while the peer is still sending from it. The matching2
    // handshake can be quiet after the connection is established, but game traffic is not.
    void RefreshObservedEndpoint(u32 addr_nbo, u16 port_nbo) {
        if (addr_nbo == 0 || port_nbo == 0) {
            return;
        }
        std::lock_guard lock(rewrite_mutex);
        const auto now = std::chrono::steady_clock::now();
        for (auto& [key, value] : peer_rewrites) {
            if (value.addr == addr_nbo && value.port == port_nbo) {
                value.seen = now;
            }
        }
    }

    bool ObservedPeerEndpoint(u32 signaled_addr_nbo, u16 signaled_port_nbo, u32* out_addr_nbo,
                              u16* out_port_nbo) {
        std::lock_guard lock(rewrite_mutex);
        const auto it = peer_rewrites.find(RewriteKey(signaled_addr_nbo, signaled_port_nbo));
        if (it == peer_rewrites.end()) {
            return false;
        }
        if (std::chrono::steady_clock::now() - it->second.seen > kPeerRewriteTtl) {
            peer_rewrites.erase(it);
            return false;
        }
        *out_addr_nbo = it->second.addr;
        *out_port_nbo = it->second.port;
        return true;
    }

    int SendFrame(u16 source_vport_nbo, u16 dest_vport_nbo, const void* data, u32 len,
                  u32 dest_addr_nbo, u16 dest_port_nbo) {
#if !defined(__linux__) && !defined(_WIN32)
        return -1;
#else
        if (!Start() || !IsValidSocket(host_socket) || (data == nullptr && len != 0) ||
            len > kMaxP2PPayload) {
            return -1;
        }
        if (dest_addr_nbo == 0) {
            // Not an address at all: there is no member to attribute the send to, so it cannot be
            // relayed either. Never guess a destination.
            DiagSendRefused(0, dest_port_nbo, "zero_address");
            return -1;
        }

        // The matching server publishes a member's UDP endpoint as it knew it when the member
        // joined, so a member whose own STUN ping had not registered yet arrives at port 0. If
        // the member's first Offer/Accept has since taught us its real source endpoint (keyed by
        // the port-0 advertisement), send there. Otherwise the pair is a relay candidate: the
        // relay may have its own authenticated link to that member, and the outbound rule names
        // the member id, not a port. Only when neither exists does the send fail (the game sees
        // EHOSTUNREACH instead of a packet going to port 0).
        if (dest_port_nbo == 0) {
            u32 learned_addr_nbo = 0;
            u16 learned_port_nbo = 0;
            if (ObservedPeerEndpoint(dest_addr_nbo, 0, &learned_addr_nbo, &learned_port_nbo) &&
                learned_port_nbo != 0) {
                if (!learned_port_logged.exchange(true)) {
                    LOG_INFO(Lib_Net,
                             "P2P: sending to a peer's learned endpoint (advertised port 0)");
                }
                dest_addr_nbo = learned_addr_nbo;
                dest_port_nbo = learned_port_nbo;
            } else {
                u16 relay_dst_member = 0;
                u16 relay_member = 0;
                u32 relay_addr_nbo = 0;
                u16 relay_port_nbo = 0;
                if (dest_vport_nbo != kSignalingVPortNbo &&
                    RelayPrepare(dest_addr_nbo, 0, &relay_dst_member, &relay_member,
                                 &relay_addr_nbo, &relay_port_nbo)) {
                    return SendRelayFrame(source_vport_nbo, dest_vport_nbo, data, len,
                                          relay_dst_member, relay_member, relay_addr_nbo,
                                          relay_port_nbo);
                }
                DiagSendRefused(dest_addr_nbo, 0, "zero_endpoint");
                return -1;
            }
        }

        const u32 original_dest_addr_nbo = dest_addr_nbo;
        const u16 original_dest_port_nbo = dest_port_nbo;
        const u32 self_addr_nbo = self_addr.load(std::memory_order_relaxed);
        const u16 self_port_host = ntohs(self_port.load(std::memory_order_relaxed));
        const u16 dest_port_host = ntohs(original_dest_port_nbo);
        const bool known_peer = IsKnownPeer(original_dest_addr_nbo, original_dest_port_nbo);

        // A game checks its own server-advertised endpoint while creating a room. On a carrier
        // NAT that endpoint is the public IP and the mapping toward the server, and it does not
        // necessarily hairpin. Deliver a send to our own advertised IP at either the advertised
        // port or the standard P2P port straight to the virtual socket; no other port is ours,
        // and a known room member is always a peer even at those two ports.
        const auto self_destination = P2PRewritePolicy::ClassifySelfDestination(
            self_addr_nbo, self_port_host, original_dest_addr_nbo, dest_port_host, physical_port,
            known_peer);
        if (self_destination != P2PRewritePolicy::SelfDestination::kNone) {
            const bool standard_port =
                self_destination == P2PRewritePolicy::SelfDestination::kStandardPort;
            std::atomic<bool>& logged =
                standard_port ? self_redirect_logged : self_endpoint_logged;
            if (!logged.exchange(true)) {
                // stdout, so the line also reaches last_run.log.
                std::printf("P2P: self-check to our own %s port %u goes to the local socket\n",
                            standard_port ? "standard" : "advertised",
                            static_cast<unsigned>(dest_port_host));
                std::fflush(stdout);
            }
            DeliverLocal(source_vport_nbo, dest_vport_nbo, self_addr_nbo, original_dest_port_nbo,
                         data, len);
            return static_cast<int>(len);
        }

        // bbport: MAXIBOOST ON checks its own address after creating a room: it sends to the
        // address sceNpMatching2SignalingGetLocalNetInfo gave it at the standard P2P port 3658,
        // about 60 times a second, and waits at "Creating room." until one arrives. The
        // server-reported endpoint above covers the carrier case; this fallback covers a local
        // or externally known address when the server has not reported one yet.
        if (!known_peer && original_dest_port_nbo == htons(kStandardP2PPort) &&
            IsOwnAddress(original_dest_addr_nbo)) {
            if (!self_redirect_logged.exchange(true)) {
                // stdout, so the line also reaches last_run.log.
                std::printf("P2P: self-check to our own address at port %u goes to the local "
                            "socket\n",
                            static_cast<unsigned>(kStandardP2PPort));
                std::fflush(stdout);
            }
            DeliverLocal(source_vport_nbo, dest_vport_nbo, original_dest_addr_nbo,
                         htons(kStandardP2PPort), data, len);
            return static_cast<int>(len);
        }

        // A symmetric NAT maps a peer's traffic toward us differently from its traffic
        // toward the matching server. Once an authenticated handshake has shown us the real
        // source endpoint, send to that instead of the advertised one.
        u32 observed_addr_nbo = 0;
        u16 observed_port_nbo = 0;
        if (ObservedPeerEndpoint(dest_addr_nbo, dest_port_nbo, &observed_addr_nbo,
                                 &observed_port_nbo)) {
            if (!peer_endpoint_logged.exchange(true)) {
                LOG_INFO(Lib_Net, "P2P: replying to a peer's observed endpoint");
            }
            dest_addr_nbo = observed_addr_nbo;
            dest_port_nbo = observed_port_nbo;
        }

        // A pair whose direct handshake has not completed is carried through a room member the
        // destination granted for exactly this pair. Signaling vports are never relayed: the
        // handshake must measure the real path.
        u16 relay_dst_member = 0;
        u16 relay_member = 0;
        u32 relay_addr_nbo = 0;
        u16 relay_port_nbo = 0;
        if (dest_vport_nbo != kSignalingVPortNbo &&
            RelayPrepare(dest_addr_nbo, dest_port_nbo, &relay_dst_member, &relay_member,
                         &relay_addr_nbo, &relay_port_nbo)) {
            return SendRelayFrame(source_vport_nbo, dest_vport_nbo, data, len,
                                  relay_dst_member, relay_member, relay_addr_nbo,
                                  relay_port_nbo);
        }

        std::vector<u8> framed(kVPortHeaderSize + len);
        std::memcpy(framed.data(), &source_vport_nbo, sizeof(source_vport_nbo));
        std::memcpy(framed.data() + sizeof(source_vport_nbo), &dest_vport_nbo,
                    sizeof(dest_vport_nbo));
        if (len != 0) {
            std::memcpy(framed.data() + kVPortHeaderSize, data, len);
        }

        sockaddr_in dest{};
        dest.sin_family = AF_INET;
        dest.sin_addr.s_addr = dest_addr_nbo;
        dest.sin_port = dest_port_nbo;

        const auto rc = ::sendto(host_socket, reinterpret_cast<const char*>(framed.data()),
                                 static_cast<int>(framed.size()), 0,
                                 reinterpret_cast<const sockaddr*>(&dest), sizeof(dest));
        if (rc < 0) {
            LOG_DEBUG(Lib_Net, "P2P sendto failed error={} dst={:#x}:{}", LastSocketError(),
                      dest_addr_nbo, ntohs(dest_port_nbo));
            return -1;
        }
        if (static_cast<size_t>(rc) != framed.size()) {
            LOG_WARNING(Lib_Net, "P2P short UDP send: {} of {} bytes", rc, framed.size());
            return -1;
        }
        DiagOnSend(dest.sin_addr.s_addr, dest.sin_port, framed.size());
        // Phase 2 input timing sees only game-vport traffic; signaling is not part of the
        // pad -> generate -> send -> receive -> consume path.
        if (dest_vport_nbo != kSignalingVPortNbo) {
            sanctuary_net_diag_input_net_send(static_cast<uint32_t>(framed.size()));
        }
        return static_cast<int>(len);
#endif
    }

    int SendInternal(const void* data, u32 len, u32 dest_addr_nbo, u16 dest_port_nbo) {
        return SendFrame(kSignalingVPortNbo, kSignalingVPortNbo, data, len, dest_addr_nbo,
                         dest_port_nbo);
    }

    int ReceiveInternal(InternalChannel channel, void* buf, u32 len, u32* from_addr,
                        u16* from_port) {
        std::lock_guard lock(internal_mutex);
        const std::size_t index = static_cast<std::size_t>(channel);
        if (internal_queues.Empty(index)) {
            return -1;
        }

        QueuedPacket packet = std::move(internal_queues.Front(index));
        internal_queues.PopFront(index);

        const u32 copy_len = static_cast<u32>(std::min<size_t>(len, packet.payload.size()));
        if (copy_len != 0 && buf != nullptr) {
            std::memcpy(buf, packet.payload.data(), copy_len);
        }
        if (from_addr != nullptr) {
            *from_addr = packet.source_addr;
        }
        if (from_port != nullptr) {
            *from_port = packet.source_port;
        }
        return static_cast<int>(copy_len);
    }

private:
    P2PTransport() = default;

    // Deliver a self packet to the game's virtual socket without touching the shared UDP
    // socket. The source is the endpoint the game addressed, so the guest sees the reply it
    // expects; no loopback packet exists to be injected or stolen by another local process.
    void DeliverLocal(u16 source_vport_nbo, u16 dest_vport_nbo, u32 source_addr_nbo,
                      u16 source_port_nbo, const void* data, u32 len) {
        const u8 empty = 0;
        const auto* payload = data != nullptr ? static_cast<const u8*>(data) : &empty;
        if (dest_vport_nbo == kSignalingVPortNbo) {
            PushInternal(ClassifyInternalDatagram(payload, len), source_addr_nbo,
                         source_port_nbo, payload, len);
            return;
        }
        std::lock_guard lock(registry_mutex);
        P2PSocket* target = game_sockets.Find(dest_vport_nbo);
        if (target == nullptr) {
            LOG_TRACE(Lib_Net, "P2P self RX no socket for dst_vport={}", ntohs(dest_vport_nbo));
            return;
        }
        if (!target->CanEnqueue(len)) {
            LOG_TRACE(Lib_Net, "P2P self RX dropping {} bytes for full dst_vport={}", len,
                      ntohs(dest_vport_nbo));
            return;
        }
        try {
            P2PDatagram packet{};
            packet.source_addr = source_addr_nbo;
            packet.source_port = source_port_nbo;
            packet.source_vport = source_vport_nbo;
            if (len != 0) {
                packet.payload.assign(payload, payload + len);
            }
            target->EnqueuePacket(std::move(packet));
        } catch (const std::exception& e) {
            LOG_WARNING(Lib_Net, "P2P self RX delivery to dst_vport={} failed: {}",
                        ntohs(dest_vport_nbo), e.what());
        } catch (...) {
            LOG_WARNING(Lib_Net, "P2P self RX delivery to dst_vport={} failed",
                        ntohs(dest_vport_nbo));
        }
    }

    // ---- opt-in diagnostics: per-peer UDP counters (EXMBO_NET_DIAGNOSTICS=1) ------------
    // diag_on is cached at Start(), so the off path is one atomic bool test in
    // SendFrame/ReceiveMain. It is atomic because Stop() runs on another thread.
    struct DiagPeer {
        u32 addr = 0;
        u16 port = 0;
        u64 tx_pkts = 0, tx_bytes = 0, rx_pkts = 0, rx_bytes = 0, gaps = 0;
        u64 emitted_tx_pkts = 0, emitted_tx_bytes = 0, emitted_rx_pkts = 0, emitted_rx_bytes = 0,
            emitted_gaps = 0;
        s32 rtt_us = -1;
        bool have_last = false;
        std::chrono::steady_clock::time_point last_rx{};
        double last_interval_ms = 0.0;
        bool have_interval = false;
        bool have_jitter = false;
        double jitter_ms = 0.0;
        std::chrono::steady_clock::time_point last_activity{};
    };

    struct DiagSample {
        u32 addr = 0;
        u16 port = 0;
        u64 tx_pkts = 0, tx_bytes = 0, rx_pkts = 0, rx_bytes = 0, gaps = 0;
        double jitter_ms = 0.0;
        s32 rtt_us = -1;
        u32 window_ms = 0;
    };

    static u64 DiagKey(u32 addr, u16 port) {
        return (u64(addr) << 16) | u64(port);
    }

    DiagPeer* DiagFindOrAddLocked(u32 addr, u16 port) {
        const u64 key = DiagKey(addr, port);
        auto it = diag_peers.find(key);
        if (it != diag_peers.end()) {
            return &it->second;
        }
        if (diag_peers.size() >= 64) {
            return nullptr;
        }
        it = diag_peers.emplace(key, DiagPeer{}).first;
        it->second.addr = addr;
        it->second.port = port;
        return &it->second;
    }

    void DiagOnSend(u32 addr, u16 port, size_t bytes) {
        if (!diag_on.load(std::memory_order_relaxed)) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard lock(diag_mutex);
        if (DiagPeer* p = DiagFindOrAddLocked(addr, port)) {
            ++p->tx_pkts;
            p->tx_bytes += bytes;
            p->last_activity = now;
        }
    }

    void DiagOnRecv(u32 addr, u16 port, size_t bytes) {
        if (!diag_on.load(std::memory_order_relaxed)) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard lock(diag_mutex);
        DiagPeer* p = DiagFindOrAddLocked(addr, port);
        if (!p) {
            return;
        }
        ++p->rx_pkts;
        p->rx_bytes += bytes;
        if (p->have_last) {
            const double dt = std::chrono::duration<double, std::milli>(now - p->last_rx).count();
            if (dt > 100.0) {
                ++p->gaps;
            }
            if (p->have_interval) {
                const double variation = std::fabs(dt - p->last_interval_ms);
                p->jitter_ms = p->have_jitter ? p->jitter_ms * 0.875 + variation * 0.125
                                               : variation;
                p->have_jitter = true;
            }
            p->last_interval_ms = dt;
            p->have_interval = true;
        }
        p->last_rx = now;
        p->last_activity = now;
        p->have_last = true;
    }

    void DiagEmit(const std::chrono::steady_clock::time_point& now) {
        if (!diag_on.load(std::memory_order_relaxed)) {
            return;
        }
        std::vector<DiagSample> samples;
        {
            std::lock_guard lock(diag_mutex);
            if (diag_last_emit.time_since_epoch().count() != 0 &&
                now - diag_last_emit < std::chrono::seconds(1)) {
                return;
            }
            u32 window_ms = 1000;
            if (diag_last_emit.time_since_epoch().count() != 0) {
                const auto delta = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - diag_last_emit);
                if (delta.count() > 0) {
                    window_ms = u32(std::min<long long>(delta.count(), 60000));
                }
            }
            for (auto it = diag_peers.begin(); it != diag_peers.end();) {
                DiagPeer& p = it->second;
                const u64 dtx = p.tx_pkts - p.emitted_tx_pkts;
                const u64 dtxb = p.tx_bytes - p.emitted_tx_bytes;
                const u64 drx = p.rx_pkts - p.emitted_rx_pkts;
                const u64 drxb = p.rx_bytes - p.emitted_rx_bytes;
                const u64 dgaps = p.gaps - p.emitted_gaps;
                p.emitted_tx_pkts = p.tx_pkts;
                p.emitted_tx_bytes = p.tx_bytes;
                p.emitted_rx_pkts = p.rx_pkts;
                p.emitted_rx_bytes = p.rx_bytes;
                p.emitted_gaps = p.gaps;
                const bool idle = dtx == 0 && dtxb == 0 && drx == 0 && drxb == 0 && dgaps == 0;
                // A peer with no traffic for 10 s is gone. Without this, a stale rtt_us
                // would keep a zero-traffic record in the file forever.
                if (idle && now - p.last_activity > std::chrono::seconds(10)) {
                    it = diag_peers.erase(it);
                    continue;
                }
                if (idle && p.rtt_us < 0) {
                    ++it;
                    continue;
                }
                samples.push_back(DiagSample{p.addr, p.port, dtx, dtxb, drx, drxb, dgaps,
                                             p.jitter_ms, p.rtt_us, window_ms});
                ++it;
            }
            diag_last_emit = now;
        }
        for (const auto& s : samples) {
            sanctuary_net_diag_peer_sample(s.addr, s.port, s.tx_pkts, s.tx_bytes, s.rx_pkts,
                                           s.rx_bytes, s.jitter_ms, s.gaps, s.rtt_us,
                                           s.window_ms);
        }
    }

    // The internal plane is reachable by any sender; cap each source's rate before the payload is
    // classified and copied. Over-rate datagrams are dropped and counted (numbers only).
    bool AdmitInternalDatagram(u32 from_addr, u16 from_port) {
        const u64 now_us = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
        if (internal_rate_limit.Allow(from_addr, from_port, now_us)) {
            return true;
        }
        ++internal_cap_dropped;
        if (internal_cap_last_report_us != 0 &&
            now_us - internal_cap_last_report_us < 1'000'000) {
            return false;
        }
        internal_cap_last_report_us = now_us;
        const u32 dropped = internal_cap_dropped;
        internal_cap_dropped = 0;
        LOG_DEBUG(Lib_Net,
                  "P2P internal plane: dropped {} datagrams over the per-source cap (last source "
                  "{:#x}:{})",
                  dropped, from_addr, ntohs(from_port));
        if (diag_on.load(std::memory_order_relaxed)) {
            const std::string fields = "\"count\":" + std::to_string(dropped);
            sanctuary_net_diag_event("p2p", "internal_source_capped", fields.c_str());
        }
        return false;
    }

    void PushInternal(InternalChannel channel, u32 from_addr, u16 from_port, const u8* payload,
                      size_t size) {
        // Every datagram is already bounded by the 64 KiB receive buffer, but check before
        // assigning so a future caller cannot make the vector copy attacker-sized.
        if (size > kMaxP2PPayload) {
            LOG_DEBUG(Lib_Net, "P2P dropping oversized internal frame size={}", size);
            return;
        }

        const std::size_t index = static_cast<std::size_t>(channel);
        std::lock_guard lock(internal_mutex);
        // F4: decide before copying. Under the same lock Push() uses, WouldAccept simulates the
        // same-channel eviction, so a flooding channel still keeps its newest packets.
        if (!internal_queues.WouldAccept(index, size)) {
            internal_queues.RecordReject(index, size);
            LOG_DEBUG(Lib_Net,
                      "P2P internal queue {} full: dropped {}B before copy (queued={}/{}B)",
                      index, size, internal_queues.TotalPackets(), internal_queues.TotalBytes());
            return;
        }

        QueuedPacket packet{};
        packet.source_addr = from_addr;
        packet.source_port = from_port;
        packet.payload.assign(payload, payload + size);

        const P2PQueueStats before = internal_queues.Stats();
        internal_queues.Push(index, std::move(packet), size);
        const P2PQueueStats& after = internal_queues.Stats();
        if (after.evicted_packets != before.evicted_packets ||
            after.rejected_packets != before.rejected_packets) {
            LOG_DEBUG(Lib_Net,
                      "P2P internal queue {} bounded: accepted={} evicted={}/{}B rejected={}/{}B "
                      "oversize={} queued={}/{}B",
                      index, after.accepted, after.evicted_packets, after.evicted_bytes,
                      after.rejected_packets, after.rejected_bytes, after.rejected_oversize,
                      internal_queues.TotalPackets(), internal_queues.TotalBytes());
        }
    }

    void ReceiveMain() {
#if defined(__linux__) || defined(_WIN32)
        std::vector<u8> buffer(65536);
        while (running.load(std::memory_order_acquire)) {
            DiagEmit(std::chrono::steady_clock::now());
            ReportInternalPlanePeak(std::chrono::steady_clock::now());
            sockaddr_in from{};
            socklen_t from_len = sizeof(from);
#ifdef _WIN32
            constexpr int receive_flags = 0;
#else
            constexpr int receive_flags = MSG_DONTWAIT;
#endif
            const auto rc = ::recvfrom(host_socket, reinterpret_cast<char*>(buffer.data()),
                                       static_cast<int>(buffer.size()), receive_flags,
                                       reinterpret_cast<sockaddr*>(&from), &from_len);

            if (rc < 0) {
                const int error = LastSocketError();
                if (IsRetryableSocketError(error)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    continue;
                }
                LOG_WARNING(Lib_Net, "P2P recvfrom failed error={}", error);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }

            if (rc < static_cast<decltype(rc)>(kVPortHeaderSize)) {
                LOG_DEBUG(Lib_Net, "P2P dropping too-short UDP frame size={}", rc);
                continue;
            }

            DiagOnRecv(from.sin_addr.s_addr, from.sin_port, static_cast<size_t>(rc));
            RefreshObservedEndpoint(from.sin_addr.s_addr, from.sin_port);

            u16 source_vport_nbo = 0;
            u16 dest_vport_nbo = 0;
            std::memcpy(&source_vport_nbo, buffer.data(), sizeof(source_vport_nbo));
            std::memcpy(&dest_vport_nbo, buffer.data() + sizeof(source_vport_nbo),
                        sizeof(dest_vport_nbo));

            if (source_vport_nbo == P2PRelayPolicy::kRelayVPort) {
                HandleRelayFrame(buffer.data(), static_cast<size_t>(rc), from.sin_addr.s_addr,
                                 from.sin_port);
                continue;
            }

            if (dest_vport_nbo != kSignalingVPortNbo) {
                sanctuary_net_diag_input_net_recv(static_cast<uint32_t>(rc));
            }

            const u8* payload = buffer.data() + kVPortHeaderSize;
            const size_t payload_size = static_cast<size_t>(rc) - kVPortHeaderSize;

            if (dest_vport_nbo == kSignalingVPortNbo) {
                // Per-source cap first: a stranger must not be able to evict the queues' real
                // signaling/matching2 control by flooding the shared internal plane.
                if (!AdmitInternalDatagram(from.sin_addr.s_addr, from.sin_port)) {
                    continue;
                }
                PushInternal(ClassifyInternalDatagram(payload, payload_size), from.sin_addr.s_addr,
                             from.sin_port, payload, payload_size);
                continue;
            }

            std::lock_guard lock(registry_mutex);
            P2PSocket* target = game_sockets.Find(dest_vport_nbo);
            if (target == nullptr) {
                LOG_TRACE(Lib_Net, "P2P RX no socket for dst_vport={}", ntohs(dest_vport_nbo));
                continue;
            }

            // F4: skip the payload copy when this socket and the aggregate budget are already
            // full. EnqueuePacket repeats the check authoritatively; this only avoids transient
            // allocations under a high-rate sender.
            if (!target->CanEnqueue(payload_size)) {
                LOG_TRACE(Lib_Net, "P2P RX dropping {} bytes for full dst_vport={}", payload_size,
                          ntohs(dest_vport_nbo));
                continue;
            }

            try {
                P2PDatagram packet{};
                packet.source_addr = from.sin_addr.s_addr;
                packet.source_port = from.sin_port;
                packet.source_vport = source_vport_nbo;
                packet.payload.assign(payload, payload + payload_size);
                target->EnqueuePacket(std::move(packet));
            } catch (const std::exception& e) {
                // A per-socket allocation failure drops this datagram, not the receive thread.
                LOG_WARNING(Lib_Net, "P2P RX delivery to dst_vport={} failed: {}",
                            ntohs(dest_vport_nbo), e.what());
            } catch (...) {
                LOG_WARNING(Lib_Net, "P2P RX delivery to dst_vport={} failed",
                            ntohs(dest_vport_nbo));
            }
        }
#endif
    }

    mutable std::mutex start_mutex;
    std::atomic<bool> running{false};
    std::thread receive_thread;
    std::thread upnp_thread;

    net_socket host_socket{kInvalidSocket};
    u16 physical_port{0};
    std::atomic<bool> self_redirect_logged{false};
    std::atomic<bool> self_endpoint_logged{false};
    std::atomic<bool> peer_endpoint_logged{false};
    std::atomic<bool> learned_port_logged{false};
    std::atomic<bool> relay_send_logged{false};
    std::atomic<bool> relay_deliver_logged{false};
    std::atomic<bool> relay_forward_logged{false};
    std::atomic<s64> last_send_refused_ms{0};
    std::atomic<u32> self_addr{0};
    std::atomic<u16> self_port{0};

    struct PeerRewrite {
        u32 addr = 0;
        u16 port = 0;
        std::chrono::steady_clock::time_point seen{};
    };
    static constexpr auto kPeerRewriteTtl = std::chrono::minutes(5);
    static constexpr std::size_t kMaxKnownPeers = 256;
    static u64 RewriteKey(u32 addr_nbo, u16 port_nbo) {
        return (static_cast<u64>(addr_nbo) << 16) | static_cast<u64>(port_nbo);
    }
    std::mutex rewrite_mutex;
    std::unordered_map<u64, PeerRewrite> peer_rewrites;
    std::mutex known_peer_mutex;
    std::unordered_set<u64> known_peers;

    // One-hop relay state machine (p2p_relay_core.h): snapshot, transport-scoped epoch and the
    // receive decision. The mutex is owned here; the core performs no I/O.
    std::mutex relay_mutex;
    P2PRelayTransport::Core relay_core;

    // Per-source receive cap for the internal plane (vport 0xFFFF). The plane is reachable by any
    // sender, so one source must not be able to evict the legitimate signaling/matching2 control
    // packets from the bounded queues. Called only from the receive thread.
    P2PInternalSourceRateLimit internal_rate_limit;
    u32 internal_cap_dropped{0};
    u64 internal_cap_last_report_us{0};
    std::chrono::steady_clock::time_point internal_peak_last_report{};

public:
    bool ConfigureRelay(u16 self_member, u64 room_id, u64 epoch,
                        const P2PRelayMember* members, u32 member_count,
                        const P2PRelayRule* rules, u32 rule_count, const P2PRelayGrant* grants,
                        u32 grant_count) {
        std::lock_guard lock(relay_mutex);
        if (member_count > 32 || rule_count > 32 || grant_count > 64) {
            return false;
        }
        return relay_core.Configure(self_member, room_id, epoch, members, member_count, rules,
                                    rule_count, grants, grant_count);
    }

    void ClearRelay() {
        std::lock_guard lock(relay_mutex);
        relay_core.Clear();
    }

    void BumpRelayEpoch() {
        std::lock_guard lock(relay_mutex);
        relay_core.BumpEpoch();
    }

    u64 RelayEpoch() {
        std::lock_guard lock(relay_mutex);
        return relay_core.Epoch();
    }

    bool TakeRelayDeliveryEvent(u16* member, u16* relay_member) {
        std::lock_guard lock(relay_mutex);
        if (relay_core.TakeDeliveryEvent(member, relay_member)) {
            return true;
        }
        return false;
    }

    bool TakeRelaySendEvent(u16* dst_member, u16* relay_member) {
        std::lock_guard lock(relay_mutex);
        return relay_core.TakeSendEvent(dst_member, relay_member);
    }

private:
    // Wrap one game datagram for the relay and send it. The header names the *member* ids; the
    // endpoint in the header is this client's own best-known endpoint and is only informational
    // (the destination never trusts it). Used both for a normal rule match and for a destination
    // whose advertised endpoint is port 0.
    int SendRelayFrame(u16 source_vport_nbo, u16 dest_vport_nbo, const void* data, u32 len,
                       u16 dst_member, u16 relay_member, u32 relay_addr_nbo,
                       u16 relay_port_nbo) {
        P2PRelayPolicy::Header header{};
        const u16 self_member = RelaySelfMember();
        RelaySelfEndpoint(&header.src_addr_nbo, &header.src_port_nbo);
        header.src_member = self_member;
        header.dst_member = dst_member;
        header.relay_member = relay_member;
        header.src_vport = source_vport_nbo;
        std::vector<u8> out(kVPortHeaderSize + sizeof(header) + len);
        const u16 relay_vport = P2PRelayPolicy::kRelayVPort;
        std::memcpy(out.data(), &relay_vport, sizeof(relay_vport));
        std::memcpy(out.data() + sizeof(relay_vport), &dest_vport_nbo, sizeof(dest_vport_nbo));
        std::memcpy(out.data() + kVPortHeaderSize, &header, sizeof(header));
        if (len != 0) {
            std::memcpy(out.data() + kVPortHeaderSize + sizeof(header), data, len);
        }
        sockaddr_in relay_dest{};
        relay_dest.sin_family = AF_INET;
        relay_dest.sin_addr.s_addr = relay_addr_nbo;
        relay_dest.sin_port = relay_port_nbo;
        const auto relay_rc =
            ::sendto(host_socket, reinterpret_cast<const char*>(out.data()),
                     static_cast<int>(out.size()), 0,
                     reinterpret_cast<const sockaddr*>(&relay_dest), sizeof(relay_dest));
        if (relay_rc < 0) {
            LOG_DEBUG(Lib_Net, "P2P relay sendto failed error={} member={} relay={}",
                      LastSocketError(), dst_member, relay_member);
            return -1;
        }
        {
            std::lock_guard lock(relay_mutex);
            relay_core.RecordSend(dst_member, relay_member);
        }
        if (!relay_send_logged.exchange(true)) {
            LOG_INFO(Lib_Net,
                     "P2P: relaying game traffic for an unreachable member through a room peer");
        }
        DiagOnSend(relay_dest.sin_addr.s_addr, relay_dest.sin_port, out.size());
        sanctuary_net_diag_input_net_send(static_cast<uint32_t>(out.size()));
        return static_cast<int>(len);
    }

    // At most one `send_refused` line per second: the playtest logged 1201 sys_sendto 65 lines
    // per episode without ever naming why the destination was refused.
    void DiagSendRefused(u32 dest_addr_nbo, u16 dest_port_nbo, const char* reason) {
        if (!sanctuary_net_diag_enabled()) {
            return;
        }
        const s64 now = RelayNowMs();
        s64 last = last_send_refused_ms.load(std::memory_order_relaxed);
        if (last != 0 && now - last < 1000) {
            return;
        }
        if (!last_send_refused_ms.compare_exchange_strong(last, now)) {
            return;
        }
        const std::string fields = std::string("\"reason\":\"") + reason + "\"";
        sanctuary_net_diag_peer_event("p2p", "send_refused", dest_addr_nbo, dest_port_nbo,
                                      fields.c_str());
    }

    bool RelayPrepare(u32 dest_addr_nbo, u16 dest_port_nbo, u16* dst_member, u16* relay_member,
                      u32* relay_addr_nbo, u16* relay_port_nbo) {
        std::lock_guard lock(relay_mutex);
        P2PRelayTransport::SendPlan plan{};
        if (!relay_core.PrepareSend(dest_addr_nbo, dest_port_nbo, RelayNowMs(), &plan)) {
            return false;
        }
        *dst_member = plan.dst_member;
        *relay_member = plan.relay_member;
        *relay_addr_nbo = plan.addr_nbo;
        *relay_port_nbo = plan.port_nbo;
        return true;
    }

    static std::int64_t RelayNowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    void HandleRelayFrame(const u8* frame, size_t size, u32 from_addr_nbo, u16 from_port_nbo) {
        if (size < kVPortHeaderSize + sizeof(P2PRelayPolicy::Header)) {
            return;
        }
        u16 dest_vport_nbo = 0;
        std::memcpy(&dest_vport_nbo, frame + sizeof(u16), sizeof(dest_vport_nbo));
        P2PRelayPolicy::Header header{};
        std::memcpy(&header, frame + kVPortHeaderSize, sizeof(header));

        P2PRelayTransport::Result result{};
        {
            std::lock_guard lock(relay_mutex);
            result = relay_core.Handle(header, dest_vport_nbo, frame, size, from_addr_nbo,
                                        from_port_nbo, RelayNowMs());
        }

        if (result.kind == P2PRelayTransport::Result::Kind::kDeliver) {
            if (!relay_deliver_logged.exchange(true)) {
                LOG_INFO(Lib_Net, "P2P: relayed game traffic delivered locally");
            }
            DeliverLocal(result.delivery.src_vport, result.delivery.dest_vport,
                         result.delivery.src_addr_nbo, result.delivery.src_port_nbo,
                         result.delivery.payload,
                         static_cast<u32>(result.delivery.payload_size));
            // Relayed game traffic from a member is live evidence that its endpoint works.
            if (auto* hook = g_relay_delivered_hook.load(std::memory_order_acquire)) {
                hook(result.delivery.src_addr_nbo, result.delivery.src_port_nbo);
            }
            sanctuary_net_diag_input_net_recv(static_cast<uint32_t>(size));
            return;
        }
        if (result.kind != P2PRelayTransport::Result::Kind::kForward) {
            return;
        }
        sockaddr_in dest{};
        dest.sin_family = AF_INET;
        dest.sin_addr.s_addr = result.addr_nbo;
        dest.sin_port = result.port_nbo;
        const auto rc = ::sendto(host_socket, reinterpret_cast<const char*>(frame),
                                 static_cast<int>(size), 0,
                                 reinterpret_cast<const sockaddr*>(&dest), sizeof(dest));
        if (rc < 0) {
            LOG_DEBUG(Lib_Net, "P2P relay forward failed error={}", LastSocketError());
            return;
        }
        if (!relay_forward_logged.exchange(true)) {
            LOG_INFO(Lib_Net, "P2P: forwarding relayed traffic between two room peers");
        }
        DiagOnSend(dest.sin_addr.s_addr, dest.sin_port, size);
    }

    void RelaySelfEndpoint(u32* addr_nbo, u16* port_nbo) const {
        const u32 addr = self_addr.load(std::memory_order_relaxed);
        const u16 port = self_port.load(std::memory_order_relaxed);
        if (addr != 0 && port != 0) {
            *addr_nbo = addr;
            *port_nbo = port;
            return;
        }
        *addr_nbo = GetP2PAdvertisedAddr();
        *port_nbo = Libraries::Net::sceNetHtons(physical_port);
    }

    u16 RelaySelfMember() {
        std::lock_guard lock(relay_mutex);
        return relay_core.Snapshot().self_member;
    }

    std::mutex registry_mutex;
    P2PVirtualSocketTable<P2PSocket> game_sockets;
    u16 next_ephemeral_vport{30000};

    std::mutex internal_mutex;
    P2PBoundedQueueSet<QueuedPacket, 3> internal_queues{kP2PInternalQueueLimits,
                                                        kP2PInternalAggregateLimits};

    // Diagnostics (off unless EXMBO_NET_DIAGNOSTICS=1 at Start()).
    std::atomic<bool> diag_on{false};
    std::mutex diag_mutex;
    std::unordered_map<u64, DiagPeer> diag_peers;
    std::chrono::steady_clock::time_point diag_last_emit{};
    // F3-C2: the live per-source peak on the internal plane (numbers only). Emitted at most once
    // per second and only when a source was seen, so an idle plane adds no rows.
    void ReportInternalPlanePeak(const std::chrono::steady_clock::time_point& now) {
        if (internal_peak_last_report.time_since_epoch().count() != 0 &&
            now - internal_peak_last_report < std::chrono::seconds(1)) {
            return;
        }
        internal_peak_last_report = now;
        const u32 peak = internal_rate_limit.TakePeak();
        if (peak == 0 || !diag_on.load(std::memory_order_relaxed)) {
            return;
        }
        const std::string fields =
            "\"peak\":" + std::to_string(peak) +
            ",\"sources\":" + std::to_string(internal_rate_limit.TrackedSources());
        sanctuary_net_diag_event("p2p", "internal_source_peak", fields.c_str());
    }
};

void P2PTransport::DiagSetPeerRtt(u32 addr, u16 port, s32 rtt_us) {
    if (!diag_on.load(std::memory_order_relaxed) || addr == 0 || port == 0) {
        return;
    }
    std::lock_guard lock(diag_mutex);
    DiagPeer* p = DiagFindOrAddLocked(addr, port);
    if (p) {
        p->rtt_us = rtt_us;
        p->last_activity = std::chrono::steady_clock::now();
    }
}

int ReadIntegerOption(const void* optval, u32 optlen, int* out) {
    if (optval == nullptr || out == nullptr) {
        return FailWith(ORBIS_NET_EFAULT);
    }
    if (optlen < sizeof(int)) {
        return FailWith(ORBIS_NET_EINVAL);
    }
    std::memcpy(out, optval, sizeof(int));
    return 0;
}

int WriteIntegerOption(void* optval, u32* optlen, int value) {
    if (optval == nullptr || optlen == nullptr) {
        return FailWith(ORBIS_NET_EFAULT);
    }
    if (*optlen < sizeof(int)) {
        return FailWith(ORBIS_NET_EINVAL);
    }
    std::memcpy(optval, &value, sizeof(int));
    *optlen = sizeof(int);
    return 0;
}

} // namespace

P2PSocket::P2PSocket(int domain, int type, int protocol) : Socket(domain, type, protocol) {
#ifdef _WIN32
    if (!CreateReadinessPair(&readiness_fd, &readiness_signal_fd)) {
        LOG_ERROR(Lib_Net, "P2P readiness socket pair failed error={}", LastSocketError());
        valid = false;
    }
#elif defined(__linux__)
    readiness_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (readiness_fd < 0) {
        LOG_ERROR(Lib_Net, "P2P eventfd() failed errno={}", errno);
        valid = false;
    }
#endif
}

P2PSocket::~P2PSocket() {
    Close();
}

int P2PSocket::Close() {
    std::lock_guard lock(m_mutex);
    if (!valid) {
        return 0;
    }

    if (bound) {
        P2PTransport::Instance().UnregisterSocket(this, local_addr.sin_vport);
        bound = false;
    }

    {
        std::lock_guard receive_lock(receive_mutex);
        valid = false;
        const size_t queued = receive_queue.Bytes();
        receive_queue.Clear();
        g_game_socket_bytes.Release(queued);
    }
    connected = false;
    receive_cv.notify_all();

#ifdef _WIN32
    CloseSocket(readiness_signal_fd);
    CloseSocket(readiness_fd);
#elif defined(__linux__)
    if (readiness_fd >= 0) {
        ::close(readiness_fd);
        readiness_fd = -1;
    }
#endif
    return 0;
}

int P2PSocket::SetSocketOptions(int level, int optname, const void* optval, u32 optlen) {
    if (level != ORBIS_NET_SOL_SOCKET) {
        LOG_WARNING(Lib_Net, "P2P setsockopt ignoring non-SOL_SOCKET level={} opt={}", level,
                    optname);
        return 0;
    }

    int value = 0;
    switch (optname) {
    case ORBIS_NET_SO_NBIO:
    case ORBIS_NET_SO_USECRYPTO:
    case ORBIS_NET_SO_USESIGNATURE:
    case ORBIS_NET_SO_REUSEADDR:
    case ORBIS_NET_SO_REUSEPORT:
    case ORBIS_NET_SO_KEEPALIVE:
    case ORBIS_NET_SO_BROADCAST:
    case ORBIS_NET_SO_ONESBCAST:
    case ORBIS_NET_SO_SNDBUF:
    case ORBIS_NET_SO_RCVBUF:
    case ORBIS_NET_SO_PRIORITY:
        if (ReadIntegerOption(optval, optlen, &value) < 0) {
            return -1;
        }
        integer_socket_options[optname] = value;
        if (optname == ORBIS_NET_SO_NBIO) {
            std::lock_guard receive_lock(receive_mutex);
            sockopt_so_nbio = value;
        } else if (optname == ORBIS_NET_SO_USECRYPTO) {
            sockopt_so_usecrypto = value;
        } else if (optname == ORBIS_NET_SO_USESIGNATURE) {
            sockopt_so_usesignature = value;
        }
        return 0;
    default:
        // For the first emulator-to-emulator PoC, remember that an option was requested
        // but do not fail the title merely because the Sony-specific behavior is absent.
        LOG_WARNING(Lib_Net, "P2P setsockopt opt={:#x} accepted as no-op", optname);
        return 0;
    }
}

int P2PSocket::GetSocketOptions(int level, int optname, void* optval, u32* optlen) {
    if (level != ORBIS_NET_SOL_SOCKET) {
        return FailWith(ORBIS_NET_ENOPROTOOPT);
    }

    switch (optname) {
    case ORBIS_NET_SO_NBIO:
        return WriteIntegerOption(optval, optlen, sockopt_so_nbio);
    case ORBIS_NET_SO_USECRYPTO:
        return WriteIntegerOption(optval, optlen, sockopt_so_usecrypto);
    case ORBIS_NET_SO_USESIGNATURE:
        return WriteIntegerOption(optval, optlen, sockopt_so_usesignature);
    case ORBIS_NET_SO_TYPE:
        return WriteIntegerOption(optval, optlen, socket_type);
    case ORBIS_NET_SO_ERROR:
    case ORBIS_NET_SO_ERROR_EX:
        return WriteIntegerOption(optval, optlen, 0);
    default:
        if (const auto it = integer_socket_options.find(optname);
            it != integer_socket_options.end()) {
            return WriteIntegerOption(optval, optlen, it->second);
        }
        return FailWith(ORBIS_NET_ENOPROTOOPT);
    }
}

int P2PSocket::Bind(const OrbisNetSockaddr* addr, u32 addrlen) {
    if (socket_type != ORBIS_NET_SOCK_DGRAM_P2P) {
        return FailWith(ORBIS_NET_EOPNOTSUPP);
    }
    if (addr == nullptr) {
        return FailWith(ORBIS_NET_EFAULT);
    }
    if (addrlen < sizeof(OrbisNetSockaddrIn)) {
        return FailWith(ORBIS_NET_EINVAL);
    }

    const auto* in = reinterpret_cast<const OrbisNetSockaddrIn*>(addr);
    if (in->sin_family != ORBIS_NET_AF_INET) {
        return FailWith(ORBIS_NET_EAFNOSUPPORT);
    }
    if (!EnsureP2PTransport()) {
        return FailWith(ORBIS_NET_ENETDOWN);
    }

    std::lock_guard lock(m_mutex);
    if (!valid) {
        return FailWith(ORBIS_NET_EBADF);
    }
    if (bound) {
        return FailWith(ORBIS_NET_EINVAL);
    }

    u16 actual_vport = 0;
    if (!P2PTransport::Instance().RegisterSocket(this, in->sin_vport, &actual_vport)) {
        return FailWith(ORBIS_NET_EADDRINUSE);
    }

    local_addr = *in;
    local_addr.sin_len = sizeof(OrbisNetSockaddrIn);
    local_addr.sin_family = ORBIS_NET_AF_INET;
    local_addr.sin_port = htons(P2PTransport::Instance().PhysicalPort());
    local_addr.sin_vport = actual_vport;
    bound = true;

    LOG_INFO(Lib_Net, "P2P bind: physical_port={} virtual_port={}",
             P2PTransport::Instance().PhysicalPort(), ntohs(local_addr.sin_vport));
    return 0;
}

int P2PSocket::Listen(int backlog) {
    LOG_WARNING(Lib_Net, "P2P STREAM listen not implemented (backlog={})", backlog);
    return FailWith(ORBIS_NET_EOPNOTSUPP);
}

int P2PSocket::SendMessage(const OrbisNetMsghdr* msg, int flags) {
    if (msg == nullptr || msg->msg_iovlen < 0) {
        return FailWith(ORBIS_NET_EINVAL);
    }

    size_t total = 0;
    for (int i = 0; i < msg->msg_iovlen; ++i) {
        total += static_cast<size_t>(msg->msg_iov[i].iov_len);
        if (total > kMaxP2PPayload || total > std::numeric_limits<u32>::max()) {
            return FailWith(ORBIS_NET_EMSGSIZE);
        }
    }

    std::vector<u8> payload(total);
    size_t offset = 0;
    for (int i = 0; i < msg->msg_iovlen; ++i) {
        const auto len = static_cast<size_t>(msg->msg_iov[i].iov_len);
        if (len != 0) {
            std::memcpy(payload.data() + offset, msg->msg_iov[i].iov_base, len);
        }
        offset += len;
    }

    return SendPacket(payload.data(), static_cast<u32>(payload.size()), flags,
                      reinterpret_cast<const OrbisNetSockaddr*>(msg->msg_name), msg->msg_namelen);
}

int P2PSocket::SendPacket(const void* msg, u32 len, int flags, const OrbisNetSockaddr* to,
                          u32 tolen) {
    if (socket_type != ORBIS_NET_SOCK_DGRAM_P2P) {
        return FailWith(ORBIS_NET_EOPNOTSUPP);
    }
    if (msg == nullptr && len != 0) {
        return FailWith(ORBIS_NET_EFAULT);
    }
    if (len > kMaxP2PPayload) {
        return FailWith(ORBIS_NET_EMSGSIZE);
    }
    if (!EnsureP2PTransport()) {
        return FailWith(ORBIS_NET_ENETDOWN);
    }

    std::lock_guard lock(m_mutex);
    if (!valid) {
        return FailWith(ORBIS_NET_EBADF);
    }

    // UDP permits implicit local binding. Give an unbound guest socket an ephemeral vport.
    if (!bound) {
        u16 actual_vport = 0;
        if (!P2PTransport::Instance().RegisterSocket(this, 0, &actual_vport)) {
            return FailWith(ORBIS_NET_EADDRINUSE);
        }
        local_addr = {};
        local_addr.sin_len = sizeof(local_addr);
        local_addr.sin_family = ORBIS_NET_AF_INET;
        local_addr.sin_port = htons(P2PTransport::Instance().PhysicalPort());
        local_addr.sin_vport = actual_vport;
        bound = true;
    }

    OrbisNetSockaddrIn target{};
    if (to != nullptr) {
        if (tolen < sizeof(OrbisNetSockaddrIn)) {
            return FailWith(ORBIS_NET_EINVAL);
        }
        target = *reinterpret_cast<const OrbisNetSockaddrIn*>(to);
        if (target.sin_family != ORBIS_NET_AF_INET) {
            return FailWith(ORBIS_NET_EAFNOSUPPORT);
        }
    } else {
        if (!connected) {
            return FailWith(ORBIS_NET_ENOTCONN);
        }
        target = peer_addr;
    }

    const int rc = P2PTransport::Instance().SendFrame(local_addr.sin_vport, target.sin_vport, msg,
                                                      len, target.sin_addr, target.sin_port);
    if (rc < 0) {
        return FailWith(ORBIS_NET_EHOSTUNREACH);
    }

    LOG_TRACE(Lib_Net, "P2P TX {} bytes vport {} -> {} dst={:#x}:{}", len,
              ntohs(local_addr.sin_vport), ntohs(target.sin_vport), target.sin_addr,
              ntohs(target.sin_port));
    return rc;
}

int P2PSocket::ReceiveMessage(OrbisNetMsghdr* msg, int flags) {
    if (msg == nullptr || msg->msg_iovlen < 0) {
        return FailWith(ORBIS_NET_EINVAL);
    }

    size_t capacity = 0;
    for (int i = 0; i < msg->msg_iovlen; ++i) {
        capacity += static_cast<size_t>(msg->msg_iov[i].iov_len);
        if (capacity > std::numeric_limits<u32>::max()) {
            return FailWith(ORBIS_NET_EMSGSIZE);
        }
    }

    std::vector<u8> payload(capacity);
    u32 name_len = msg->msg_namelen;
    const int rc = ReceivePacket(payload.data(), static_cast<u32>(payload.size()), flags,
                                 reinterpret_cast<OrbisNetSockaddr*>(msg->msg_name),
                                 msg->msg_name != nullptr ? &name_len : nullptr);
    if (rc < 0) {
        return rc;
    }
    msg->msg_namelen = name_len;
    msg->msg_flags = 0;

    size_t remaining = static_cast<size_t>(rc);
    size_t offset = 0;
    for (int i = 0; i < msg->msg_iovlen && remaining != 0; ++i) {
        const size_t amount =
            std::min<size_t>(remaining, static_cast<size_t>(msg->msg_iov[i].iov_len));
        if (amount != 0) {
            std::memcpy(msg->msg_iov[i].iov_base, payload.data() + offset, amount);
        }
        offset += amount;
        remaining -= amount;
    }
    return rc;
}

int P2PSocket::ReceivePacket(void* buf, u32 len, int flags, OrbisNetSockaddr* from, u32* fromlen) {
    if (buf == nullptr && len != 0) {
        return FailWith(ORBIS_NET_EFAULT);
    }

    std::unique_lock lock(receive_mutex);
    while (receive_queue.Empty() && valid) {
        if (sockopt_so_nbio != 0 || (flags & ORBIS_NET_MSG_DONTWAIT) != 0) {
            return FailWith(ORBIS_NET_EWOULDBLOCK);
        }
        receive_cv.wait(lock);
    }

    if (!valid) {
        return FailWith(ORBIS_NET_EBADF);
    }

    const P2PDatagram& packet = receive_queue.Front();
    const u32 amount = static_cast<u32>(std::min<size_t>(len, packet.payload.size()));
    if (amount != 0) {
        std::memcpy(buf, packet.payload.data(), amount);
    }

    if (from != nullptr && fromlen != nullptr) {
        if (*fromlen < sizeof(OrbisNetSockaddrIn)) {
            return FailWith(ORBIS_NET_EINVAL);
        }
        auto* out = reinterpret_cast<OrbisNetSockaddrIn*>(from);
        *out = {};
        out->sin_len = sizeof(OrbisNetSockaddrIn);
        out->sin_family = ORBIS_NET_AF_INET;
        out->sin_addr = packet.source_addr;
        out->sin_port = packet.source_port;
        out->sin_vport = packet.source_vport;
        *fromlen = sizeof(OrbisNetSockaddrIn);
    }

    const bool peek = (flags & ORBIS_NET_MSG_PEEK) != 0;
    const bool peek_len =
        (flags & ORBIS_NET_MSG_PEEKLEN) == static_cast<int>(ORBIS_NET_MSG_PEEKLEN);
    const int result =
        peek_len ? static_cast<int>(packet.payload.size()) : static_cast<int>(amount);

    if (!peek) {
        const size_t released = receive_queue.Front().payload.size();
        receive_queue.PopFront();
        g_game_socket_bytes.Release(released);
#ifdef _WIN32
        if (receive_queue.Empty() && IsValidSocket(readiness_fd)) {
            char signal = 0;
            (void)::recv(readiness_fd, &signal, sizeof(signal), 0);
        }
#elif defined(__linux__)
        if (receive_queue.Empty() && readiness_fd >= 0) {
            u64 event_count = 0;
            (void)::read(readiness_fd, &event_count, sizeof(event_count));
        }
#endif
    }

    return result;
}

SocketPtr P2PSocket::Accept(OrbisNetSockaddr* addr, u32* addrlen) {
    LOG_WARNING(Lib_Net, "P2P STREAM accept not implemented");
    *Libraries::Kernel::__Error() = ORBIS_NET_EOPNOTSUPP;
    return nullptr;
}

int P2PSocket::Connect(const OrbisNetSockaddr* addr, u32 namelen) {
    if (socket_type != ORBIS_NET_SOCK_DGRAM_P2P) {
        return FailWith(ORBIS_NET_EOPNOTSUPP);
    }
    if (addr == nullptr) {
        return FailWith(ORBIS_NET_EFAULT);
    }
    if (namelen < sizeof(OrbisNetSockaddrIn)) {
        return FailWith(ORBIS_NET_EINVAL);
    }

    const auto* in = reinterpret_cast<const OrbisNetSockaddrIn*>(addr);
    if (in->sin_family != ORBIS_NET_AF_INET) {
        return FailWith(ORBIS_NET_EAFNOSUPPORT);
    }
    if (!EnsureP2PTransport()) {
        return FailWith(ORBIS_NET_ENETDOWN);
    }

    std::lock_guard lock(m_mutex);
    peer_addr = *in;
    connected = true;
    return 0;
}

int P2PSocket::GetSocketAddress(OrbisNetSockaddr* name, u32* namelen) {
    if (name == nullptr || namelen == nullptr) {
        return FailWith(ORBIS_NET_EFAULT);
    }
    if (*namelen < sizeof(OrbisNetSockaddrIn)) {
        return FailWith(ORBIS_NET_EINVAL);
    }

    OrbisNetSockaddrIn out{};
    bool was_bound = false;
    {
        std::lock_guard lock(m_mutex);
        out = local_addr;
        was_bound = bound;
    }
    out.sin_len = sizeof(out);
    out.sin_family = ORBIS_NET_AF_INET;
    if (!was_bound && EnsureP2PTransport()) {
        out.sin_port = htons(GetP2PConfiguredPort());
    }
    std::memcpy(name, &out, sizeof(out));
    *namelen = sizeof(out);
    return 0;
}

int P2PSocket::GetPeerName(OrbisNetSockaddr* addr, u32* namelen) {
    std::lock_guard lock(m_mutex);
    if (!connected) {
        return FailWith(ORBIS_NET_ENOTCONN);
    }
    if (addr == nullptr || namelen == nullptr) {
        return FailWith(ORBIS_NET_EFAULT);
    }
    if (*namelen < sizeof(OrbisNetSockaddrIn)) {
        return FailWith(ORBIS_NET_EINVAL);
    }
    std::memcpy(addr, &peer_addr, sizeof(peer_addr));
    *namelen = sizeof(peer_addr);
    return 0;
}

bool P2PSocket::CanEnqueue(std::size_t bytes) const {
    std::lock_guard lock(receive_mutex);
    if (!valid.load(std::memory_order_acquire)) {
        return false;
    }
    if (bytes > receive_queue.Limits().max_bytes) {
        return false;
    }
    // Push() may evict this socket's oldest packets, so only the rest of the process budget is
    // fixed. This mirrors the reservation in EnqueuePacket without taking it here.
    const std::size_t queued = receive_queue.Bytes();
    const std::size_t used = g_game_socket_bytes.Used();
    const std::size_t other = used >= queued ? used - queued : 0;
    const std::size_t limit = g_game_socket_bytes.Limit();
    return other <= limit && bytes <= limit - other;
}

int P2PSocket::fstat(Libraries::Kernel::OrbisKernelStat* stat) {
    LOG_DEBUG(Lib_Net, "P2P fstat called");
    return 0;
}

void P2PSocket::EnqueuePacket(P2PDatagram packet) {
    std::lock_guard lock(receive_mutex);
    if (!valid) {
        return;
    }

    const bool was_empty = receive_queue.Empty();
    const std::size_t bytes = packet.payload.size();
    LOG_TRACE(Lib_Net, "P2P RX {} bytes vport {} <- {} src={:#x}:{}", bytes,
              ntohs(local_addr.sin_vport), ntohs(packet.source_vport), packet.source_addr,
              ntohs(packet.source_port));
    auto reservation = g_game_socket_bytes.Reserve(bytes);
    if (!reservation.Active()) {
        LOG_DEBUG(Lib_Net,
                  "P2P aggregate game-socket queue full ({} bytes in use, limit {}); dropped {}",
                  g_game_socket_bytes.Used(), g_game_socket_bytes.Limit(), bytes);
        return;
    }
    const std::size_t before_bytes = receive_queue.Bytes();
    const P2PQueueStats before = receive_queue.Stats();
    // If push_back throws, `reservation` releases the pre-charge on unwind.
    const bool pushed = receive_queue.Push(std::move(packet), bytes);
    const std::size_t after_bytes = receive_queue.Bytes();
    if (!pushed) {
        // The queue rejected the packet; the reservation destructor releases the charge.
        LOG_DEBUG(Lib_Net,
                  "P2P virtual socket queue rejected {} bytes (queued {}/{}B, rejected {}/{})",
                  bytes, receive_queue.Size(), receive_queue.Bytes(),
                  receive_queue.Stats().rejected_packets,
                  receive_queue.Stats().rejected_bytes);
        return;
    }
    // We pre-reserved `bytes`. The queue may have evicted its own oldest packets; release the
    // difference so the global budget matches the actual queued bytes, then keep the rest charged.
    const long long delta = static_cast<long long>(after_bytes) -
                            static_cast<long long>(before_bytes) -
                            static_cast<long long>(bytes);
    if (delta < 0) {
        g_game_socket_bytes.Release(static_cast<size_t>(-delta));
    }
    reservation.Commit();
    const P2PQueueStats& stats = receive_queue.Stats();
    if (stats.evicted_packets != before.evicted_packets ||
        stats.rejected_packets != before.rejected_packets) {
        LOG_DEBUG(Lib_Net,
                  "P2P virtual socket queue bounded: accepted={} evicted={}/{}B queued={}/{}B",
                  stats.accepted, stats.evicted_packets, stats.evicted_bytes,
                  receive_queue.Size(), receive_queue.Bytes());
    }

#ifdef _WIN32
    if (was_empty && IsValidSocket(readiness_signal_fd)) {
        constexpr char signal = 1;
        if (::send(readiness_signal_fd, &signal, sizeof(signal), 0) < 0) {
            LOG_WARNING(Lib_Net, "P2P readiness signal failed error={}", LastSocketError());
        }
    }
#elif defined(__linux__)
    if (was_empty && readiness_fd >= 0) {
        const u64 one = 1;
        (void)::write(readiness_fd, &one, sizeof(one));
    }
#endif
    receive_cv.notify_all();
}

u16 GetP2PConfiguredPort() {
    return P2PTransport::Instance().PhysicalPort();
}

void SetP2PSelfEndpoint(u32 addr_nbo, u16 port_nbo) {
    P2PTransport::Instance().SetSelfEndpoint(addr_nbo, port_nbo);
}

void P2PAddKnownPeerEndpoint(u32 addr_nbo, u16 port_nbo) {
    P2PTransport::Instance().AddKnownPeer(addr_nbo, port_nbo);
}

void P2PClearPeerEndpoint(u32 signaled_addr_nbo, u16 signaled_port_nbo) {
    P2PTransport::Instance().ClearPeerEndpoint(signaled_addr_nbo, signaled_port_nbo);
}

void P2PClearPeerEndpoints() {
    P2PTransport::Instance().ClearPeerEndpoints();
}

bool P2PObservedPeerEndpoint(u32 signaled_addr_nbo, u16 signaled_port_nbo, u32* out_addr_nbo,
                             u16* out_port_nbo) {
    return P2PTransport::Instance().ObservedPeerEndpoint(signaled_addr_nbo, signaled_port_nbo,
                                                          out_addr_nbo, out_port_nbo);
}

void P2PLearnPeerEndpoint(u32 signaled_addr_nbo, u16 signaled_port_nbo, u32 observed_addr_nbo,
                          u16 observed_port_nbo) {
    P2PTransport::Instance().LearnPeerEndpoint(signaled_addr_nbo, signaled_port_nbo,
                                               observed_addr_nbo, observed_port_nbo);
}

u32 GetP2PAdvertisedAddr() {
    auto* netinfo = Common::Singleton<NetUtil::NetUtilInternal>::Instance();
    return netinfo->GetExternalIp();
}

bool EnsureP2PTransport() {
    return P2PTransport::Instance().Start();
}

bool P2PTransportIsReady() {
    return P2PTransport::Instance().IsReady();
}

int P2PSignalingSendTo(const void* data, u32 len, u32 dest_addr, u16 dest_port) {
    return P2PTransport::Instance().SendInternal(data, len, dest_addr, dest_port);
}

int P2PSignalingRecvFrom(void* buf, u32 len, u32* from_addr, u16* from_port) {
    return P2PTransport::Instance().ReceiveInternal(InternalChannel::Signaling, buf, len, from_addr,
                                                    from_port);
}

int P2PControlSendTo(const void* data, u32 len, u32 dest_addr, u16 dest_port) {
    return P2PTransport::Instance().SendInternal(data, len, dest_addr, dest_port);
}

int P2PControlRecvFrom(void* buf, u32 len, u32* from_addr, u16* from_port) {
    return P2PTransport::Instance().ReceiveInternal(InternalChannel::Control, buf, len, from_addr,
                                                    from_port);
}

int P2PMatching2SendTo(const void* data, u32 len, u32 dest_addr, u16 dest_port) {
    return P2PTransport::Instance().SendInternal(data, len, dest_addr, dest_port);
}

int P2PMatching2RecvFrom(void* buf, u32 len, u32* from_addr, u16* from_port) {
    return P2PTransport::Instance().ReceiveInternal(InternalChannel::Matching2, buf, len, from_addr,
                                                    from_port);
}

void P2PSetPeerRtt(u32 addr, u16 port, s32 rtt_us) {
    P2PTransport::Instance().DiagSetPeerRtt(addr, port, rtt_us);
}

void P2PSetRelayDeliveredHook(void (*hook)(u32 src_addr_nbo, u16 src_port_nbo)) {
    g_relay_delivered_hook.store(hook, std::memory_order_release);
}

bool P2PRelayConfigure(u16 self_member, u64 room_id, u64 epoch,
                       const P2PRelayMember* members, u32 member_count,
                       const P2PRelayRule* rules, u32 rule_count, const P2PRelayGrant* grants,
                       u32 grant_count) {
    return P2PTransport::Instance().ConfigureRelay(self_member, room_id, epoch, members,
                                                   member_count, rules, rule_count, grants,
                                                   grant_count);
}

void P2PRelayClear() {
    P2PTransport::Instance().ClearRelay();
}

u64 P2PRelayEpoch() {
    return P2PTransport::Instance().RelayEpoch();
}

void P2PRelayBumpEpoch() {
    P2PTransport::Instance().BumpRelayEpoch();
}

bool P2PRelayTakeDeliveryEvent(u16* member, u16* relay_member) {
    return P2PTransport::Instance().TakeRelayDeliveryEvent(member, relay_member);
}

bool P2PRelayTakeSendEvent(u16* dst_member, u16* relay_member) {
    return P2PTransport::Instance().TakeRelaySendEvent(dst_member, relay_member);
}

} // namespace Libraries::Net
