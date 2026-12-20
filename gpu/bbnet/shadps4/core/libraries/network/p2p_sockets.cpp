// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <iterator>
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
#include "p2p_input_window.h"
#include "p2p_internal_channel.h"
#include "bbnet.h"
#include "p2p_connection_class.h"
#include "p2p_input_channel.h"
#include "p2p_input_delivery.h"
#include "p2p_input_table.h"
#include "p2p_input_wait.h"
#include "p2p_input_wire.h"
#include "p2p_internal_rate_limit.h"
#include "p2p_peer_health.h"
#include "p2p_probe.h"
#include "p2p_probe_class.h"
#include "p2p_probe_glue.h"
#include "p2p_probe_wiring.h"
#include "p2p_relay_core.h"
#include "p2p_relay_policy.h"
#include "p2p_rewrite_policy.h"
#include "p2p_split_log.h"
#include "p2p_state_hash_rate.h"
#include "runtime_desync_check.h"
#include "sanctuary_net_diag.h"

namespace Libraries::Net {

namespace {

constexpr u16 kSignalingVPortNbo = 0xffff;
constexpr u16 kStandardP2PPort = P2PRewritePolicy::kStandardP2PPort;
constexpr size_t kVPortHeaderSize = 4;
// Game vports only: [u16 ordinal][u16 flags] follow the vport pair. Signaling keeps the 4-byte
// prefix; the guest never sees either. See p2p_input_channel.h for the state machine.
constexpr size_t kInputHeaderSize = 4;
// The gated input message is one 8-byte key (a few bytes with the guest's channel header); the
// battle mirror is a 0x144-byte windowed packet with its own 20-frame redundancy. Only the gated
// stream is ordered here; a mirror packet is delivered as-is (kFlagUnordered), so a lost window
// keeps its own loss tolerance instead of stalling this channel.
// The battle mirror is the one game stream that must not be ordered: it is a rolling 20-frame
// window (0x144 bytes, frame-indexed) that already carries its own redundancy, and ordering it
// would turn one lost window into a stall. Everything else on a game vport is the gated input
// stream and is ordered whatever its size. The measured guest message is 87 B (a 91 B datagram,
// ROOT-CAUSE.md 3.1), so a size cutoff would classify the input stream itself as unordered and
// the fix would do nothing; the mirror is recognised by its exact frame length instead.
constexpr u32 kMirrorFrameSize = 0x144;
constexpr std::size_t kInputChannelEntries = 128;
constexpr size_t kMaxUdpPayload = 65507;
// Set by matching2: a locally delivered relayed game datagram is live evidence that the origin
// member's endpoint works (review v4-2).
std::atomic<void (*)(u32, u16)> g_relay_delivered_hook{nullptr};
constexpr size_t kMaxP2PPayload = kMaxUdpPayload - kVPortHeaderSize;

// Log-only desync check (runtime_desync_check.h / p2p_internal_channel.h). One 21-byte datagram
// per peer per second plus one duplicate; the receive side accepts at most 4 per second per
// member slot (ids colliding modulo the table share that budget, p2p_state_hash_rate.h) and keeps
// its own 64-packet / 64 KiB queue, so a hash burst can never touch the handshake queues. The
// 17-byte SHAD payload size is defined once, in p2p_internal_channel.h.
constexpr P2PQueueLimits kP2PStateHashQueueLimits{64, 64u * 1024u};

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
        {
            // Member ids restart per room: a new match must not inherit the previous match's
            // counters or input-window state under the same id (N5-2).
            std::lock_guard lock(health_mutex);
            health.clear();
            health_last_emit = {};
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
        CloseSplitEpisodes();
        ClearRelay();
        ProbeReset();
        diag_on.store(false, std::memory_order_release);
        {
            std::lock_guard lock(internal_mutex);
            internal_queues.Clear();
        }
        {
            std::lock_guard lock(diag_mutex);
            diag_peers.clear();
        }
        {
            std::lock_guard lock(health_mutex);
            health.clear();
            health_last_emit = {};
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
    int ConnectionClass(SanctuaryNetConnectionClass* out, u32 size);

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
                    candidate_nbo == P2PProbe::kVPort || game_sockets.Contains(candidate_nbo)) {
                    continue;
                }
                vport = candidate_nbo;
                break;
            }
        }

        if (vport == 0 || vport == kSignalingVPortNbo ||
            vport == htons(P2PRelayPolicy::kRelayVPort) || vport == P2PProbe::kVPort ||
            !game_sockets.Insert(vport, socket)) {
            return false;
        }
        // A new game socket is a new input stream for this vport: drop any ordinal state left
        // over from a previous session on the same virtual port.
        InputResetVport(vport);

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
        std::vector<std::pair<u32, u16>> input_endpoints;
        {
            std::lock_guard lock(rewrite_mutex);
            CollectPeerInputEndpointsLocked(signaled_addr_nbo, signaled_port_nbo,
                                            input_endpoints);
            const u64 key = RewriteKey(signaled_addr_nbo, signaled_port_nbo);
            const auto it = peer_rewrites.find(key);
            if (it != peer_rewrites.end()) {
                observed_addr_nbo = it->second.addr;
                observed_port_nbo = it->second.port;
                peer_rewrites.erase(it);
            }
        }
        if (observed_addr_nbo != 0) {
            input_endpoints.emplace_back(observed_addr_nbo, observed_port_nbo);
        }
        RemoveKnownPeer(signaled_addr_nbo, signaled_port_nbo);
        if (observed_addr_nbo != 0) {
            RemoveKnownPeer(observed_addr_nbo, observed_port_nbo);
        }
        ResetPeerInputEndpoints(input_endpoints);
    }

    // Drop every rewrite on room leave or transport stop. The key has no room identity, so this
    // is the safe whole-context clear.
    void ClearPeerEndpoints() {
        {
            std::lock_guard lock(rewrite_mutex);
            peer_rewrites.clear();
        }
        ClearKnownPeers();
        // A new room snapshot or room leave ends the previous session's ordered input
        // streams; both sides must restart at ordinal 0.
        InputResetAll();
    }

    // Drop the ordered input streams for one peer endpoint and its learned aliases. The
    // channel keys carry no room/session identity: when a member rejoins or a client
    // restarts, a fresh process sends ordinals from 0 while the other side still keeps the
    // previous session's cursors. Resetting only the local process leaves one direction
    // stuck (window full, then stall/fatal) until both sides start a stream at 0 again.
    void ResetPeerInput(u32 addr_nbo, u16 port_nbo) {
        if (addr_nbo == 0) {
            return;
        }
        std::vector<std::pair<u32, u16>> endpoints;
        {
            std::lock_guard lock(rewrite_mutex);
            CollectPeerInputEndpointsLocked(addr_nbo, port_nbo, endpoints);
        }
        ResetPeerInputEndpoints(endpoints);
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
            len > kMaxP2PPayload - kInputHeaderSize) {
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
                // The channel key captured below is the learned endpoint, so a pair that moves
                // from the relay-with-port-0 path to a direct link starts a new direct channel
                // from ordinal 0 and abandons the relay channel. That is a stop/restart, not a
                // silent shift (documented in REVIEW-REQUEST §2.3 and FIX-RESULTS).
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
                    // Advertised port 0, so the channel key is the advertised endpoint: the
                    // ordinal stream does not restart when the real endpoint is learned later.
                    if (SendRelayGame(source_vport_nbo, dest_vport_nbo, data, len, dest_addr_nbo, 0,
                                      relay_dst_member, relay_member, relay_addr_nbo,
                                      relay_port_nbo) < 0) {
                        return -1;
                    }
                    return static_cast<int>(len);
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
        bool relayed = false;
        if (dest_vport_nbo != kSignalingVPortNbo) {
            P2PRelayPolicy::DropReason refusal = P2PRelayPolicy::DropReason::kNone;
            if (RelayPrepare(dest_addr_nbo, dest_port_nbo, &relay_dst_member, &relay_member,
                             &relay_addr_nbo, &relay_port_nbo, &refusal)) {
                // Decided here, sent below with the same ordinal frames a direct leg carries.
                relayed = true;
            }
            // A rule exists for this destination and the pair is not directly linked, yet no plan
            // came out (relay down, relay endpoint expired, or the pair budget): this datagram is
            // about to be sent to an endpoint the game cannot reach, so it is a relay-only loss.
            if (refusal != P2PRelayPolicy::DropReason::kNone &&
                refusal != P2PRelayPolicy::DropReason::kNoRule &&
                refusal != P2PRelayPolicy::DropReason::kDirectActive) {
                NoteSendNoRoute(relay_dst_member, refusal);
            }
        }

        std::vector<std::vector<u8>> bodies;
        if (dest_vport_nbo != kSignalingVPortNbo) {
            if (!InputPrepareFrames(original_dest_addr_nbo, original_dest_port_nbo,
                                    source_vport_nbo, static_cast<const u8*>(data), len, bodies)) {
                // The history is full: sending a serial that cannot be re-sent would create an
                // unrecoverable gap, so the datagram is not sent at all. The peer's channel then
                // stops receiving and every seat holds together (no silent shift).
                ++input_refused;
                return -1;
            }
        } else {
            bodies.emplace_back();
            if (len != 0) {
                bodies.back().assign(static_cast<const u8*>(data),
                                     static_cast<const u8*>(data) + len);
            }
        }

        if (relayed) {
            if (SendRelayBodies(source_vport_nbo, dest_vport_nbo, bodies, relay_dst_member,
                                relay_member, relay_addr_nbo, relay_port_nbo) < 0) {
                return -1;
            }
            // Our own traffic goes through the relay: the direct RTT does not describe this path.
            NoteRelaySeen();
            // The send path returns here, before DrainStateHashSends, so a pair whose every
            // datagram is relayed would otherwise never be named: mark it unchecked once.
            if (dest_vport_nbo != kSignalingVPortNbo) {
                runtime_desync_note_unchecked(relay_dst_member, original_dest_addr_nbo,
                                              original_dest_port_nbo);
            }
            return static_cast<int>(len);
        }

        sockaddr_in dest{};
        dest.sin_family = AF_INET;
        dest.sin_addr.s_addr = dest_addr_nbo;
        dest.sin_port = dest_port_nbo;

        for (const std::vector<u8>& body : bodies) {
            std::vector<u8> framed(kVPortHeaderSize + body.size());
            std::memcpy(framed.data(), &source_vport_nbo, sizeof(source_vport_nbo));
            std::memcpy(framed.data() + sizeof(source_vport_nbo), &dest_vport_nbo,
                        sizeof(dest_vport_nbo));
            if (!body.empty()) {
                std::memcpy(framed.data() + kVPortHeaderSize, body.data(), body.size());
            }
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
        }
        // A battle send is the natural tick for the desync check: one sample per 60 consumed
        // serials. Once per guest datagram, not once per copy.
        if (dest_vport_nbo != kSignalingVPortNbo) {
            DrainStateHashSends();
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
        if (channel == InternalChannel::StateHash) {
            if (state_hash_queue.Empty()) {
                return -1;
            }
            QueuedPacket packet = std::move(state_hash_queue.Front());
            state_hash_queue.PopFront();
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

    // Desync check: drain the queued 0x25 samples and compare them (matching2 worker thread).
    void DrainStateHashQueue() { DrainStateHash(); }

private:
    P2PTransport() {
        probe.SetOps(P2PProbe::Host::Ops{this, nullptr, &P2PTransport::ProbeAliasTrampoline});
    }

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
            if (!target->EnqueuePacket(std::move(packet))) {
                LOG_TRACE(Lib_Net, "P2P self RX refused {} bytes for dst_vport={}", len,
                          ntohs(dest_vport_nbo));
            }
        } catch (const std::exception& e) {
            LOG_WARNING(Lib_Net, "P2P self RX delivery to dst_vport={} failed: {}",
                        ntohs(dest_vport_nbo), e.what());
        } catch (...) {
            LOG_WARNING(Lib_Net, "P2P self RX delivery to dst_vport={} failed",
                        ntohs(dest_vport_nbo));
        }
    }

    // ---- ordered input plane (game vports) -------------------------------------------------
    // One channel per (peer, local vport) in each direction. The sender attaches an ordinal to
    // every game message and re-sends the two previous ones with it, so a single lost datagram
    // on a leg is recovered by the next frame's copies without any reverse channel; the receiver
    // delivers each ordinal exactly once and in order, and the guest's cursor therefore advances
    // by one per key no matter what the network did.
    // The channel identity is the shared key (direct: observed source; relay: the advertised
    // source the relay header carries, which is the key the origin's send slot used).
    using InputKey = P2PInputDelivery::Key;
    using InputKeyHash = P2PInputDelivery::Key::Hash;
    struct InputRxSlot {
        P2PInputChannel::Receiver receiver{InputChannelConfig()};
        u16 peer_vport{0}; // the source vport last seen on this leg, for the NACK's header
        // The room member and the relay that carried the last delivery on this channel, or 0/0
        // for a direct one. A reverse request follows the route the data proved; a channel that
        // was delivered direct never tries the relay, and a relayed one never tries direct first.
        u16 peer_member{0};
        u16 relay_member{0};
    };
    struct InputSendSlot {
        P2PInputChannel::Sender sender{InputChannelConfig()};
        std::array<std::vector<u8>, 2> previous{};
        std::array<u16, 2> previous_ordinal{};
        std::size_t previous_count{0};
    };
    static u64 NowMs() {
        return static_cast<u64>(RelayNowMs());
    }
    // Probe samples are microsecond-resolution: a 1 ms clock would quantise a LAN RTT to 0/1 ms
    // and make the lateness percentile meaningless.
    static u64 NowUs() {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count());
    }
    static P2PInputChannel::Config InputChannelConfig() {
        P2PInputChannel::Config cfg{};
        cfg.keep = 1024;
        // The two previous messages are re-sent from `previous`; the history is what a NACK can
        // ask for. It must outlive a real blackout (the 12-09 hotspot was 2 s every 10 s), or a
        // hole longer than two copies can never be filled and the stream starves.
        cfg.history_ms = 5000;
        return cfg;
    }
    // Frames to put on the wire for one game message: the message itself and up to two previous
    // ones. `duplicate` means the game asked to send bytes already sent in this frame; nothing
    // more is needed.
    // One ordinal per *send call*, never by content. The gated stream is one message per serial
    // (SendNetKeySerial drains exactly the serials not yet sent), and two consecutive frames with
    // identical input are still two messages: their identity is the call, not the bytes. A
    // content rule would merge idle/held frames and create the very shift this channel removes.
    bool InputPrepareFrames(u32 addr_nbo, u16 port_nbo, u16 source_vport_nbo, const u8* data,
                            u32 len, std::vector<std::vector<u8>>& frames) {
        NoteInputShape(source_vport_nbo, len);
        if (P2PInputWire::IsUnordered(len, kMirrorFrameSize)) {
            // Ordering belongs to the stream that has none. This one already carries its own
            // frame-indexed redundancy; deliver it untouched (the product and the unit gate share
            // this predicate and the frame layout).
            P2PInputWire::PrepareFrames(0, P2PInputChannel::kFlagUnordered, data, len,
                                        kMirrorFrameSize, {}, {}, 0, frames);
            return true;
        }
        std::lock_guard lock(input_mutex);
        if (input_tx.size() >= kInputChannelEntries) {
            return false;
        }
        auto [it, inserted] =
            input_tx.try_emplace(InputKey{addr_nbo, port_nbo, source_vport_nbo});
        InputSendSlot& slot = it->second;
        if (inserted) {
            slot.sender = P2PInputChannel::Sender(InputChannelConfig());
        }
        u16 ordinal = 0;
        if (!slot.sender.Assign(data, len, NowMs(), ordinal)) {
            return false; // history full: never send a key we cannot re-send
        }
        // The current message and the two previous ones, each with its own ordinal: the shared
        // wire builder is the code the unit gate exercises.
        P2PInputWire::PrepareFrames(ordinal, 0, data, len, kMirrorFrameSize, slot.previous,
                                    slot.previous_ordinal, slot.previous_count, frames);
        slot.previous[1] = std::move(slot.previous[0]);
        slot.previous_ordinal[1] = slot.previous_ordinal[0];
        slot.previous[0].assign(data, data + len);
        slot.previous_ordinal[0] = ordinal;
        slot.previous_count = std::min<std::size_t>(2, slot.previous_count + 1);
        return true;
    }
    // Reverse channel: a 4-byte NACK frame asks for one missing ordinal. It is rate limited per
    // peer, carries no payload, and can only be answered from the sender's bounded history, so a
    // spoofed burst cannot amplify anything. The receive path has already dropped unknown sources.
    bool SendInputNack(u32 addr_nbo, u16 port_nbo, u16 our_vport, u16 peer_vport, u16 ordinal) {
        const u64 key = (u64(addr_nbo) << 16) | port_nbo;
        if (!nack_out_rates.Take(static_cast<u32>(key ^ (key >> 32)), NowMs(), kNackOutPerSecond)) {
            ++nack_refused;
            return false;
        }
        const std::vector<u8> frame = P2PInputWire::NackFrame(our_vport, peer_vport, ordinal);
        sockaddr_in dest{};
        dest.sin_family = AF_INET;
        dest.sin_addr.s_addr = addr_nbo;
        dest.sin_port = port_nbo;
        const auto rc = ::sendto(host_socket, reinterpret_cast<const char*>(frame.data()),
                                 static_cast<int>(frame.size()), 0,
                                 reinterpret_cast<const sockaddr*>(&dest), sizeof(dest));
        if (rc < 0) {
            return false;
        }
        ++nacks_sent;
        return true;
    }

    // A relayed channel asks for its gap *through the relay*: the same 4-byte
    // [ordinal][kFlagNack] body the direct path sends, inside the normal SRY1 frame, in the
    // pair's existing reverse direction. No new grant is needed or wanted: the destination of
    // that direction already installed the grant the relay checks, and the relay already
    // forwards exactly one frame per frame under its own budgets. Only the send decision is new.
    // Returns false when no relay route can be used right now; `refusal` says why.
    bool SendRelayInputNack(u16 our_vport, u16 peer_vport, u16 ordinal, u32 peer_addr_nbo,
                            u16 peer_port_nbo, u16 expected_relay,
                            P2PRelayPolicy::DropReason* refusal) {
        if (refusal != nullptr) {
            *refusal = P2PRelayPolicy::DropReason::kNone;
        }
        P2PRelayTransport::SendPlan plan{};
        {
            std::lock_guard lock(relay_mutex);
            if (!relay_core.PrepareControlSend(peer_addr_nbo, peer_port_nbo, RelayNowMs(),
                                               &plan)) {
                if (refusal != nullptr) {
                    *refusal = plan.refusal;
                }
                return false;
            }
        }
        if (expected_relay != 0 && plan.relay_member != expected_relay) {
            // The route changed since the data arrived: the request follows the route the data
            // proved or it is not sent at all (the next delivery updates the slot).
            if (refusal != nullptr) {
                *refusal = P2PRelayPolicy::DropReason::kRouteChanged;
            }
            return false;
        }
        std::vector<std::vector<u8>> bodies;
        bodies.push_back(P2PInputWire::NackBody(ordinal));
        if (SendRelayBodies(our_vport, peer_vport, bodies, plan.dst_member, plan.relay_member,
                            plan.addr_nbo, plan.port_nbo) != 0) {
            // The route was taken but the relay leg could not carry the frame: named, so the
            // caller counts it as a request the relay route could not deliver (and still tries
            // the direct datagram below), instead of an unexplained kNone.
            if (refusal != nullptr) {
                *refusal = P2PRelayPolicy::DropReason::kForwardSend;
            }
            return false;
        }
        ++relay_nacks_sent;
        return true;
    }

    // The single place that decides direct vs relay for a reverse request. A relay route wins
    // when the pair has one (a relay-only pair). A direct pair - or a pair whose relay route is
    // not ready - keeps the direct datagram baseline: that is exactly the rc13 behaviour, so a
    // path that used to recover direct still does, and nothing gets worse for it.
    void SendInputNackFor(u32 addr_nbo, u16 port_nbo, u16 our_vport, u16 peer_vport,
                          u16 ordinal, bool relay_channel, u16 relay_member) {
        P2PRelayPolicy::DropReason refusal = P2PRelayPolicy::DropReason::kNone;
        if (relay_channel &&
            SendRelayInputNack(our_vport, peer_vport, ordinal, addr_nbo, port_nbo, relay_member,
                               &refusal)) {
            return;
        }
        if (!relay_channel) {
            refusal = P2PRelayPolicy::DropReason::kNone; // direct baseline, nothing to explain
        }
        switch (refusal) {
        case P2PRelayPolicy::DropReason::kRelayInactive:
        case P2PRelayPolicy::DropReason::kDstNoEndpoint:
        case P2PRelayPolicy::DropReason::kDstInactive:
        case P2PRelayPolicy::DropReason::kBudget:
        case P2PRelayPolicy::DropReason::kRouteChanged:
        case P2PRelayPolicy::DropReason::kForwardSend:
            // A relay rule exists for this pair and the reverse route could not be used: counted
            // (the direct attempt below is a long shot), never silent.
            ++relay_nack_unavailable;
            break;
        default:
            break; // no rule / direct-active / endpoint not a member: the direct baseline
        }
        SendInputNack(addr_nbo, port_nbo, our_vport, peer_vport, ordinal);
    }

    bool RetransmitForSlot(u32 addr_nbo, u16 port_nbo, u16 our_vport, u16 ordinal,
                           std::vector<u8>& body, bool& had_slot) {
        std::lock_guard lock(input_mutex);
        auto it = input_tx.find(InputKey{addr_nbo, port_nbo, our_vport});
        if (it == input_tx.end()) {
            had_slot = false;
            return false;
        }
        had_slot = true;
        return it->second.sender.Retransmit(ordinal, body);
    }

    // Inverse of the endpoint rewrite: the advertised key the send slot was created with, found
    // from the observed source the NACK arrived from. Called after the input lock is released, so
    // there is no input/rewrite nesting.
    bool SignaledForObserved(u32 observed_addr_nbo, u16 observed_port_nbo, u32* signaled_addr_nbo,
                             u16* signaled_port_nbo) {
        std::lock_guard lock(rewrite_mutex);
        const auto now = std::chrono::steady_clock::now();
        for (auto it = peer_rewrites.begin(); it != peer_rewrites.end();) {
            if (now - it->second.seen > kPeerRewriteTtl) {
                it = peer_rewrites.erase(it);
                continue;
            }
            if (it->second.addr == observed_addr_nbo && it->second.port == observed_port_nbo) {
                *signaled_addr_nbo = static_cast<u32>(it->first >> 16);
                *signaled_port_nbo = static_cast<u16>(it->first & 0xffffu);
                return true;
            }
            ++it;
        }
        return false;
    }

    // A NACK arrived: re-send that ordinal from the sender slot for (peer, our vport). The ordinal
    // must still be in the bounded history; anything else is refused and counted. The observed
    // source is tried first, then the advertised key it rewrites from (symmetric NAT/relay-only).
    void HandleInputNack(u32 addr_nbo, u16 port_nbo, u16 our_vport, u16 peer_vport, u16 ordinal) {
        const u64 key = (u64(addr_nbo) << 16) | port_nbo;
        if (!nack_in_rates.Take(static_cast<u32>(key ^ (key >> 32)), NowMs(), kNackInPerSecond)) {
            ++nack_refused;
            return;
        }
        std::vector<u8> body;
        bool had_slot = false;
        bool found = RetransmitForSlot(addr_nbo, port_nbo, our_vport, ordinal, body, had_slot);
        if (!found && !had_slot) {
            u32 signaled_addr_nbo = 0;
            u16 signaled_port_nbo = 0;
            if (SignaledForObserved(addr_nbo, port_nbo, &signaled_addr_nbo, &signaled_port_nbo) &&
                (signaled_addr_nbo != addr_nbo || signaled_port_nbo != port_nbo)) {
                bool had_signaled_slot = false;
                if (RetransmitForSlot(signaled_addr_nbo, signaled_port_nbo, our_vport, ordinal,
                                      body, had_signaled_slot)) {
                    found = true;
                } else {
                    had_slot = had_signaled_slot;
                }
            }
        }
        if (!found) {
            if (had_slot) {
                ++nack_history_miss;
            } else {
                ++nack_no_slot;
            }
            return;
        }
        // The reply goes back to the NACK's observed source, not to the advertised key.
        const std::vector<u8> frame =
            P2PInputWire::DataFrame(our_vport, peer_vport, ordinal, 0, body.data(), body.size());
        sockaddr_in dest{};
        dest.sin_family = AF_INET;
        dest.sin_addr.s_addr = addr_nbo;
        dest.sin_port = port_nbo;
        if (::sendto(host_socket, reinterpret_cast<const char*>(frame.data()),
                     static_cast<int>(frame.size()), 0,
                     reinterpret_cast<const sockaddr*>(&dest), sizeof(dest)) >= 0) {
            ++retransmits;
        }
    }

    // A reverse request that arrived through the relay. The core has already authenticated the
    // sender member (against the grant the destination installed) and the relay (against its
    // learned endpoint); the reply is data in that same authorised direction, so it goes back
    // through the same relay member. A reply that cannot use that exact route is counted and
    // dropped - the receiver's own 10 ms timer retries - never sent direct to an endpoint known
    // to be unreachable and never switched to a guessed relay.
    void HandleRelayInputNack(const P2PRelayPolicy::Header& header,
                              const P2PRelayPolicy::Delivery& delivery, u16 ordinal) {
        // Keyed on the authenticated member, not on the datagram's source port: one member
        // cannot multiply this budget by rotating ports (the relay's own budget bounds it too).
        if (!nack_in_relay_rates.Take(header.src_member, NowMs(), kNackInPerSecond)) {
            ++relay_nack_refused;
            return;
        }
        std::vector<u8> body;
        bool had_slot = false;
        if (!RetransmitForSlot(delivery.src_addr_nbo, delivery.src_port_nbo, delivery.dest_vport,
                               ordinal, body, had_slot)) {
            if (had_slot) {
                ++nack_history_miss;
                ++relay_nack_history_miss;
            } else {
                ++nack_no_slot;
            }
            return;
        }
        P2PRelayTransport::SendPlan plan{};
        bool planned = false;
        {
            std::lock_guard lock(relay_mutex);
            planned = relay_core.PrepareSend(delivery.src_addr_nbo, delivery.src_port_nbo,
                                             RelayNowMs(), &plan);
        }
        if (!planned || plan.dst_member != header.src_member ||
            plan.relay_member != header.relay_member) {
            // The reverse route changed or disappeared since the request was authenticated. The
            // answer stays on the route the request came from; it is not re-routed.
            ++relay_reply_refused;
            if (!planned) {
                NoteRelayDrop(header.src_member, plan.refusal);
            }
            return;
        }
        std::vector<std::vector<u8>> bodies;
        bodies.push_back(P2PInputWire::Body(ordinal, 0, body.data(), body.size()));
        if (SendRelayBodies(delivery.dest_vport, delivery.src_vport, bodies, plan.dst_member,
                            plan.relay_member, plan.addr_nbo, plan.port_nbo) == 0) {
            ++retransmits;
            ++relay_retransmits;
        }
    }

    // The socket side of the shared admission transaction. The transport creates one per
    // received datagram while it holds registry_mutex; PushPrefix takes the socket's
    // receive_mutex, so the documented registry -> input -> receive order is preserved.
    class SocketInputSink final : public P2PInputDelivery::Sink {
    public:
        SocketInputSink(P2PSocket& socket, u32 addr_nbo, u16 port_nbo, u16 vport_nbo)
            : socket_(socket), addr_nbo_(addr_nbo), port_nbo_(port_nbo), vport_nbo_(vport_nbo) {}
        P2PInputDelivery::Limits GetLimits() const override {
            return socket_.InputLimits();
        }
        P2PInputDelivery::State GetState() const override {
            return socket_.InputState();
        }
        P2PInputDelivery::Result PushPrefix(std::vector<std::vector<u8>>&& payloads,
                                            std::size_t* accepted) override {
            return socket_.TryEnqueueInputBatch(std::move(payloads), addr_nbo_, port_nbo_,
                                                vport_nbo_, accepted);
        }

    private:
        P2PSocket& socket_;
        u32 addr_nbo_;
        u16 port_nbo_;
        u16 vport_nbo_;
    };

    // Ordered delivery for one received game datagram. The channel's commit happens inside
    // P2PInputDelivery::Deliver only after `sink` accepted the committed prefix; `raw_out` is the
    // unordered mirror (and the pre-compat short payload), never a framed input message.
    bool InputDeliver(const InputKey& key, u16 source_vport_nbo, const u8* payload,
                      std::size_t payload_size, P2PInputDelivery::Sink* sink,
                      std::vector<std::vector<u8>>& raw_out, std::vector<u16>& nacks,
                      bool dest_socket, P2PInputChannel::Delivery* info,
                      u16 peer_member = 0, u16 relay_member = 0) {
        if (payload_size < kInputHeaderSize) {
            return false;
        }
        u16 ordinal = 0;
        u16 flags = 0;
        std::memcpy(&ordinal, payload, sizeof(ordinal));
        std::memcpy(&flags, payload + sizeof(ordinal), sizeof(flags));
        if ((flags & P2PInputChannel::kFlagNack) != 0) {
            return true; // handled by the caller (it has the vports the reverse frame needs)
        }
        if ((flags & P2PInputChannel::kFlagUnordered) != 0) {
            raw_out.emplace_back(payload + kInputHeaderSize, payload + payload_size);
            return true;
        }
        if (sink == nullptr) {
            // No transactional sink: the ordered payload must not reach the guest. A framed
            // message is dropped before the channel rather than handed over with its prefix.
            ++input_channel_dropped;
            return true;
        }
        std::lock_guard lock(input_mutex);
        // Resolve the channel before the cap: an existing channel must keep working even when the
        // table is full, and a *new* key at the cap is dropped (counted) rather than pushed onto
        // the caller's legacy path. Returning false here used to hand the guest the four-byte
        // [ordinal][flags] prefix as part of its key - a corrupt message, not a fallback.
        auto found = input_rx.find(key);
        if (!P2PInputTable::Admit(input_rx.size(), kInputChannelEntries,
                                  found != input_rx.end(), dest_socket)) {
            ++input_channel_dropped;
            return true;
        }
        auto [it, inserted] = input_rx.try_emplace(key);
        if (inserted) {
            it->second.receiver = P2PInputChannel::Receiver(InputChannelConfig());
        }
        it->second.peer_vport = source_vport_nbo;
        // The route this delivery proved. A direct delivery clears it (0/0), so a channel never
        // keeps asking through a relay it no longer uses.
        it->second.peer_member = peer_member;
        it->second.relay_member = relay_member;
        P2PInputChannel::Delivery delivery{};
        try {
            delivery = P2PInputDelivery::Deliver(
                it->second.receiver, ordinal, flags, payload + kInputHeaderSize,
                payload_size - kInputHeaderSize, NowMs(), *sink);
        } catch (const std::exception& e) {
            // A per-datagram allocation failure must not kill the receive thread. A throw after
            // the sink's push leaves that committed prefix in place; the channel's tick
            // re-requests any held head. Do not turn this into a second delivery path.
            LOG_WARNING(Lib_Net, "P2P input admission failed for dst_vport={}: {}",
                        ntohs(key.vport), e.what());
            ++input_channel_dropped;
            return true;
        } catch (...) {
            LOG_WARNING(Lib_Net, "P2P input admission failed for dst_vport={}",
                        ntohs(key.vport));
            ++input_channel_dropped;
            return true;
        }
        if (info != nullptr) {
            *info = delivery;
        }
        // Wait attribution: did this seat's stream leave the guest waiting? Counters only.
        P2PInputWait::Update(input_wait[it->first], it->second.receiver.Waiting(), NowMs());
        for (u16 missing : delivery.nack) {
            nacks.push_back(missing);
        }
        if (delivery.overflow) {
            LOG_WARNING(Lib_Net, "P2P input channel window full for dst_vport={}: a hard error",
                        ntohs(key.vport));
        }
        return true;
    }
    // The reverse channel's retry timer. The receiver only asks for a gap once in OnData; after
    // that the datagrams that would carry another request stop arriving (that is what a gap is),
    // so without this tick a NACK lost on the wire is never repeated and a hole longer than the
    // copies starves the guest forever. Runs from the receive loop, throttled to the channel's
    // 10 ms retry cadence.
    void InputTickAll() {
        const u64 now = NowMs();
        if (now - last_input_tick_ms_ < 10) {
            return;
        }
        last_input_tick_ms_ = now;
        ProbeTick(NowUs());
        struct PendingNack {
            u32 addr;
            u16 port;
            u16 our_vport;
            u16 peer_vport;
            u16 ordinal;
            bool relay_channel;
            u16 relay_member;
        };
        std::vector<PendingNack> nacks;
        {
            std::lock_guard lock(input_mutex);
            for (auto& [key, slot] : input_rx) {
                P2PInputChannel::Delivery d = slot.receiver.OnTick(now);
                for (u16 missing : d.nack) {
                    nacks.push_back(PendingNack{key.addr, key.port, key.vport, slot.peer_vport,
                                                missing, slot.peer_member != 0,
                                                slot.relay_member});
                }
                P2PInputWait::Update(input_wait[key], slot.receiver.Waiting(), now);
            }
        }
        for (const PendingNack& n : nacks) {
            // One decision point: the route this channel's data proved (see SendInputNackFor).
            SendInputNackFor(n.addr, n.port, n.our_vport, n.peer_vport, n.ordinal,
                             n.relay_channel, n.relay_member);
        }
    }
    void InputResetVport(u16 vport_nbo) {
        std::lock_guard lock(input_mutex);
        for (auto it = input_tx.begin(); it != input_tx.end();) {
            if (it->first.vport == vport_nbo) {
                it = input_tx.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = input_rx.begin(); it != input_rx.end();) {
            if (it->first.vport == vport_nbo) {
                it = input_rx.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = input_wait.begin(); it != input_wait.end();) {
            if (it->first.vport == vport_nbo) {
                it = input_wait.erase(it);
            } else {
                ++it;
            }
        }
    }
    void InputResetAll() {
        std::lock_guard lock(input_mutex);
        input_tx.clear();
        input_rx.clear();
        input_wait.clear();
        nack_in_relay_rates.Clear();
    }
    // Collect every endpoint alias for one peer: its exact endpoint, a learned observed
    // endpoint, and the signaled endpoint that redirects to the given observed endpoint.
    // Caller holds rewrite_mutex.
    void CollectPeerInputEndpointsLocked(u32 addr_nbo, u16 port_nbo,
                                         std::vector<std::pair<u32, u16>>& out) const {
        if (addr_nbo == 0) {
            return;
        }
        out.emplace_back(addr_nbo, port_nbo);
        const auto it = peer_rewrites.find(RewriteKey(addr_nbo, port_nbo));
        if (it != peer_rewrites.end()) {
            out.emplace_back(it->second.addr, it->second.port);
        }
        for (const auto& [key, value] : peer_rewrites) {
            if (value.addr == addr_nbo && value.port == port_nbo) {
                out.emplace_back(static_cast<u32>(key >> 16),
                                 static_cast<u16>(key & 0xFFFFu));
            }
        }
    }
    void ResetPeerInputEndpoints(const std::vector<std::pair<u32, u16>>& endpoints) {
        if (endpoints.empty()) {
            return;
        }
        const auto matches = [&endpoints](const InputKey& key) {
            for (const auto& [addr, port] : endpoints) {
                if (key.addr == addr && key.port == port) {
                    return true;
                }
            }
            return false;
        };
        std::lock_guard lock(input_mutex);
        for (auto it = input_tx.begin(); it != input_tx.end();) {
            if (matches(it->first)) {
                it = input_tx.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = input_rx.begin(); it != input_rx.end();) {
            if (matches(it->first)) {
                it = input_rx.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = input_wait.begin(); it != input_wait.end();) {
            if (matches(it->first)) {
                it = input_wait.erase(it);
            } else {
                ++it;
            }
        }
    }

    mutable std::mutex input_mutex;
    std::unordered_map<InputKey, InputSendSlot, InputKeyHash> input_tx;
    std::unordered_map<InputKey, InputRxSlot, InputKeyHash> input_rx;
    // Which seat's stream made the guest wait, and for how long. Counters only (see
    // p2p_input_wait.h); never the keys themselves.
    std::unordered_map<InputKey, P2PInputWait::Slot, InputKeyHash> input_wait;
    // Split/route episodes per peer endpoint (receive thread only, see SplitStateEmit). The
    // member id is kept beside the episode state so a closing row still names the room member
    // (aliased) after the member left the relay snapshot.
    struct SplitPeerState {
        P2PSplitLog::Peer log;
        u16 member = 0;
    };
    std::unordered_map<u64, SplitPeerState> split_peers;
    // Room member order as the matching server listed it (diagnostics only, receive thread reads
    // it under seat_mutex when a battle starts).
    std::mutex seat_mutex;
    std::array<u16, 8> seat_order{};
    u32 seat_order_count = 0;
    // Battle state seen at the previous diagnostics tick (receive thread only).
    bool split_battle_prev = false;
    bool split_battle_started = false;
    std::atomic<u64> input_refused{0};
    std::atomic<u64> input_admission_refused{0};
    std::atomic<s64> last_input_refused_log_ms{0};
    // New input channels refused because the table is full (dropped, never delivered raw).
    std::atomic<u64> input_channel_dropped{0};
    // Reverse channel (NACK/retransmit): bounded history, per-peer rate, authenticated source.
    std::atomic<u64> nacks_sent{0};
    std::atomic<u64> retransmits{0};
    std::atomic<u64> nack_refused{0};
    std::atomic<u64> nack_no_slot{0};
    std::atomic<u64> nack_history_miss{0};
    // Relay-carried reverse channel (the rc14 relay-only recovery). Counters only, exported once
    // per second as `p2p/relay_nack` while any of them moves: a tester's log can then show
    // whether the relay carried the request, the answer, or neither.
    std::atomic<u64> relay_nacks_sent{0};      // requests carried by a relay
    std::atomic<u64> relay_nack_unavailable{0}; // a relay rule exists but the route was unusable
    std::atomic<u64> relay_nack_refused{0};    // answers refused by the member-keyed in-rate
    std::atomic<u64> relay_nack_history_miss{0}; // request for an ordinal outside the history
    std::atomic<u64> relay_retransmits{0};     // answers carried back through the relay
    std::atomic<u64> relay_reply_refused{0};   // the reverse route changed or is gone
    std::atomic<u64> nack_bad_body{0};         // a NACK body that was not exactly 4 bytes/kFlagNack
    // Reverse requests authenticated by member (relay path): keyed by member id, never by an
    // endpoint a member could rotate.
    P2PRelayPolicy::RateTable<32> nack_in_relay_rates;
    // The receiver asks for up to nack_batch (32) missing ordinals every 10 ms; 800/s out and
    // 600 answers/s in let one two-second gap fill in a few round trips instead of one batch per
    // round trip. Both stay bounded per peer and the sender only answers from its history.
    static constexpr u32 kNackOutPerSecond = 800;
    static constexpr u32 kNackInPerSecond = 600;
    // A probe request is answered at most this often per peer (the sender's own cadence is 20/s).
    P2PRelayPolicy::RateTable<64> nack_out_rates{};
    P2PRelayPolicy::RateTable<64> nack_in_rates{};
    u64 last_input_tick_ms_{0};
    // Game-plane datagrams from an endpoint that never completed the handshake: dropped before a
    // channel can be created (the source is not an authenticated room peer).
    std::atomic<u64> input_unknown_source{0};
    // Relayed datagrams refused because the 20 byte relay header would push them past one UDP
    // datagram (a direct datagram can sit at the very limit).
    std::atomic<u64> relay_oversize{0};
    // Relayed datagrams whose destination vport no local game socket owns (R2 pass-2 H1).
    std::atomic<u64> relay_no_socket{0};
    std::atomic<bool> relay_oversize_logged{false};

    // ---- input shape: what the ordered path actually sees, per vport -----------------------
    // The classification above is only as good as the sizes it meets, so the transport reports
    // the sent game messages bucketed by vport and size (counters only, no payload and no key).
    // A real run can then show whether the gated stream is ordered (87 B <= 128) or was excluded.
    void NoteInputShape(u16 vport_nbo, u32 len) {
        const std::size_t bucket = len <= 64 ? 0 : len <= 128 ? 1 : len <= 512 ? 2 : 3;
        std::lock_guard lock(shape_mutex);
        for (std::size_t i = 0; i < shape_vport.size(); ++i) {
            if (shape_vport[i] != 0 && shape_vport[i] != vport_nbo) {
                continue;
            }
            shape_vport[i] = vport_nbo;
            ++shape_count[i][bucket];
            return;
        }
    }

    // ---- connection class probe (always on, counters only) --------------------------------
    // The class the smart-delay controller reads before a battle. Two inputs: repeated probe
    // RTTs per current room peer (real round trips on their own cadence, never a repeated
    // diagnostic value) and the ordered input channel's delivered/highest counters for loss.
    // Nothing here leaves as addresses, ports or key material. The decisions live in
    // P2PProbe::Host (identity, cadence, echo, loss gate) and are tested with fakes; this class
    // supplies the socket, the known-peer rule and the rewrite table.
public:
    // The room names a member by the endpoint the matching layer hands over; an endpoint the
    // handshake merely learned is a send target, never a second member. The probe wiring is the
    // same code the transport test drives (p2p_probe_wiring.cpp).
    void ProbeAddMember(u32 addr_nbo, u16 port_nbo) {
        P2PProbeWiring::AddMember(probe, probe_mutex, addr_nbo, port_nbo);
    }
    void ProbeRemovePeer(u32 addr_nbo, u16 port_nbo) {
        P2PProbeWiring::RemoveMember(probe, probe_mutex, addr_nbo, port_nbo);
    }
    // A room change or a transport stop: the next match must not inherit one sample.
    void ProbeReset() { P2PProbeWiring::Reset(probe, probe_mutex); }

    // A free-standing hook for the tested wiring glue (p2p_probe_glue.h). It only forwards to
    // the socket send; no guest state and no public symbol.
public:
    bool SendProbeForOps(u32 addr_nbo, u16 port_nbo, u32 nonce, P2PProbe::Kind kind) {
        return SendProbe(addr_nbo, port_nbo, nonce, kind);
    }

private:
    // Every rewrite source currently pointing at (addr,port): the endpoints this member had
    // before an update. Only a key, never an address, leaves this function.
    static std::size_t ProbeAliasTrampoline(void* ctx, u32 addr_nbo, u16 port_nbo,
                                            P2PProbe::Store::PeerInfo* out, std::size_t cap) {
        auto* self = static_cast<P2PTransport*>(ctx);
        std::lock_guard lock(self->rewrite_mutex);
        std::size_t n = 0;
        for (const auto& [key, value] : self->peer_rewrites) {
            if (value.addr != addr_nbo || value.port != port_nbo || n >= cap) {
                continue;
            }
            out[n].addr = static_cast<u32>(key >> 16);
            out[n].port = static_cast<u16>(key & 0xffffu);
            ++n;
        }
        return n;
    }

    static std::array<u8, kVPortHeaderSize + P2PProbe::kWireSize> ProbeDatagram(
        std::uint32_t nonce, P2PProbe::Kind kind) {
        std::array<u8, kVPortHeaderSize + P2PProbe::kWireSize> datagram{};
        const u16 vport = P2PProbe::kVPort; // byte-order symmetric by construction
        std::memcpy(datagram.data(), &vport, sizeof(vport));
        std::memcpy(datagram.data() + sizeof(vport), &vport, sizeof(vport));
        const auto body = P2PProbe::Encode(nonce, kind);
        std::memcpy(datagram.data() + kVPortHeaderSize, body.data(), body.size());
        return datagram;
    }
    bool SendProbe(std::uint32_t addr_nbo, u16 port_nbo, std::uint32_t nonce,
                   P2PProbe::Kind kind) {
        if (!IsValidSocket(host_socket) || addr_nbo == 0 || port_nbo == 0) {
            return false;
        }
        const auto datagram = ProbeDatagram(nonce, kind);
        sockaddr_in dest{};
        dest.sin_family = AF_INET;
        dest.sin_addr.s_addr = addr_nbo;
        dest.sin_port = port_nbo;
        return ::sendto(host_socket, reinterpret_cast<const char*>(datagram.data()),
                        static_cast<int>(datagram.size()), 0,
                        reinterpret_cast<const sockaddr*>(&dest), sizeof(dest)) >= 0;
    }
    // The wiring plans under the probe lock and sends outside it (F3).
    void ProbeTick(u64 now_us) {
        if (!IsValidSocket(host_socket)) {
            return;
        }
        P2PProbeWiring::Tick(probe, probe_mutex, now_us, P2PProbeWiring::MakeOps(this));
    }
    void HandleProbe(const u8* datagram, size_t size, u32 from_addr_nbo, u16 from_port_nbo) {
        P2PProbeWiring::Handle(probe, probe_mutex, datagram, size, from_addr_nbo, from_port_nbo,
                               NowUs(), P2PProbeWiring::MakeOps(this));
    }
    // The handshake's one-shot RTT is a genuine sample too; it joins the peer's ring (the
    // repeated probes are what fill it). Ignored for an endpoint that is not a current member.
    void ProbeSetRtt(u32 addr, u16 port, s32 rtt_us) {
        P2PProbeWiring::SetRtt(probe, probe_mutex, addr, port, rtt_us, NowUs());
    }
    void NoteRelaySeen() { P2PProbeWiring::NoteRelay(probe, probe_mutex, NowUs()); }

    // Once per second: snapshot how many input keys have been seen and how many were delivered.
    // The cheap gate runs first, so a busy match does not take the input lock for every datagram.
    // The epoch is read before the scan so a room change during it discards the snapshot (F6).
    void ProbeSample() {
        const u32 now = static_cast<u32>(NowUs());
        if (!probe.SampleDue(now)) {
            return;
        }
        const u32 epoch = probe.Epoch();
        u64 seen = 0;
        u64 delivered = 0;
        {
            std::lock_guard lock(input_mutex);
            for (const auto& entry : input_rx) {
                seen += static_cast<u64>(entry.second.receiver.HighestSeen()) + 1;
                delivered += entry.second.receiver.Stats().delivered;
            }
        }
        std::lock_guard lock(probe_mutex);
        probe.LossSample(seen, delivered, now, epoch);
    }

    mutable std::mutex probe_mutex;
    std::mutex shape_mutex;
    std::array<u16, 8> shape_vport{};
    std::array<std::array<u64, 4>, 8> shape_count{};

    P2PProbe::Host probe{};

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
        // First time this endpoint was seen at all: a peer we send to and never hear from is a
        // silence that started there, not "no silence".
        std::chrono::steady_clock::time_point first_activity{};
    };

    struct DiagSample {
        u32 addr = 0;
        u16 port = 0;
        u64 tx_pkts = 0, tx_bytes = 0, rx_pkts = 0, rx_bytes = 0, gaps = 0;
        double jitter_ms = 0.0;
        s32 rtt_us = -1;
        u32 window_ms = 0;
        // Time since the last datagram from this peer, sampled under the same lock. The split log
        // needs it to tell a quiet link from a dropped one; the peer sample row keeps its own
        // `gaps` counter.
        u32 silence_ms = 0;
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
        it->second.first_activity = std::chrono::steady_clock::now();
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

    // One row per seat per second while its input stream left the guest waiting: how many wait
    // episodes, how long they lasted, and whether one is open right now. Counters only, and the
    // peer is an alias (the writer's own hashing), so no address, port or key byte is recorded.
    void InputWaitEmit() {
        struct Row {
            u32 addr = 0;
            u16 port = 0;
            P2PInputWait::Delta delta{};
        };
        std::vector<Row> rows;
        const u64 now = NowMs();
        {
            std::lock_guard lock(input_mutex);
            for (auto& [key, slot] : input_wait) {
                if (!P2PInputWait::Pending(slot) || rows.size() >= 8) {
                    continue;
                }
                rows.push_back(Row{key.addr, key.port, P2PInputWait::Take(slot, now)});
            }
        }
        for (const Row& r : rows) {
            const std::string alias = sanctuary_net_diag_alias("peer", DiagKey(r.addr, r.port));
            const std::string fields =
                "\"peer\":\"" + alias + "\",\"episodes\":" + std::to_string(r.delta.episodes) +
                ",\"wait_ms\":" + std::to_string(r.delta.wait_ms) +
                ",\"waiting_ms\":" + std::to_string(r.delta.waiting_ms) +
                ",\"open\":" + (r.delta.open ? "1" : "0") +
                ",\"frame\":" + std::to_string(sanctuary_net_diag_battle_frame());
            sanctuary_net_diag_event("p2p", "input_wait", fields.c_str());
        }
    }

    void InputShapeEmit() {
        std::lock_guard lock(shape_mutex);
        for (std::size_t i = 0; i < shape_vport.size(); ++i) {
            if (shape_vport[i] == 0) {
                continue;
            }
            auto& c = shape_count[i];
            if (c[0] | c[1] | c[2] | c[3]) {
                // Alias, not the vport number: the new diag rows carry indexes, aliases and
                // counters only (R2 pass-2 must-fix 3).
                const std::string alias =
                    sanctuary_net_diag_alias("vport", static_cast<uint64_t>(shape_vport[i]));
                const std::string fields =
                    std::string("\"vport\":\"") + alias + "\",\"le64\":" + std::to_string(c[0]) +
                    ",\"le128\":" + std::to_string(c[1]) + ",\"le512\":" + std::to_string(c[2]) +
                    ",\"gt512\":" + std::to_string(c[3]);
                sanctuary_net_diag_event("p2p", "input_shape", fields.c_str());
                c = {};
            }
        }
    }

    // ---- split / route episodes (p2p_split_log.h) --------------------------------------
    //
    // Once per diagnostics tick, turn the per-peer observations into the rows a tester's log
    // needs at a split: the pair's route (direct/relayed), a connection blackout with its start,
    // length and battle frame, a seat's ordered-stream hole, and the `split` marker once an
    // episode lasts a second. The state machine is header-only and unit-tested
    // (tests/p2p_split_log_test.cpp). Only the receive thread calls this, so no lock is needed
    // for split_peers; the relay snapshot and the input tables are copied under their own locks.
    struct SplitChanState {
        bool has = false;
        bool waiting = false;
        bool fatal = false;
        u32 waiting_ms = 0;
        u32 delivered = 0;
        u32 missing = 0;
        u32 refused = 0;
    };

    void SplitStateEmit(const std::vector<DiagSample>& samples,
                        const std::chrono::steady_clock::time_point& now) {
        if (!diag_on.load(std::memory_order_relaxed)) {
            return;
        }
        const u64 now_ms = NowMs();
        const s32 frame = static_cast<s32>(sanctuary_net_diag_battle_frame());
        const bool battle = sanctuary_net_diag_battle_active() != 0;

        // One relay snapshot per tick, copied under the lock so the observations below run
        // without it (the same shape DrainStateHashSends uses).
        P2PRelayPolicy::MemberEntry members[P2PRelayPolicy::kMaxAssignRatePeers];
        P2PRelayPolicy::RuleEntry rules[P2PRelayPolicy::kMaxAssignRatePeers];
        P2PRelayPolicy::Snapshot snapshot{};
        snapshot.members = members;
        snapshot.rules = rules;
        {
            std::lock_guard lock(relay_mutex);
            const auto live = relay_core.Snapshot();
            snapshot.self_member = live.self_member;
            for (std::size_t i = 0;
                 i < live.member_count && snapshot.member_count < std::size(members); ++i) {
                members[snapshot.member_count++] = live.members[i];
            }
            for (std::size_t i = 0;
                 i < live.rule_count && snapshot.rule_count < std::size(rules); ++i) {
                rules[snapshot.rule_count++] = live.rules[i];
            }
        }

        // Ordered-plane state per peer endpoint: a gap open, its age, and the plain counters.
        // Nothing here reads a key byte: the channel only counts ordinals.
        std::unordered_map<u64, SplitChanState> chans;
        {
            std::lock_guard lock(input_mutex);
            for (const auto& [key, slot] : input_wait) {
                if (!slot.open) {
                    continue;
                }
                SplitChanState& c = chans[DiagKey(key.addr, key.port)];
                c.has = true;
                c.waiting = true;
                const u32 age = now_ms >= slot.since_ms
                                    ? static_cast<u32>(
                                          std::min<u64>(now_ms - slot.since_ms, 600000))
                                    : 0;
                if (age > c.waiting_ms) {
                    c.waiting_ms = age;
                }
            }
            for (const auto& [key, slot] : input_rx) {
                SplitChanState& c = chans[DiagKey(key.addr, key.port)];
                c.has = true;
                const u64 delivered = slot.receiver.Stats().delivered;
                const u64 highest = static_cast<u64>(slot.receiver.HighestSeen()) + 1;
                c.delivered += static_cast<u32>(delivered);
                c.missing += static_cast<u32>(highest > delivered ? highest - delivered : 0);
                c.refused += static_cast<u32>(slot.receiver.Stats().admission_refused);
                if (slot.receiver.Fatal()) {
                    c.fatal = true;
                }
            }
        }

        if (split_battle_started) {
            split_battle_started = false;
            EmitBattleRoster(snapshot, frame);
        }

        struct PendingRow {
            u32 addr;
            u16 port;
            u16 member;
            P2PSplitLog::Event event;
        };
        std::array<PendingRow, 64> pending{};
        std::size_t pending_count = 0;
        std::size_t emitted_peers = 0;
        std::unordered_set<u64> seen;
        seen.reserve(samples.size());
        for (const DiagSample& s : samples) {
            seen.insert(DiagKey(s.addr, s.port));
            const P2PRelayPolicy::MemberEntry* member =
                P2PRelayPolicy::FindMemberByEndpoint(snapshot, s.addr, s.port);
            const u64 key = DiagKey(s.addr, s.port);
            auto chan_it = chans.find(key);

            P2PSplitLog::Observed obs{};
            obs.present =
                (member != nullptr && member->id != 0 && member->id != snapshot.self_member) ||
                // No room roster (relay disabled, pass not run yet): a peer we actually
                // exchange ordered keys with is still a peer, so the split rows are not inert.
                (snapshot.member_count == 0 && chan_it != chans.end() && chan_it->second.has);
            obs.battle_active = battle;
            obs.silence_ms = s.silence_ms;
            if (member != nullptr) {
                for (std::size_t r = 0; r < snapshot.rule_count; ++r) {
                    if (snapshot.rules[r].dst_member == member->id) {
                        obs.route = 1;
                        obs.relay = snapshot.rules[r].relay_member;
                        break;
                    }
                }
            }
            if (chan_it != chans.end()) {
                obs.has_channel = chan_it->second.has;
                obs.waiting = chan_it->second.waiting;
                obs.fatal = chan_it->second.fatal;
                obs.waiting_ms = chan_it->second.waiting_ms;
                obs.delivered = chan_it->second.delivered;
                obs.missing = chan_it->second.missing;
                obs.refused = chan_it->second.refused;
            }

            // Only a room member (or an endpoint that already has episode state) is observed:
            // a matching-server or signaling endpoint must never take a slot in the bounded
            // table, and a member that stops being one closes through the same call.
            auto state_it = split_peers.find(key);
            if (state_it == split_peers.end()) {
                if (!obs.present || split_peers.size() >= kSplitPeersMax) {
                    continue;
                }
            }
            SplitPeerState& state = split_peers[key];
            // A present sample does not prove a roster entry: at disband the roster is cleared
            // while the ordered channel stays open, so `member` is null here (065dca1 crashed on
            // the next tick). ObserveSample keeps the last alias instead of dereferencing it.
            const P2PSplitLog::SampleResult sample = P2PSplitLog::ObserveSample(
                state.log, obs, member, state.member, now_ms, frame);
            state.member = sample.member;
            const P2PSplitLog::Result result = sample.result;
            const u16 member_id = state.member;
            if (!obs.present) {
                split_peers.erase(key); // it left: its episodes were closed above
            }
            if (result.count == 0) {
                continue;
            }
            for (std::size_t e = 0; e < result.count && pending_count < pending.size(); ++e) {
                pending[pending_count++] = PendingRow{s.addr, s.port, member_id, result.events[e]};
            }
        }

        // A peer that left the room (its per-peer diag row is erased after 10 s of silence) must
        // still close its episodes, or the file keeps an `open` blackout for the rest of the
        // session. Its endpoint is decoded back out of the map key.
        std::vector<u64> gone;
        for (const auto& entry : split_peers) {
            if (seen.count(entry.first) == 0) {
                gone.push_back(entry.first); // close what is open, then drop the state
            }
        }
        for (const u64 key : gone) {
            auto it = split_peers.find(key);
            if (it == split_peers.end()) {
                continue;
            }
            P2PSplitLog::Observed obs{};
            obs.present = false;
            obs.battle_active = battle;
            obs.route = it->second.log.route;
            obs.relay = it->second.log.relay;
            const P2PSplitLog::Result result =
                P2PSplitLog::Observe(it->second.log, obs, now_ms, frame);
            DiagSample gone_sample{};
            gone_sample.addr = static_cast<u32>(key >> 16);
            gone_sample.port = static_cast<u16>(key & 0xffffu);
            for (std::size_t e = 0; e < result.count && pending_count < pending.size(); ++e) {
                pending[pending_count++] =
                    PendingRow{gone_sample.addr, gone_sample.port, it->second.member,
                               result.events[e]};
            }
            split_peers.erase(it);
        }

        // Ends and split markers first, then starts (P2PSplitLog::EmitTickRows, unit-tested): a
        // bounded tick can only lose a start, never the closing row of an episode already in the
        // file.
        (void)emitted_peers;
        P2PSplitLog::EmitTickRows(
            pending.data(), pending_count, kSplitRowsPerTick,
            [this](const PendingRow& item) {
                DiagSample row{};
                row.addr = item.addr;
                row.port = item.port;
                EmitSplitRow(row, item.member, item.event);
            });
    }

    static constexpr std::size_t kSplitRowsPerTick = 16;
    static constexpr std::size_t kSplitPeersMax = 64;

    // Once per battle start: the local pad index beside the room order the matching server listed
    // (aliases only). A reader can see whether this cab is entry 0 - the 2026-12-15 IB study found
    // code that assumed it was, and mislabelled a seat in 4-player matches. Our transport keys on
    // member ids, so this row is evidence, not an input to anything.
    void EmitBattleRoster(const P2PRelayPolicy::Snapshot& snapshot, s32 frame) {
        u16 server_ids[8];
        u32 server_count = 0;
        {
            std::lock_guard lock(seat_mutex);
            server_count = seat_order_count;
            for (u32 i = 0; i < server_count; ++i) {
                server_ids[i] = seat_order[i];
            }
        }
        u16 member_ids[8];
        u32 member_count = 0;
        for (std::size_t i = 0;
             i < snapshot.member_count && member_count < std::size(member_ids); ++i) {
            member_ids[member_count++] = snapshot.members[i].id;
        }
        const P2PSplitLog::RosterView view = P2PSplitLog::BuildBattleRoster(
            server_ids, server_count, member_ids, member_count, snapshot.self_member,
            sanctuary_net_diag_local_seat());
        if (!view.emit) {
            if (snapshot.member_count == 0) {
                // No roster at all (relay disabled, or the matching2 pass has not run): say so
                // once at battle start instead of leaving the split rows silently absent.
                const std::string fields =
                    "\"reason\":\"relay-disabled\",\"frame\":" +
                    std::to_string(static_cast<long long>(frame));
                sanctuary_net_diag_event("p2p", "roster_missing", fields.c_str());
            }
            return;
        }
        std::string roster;
        for (unsigned i = 0; i < view.members; ++i) {
            if (!roster.empty()) {
                roster += ',';
            }
            roster += sanctuary_net_diag_alias("member", static_cast<u64>(view.ids[i]));
        }
        const std::string self_alias =
            sanctuary_net_diag_alias("member", static_cast<u64>(snapshot.self_member));
        const std::string fields = P2PSplitLog::FormatBattleRoster(
            view.seat, view.self_pos, view.members, view.server_order, self_alias, roster, frame);
        sanctuary_net_diag_event("p2p", "battle_roster", fields.c_str());
    }

    // Session end: every episode still open gets its closing row, measured to now. Called from
    // Stop() after the receive thread was joined, so nothing else touches split_peers.
    void CloseSplitEpisodes() {
        if (!diag_on.load(std::memory_order_relaxed) || split_peers.empty()) {
            split_peers.clear();
            return;
        }
        const u64 now_ms = NowMs();
        const s32 frame = static_cast<s32>(sanctuary_net_diag_battle_frame());
        for (auto& entry : split_peers) {
            P2PSplitLog::Observed obs{};
            obs.present = false;
            obs.battle_active = false;
            obs.route = entry.second.log.route;
            obs.relay = entry.second.log.relay;
            const P2PSplitLog::Result result =
                P2PSplitLog::Observe(entry.second.log, obs, now_ms, frame);
            DiagSample row{};
            row.addr = static_cast<u32>(entry.first >> 16);
            row.port = static_cast<u16>(entry.first & 0xffffu);
            for (std::size_t e = 0; e < result.count; ++e) {
                EmitSplitRow(row, entry.second.member, result.events[e]);
            }
        }
        split_peers.clear();
    }

    // `peer` is the endpoint alias the writer already uses; `member` is the room member alias.
    // No address, port, endpoint or key byte reaches the row.
    void EmitSplitRow(const DiagSample& s, u16 member_id, const P2PSplitLog::Event& event) {
        const std::string member_alias =
            sanctuary_net_diag_alias("member", static_cast<u64>(member_id));
        const std::string relay_alias =
            event.route == 1
                ? std::string(sanctuary_net_diag_alias("member", static_cast<u64>(event.relay)))
                : std::string();
        std::string fields = P2PSplitLog::FormatFields(event, member_alias, relay_alias);
        if (event.kind == P2PSplitLog::Kind::kRoute) {
            sanctuary_net_diag_peer_event("p2p", "route", s.addr, s.port, fields.c_str());
            return;
        }
        if (event.split) {
            sanctuary_net_diag_peer_event("p2p", "split", s.addr, s.port, fields.c_str());
            return;
        }
        sanctuary_net_diag_peer_event("p2p", P2PSplitLog::KindName(event.kind), s.addr, s.port,
                                      fields.c_str());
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
            // A battle that just started gives a peer we never heard from a fresh baseline, so
            // a pre-match menu silence is not reported as a blackout at frame 0.
            const bool battle_started = !split_battle_prev && sanctuary_net_diag_battle_active() != 0;
            if (battle_started) {
                for (auto& entry : diag_peers) {
                    if (!entry.second.have_last) {
                        entry.second.first_activity = now;
                    }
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
                // Silence is measured from the last datagram received, or from first contact
                // when nothing has ever come back: a one-way link must not read as "no silence".
                const auto silence_since =
                    p.have_last ? p.last_rx
                                : (p.first_activity.time_since_epoch().count() != 0
                                       ? p.first_activity
                                       : now);
                u32 silence_ms = 0;
                if (now >= silence_since) {
                    silence_ms = static_cast<u32>(std::min<long long>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(now - silence_since)
                            .count(),
                        60000));
                }
                samples.push_back(DiagSample{p.addr, p.port, dtx, dtxb, drx, drxb, dgaps,
                                             p.jitter_ms, p.rtt_us, window_ms, silence_ms});
                ++it;
            }
            diag_last_emit = now;
            split_battle_prev = sanctuary_net_diag_battle_active() != 0;
            split_battle_started = battle_started;
        }
        InputWaitEmit();
        InputShapeEmit();
        SplitStateEmit(samples, now);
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
        if (channel == InternalChannel::StateHash) {
            // Own bounded queue: a hash burst evicts only itself and can never evict a
            // handshake/link report/relay assignment.
            if (!state_hash_queue.Push(QueuedPacket{from_addr, from_port, {payload, payload + size}},
                                       size)) {
                LOG_DEBUG(Lib_Net, "P2P state-hash queue full: dropped {}B (queued={}/{}B)",
                          size, state_hash_queue.Size(), state_hash_queue.Bytes());
            }
            return;
        }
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

    // ---- log-only desync check (runtime_desync_check.h) --------------------------------
    //
    // Receive: a 0x25 sample is member-gated and rate-capped here, then queued in its own
    // bounded queue and compared by the matching2 worker. Send: the sampler queues one sample
    // per 60 consumed serials; the game send path drains it to every directly linked member.
    // A relayed pair is not carried in v1 (design §4.3): it is logged `unchecked` and its
    // samples are not compared.

    // One budget per slot index. Two member ids that collide modulo the slot count share that
    // slot's budget: a member change never resets the count (only the 1 s window does), so
    // colliding ids cannot give each other an unlimited stream (R2 round-4 nit 1). The rule is
    // in p2p_state_hash_rate.h so the receive answer is testable without this class.
    bool StateHashRateAllows(u16 member) {
        const auto now_ms = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 std::chrono::steady_clock::now().time_since_epoch())
                                                 .count());
        return P2PStateHashRate::Allows(
            state_hash_rate[member % static_cast<u16>(state_hash_rate.size())], member, now_ms);
    }

    void HandleStateHashDatagram(u32 from_addr, u16 from_port, const u8* payload, size_t size) {
        if (!runtime_desync_check_enabled()) {
            return; // known class, no consumer: never counted as a signaling packet
        }
        if (!IsStateHashPayloadSize(size)) {
            runtime_desync_note_drop(2);
            return;
        }
        const u16 member = MemberForEndpoint(from_addr, from_port);
        if (member == 0) {
            runtime_desync_note_drop(1);
            return;
        }
        if (!StateHashRateAllows(member)) {
            runtime_desync_note_drop(3);
            return;
        }
        if (!PushStateHash(from_addr, from_port, payload, size)) {
            runtime_desync_note_drop(4);
        }
    }

    bool PushStateHash(u32 from_addr, u16 from_port, const u8* payload, size_t size) {
        std::lock_guard lock(internal_mutex);
        return state_hash_queue.Push(QueuedPacket{from_addr, from_port, {payload, payload + size}},
                                     size);
    }

    // Drained by the matching2 worker: compare on the consumer side, never on the network
    // thread. Logging is enqueue-only (net-diag writer).
    void DrainStateHash() {
        if (!runtime_desync_check_enabled()) {
            return;
        }
        for (;;) {
            QueuedPacket packet;
            {
                std::lock_guard lock(internal_mutex);
                if (state_hash_queue.Empty()) {
                    return;
                }
                packet = std::move(state_hash_queue.Front());
                state_hash_queue.PopFront();
            }
            if (!IsStateHashPayloadSize(packet.payload.size())) {
                runtime_desync_note_drop(2);
                continue;
            }
            const u16 member = MemberForEndpoint(packet.source_addr, packet.source_port);
            if (member == 0) {
                runtime_desync_note_drop(1);
                continue;
            }
            runtime_desync_rx(member, packet.source_addr, packet.source_port,
                              packet.payload.data() + kStateHashBodyOffset,
                              packet.payload.size() - kStateHashBodyOffset);
        }
    }

    // Called from the game send path (same thread ownership as the input send): drain the
    // sampler's ring and send each due sample to every directly linked room member.
    void DrainStateHashSends() {
        if (!runtime_desync_check_enabled()) {
            return;
        }
        for (int n = 0; n < 4; ++n) {
            ExmboDesyncSample sample{};
            if (!runtime_desync_tx_next(&sample)) {
                return;
            }
            // Exactly the payload we parse: 5 + 12 = 17 bytes, all written (R2 B1). SendFrame
            // prepends the 4-byte vport header, so the datagram is 21 bytes.
            std::array<u8, kStateHashPayloadSize> frame{};
            BuildStateHashPayload(sample, frame.data());

            P2PRelayPolicy::MemberEntry members[P2PRelayPolicy::kMaxAssignRatePeers];
            P2PRelayPolicy::RuleEntry rules[P2PRelayPolicy::kMaxAssignRatePeers];
            std::size_t member_count = 0;
            std::size_t rule_count = 0;
            u16 self_member = 0;
            {
                std::lock_guard lock(relay_mutex);
                const auto snapshot = relay_core.Snapshot();
                self_member = snapshot.self_member;
                for (std::size_t i = 0;
                     i < snapshot.member_count && member_count < std::size(members); ++i) {
                    members[member_count++] = snapshot.members[i];
                }
                for (std::size_t i = 0; i < snapshot.rule_count && rule_count < std::size(rules);
                     ++i) {
                    rules[rule_count++] = snapshot.rules[i];
                }
            }
            if (member_count == 0) {
                // No roster (relay disabled, or the matching2 pass has not run yet): say so
                // once instead of leaving a match with zero samples and no explanation.
                runtime_desync_note_no_roster();
                continue;
            }
            for (std::size_t i = 0; i < member_count; ++i) {
                const auto& member = members[i];
                if (member.id == 0 || member.id == self_member) {
                    continue;
                }
                bool relayed = false;
                for (std::size_t r = 0; r < rule_count; ++r) {
                    if (rules[r].dst_member == member.id) {
                        relayed = true;
                        break;
                    }
                }
                if (relayed) {
                    // v1 does not carry the check through the relay.
                    runtime_desync_note_unchecked(member.id, member.addr_nbo, member.port_nbo);
                    continue;
                }
                if (!member.active || member.addr_nbo == 0 || member.port_nbo == 0) {
                    // No established direct link (or no known endpoint yet): there is nowhere
                    // to send, so skip rather than fail one SendInternal per sample. The
                    // comment above says "directly linked"; active is that test.
                    continue;
                }
                SendInternal(frame.data(), static_cast<u32>(frame.size()), member.addr_nbo,
                             member.port_nbo);
            }
        }
    }

    // The relay-carried reverse channel as one row per second, only while something moved. The
    // numbers say whether the relay carried the request (`sent`), the answer (`answered`), or
    // neither (`unavailable`/`reply_refused`/`history_miss`/`bad_body`) - the difference between
    // "the fix was never used" and "the fix was used and the route failed" in a field log.
    std::chrono::steady_clock::time_point relay_nack_last_emit{};
    std::array<u64, 7> relay_nack_emitted{};
    void EmitRelayControl() {
        const std::array<u64, 7> counts{
            relay_nacks_sent.load(std::memory_order_relaxed),
            relay_retransmits.load(std::memory_order_relaxed),
            relay_nack_unavailable.load(std::memory_order_relaxed),
            relay_nack_refused.load(std::memory_order_relaxed),
            relay_nack_history_miss.load(std::memory_order_relaxed),
            relay_reply_refused.load(std::memory_order_relaxed),
            nack_bad_body.load(std::memory_order_relaxed)};
        bool moved = false;
        for (std::size_t i = 0; i < counts.size(); ++i) {
            moved = moved || counts[i] != relay_nack_emitted[i];
        }
        if (!moved) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (relay_nack_last_emit.time_since_epoch().count() != 0 &&
            now - relay_nack_last_emit < std::chrono::seconds(1)) {
            return; // one row per second; a movement inside this window is emitted next call
        }
        relay_nack_last_emit = now;
        relay_nack_emitted = counts;
        if (!diag_on.load(std::memory_order_relaxed)) {
            return;
        }
        std::string fields = "\"sent\":" + std::to_string(counts[0]) +
                             ",\"answered\":" + std::to_string(counts[1]) +
                             ",\"unavailable\":" + std::to_string(counts[2]) +
                             ",\"refused\":" + std::to_string(counts[3]) +
                             ",\"history_miss\":" + std::to_string(counts[4]) +
                             ",\"reply_refused\":" + std::to_string(counts[5]) +
                             ",\"bad_body\":" + std::to_string(counts[6]);
        sanctuary_net_diag_event("p2p", "relay_nack", fields.c_str());
    }

    void ReceiveMain() {
#if defined(__linux__) || defined(_WIN32)
        std::vector<u8> buffer(65536);
        while (running.load(std::memory_order_acquire)) {
            InputTickAll();
            DiagEmit(std::chrono::steady_clock::now());
            EmitPeerHealth();
            EmitRelayControl();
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

            u16 source_vport_nbo = 0;
            u16 dest_vport_nbo = 0;
            std::memcpy(&source_vport_nbo, buffer.data(), sizeof(source_vport_nbo));
            std::memcpy(&dest_vport_nbo, buffer.data() + sizeof(source_vport_nbo),
                        sizeof(dest_vport_nbo));

            // The pre-battle RTT probe is transport control, not game traffic: it never reaches
            // the guest and never enters the per-peer diagnostic counters.
            if (P2PProbe::IsProbeVPort(dest_vport_nbo)) {
                HandleProbe(buffer.data(), static_cast<size_t>(rc), from.sin_addr.s_addr,
                            from.sin_port);
                continue;
            }

            DiagOnRecv(from.sin_addr.s_addr, from.sin_port, static_cast<size_t>(rc));
            ProbeSample();
            RefreshObservedEndpoint(from.sin_addr.s_addr, from.sin_port);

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
                // Admit -> classify -> 0x25. The internal-plane policy (the per-source cap) runs
                // before the desync check's own handling, and a non-member 0x25 is dropped by
                // the member gate inside HandleStateHashDatagram: a stranger can neither evict
                // the shared signaling/matching2 control nor reach the desync queue.
                if (!AdmitInternalDatagram(from.sin_addr.s_addr, from.sin_port)) {
                    continue;
                }
                const InternalChannel channel = ClassifyInternalDatagram(payload, payload_size);
                if (channel == InternalChannel::StateHash) {
                    // Own queue + member gate + per-member rate cap (design §4.4/§4.5).
                    HandleStateHashDatagram(from.sin_addr.s_addr, from.sin_port, payload,
                                            payload_size);
                    continue;
                }
                PushInternal(channel, from.sin_addr.s_addr, from.sin_port, payload, payload_size);
                continue;
            }

            // Resolve the destination socket before a channel can exist for it: a game vport
            // that no socket owns must not occupy the bounded channel table, and a sender that
            // never completed the handshake (no authenticated endpoint) is not a room peer.
            // registry -> input is the only nesting order anywhere in this file.
            std::lock_guard lock(registry_mutex);
            P2PSocket* target = game_sockets.Find(dest_vport_nbo);
            if (target == nullptr) {
                LOG_TRACE(Lib_Net, "P2P RX no socket for dst_vport={}", ntohs(dest_vport_nbo));
                continue;
            }
            if (!IsKnownPeer(from.sin_addr.s_addr, from.sin_port)) {
                // H2: a fresh channel would otherwise trust a far-ahead first ordinal from an
                // endpoint that never authenticated. The direct plane accepts only peers the
                // handshake has taught us (the residual is endpoint spoofing inside the room).
                ++input_unknown_source;
                continue;
            }

            // Ordered game plane: the datagram carries [ordinal][flags] in front of the game
            // message. The channel delivers each ordinal exactly once and in order; a datagram
            // that covers a gap may release several payloads at once.
            const bool framed = P2PInputTable::Framed(payload_size, kInputHeaderSize);
            u16 in_ordinal = 0;
            u16 in_flags = 0;
            if (framed) {
                std::memcpy(&in_ordinal, payload, sizeof(in_ordinal));
                std::memcpy(&in_flags, payload + sizeof(in_ordinal), sizeof(in_flags));
            }
            if (framed && (in_flags & P2PInputChannel::kFlagNack) != 0) {
                // A reverse request for our stream on this vport: re-send from the bounded
                // history. The body must be exactly [ordinal][kFlagNack] - four bytes and no
                // other flag - so a request can neither carry a payload nor be answered from a
                // shape the sender did not mean.
                if (!P2PInputWire::IsNackBody(payload, payload_size)) {
                    ++nack_bad_body;
                    continue;
                }
                HandleInputNack(from.sin_addr.s_addr, from.sin_port, dest_vport_nbo,
                                source_vport_nbo, in_ordinal);
                continue;
            }
            // Ordered payloads are admitted and committed inside InputDeliver; only the
            // unordered mirror (and a pre-compat short payload) comes back in `raw`.
            SocketInputSink sink(*target, from.sin_addr.s_addr, from.sin_port, source_vport_nbo);
            std::vector<std::vector<u8>> raw;
            std::vector<u16> nacks;
            P2PInputChannel::Delivery info{};
            if (!InputDeliver(P2PInputDelivery::DirectKey(from.sin_addr.s_addr, from.sin_port,
                                                          dest_vport_nbo),
                              source_vport_nbo, payload, payload_size, &sink, raw, nacks,
                              /*dest_socket=*/true, &info)) {
                // Only a payload too short to carry the prefix may take the legacy path (a
                // pre-compat peer, which the sign-in gate refuses). A parsed frame that could not
                // be delivered is dropped, never handed to the guest with its prefix attached.
                if (!framed) {
                    raw.emplace_back(payload, payload + payload_size);
                } else {
                    ++input_channel_dropped;
                }
            }
            if (info.admission_refused) {
                NoteInputRefused(MemberForEndpoint(from.sin_addr.s_addr, from.sin_port),
                                 info.admission_reason);
            }
            for (u16 missing : nacks) {
                SendInputNackFor(from.sin_addr.s_addr, from.sin_port, dest_vport_nbo,
                                 source_vport_nbo, missing, /*relay_channel=*/false,
                                 /*relay_member=*/0);
            }
            for (const std::vector<u8>& message : raw) {
                try {
                    P2PDatagram packet{};
                    packet.source_addr = from.sin_addr.s_addr;
                    packet.source_port = from.sin_port;
                    packet.source_vport = source_vport_nbo;
                    packet.payload = message;
                    if (!target->EnqueuePacket(std::move(packet))) {
                        LOG_TRACE(Lib_Net, "P2P RX dropping {} bytes for full dst_vport={}",
                                  message.size(), ntohs(dest_vport_nbo));
                        NoteQueueFull(MemberForEndpoint(from.sin_addr.s_addr, from.sin_port));
                        continue;
                    }
                } catch (const std::exception& e) {
                    // A per-socket allocation failure drops this datagram, not the receive thread.
                    LOG_WARNING(Lib_Net, "P2P RX delivery to dst_vport={} failed: {}",
                                ntohs(dest_vport_nbo), e.what());
                    continue;
                } catch (...) {
                    LOG_WARNING(Lib_Net, "P2P RX delivery to dst_vport={} failed",
                                ntohs(dest_vport_nbo));
                    continue;
                }
                // Per-peer input-stream view: only after the raw packet was accepted.
                if (diag_on.load(std::memory_order_relaxed)) {
                    NotePeerDatagram(MemberForEndpoint(from.sin_addr.s_addr, from.sin_port),
                                     message.data(), message.size());
                }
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

    void SetRoomSeatOrder(const u16* ids, u32 count) {
        std::lock_guard lock(seat_mutex);
        seat_order_count = 0;
        if (ids == nullptr) {
            return;
        }
        for (u32 i = 0; i < count && seat_order_count < seat_order.size(); ++i) {
            if (ids[i] != 0) {
                seat_order[seat_order_count++] = ids[i];
            }
        }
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
    // A game message that the transport is about to relay: it is framed exactly like a direct
    // one (one ordinal per send call, plus the two previous gated messages), because the relay
    // member forwards the payload verbatim and the destination must find the same ordered
    // stream on both routes. The channel key is the *advertised* destination endpoint, so a
    // pair that is relayed at the start of a message stream and direct later keeps its ordinal
    // state instead of restarting (see HOW-TO / OI: a route change that also changes the key is
    // still a restart).
    int SendRelayGame(u16 source_vport_nbo, u16 dest_vport_nbo, const void* data, u32 len,
                      u32 channel_addr_nbo, u16 channel_port_nbo, u16 dst_member,
                      u16 relay_member, u32 relay_addr_nbo, u16 relay_port_nbo) {
        std::vector<std::vector<u8>> bodies;
        if (!InputPrepareFrames(channel_addr_nbo, channel_port_nbo, source_vport_nbo,
                                static_cast<const u8*>(data), len, bodies)) {
            ++input_refused;
            return -1;
        }
        return SendRelayBodies(source_vport_nbo, dest_vport_nbo, bodies, dst_member, relay_member,
                               relay_addr_nbo, relay_port_nbo);
    }

    // The relayed wire: [relay vport][dest vport][relay header][prepared body]. One datagram per
    // body, so the destination sees the same ordinals and copies it would see on a direct leg.
    int SendRelayBodies(u16 source_vport_nbo, u16 dest_vport_nbo,
                        const std::vector<std::vector<u8>>& bodies, u16 dst_member,
                        u16 relay_member, u32 relay_addr_nbo, u16 relay_port_nbo) {
        P2PRelayPolicy::Header header{};
        const u16 self_member = RelaySelfMember();
        RelaySelfEndpoint(&header.src_addr_nbo, &header.src_port_nbo);
        header.src_member = self_member;
        header.dst_member = dst_member;
        header.relay_member = relay_member;
        header.src_vport = source_vport_nbo;
        const u16 relay_vport = P2PRelayPolicy::kRelayVPort;
        sockaddr_in relay_dest{};
        relay_dest.sin_family = AF_INET;
        relay_dest.sin_addr.s_addr = relay_addr_nbo;
        relay_dest.sin_port = relay_port_nbo;
        u64 sent_bytes = 0;
        for (const std::vector<u8>& body : bodies) {
            const size_t size = kVPortHeaderSize + sizeof(header) + body.size();
            if (size > kMaxUdpPayload) {
                // A relayed datagram carries 20 more bytes than a direct one; refuse it here
                // instead of fragmenting or truncating.
                if (!relay_oversize_logged.exchange(true)) {
                    LOG_WARNING(Lib_Net, "P2P relay: refusing a {} byte game datagram (too large)",
                                size);
                }
                ++relay_oversize;
                return -1;
            }
            std::vector<u8> out(size);
            std::memcpy(out.data(), &relay_vport, sizeof(relay_vport));
            std::memcpy(out.data() + sizeof(relay_vport), &dest_vport_nbo, sizeof(dest_vport_nbo));
            std::memcpy(out.data() + kVPortHeaderSize, &header, sizeof(header));
            if (!body.empty()) {
                std::memcpy(out.data() + kVPortHeaderSize + sizeof(header), body.data(),
                            body.size());
            }
            const auto relay_rc =
                ::sendto(host_socket, reinterpret_cast<const char*>(out.data()),
                         static_cast<int>(out.size()), 0,
                         reinterpret_cast<const sockaddr*>(&relay_dest), sizeof(relay_dest));
            if (relay_rc < 0) {
                LOG_DEBUG(Lib_Net, "P2P relay sendto failed error={} member={} relay={}",
                          LastSocketError(), dst_member, relay_member);
                return -1;
            }
            sent_bytes += out.size();
        }
        {
            std::lock_guard lock(relay_mutex);
            relay_core.RecordSend(dst_member, relay_member);
        }
        if (!relay_send_logged.exchange(true)) {
            LOG_INFO(Lib_Net,
                     "P2P: relaying game traffic for an unreachable member through a room peer");
        }
        DiagOnSend(relay_dest.sin_addr.s_addr, relay_dest.sin_port,
                   static_cast<size_t>(sent_bytes));
        sanctuary_net_diag_input_net_send(static_cast<uint32_t>(sent_bytes));
        return 0; // bytes are the caller's message length, not the wire total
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
                      u32* relay_addr_nbo, u16* relay_port_nbo,
                      P2PRelayPolicy::DropReason* refusal = nullptr) {
        std::lock_guard lock(relay_mutex);
        P2PRelayTransport::SendPlan plan{};
        if (!relay_core.PrepareSend(dest_addr_nbo, dest_port_nbo, RelayNowMs(), &plan)) {
            if (refusal != nullptr) {
                *refusal = plan.refusal;
            }
            // A known destination whose relay plan was refused still has an id for the counters.
            if (dst_member != nullptr) {
                *dst_member = plan.dst_member;
            }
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
            NoteRelaySeen();
            // The relayed route carries the same ordered game plane as a direct one: the origin
            // framed the message with its ordinal (and its two previous copies) and the relay
            // member forwards those bytes verbatim, so the same channel reassembles it here. A
            // payload that is not a well-formed frame falls back to raw delivery, exactly like
            // the direct path.
            const bool framed = P2PInputTable::Framed(result.delivery.payload_size,
                                                      kInputHeaderSize);
            u16 in_ordinal = 0;
            u16 in_flags = 0;
            if (framed) {
                std::memcpy(&in_ordinal, result.delivery.payload, sizeof(in_ordinal));
                std::memcpy(&in_flags, result.delivery.payload + sizeof(in_ordinal),
                            sizeof(in_flags));
            }
            if (framed && (in_flags & P2PInputChannel::kFlagNack) != 0) {
                // A relayed reverse request. The core already refused any shape but the 4-byte
                // NACK at the relay; this copy is checked again here because neither end trusts
                // the other's validation. A malformed one is counted and dropped: never
                // answered, never delivered to the guest, never used to move the cursor.
                if (!P2PInputWire::IsNackBody(result.delivery.payload,
                                              result.delivery.payload_size)) {
                    ++nack_bad_body;
                    sanctuary_net_diag_input_net_recv(static_cast<uint32_t>(size));
                    return;
                }
                HandleRelayInputNack(header, result.delivery,
                                     P2PInputWire::NackOrdinal(result.delivery.payload));
                sanctuary_net_diag_input_net_recv(static_cast<uint32_t>(size));
                return;
            }
            std::vector<std::vector<u8>> raw;
            std::vector<u16> nacks;
            P2PInputChannel::Delivery info{};
            bool admitted_any = false;
            {
                // Same rule as the direct plane: resolve the destination socket before a channel
                // can exist for it. The relay frame carries the dest vport itself, so without
                // this a granted relay could fill the shared channel table with vports no local
                // game socket owns and starve every real channel (R2 pass-2 H1). The ordered
                // admission and the raw fallback both run under this one registry hold, so a
                // close/unregister cannot interleave with the commit.
                std::lock_guard lock(registry_mutex);
                P2PSocket* target = game_sockets.Find(result.delivery.dest_vport);
                if (target == nullptr) {
                    ++relay_no_socket;
                    sanctuary_net_diag_input_net_recv(static_cast<uint32_t>(size));
                    return;
                }
                SocketInputSink sink(*target, result.delivery.src_addr_nbo,
                                     result.delivery.src_port_nbo, result.delivery.src_vport);
                const bool ordered = InputDeliver(
                    P2PInputDelivery::RelayKey(result.delivery.src_addr_nbo,
                                               result.delivery.src_port_nbo,
                                               result.delivery.dest_vport),
                    result.delivery.src_vport, result.delivery.payload,
                    result.delivery.payload_size, &sink, raw, nacks, /*dest_socket=*/true,
                    &info, header.src_member, header.relay_member);
                if (!ordered) {
                    raw.emplace_back(result.delivery.payload,
                                     result.delivery.payload + result.delivery.payload_size);
                }
                admitted_any = info.accepted != 0;
                for (const std::vector<u8>& message : raw) {
                    try {
                        P2PDatagram packet{};
                        packet.source_addr = result.delivery.src_addr_nbo;
                        packet.source_port = result.delivery.src_port_nbo;
                        packet.source_vport = result.delivery.src_vport;
                        packet.payload = message;
                        if (!target->EnqueuePacket(std::move(packet))) {
                            NoteQueueFull(header.src_member);
                            continue;
                        }
                    } catch (const std::exception& e) {
                        LOG_WARNING(Lib_Net, "P2P relay delivery to dst_vport={} failed: {}",
                                    ntohs(result.delivery.dest_vport), e.what());
                        continue;
                    } catch (...) {
                        LOG_WARNING(Lib_Net, "P2P relay delivery to dst_vport={} failed",
                                    ntohs(result.delivery.dest_vport));
                        continue;
                    }
                    admitted_any = true;
                    // Relayed input is stamped per source member exactly like a direct datagram,
                    // so the per-peer view covers both paths; only after acceptance.
                    if (diag_on.load(std::memory_order_relaxed)) {
                        NotePeerDatagram(header.src_member, message.data(), message.size());
                    }
                }
                if (admitted_any && !relay_deliver_logged.exchange(true)) {
                    LOG_INFO(Lib_Net, "P2P: relayed game traffic delivered locally");
                }
            }
            if (info.admission_refused) {
                NoteInputRefused(header.src_member, info.admission_reason);
            }
            for (u16 missing : nacks) {
                // This channel was carried by the relay, so its requests go back the same way
                // (SendInputNackFor keeps the direct datagram as the fallback).
                SendInputNackFor(result.delivery.src_addr_nbo, result.delivery.src_port_nbo,
                                 result.delivery.dest_vport, result.delivery.src_vport, missing,
                                 /*relay_channel=*/true, header.relay_member);
            }
            // Relayed game traffic from a member is live evidence that its endpoint works; only
            // when at least one payload was accepted.
            if (admitted_any) {
                if (auto* hook = g_relay_delivered_hook.load(std::memory_order_acquire)) {
                    hook(result.delivery.src_addr_nbo, result.delivery.src_port_nbo);
                }
            }
            sanctuary_net_diag_input_net_recv(static_cast<uint32_t>(size));
            return;
        }
        if (result.kind != P2PRelayTransport::Result::Kind::kForward) {
            // A relay frame that was refused. Counted per peer and reason so a silent transient on
            // the relayed path shows up in net-diag and in one rate-limited log line.
            NoteRelayDrop(result.peer != 0 ? result.peer : header.dst_member, result.reason);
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
            NoteRelayDrop(header.dst_member, P2PRelayPolicy::DropReason::kForwardSend);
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
    // Desync check: its own bounded queue (64 packets / 64 KiB), away from the shared
    // 341-packet channels. Guarded by internal_mutex, like internal_queues.
    P2PBoundedQueue<QueuedPacket> state_hash_queue{kP2PStateHashQueueLimits};
    std::array<P2PStateHashRate::Slot, P2PRelayPolicy::kMaxAssignRatePeers> state_hash_rate{};

    // Diagnostics (off unless EXMBO_NET_DIAGNOSTICS=1 at Start()).
    std::atomic<bool> diag_on{false};
    std::mutex diag_mutex;
    std::unordered_map<u64, DiagPeer> diag_peers;
    std::chrono::steady_clock::time_point diag_last_emit{};

    // ---- relay-path and input-stream accounting (issue: silent relay drops) ----------------
    //
    // Every relay refusal used to be a LOG_DEBUG at best, so the 2026-12-09 2v2 divergence (which
    // split the room exactly along the clients holding an outbound relay rule) could not be
    // attributed to a drop. Counted per peer member id and per reason; the counters are bounded
    // (kMaxRelayStatPeers entries, oldest dropped) and the report is rate-limited to 1 Hz.
    struct PeerHealth {
        u16 member = 0;
        u32 drops[static_cast<std::size_t>(P2PRelayPolicy::DropReason::kCount)]{};
        u32 queue_full = 0;       // this client's game-socket queue refused a datagram from it
        u32 send_no_route = 0;    // a relay was needed but no plan could be produced
        u32 not_input_shaped = 0; // game datagrams that were not the documented input packet
        u32 emitted_drops[static_cast<std::size_t>(P2PRelayPolicy::DropReason::kCount)]{};
        u32 emitted_queue_full = 0;
        u32 emitted_send_no_route = 0;
        u32 emitted_not_input_shaped = 0;
        P2PInputWindow::Stats input{};
        P2PInputWindow::Stats emitted_input{};
        std::chrono::steady_clock::time_point last_activity{};
    };
    static constexpr std::size_t kMaxRelayStatPeers = 64;
    std::mutex health_mutex;
    std::vector<PeerHealth> health; // linear map, bounded by kMaxRelayStatPeers

    PeerHealth* HealthLocked(u16 member) {
        if (member == 0) {
            return nullptr;
        }
        for (auto& e : health) {
            if (e.member == member) {
                return &e;
            }
        }
        if (health.size() >= kMaxRelayStatPeers) {
            // Bounded, but never refuse a new peer: evicting the least recently active entry keeps
            // a header-supplied-id flood from starving the real peers for the session (N5-1).
            PeerHealth& reused = health[P2PHealth::OldestIndex(health)];
            reused = PeerHealth{};
            reused.member = member;
            return &reused;
        }
        health.emplace_back();
        health.back().member = member;
        return &health.back();
    }

    void NoteRelayDrop(u16 member, P2PRelayPolicy::DropReason reason) {
        if (member == 0 || reason == P2PRelayPolicy::DropReason::kNone ||
            reason >= P2PRelayPolicy::DropReason::kCount) {
            return;
        }
        std::lock_guard lock(health_mutex);
        if (PeerHealth* e = HealthLocked(member)) {
            ++e->drops[static_cast<std::size_t>(reason)];
            e->last_activity = std::chrono::steady_clock::now();
        }
    }

    // A relay was needed (a rule exists, the pair is not directly linked) but no plan came out:
    // the game datagram is lost, which is the relay-only failure the direct path does not have.
    void NoteSendNoRoute(u16 member, P2PRelayPolicy::DropReason reason) {
        if (member == 0) {
            return;
        }
        std::lock_guard lock(health_mutex);
        if (PeerHealth* e = HealthLocked(member)) {
            ++e->send_no_route;
            if (reason != P2PRelayPolicy::DropReason::kNone &&
                reason < P2PRelayPolicy::DropReason::kCount) {
                ++e->drops[static_cast<std::size_t>(reason)];
            }
            e->last_activity = std::chrono::steady_clock::now();
        }
    }

    void NoteQueueFull(u16 member) {
        if (member == 0) {
            return;
        }
        std::lock_guard lock(health_mutex);
        if (PeerHealth* e = HealthLocked(member)) {
            ++e->queue_full;
            e->last_activity = std::chrono::steady_clock::now();
        }
    }

    // A named, rate-limited refusal from the ordered admission. The member id is the numeric
    // room id (the split log already carries it as an alias); no address, port or key is logged.
    void NoteInputRefused(u16 member, int reason) {
        const u64 total = ++input_admission_refused;
        const auto result = static_cast<P2PInputDelivery::Result>(reason);
        const s64 now = RelayNowMs();
        s64 last = last_input_refused_log_ms.load(std::memory_order_relaxed);
        if (last != 0 && now - last < 1000) {
            return;
        }
        if (!last_input_refused_log_ms.compare_exchange_strong(last, now)) {
            return;
        }
        LOG_DEBUG(Lib_Net, "P2P input admission refused member={} reason={} refused_total={}",
                  member, P2PInputDelivery::Name(result), total);
    }

    // Per-peer input stream view: only the documented 20x16 B + u32 packet is parsed. A game
    // datagram that is not that shape is counted instead of guessed at, so the next session shows
    // the real size if the battle core fragments it.
    void NotePeerDatagram(u16 member, const u8* payload, size_t size) {
        if (member == 0 || payload == nullptr) {
            return;
        }
        u32 base = 0;
        std::lock_guard lock(health_mutex);
        PeerHealth* e = HealthLocked(member);
        if (e == nullptr) {
            return;
        }
        if (!P2PInputWindow::ReadBaseFrame(payload, size, &base)) {
            ++e->not_input_shaped;
            e->last_activity = std::chrono::steady_clock::now();
            return;
        }
        P2PInputWindow::Feed(e->input, base);
        e->last_activity = std::chrono::steady_clock::now();
    }

    // Which room member a UDP endpoint belongs to, for attributing a direct (non-relay) game
    // datagram. Returns 0 when the endpoint is not a current member (before the first snapshot).
    u16 MemberForEndpoint(u32 addr_nbo, u16 port_nbo) {
        std::lock_guard lock(relay_mutex);
        const auto snapshot = relay_core.Snapshot();
        const auto* member = P2PRelayPolicy::FindMemberByEndpoint(snapshot, addr_nbo, port_nbo);
        return member != nullptr ? member->id : 0;
    }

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

    // One record per peer per second while anything was dropped for it: a rate-limited log line
    // (visible without the net-diag switch) and, when diagnostics are on, the same numbers as a
    // net-diag event. Silent drops were the whole problem the 2026-12-09 session could not answer.
    std::chrono::steady_clock::time_point health_last_emit{};
    void EmitPeerHealth() {
        const auto now = std::chrono::steady_clock::now();
        if (health_last_emit.time_since_epoch().count() != 0 &&
            now - health_last_emit < std::chrono::seconds(1)) {
            return;
        }
        health_last_emit = now;
        const bool emit_diag = diag_on.load(std::memory_order_relaxed);
        struct Report {
            u16 member = 0;
            u32 drops = 0;
            u32 queue_full = 0;
            u32 send_no_route = 0;
            u32 not_input_shaped = 0;
            P2PInputWindow::Stats input{};
            std::string reasons;
        };
        std::vector<Report> reports;
        {
            std::lock_guard lock(health_mutex);
            for (auto& e : health) {
                u32 total = 0;
                std::string reasons;
                for (std::size_t r = 0; r < static_cast<std::size_t>(
                                                 P2PRelayPolicy::DropReason::kCount);
                     ++r) {
                    const u32 delta = e.drops[r] - e.emitted_drops[r];
                    if (delta == 0) {
                        continue;
                    }
                    e.emitted_drops[r] = e.drops[r];
                    total += delta;
                    if (!reasons.empty()) {
                        reasons += ',';
                    }
                    reasons += P2PRelayPolicy::DropReasonName(
                        static_cast<P2PRelayPolicy::DropReason>(r));
                    reasons += ':';
                    reasons += std::to_string(delta);
                }
                const u32 queue_full = e.queue_full - e.emitted_queue_full;
                const u32 send_no_route = e.send_no_route - e.emitted_send_no_route;
                const u32 not_input_shaped = e.not_input_shaped - e.emitted_not_input_shaped;
                const bool input_changed =
                    e.input.highest != e.emitted_input.highest ||
                    e.input.frames_missed != e.emitted_input.frames_missed ||
                    e.input.duplicates != e.emitted_input.duplicates ||
                    e.input.windows != e.emitted_input.windows;
                if (!P2PHealth::ShouldEmit(total, queue_full, send_no_route, not_input_shaped,
                                           input_changed)) {
                    continue;
                }
                e.emitted_queue_full = e.queue_full;
                e.emitted_send_no_route = e.send_no_route;
                e.emitted_not_input_shaped = e.not_input_shaped;
                e.emitted_input = e.input;
                reports.push_back(Report{e.member, total, queue_full, send_no_route,
                                         not_input_shaped, e.input, std::move(reasons)});
            }
        }
        if (reports.empty()) {
            return;
        }
        // Per-peer structured records when net-diag asked for them; they go to the bounded diag
        // queue, not the log. The human-readable line is one per interval overall (N5-1): a
        // spoofed relay stream can create many peers, and a line per peer is a cheap log
        // amplifier.
        if (emit_diag) {
            for (const auto& r : reports) {
                const std::string member_alias = sanctuary_net_diag_alias("member", r.member);
                const std::string fields =
                    "\"member\":\"" + member_alias + "\",\"dropped\":" +
                    std::to_string(r.drops) + ",\"reasons\":\"" + r.reasons +
                    "\",\"queue_full\":" + std::to_string(r.queue_full) +
                    ",\"send_no_route\":" + std::to_string(r.send_no_route) +
                    ",\"input_frame\":" + std::to_string(r.input.highest) +
                    ",\"input_gaps\":" + std::to_string(r.input.frames_missed) +
                    ",\"input_dups\":" + std::to_string(r.input.duplicates) +
                    ",\"input_windows\":" + std::to_string(r.input.windows) +
                    ",\"not_input_shaped\":" + std::to_string(r.not_input_shaped);
                sanctuary_net_diag_event("signaling", "relay_peer", fields.c_str());
            }
        }
        u32 all_drops = 0, all_queue = 0, all_route = 0, all_shaped = 0;
        std::string detail;
        constexpr std::size_t kDetailPeers = 8;
        for (std::size_t i = 0; i < reports.size(); ++i) {
            const auto& r = reports[i];
            all_drops += r.drops;
            all_queue += r.queue_full;
            all_route += r.send_no_route;
            all_shaped += r.not_input_shaped;
            if (i >= kDetailPeers) continue;
            detail += detail.empty() ? "" : "; ";
            detail += "member " + std::to_string(r.member);
            if (!r.reasons.empty()) detail += " [" + r.reasons + "]";
            if (r.queue_full) detail += " queue_full=" + std::to_string(r.queue_full);
            if (r.send_no_route) detail += " send_no_route=" + std::to_string(r.send_no_route);
            if (r.not_input_shaped) detail += " not_input_shaped=" + std::to_string(r.not_input_shaped);
            detail += " input=" + std::to_string(r.input.highest) + "/gaps=" +
                      std::to_string(r.input.frames_missed) + "/dups=" +
                      std::to_string(r.input.duplicates);
        }
        if (reports.size() > kDetailPeers) {
            detail += "; +" + std::to_string(reports.size() - kDetailPeers) + " more peer(s)";
        }
        LOG_INFO(Lib_Net,
                 "P2P relay: {} peer(s) lost {} frame(s), queue_full={} send_no_route={} "
                 "not_input_shaped={} ({})",
                 reports.size(), all_drops, all_queue, all_route, all_shaped, detail);
    }
};
int P2PTransport::ConnectionClass(SanctuaryNetConnectionClass* out, u32 size) {
    // The versioned entry point validates the caller's size and ABI before any write; the fill
    // logic is the same P2PProbe::FillClass the canary test drives.
    return P2PProbeWiring::FillClass(probe, probe_mutex, out, size, NowUs());
}

void P2PTransport::DiagSetPeerRtt(u32 addr, u16 port, s32 rtt_us) {
    ProbeSetRtt(addr, port, rtt_us); // always: the connection class reads this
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

int P2PSocket::fstat(Libraries::Kernel::OrbisKernelStat* stat) {
    LOG_DEBUG(Lib_Net, "P2P fstat called");
    return 0;
}

bool P2PSocket::CanEnqueue(std::size_t bytes) const {
    std::lock_guard lock(receive_mutex);
    if (!valid.load(std::memory_order_acquire)) {
        return false;
    }
    // Same no-eviction semantics as the authoritative EnqueuePacket: this socket's own queued
    // bytes count, and a full queue is a refusal, not an eviction.
    return receive_queue.CanFitNoEvict(1, bytes) && g_game_socket_bytes.HasRoom(bytes);
}

void P2PSocket::SignalReadable(bool was_empty) {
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

bool P2PSocket::EnqueuePacket(P2PDatagram packet) {
    std::lock_guard lock(receive_mutex);
    if (!valid) {
        return false;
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
        return false;
    }
    if (!receive_queue.PushNoEvict(std::move(packet), bytes)) {
        LOG_DEBUG(Lib_Net,
                  "P2P virtual socket queue refused {} bytes (queued {}/{}B, rejected {}/{})",
                  bytes, receive_queue.Size(), receive_queue.Bytes(),
                  receive_queue.Stats().rejected_packets,
                  receive_queue.Stats().rejected_bytes);
        return false; // the reservation releases on return
    }
    reservation.Commit();
    SignalReadable(was_empty);
    return true;
}

P2PInputDelivery::Limits P2PSocket::InputLimits() const {
    std::lock_guard lock(receive_mutex);
    return P2PInputDelivery::Limits{receive_queue.Limits().max_packets,
                                    receive_queue.Limits().max_bytes,
                                    g_game_socket_bytes.Limit()};
}

P2PInputDelivery::State P2PSocket::InputState() const {
    std::lock_guard lock(receive_mutex);
    return P2PInputDelivery::State{receive_queue.Size(), receive_queue.Bytes(),
                                   g_game_socket_bytes.Used(),
                                   valid.load(std::memory_order_acquire)};
}

P2PInputDelivery::Result P2PSocket::TryEnqueueInputBatch(
    std::vector<std::vector<u8>>&& payloads, u32 source_addr, u16 source_port, u16 source_vport,
    std::size_t* accepted) {
    std::lock_guard lock(receive_mutex);
    if (accepted == nullptr) {
        return P2PInputDelivery::Result::Error;
    }
    *accepted = 0;
    if (!valid.load(std::memory_order_acquire)) {
        return P2PInputDelivery::Result::Closed;
    }
    const bool was_empty = receive_queue.Empty();
    std::vector<P2PDatagram> packets;
    packets.reserve(payloads.size());
    std::vector<std::size_t> sizes;
    sizes.reserve(payloads.size());
    for (std::vector<u8>& payload : payloads) {
        P2PDatagram packet{};
        packet.source_addr = source_addr;
        packet.source_port = source_port;
        packet.source_vport = source_vport;
        sizes.push_back(payload.size());
        packet.payload = std::move(payload);
        packets.push_back(std::move(packet));
    }
    const P2PInputDelivery::Result result = P2PInputDelivery::PushQueueBatch(
        receive_queue, g_game_socket_bytes, std::move(packets), std::move(sizes), accepted);
    if (result == P2PInputDelivery::Result::Ok) {
        SignalReadable(was_empty);
    }
    return result;
}

u16 GetP2PConfiguredPort() {
    return P2PTransport::Instance().PhysicalPort();
}

void SetP2PSelfEndpoint(u32 addr_nbo, u16 port_nbo) {
    P2PTransport::Instance().SetSelfEndpoint(addr_nbo, port_nbo);
}

void P2PAddKnownPeerEndpoint(u32 addr_nbo, u16 port_nbo) {
    // Known-peer and rewrite state only: an endpoint the handshake merely learned (a NAT
    // mapping) is a valid source and send target, but it is not a room member.
    P2PTransport::Instance().AddKnownPeer(addr_nbo, port_nbo);
}

void P2PAddProbeMember(u32 addr_nbo, u16 port_nbo) {
    // The matching layer names a room participant: one identity, rekeying any older endpoint the
    // server redirected to this one.
    P2PTransport::Instance().ProbeAddMember(addr_nbo, port_nbo);
}

void P2PClearPeerEndpoint(u32 signaled_addr_nbo, u16 signaled_port_nbo) {
    P2PTransport::Instance().ClearPeerEndpoint(signaled_addr_nbo, signaled_port_nbo);
    P2PTransport::Instance().ProbeRemovePeer(signaled_addr_nbo, signaled_port_nbo);
}

void P2PClearPeerEndpoints() {
    P2PTransport::Instance().ClearPeerEndpoints();
    P2PTransport::Instance().ProbeReset();
}

void P2PResetPeerInput(u32 addr_nbo, u16 port_nbo) {
    P2PTransport::Instance().ResetPeerInput(addr_nbo, port_nbo);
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

// Desync check (log-only): compare every queued 0x25 sample. Called from the matching2 worker,
// which already owns the same bounded queue discipline; no new thread.
void P2PDrainStateHash() {
    P2PTransport::Instance().DrainStateHashQueue();
}

void P2PSetPeerRtt(u32 addr, u16 port, s32 rtt_us) {
    P2PTransport::Instance().DiagSetPeerRtt(addr, port, rtt_us);
}

// The module is built with -fvisibility=hidden and the version script can only export a symbol
// that is visible, so this carries the same attribute as the runtime's other entry points
// (bbnet_glue.cpp). Without it the export list is right but the symbol stays local.
extern "C" __attribute__((visibility("default"))) int exmbonet_connection_class_v3(
    SanctuaryNetConnectionClass* out, uint32_t size) {
    if (out == nullptr || size < sizeof(SanctuaryNetConnectionClass)) {
        return -1; // no write: the caller's buffer is short or older
    }
    return P2PTransport::Instance().ConnectionClass(out, size);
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

void P2PSetRoomSeatOrder(const u16* ids, u32 count) {
    P2PTransport::Instance().SetRoomSeatOrder(ids, count);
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
