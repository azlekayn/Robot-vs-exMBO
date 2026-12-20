// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <mutex>

#ifdef _WIN32
#define _WINSOCK_DEPRECATED_NO_WARNINGS
// clang-format off
#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
#include <iphlpapi.h>
#include <mstcpip.h>
// clang-format on
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#include "shadnet/winsock_ref.h"
typedef SOCKET net_socket;
typedef int socklen_t;
inline net_socket CreateSocketEx(int domain, int type, int protocol, DWORD flags = 0) {
    SOCKET s = WSASocketW(domain, type, protocol, nullptr, 0, flags | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s != INVALID_SOCKET && type == SOCK_DGRAM) {
        BOOL off = FALSE;
        DWORD bytes = 0;
        (void)WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof(off), nullptr, 0, &bytes, nullptr,
                       nullptr);
    }
    return s;
}
inline void SecureAcceptedSocket(net_socket s) {
    if (s != INVALID_SOCKET) {
        SetHandleInformation(reinterpret_cast<HANDLE>(s), HANDLE_FLAG_INHERIT, 0);
    }
}
namespace Libraries::Net {
inline bool EnsureWinsock() { return SanctuaryWinsock::Add(); }
inline void ReleaseWinsock() { SanctuaryWinsock::Release(); }
} // namespace Libraries::Net
#ifndef LPFN_WSASENDMSG
typedef INT(PASCAL* LPFN_WSASENDMSG)(SOCKET s, LPWSAMSG lpMsg, DWORD dwFlags,
                                     LPDWORD lpNumberOfBytesSent, LPWSAOVERLAPPED lpOverlapped,
                                     LPWSAOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine);
#endif
#ifndef WSAID_WSASENDMSG
static const GUID WSAID_WSASENDMSG = {
    0xa441e712, 0x754f, 0x43ca, {0x84, 0xa7, 0x0d, 0xee, 0x44, 0xcf, 0x60, 0x6d}};
#endif
#ifndef LPFN_WSARECVMSG
typedef INT(PASCAL* LPFN_WSARECVMSG)(SOCKET s, LPWSAMSG lpMsg, LPDWORD lpdwNumberOfBytesRecvd,
                                     LPWSAOVERLAPPED lpOverlapped,
                                     LPWSAOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine);
#endif

#ifndef WSAID_WSARECVMSG
static const GUID WSAID_WSARECVMSG = {
    0xf689d7c8, 0x6f1f, 0x436b, {0x8a, 0x53, 0xe5, 0x4f, 0xe3, 0x51, 0xc3, 0x22}};
#endif
#else
#include <cerrno>
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int net_socket;
inline net_socket CreateSocketEx(int domain, int type, int protocol, unsigned = 0) {
    return ::socket(domain, type, protocol);
}
inline void SecureAcceptedSocket(net_socket) {}
#endif
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <vector>
#include "net.h"
#include "p2p_input_delivery.h"
#include "p2p_relay_policy.h"
#include "p2p_queue.h"

namespace Libraries::Kernel {
struct OrbisKernelStat;
}

namespace Libraries::Net {

struct Socket;

typedef std::shared_ptr<Socket> SocketPtr;

struct OrbisNetLinger {
    s32 l_onoff;
    s32 l_linger;
};
struct Socket {
    explicit Socket(int domain, int type, int protocol) : socket_type(type) {}
    virtual ~Socket() = default;
    virtual bool IsValid() const = 0;
    virtual int Close() = 0;
    virtual int SetSocketOptions(int level, int optname, const void* optval, u32 optlen) = 0;
    virtual int GetSocketOptions(int level, int optname, void* optval, u32* optlen) = 0;
    virtual int Bind(const OrbisNetSockaddr* addr, u32 addrlen) = 0;
    virtual int Listen(int backlog) = 0;
    virtual int SendMessage(const OrbisNetMsghdr* msg, int flags) = 0;
    virtual int SendPacket(const void* msg, u32 len, int flags, const OrbisNetSockaddr* to,
                           u32 tolen) = 0;
    virtual SocketPtr Accept(OrbisNetSockaddr* addr, u32* addrlen) = 0;
    virtual int ReceiveMessage(OrbisNetMsghdr* msg, int flags) = 0;
    virtual int ReceivePacket(void* buf, u32 len, int flags, OrbisNetSockaddr* from,
                              u32* fromlen) = 0;
    virtual int Connect(const OrbisNetSockaddr* addr, u32 namelen) = 0;
    virtual int GetSocketAddress(OrbisNetSockaddr* name, u32* namelen) = 0;
    virtual int GetPeerName(OrbisNetSockaddr* addr, u32* namelen) = 0;
    virtual int fstat(Libraries::Kernel::OrbisKernelStat* stat) = 0;
    virtual std::optional<net_socket> Native() = 0;
    std::mutex m_mutex;
    mutable std::mutex receive_mutex; // P2PSocket::CanEnqueue is const
    int socket_type;
};

struct PosixSocket : public Socket {
    net_socket sock;
    int sockopt_so_connecttimeo = 0;
    int sockopt_so_reuseport = 0;
    int sockopt_so_onesbcast = 0;
    int sockopt_so_usecrypto = 0;
    int sockopt_so_usesignature = 0;
    int sockopt_so_nbio = 0;
    int sockopt_ip_ttlchk = 0;
    int sockopt_ip_maxttl = 0;
    int sockopt_tcp_mss_to_advertise = 0;
    int socket_type;
    explicit PosixSocket(int domain, int type, int protocol)
        : Socket(domain, type, protocol), sock(CreateSocketEx(domain, type, protocol)) {
        socket_type = type;
    }
    explicit PosixSocket(net_socket sock) : Socket(0, 0, 0), sock(sock) {}
    bool IsValid() const override;
    int Close() override;
    int SetSocketOptions(int level, int optname, const void* optval, u32 optlen) override;
    int GetSocketOptions(int level, int optname, void* optval, u32* optlen) override;
    int Bind(const OrbisNetSockaddr* addr, u32 addrlen) override;
    int Listen(int backlog) override;
    int SendMessage(const OrbisNetMsghdr* msg, int flags) override;
    int SendPacket(const void* msg, u32 len, int flags, const OrbisNetSockaddr* to,
                   u32 tolen) override;
    int ReceiveMessage(OrbisNetMsghdr* msg, int flags) override;
    int ReceivePacket(void* buf, u32 len, int flags, OrbisNetSockaddr* from, u32* fromlen) override;
    SocketPtr Accept(OrbisNetSockaddr* addr, u32* addrlen) override;
    int Connect(const OrbisNetSockaddr* addr, u32 namelen) override;
    int GetSocketAddress(OrbisNetSockaddr* name, u32* namelen) override;
    int GetPeerName(OrbisNetSockaddr* addr, u32* namelen) override;
    int fstat(Libraries::Kernel::OrbisKernelStat* stat) override;
    std::optional<net_socket> Native() override {
        return sock;
    }
};

struct P2PDatagram {
    u32 source_addr{};
    u16 source_port{};
    u16 source_vport{};
    std::vector<u8> payload;
};

struct P2PSocket : public Socket {
    explicit P2PSocket(int domain, int type, int protocol);
    ~P2PSocket() override;
    bool IsValid() const override {
        // Close() writes valid from the guest's close path while another thread may poll it.
        return valid.load(std::memory_order_acquire);
    }
    int Close() override;
    int SetSocketOptions(int level, int optname, const void* optval, u32 optlen) override;
    int GetSocketOptions(int level, int optname, void* optval, u32* optlen) override;
    int Bind(const OrbisNetSockaddr* addr, u32 addrlen) override;
    int Listen(int backlog) override;
    int SendMessage(const OrbisNetMsghdr* msg, int flags) override;
    int SendPacket(const void* msg, u32 len, int flags, const OrbisNetSockaddr* to,
                   u32 tolen) override;
    int ReceiveMessage(OrbisNetMsghdr* msg, int flags) override;
    int ReceivePacket(void* buf, u32 len, int flags, OrbisNetSockaddr* from, u32* fromlen) override;
    SocketPtr Accept(OrbisNetSockaddr* addr, u32* addrlen) override;
    int Connect(const OrbisNetSockaddr* addr, u32 namelen) override;
    int GetSocketAddress(OrbisNetSockaddr* name, u32* namelen) override;
    int GetPeerName(OrbisNetSockaddr* addr, u32* namelen) override;
    int fstat(Libraries::Kernel::OrbisKernelStat* stat) override;
    std::optional<net_socket> Native() override {
#ifdef _WIN32
        if (readiness_fd != INVALID_SOCKET) {
            return readiness_fd;
        }
#elif defined(__linux__)
        if (readiness_fd >= 0) {
            return readiness_fd;
        }
#endif
        return {};
    }

    // Called by the shared UDP transport after it demultiplexes a virtual port.
    bool EnqueuePacket(P2PDatagram packet);
    // F4: cheap preflight so the transport does not copy a payload that the bounded queue and
    // process-wide budget would drop. EnqueuePacket still performs the authoritative reserve.
    bool CanEnqueue(std::size_t bytes) const;
    // Ordered input: the transaction shared with the tests (P2PInputDelivery::PushQueueBatch).
    // The sink must stay under receive_mutex for the whole plan/reserve/push/commit operation.
    P2PInputDelivery::Limits InputLimits() const;
    P2PInputDelivery::State InputState() const;
    P2PInputDelivery::Result TryEnqueueInputBatch(std::vector<std::vector<u8>>&& payloads,
                                                  u32 source_addr, u16 source_port,
                                                  u16 source_vport, std::size_t* accepted);

private:
    std::atomic<bool> valid{true};
    bool bound{false};
    bool connected{false};
    OrbisNetSockaddrIn local_addr{};
    OrbisNetSockaddrIn peer_addr{};

    int sockopt_so_nbio{0};
    int sockopt_so_usecrypto{0};
    int sockopt_so_usesignature{0};
    std::map<int, int> integer_socket_options;

    std::condition_variable receive_cv;
    P2PBoundedQueue<P2PDatagram> receive_queue{kP2PSocketQueueLimits};
    void SignalReadable(bool was_empty);

#ifdef _WIN32
    // wepoll requires a Winsock handle. A private loopback pair carries readiness bytes only.
    net_socket readiness_fd{INVALID_SOCKET};
    net_socket readiness_signal_fd{INVALID_SOCKET};
#elif defined(__linux__)
    // eventfd carries readiness only; network data stays on the shared UDP transport.
    int readiness_fd{-1};
#endif
};

struct UnixSocket : public Socket {
    net_socket sock;
    int socket_type;
    explicit UnixSocket(int domain, int type, int protocol)
        : Socket(domain, type, protocol), sock(CreateSocketEx(domain, type, protocol)) {
        socket_type = type;
    }
    explicit UnixSocket(net_socket sock) : Socket(0, 0, 0), sock(sock) {}
    bool IsValid() const override;
    int Close() override;
    int SetSocketOptions(int level, int optname, const void* optval, u32 optlen) override;
    int GetSocketOptions(int level, int optname, void* optval, u32* optlen) override;
    int Bind(const OrbisNetSockaddr* addr, u32 addrlen) override;
    int Listen(int backlog) override;
    int SendMessage(const OrbisNetMsghdr* msg, int flags) override;
    int SendPacket(const void* msg, u32 len, int flags, const OrbisNetSockaddr* to,
                   u32 tolen) override;
    int ReceiveMessage(OrbisNetMsghdr* msg, int flags) override;
    int ReceivePacket(void* buf, u32 len, int flags, OrbisNetSockaddr* from, u32* fromlen) override;
    SocketPtr Accept(OrbisNetSockaddr* addr, u32* addrlen) override;
    int Connect(const OrbisNetSockaddr* addr, u32 namelen) override;
    int GetSocketAddress(OrbisNetSockaddr* name, u32* namelen) override;
    int GetPeerName(OrbisNetSockaddr* addr, u32* namelen) override;
    int fstat(Libraries::Kernel::OrbisKernelStat* stat) override;
    std::optional<net_socket> Native() override {
        return sock;
    }
};

u16 GetP2PConfiguredPort();
u32 GetP2PAdvertisedAddr();
// The endpoint the server reported for this client's own room member. Sends to it are
// delivered in process to the game's virtual socket instead of being lost to a non-hairpinning
// NAT. Both values are in network byte order; pass 0,0 to forget it.
void SetP2PSelfEndpoint(u32 addr_nbo, u16 port_nbo);
// A room member's endpoint from the matching2 member table. A send to one is always a peer,
// even at 3658 or at our own mapped port, so a same-CGNAT member is never looped as self.
void P2PAddKnownPeerEndpoint(u32 addr_nbo, u16 port_nbo);
// A room participant named by the matching layer, for the pre-battle RTT probe. One identity
// per member: an endpoint the server redirected to this one retires the old identity, while an
// observed NAT mapping (P2PAddKnownPeerEndpoint) is only a send target.
void P2PAddProbeMember(u32 addr_nbo, u16 port_nbo);
// Learn a peer's observed UDP source endpoint from the first matching2 Offer/Accept for a member
// in the room. Sends to the server-advertised endpoint are redirected to it (symmetric NAT).
// The IP must equal the server-advertised member IP; the handshake is not authenticated, so a
// same-IP attacker can still race that first packet. Network byte order.
void P2PLearnPeerEndpoint(u32 signaled_addr_nbo, u16 signaled_port_nbo, u32 observed_addr_nbo,
                          u16 observed_port_nbo);
// Look up the observed UDP source endpoint learned for a member's advertised endpoint. Used when
// the matching server never published a port for that member and the game asks for a peer
// endpoint: only a complete (addr, port) is returned. Network byte order.
bool P2PObservedPeerEndpoint(u32 signaled_addr_nbo, u16 signaled_port_nbo, u32* out_addr_nbo,
                             u16* out_port_nbo);
// Forget one member's redirect (member left) or every redirect (room leave, transport stop).
void P2PClearPeerEndpoint(u32 signaled_addr_nbo, u16 signaled_port_nbo);
void P2PClearPeerEndpoints();
// Drop the ordered input channels for one peer endpoint and its learned aliases. Called when a
// P2P handshake establishes so a restarted or rejoined peer starts its input streams at
// ordinal 0 on both sides instead of inheriting the previous session's cursors.
void P2PResetPeerInput(u32 addr_nbo, u16 port_nbo);
bool EnsureP2PTransport();
bool P2PTransportIsReady();
int P2PSignalingSendTo(const void* data, u32 len, u32 dest_addr, u16 dest_port);
int P2PSignalingRecvFrom(void* buf, u32 len, u32* from_addr, u16* from_port);
int P2PControlSendTo(const void* data, u32 len, u32 dest_addr, u16 dest_port);
int P2PControlRecvFrom(void* buf, u32 len, u32* from_addr, u16* from_port);
int P2PMatching2SendTo(const void* data, u32 len, u32 dest_addr, u16 dest_port);
int P2PMatching2RecvFrom(void* buf, u32 len, u32* from_addr, u16* from_port);
// Log-only desync check: drain and compare the peer state-hash samples queued on their own
// bounded channel. No-op unless the runtime enabled the check (runtime_desync_check.h).
void P2PDrainStateHash();
// Optional diagnostics: the matching2 handshake's ping_us for this UDP endpoint. Ignored
// unless EXMBO_NET_DIAGNOSTICS=1. Never sent to the game.
void P2PSetPeerRtt(u32 addr, u16 port, s32 rtt_us);
// Optional: called when a relayed game datagram is delivered locally, with the origin member's
// transport endpoint (network byte order). Matching2 uses it as live evidence that the member's
// endpoint is current; pass nullptr to clear (transport stop, matching2 disabled).
void P2PSetRelayDeliveredHook(void (*hook)(u32 src_addr_nbo, u16 src_port_nbo));

// ---- one-hop peer relay --------------------------------------------------------------
// The matching2 signaling layer owns membership, links and grants; it pushes a snapshot here
// whenever a room changes or a link is added. The transport only wraps, forwards and unwraps game
// datagrams; signaling frames are never relayed. `rules` are outbound (send this member's traffic
// through that relay); `grants` authorise an inbound/forwarded pair. Endpoints are the current
// transport endpoints; an active entry has an established direct link.
using P2PRelayMember = P2PRelayPolicy::MemberEntry;
using P2PRelayRule = P2PRelayPolicy::RuleEntry;
using P2PRelayGrant = P2PRelayPolicy::GrantEntry;

// `epoch` is captured under the matching2 context lock. A snapshot that is not exactly the
// current transport epoch (a pass that raced a leave/re-join, a teardown or a new context) is
// refused by the transport.
// Returns false when the snapshot was refused (stale epoch after a clear/reset/restart, or a
// table larger than the transport bounds). The caller reports the refusal; nothing is installed.
bool P2PRelayConfigure(u16 self_member, u64 room_id, u64 epoch,
                       const P2PRelayMember* members, u32 member_count,
                       const P2PRelayRule* rules, u32 rule_count,
                       const P2PRelayGrant* grants, u32 grant_count);
void P2PRelayClear();
// The room member ids in the order the matching server listed them at the last create/join
// reply. Diagnostics only: the transport logs it once at battle start beside the local pad index,
// so a reader can see which roster position this cab was in. Nothing keys on the position.
void P2PSetRoomSeatOrder(const u16* ids, u32 count);
// Transport-scoped epoch: monotonic, bumped by Clear/Start/Stop. A snapshot must carry the
// current value; anything else is refused.
u64 P2PRelayEpoch();
// Invalidate any snapshot captured before a roster/room change.
void P2PRelayBumpEpoch();
// True when a relayed datagram from `member` was delivered to the game since the last call, and
// clears the flag. Used for one diag line per active relayed pair instead of one per packet.
bool P2PRelayTakeDeliveryEvent(u16* member, u16* relay_member);
// True when an outbound game datagram was wrapped for this member since the last call.
bool P2PRelayTakeSendEvent(u16* dst_member, u16* relay_member);

} // namespace Libraries::Net