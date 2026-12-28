// SPDX-FileCopyrightText: Copyright 2019-2026 rpcs3 Project
// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#ifndef _WIN32
#include <netinet/tcp.h>
#include <poll.h>
#endif

#include "client.h"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/thread.h"
#include "sanctuary_net_diag.h"
#include "compat_gate.h"
#include "runtime_host_api.h" // runtime_deterministic_fp (src/probe.c): the exact-FP rewrite ran
#include "shadnet.pb.h"

#ifdef _WIN32
#pragma comment(lib, "Ws2_32.lib")
#include <mstcpip.h>
#include "shadnet/winsock_ref.h"
static void PlatformInit() {
    struct Lifetime {
        Lifetime() { SanctuaryWinsock::Add(); }
        ~Lifetime() { SanctuaryWinsock::Release(); }
    };
    static Lifetime lifetime;
    (void)lifetime;
}
#else
static void PlatformInit() {}
#endif

// Refresh NAT/firewall state for the client-to-server TCP connection even while ShadNet is idle.
// The game sends no periodic ShadNet traffic in menus or during a battle, and some NATs silently
// drop idle TCP mappings after roughly ten minutes; the client only notices on its next request,
// which tears down the NP session and can stall the battle. Kernel keepalive probes are answered
// by the server's TCP stack, so no server change is required.
static void EnableTcpKeepAlive(ShadSocketHandle sock) {
    const int on = 1;
    ::setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&on), sizeof(on));
#ifdef _WIN32
    tcp_keepalive ka{};
    ka.onoff = 1;
    ka.keepalivetime = 60'000; // idle before the first probe (ms)
    ka.keepaliveinterval = 10'000; // between probes (ms)
    DWORD bytes_returned = 0;
    ::WSAIoctl(sock, SIO_KEEPALIVE_VALS, &ka, sizeof(ka), nullptr, 0, &bytes_returned, nullptr,
               nullptr);
#else
    const unsigned int idle = 60;
    const unsigned int interval = 10;
    const unsigned int count = 3;
#if defined(TCP_KEEPIDLE)
    (void)::setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
#elif defined(TCP_KEEPALIVE)
    (void)::setsockopt(sock, IPPROTO_TCP, TCP_KEEPALIVE, &idle, sizeof(idle));
#endif
#ifdef TCP_KEEPINTVL
    (void)::setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
#endif
#ifdef TCP_KEEPCNT
    (void)::setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
#endif
#endif
}

namespace ShadNet {

namespace {
// True when this build's client can both receive Notification 12 and carry the token in a
// STUN ping. The code path is compiled in, so the default is true; the matching2 hook install
// can keep it true, and a reduced build/test can clear it before login.
std::atomic<bool> g_udp_token_path_wired{true};
} // namespace

void ShadNetClient::SetUdpTokenPathWired(bool wired) {
    g_udp_token_path_wired.store(wired);
}

bool ShadNetClient::UdpTokenPathWired() {
    return g_udp_token_path_wired.load();
}

// Build a u32-LE-prefixed proto blob payload for a request packet.
template <typename T>
static std::vector<u8> MakeProtoPayload(const T& msg) {
    const std::string serialised = msg.SerializeAsString();
    const u32 len = static_cast<u32>(serialised.size());
    std::vector<u8> out(4);
    out[0] = static_cast<u8>(len);
    out[1] = static_cast<u8>(len >> 8);
    out[2] = static_cast<u8>(len >> 16);
    out[3] = static_cast<u8>(len >> 24);
    out.insert(out.end(), serialised.begin(), serialised.end());
    return out;
}

// Read a u32-LE-prefixed proto blob starting at pos in p.
// Returns the raw bytes ready for ParseFromString.
std::string ShadNetClient::ExtractBlob(const std::vector<u8>& p, size_t pos) {
    if (pos > p.size() || p.size() - pos < 4)
        return {};
    const u32 len = GetLE32(p.data() + pos);
    pos += 4;
    if (static_cast<size_t>(len) > p.size() - pos)
        return {};
    return std::string(reinterpret_cast<const char*>(p.data() + pos),
                       static_cast<size_t>(len));
}

ShadNetClient::ShadNetClient() {
    PlatformInit();
}

ShadNetClient::~ShadNetClient() {
    Stop();
}

void ShadNetClient::Start(const std::string& host, u16 port, const std::string& npid,
                          const std::string& password, const std::string& token,
                          u64 resume_token) {
    // A previous session (if any) is fully stopped before the thread handles are reused.
    Stop();
    m_host = host;
    m_port = port;
    m_npid = npid;
    m_password = password;
    m_token = token;
    m_resume_token = resume_token;
    m_terminate = false;
    m_cancelled = false;
    // A client object is normally used for one session, but reset all session state so a
    // stop/start/reconnect test cannot observe the previous session's auth, features, protocol,
    // rejection, friends or packet counter.
    {
        std::lock_guard lock(m_mutex_connected);
        m_connected.store(false);
        m_connect_settled = false;
    }
    m_rejected.store(false);
    m_state.store(ShadNetState::Ok);
    m_server_protocol_version.store(0);
    m_udp_token.store(0);
    m_login_declared_udp_capable = false;
    m_udp_legacy_sent = false;
    m_user_id = 0;
    m_avatar_url.clear();
    {
        std::lock_guard lock(m_mutex_authenticated);
        m_authenticated.store(false);
        m_auth_settled = false;
    }
    {
        std::lock_guard lock(m_mutex_features);
        m_matching2_enabled.store(false);
        m_server_features_received.store(false);
        m_features_settled = false;
    }
    {
        std::lock_guard lock(m_mutex_bearer);
        m_bearer_token.clear();
    }
    {
        std::lock_guard lock(m_mutex_friends);
        m_friends.clear();
    }
    m_pkt_counter.store(1);
    m_thread_connect = std::thread(&ShadNetClient::ConnectThread, this);
}

void ShadNetClient::Cancel() {
    if (m_cancelled.exchange(true))
        return;
    m_terminate.store(true);
    {
        std::lock_guard lock(m_mutex_connected);
        m_cv_connected.notify_all();
    }
    // Wake under the predicate mutexes: a waiter holds the mutex across its check and wait
    // registration, so a notify that happens after it starts waiting cannot be lost.
    {
        std::lock_guard lock(m_mutex_authenticated);
        m_cv_authenticated.notify_all();
    }
    {
        std::lock_guard lock(m_mutex_features);
        m_cv_features.notify_all();
    }
    {
        std::lock_guard lock(m_mutex_send_queue);
        m_cv_send_queue.notify_all();
    }
    // Unblock a recv() already in progress without closing the descriptor (the owning
    // ConnectUser/Stop still performs the close/join). A connect() select is sliced and also
    // observes m_terminate.
    m_socket.Shutdown();
}

void ShadNetClient::Stop() {
    Cancel();
    // Only the owning client thread closes the descriptor, and only after the connect/reader/
    // writer threads have observed termination and been joined. This prevents close/reuse while
    // select/recv/send still holds a snapshot. Self-join is unsupported (assert, no detach).
    const auto join_owner = [](std::thread& thread, const char* name) {
        if (!thread.joinable())
            return;
        if (thread.get_id() == std::this_thread::get_id()) {
            LOG_ERROR(ShadNet, "Stop called on the {} thread; refusing self-detach", name);
            assert(false);
            return;
        }
        thread.join();
    };
    join_owner(m_thread_connect, "connect");
    join_owner(m_thread_reader, "reader");
    join_owner(m_thread_writer, "writer");
    m_socket.Close();
}

ShadNetState ShadNetClient::WaitForConnection(u32 timeout_ms) {
    std::unique_lock lock(m_mutex_connected);
    const auto ready = [&] { return m_connect_settled || m_terminate.load(); };
    bool settled;
    if (timeout_ms == 0) {
        m_cv_connected.wait(lock, ready);
        settled = true;
    } else {
        settled = m_cv_connected.wait_for(lock, std::chrono::milliseconds(timeout_ms), ready);
    }
    if (!settled)
        return ShadNetState::FailureConnect;
    if (m_connected.load() && !m_terminate.load())
        return ShadNetState::Ok;
    const ShadNetState state = m_state.load();
    return state == ShadNetState::Ok ? ShadNetState::FailureOther : state;
}

void ShadNetClient::SignalConnection() {
    {
        std::lock_guard lock(m_mutex_connected);
        m_connect_settled = true;
    }
    m_cv_connected.notify_all();
}

ShadNetState ShadNetClient::WaitForAuthenticated(u32 timeout_ms) {
    std::unique_lock lock(m_mutex_authenticated);
    const bool settled = m_cv_authenticated.wait_for(
        lock, std::chrono::milliseconds(timeout_ms),
        [&] { return m_auth_settled || m_terminate.load(); });
    if (!settled && !m_auth_settled)
        return ShadNetState::FailureOther; // bounded wait expired; caller stops the client
    if (!m_authenticated.load() || m_terminate.load()) {
        const ShadNetState state = m_state.load();
        return state == ShadNetState::Ok ? ShadNetState::FailureOther : state;
    }
    return ShadNetState::Ok;
}

bool ShadNetClient::WaitForServerFeatures(u32 timeout_ms) {
    std::unique_lock lock(m_mutex_features);
    m_cv_features.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
        return m_features_settled || m_terminate.load() || !m_authenticated.load();
    });
    return m_features_settled;
}

bool ShadNetClient::IsServerFeaturesSettled() const {
    std::lock_guard lock(m_mutex_features);
    return m_features_settled;
}

void ShadNetClient::SignalAuthenticated(bool authenticated) {
    bool previous;
    {
        std::lock_guard lock(m_mutex_authenticated);
        previous = m_authenticated.exchange(authenticated);
        m_auth_settled = true;
    }
    if (previous != authenticated && sanctuary_net_diag_enabled()) {
        sanctuary_net_diag_event("timeline", authenticated ? "signin" : "signout",
                                 authenticated ? "\"authenticated\":true"
                                               : "\"authenticated\":false");
    }
    m_cv_authenticated.notify_all();
    if (!authenticated)
        NotifyFeatureWaiters(); // the feature predicate also observes !authenticated
}

void ShadNetClient::NotifyFeatureWaiters() {
    std::lock_guard lock(m_mutex_features);
    m_cv_features.notify_all();
}

bool ShadNetClient::IsConnected() const {
    return m_connected.load();
}
bool ShadNetClient::IsAuthenticated() const {
    return m_authenticated.load();
}
ShadNetState ShadNetClient::GetState() const {
    return m_state.load();
}
const std::string& ShadNetClient::GetAvatarUrl() const {
    return m_avatar_url;
}
u64 ShadNetClient::GetUserId() const {
    return m_user_id;
}
u32 ShadNetClient::GetAddrLocal() const {
    return m_addr_local.load();
}
u32 ShadNetClient::GetAddrServer() const {
    return m_addr_server.load();
}
bool ShadNetClient::IsMatching2Enabled() const {
    return m_matching2_enabled.load();
}

u32 ShadNetClient::GetNumFriends() const {
    std::lock_guard lock(m_mutex_friends);
    return static_cast<u32>(m_friends.size());
}

std::optional<std::string> ShadNetClient::GetFriendNpid(u32 index) const {
    std::lock_guard lock(m_mutex_friends);
    if (index >= m_friends.size())
        return std::nullopt;
    return m_friends[index].npid;
}

std::string ShadNetClient::GetBearerToken() const {
    std::lock_guard lock(m_mutex_bearer);
    return m_bearer_token;
}

// Threading

void ShadNetClient::ConnectThread() {
    Common::SetCurrentThreadName("ShadNet:Connect");
    bool connected = false;
    u32 backoff_ms = SHAD_CONNECT_RETRY_BACKOFF_MS;
    for (u32 attempt = 1; attempt <= SHAD_CONNECT_MAX_ATTEMPTS && !m_terminate; ++attempt) {
        if (DoConnect()) {
            connected = true;
            break;
        }
        if (m_state == ShadNetState::FailureProtocol ||
            m_state == ShadNetState::FailureServerInfo)
            break;
        if (m_terminate || attempt == SHAD_CONNECT_MAX_ATTEMPTS)
            break;
        LOG_WARNING(ShadNet, "ShadNet: connect attempt {}/{} to {}:{} failed, retrying in {} ms",
                    attempt, SHAD_CONNECT_MAX_ATTEMPTS, m_host, m_port, backoff_ms);
        // Interruptible backoff: poll m_terminate so Stop() wakes us promptly.
        for (u32 waited = 0; waited < backoff_ms && !m_terminate; waited += 100)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        backoff_ms = std::min<u32>(backoff_ms * 2, 8000);
    }

    if (!connected) {
        // m_state holds the last failure reason from DoConnect.
        SignalConnection();
        SignalAuthenticated(false);
        return;
    }

    m_thread_reader = std::thread(&ShadNetClient::ReaderThread, this);
    m_thread_writer = std::thread(&ShadNetClient::WriterThread, this);
    SignalConnection();

    // Build Login request as protobuf
    shadnet::LoginRequest req;
    req.set_npid(m_npid);
    req.set_password(m_password);
    if (!m_token.empty())
        req.set_token(m_token);
    req.set_title_id(std::string(Common::ElfInfo::Instance().GameSerial()));
    req.set_title_name(std::string(Common::ElfInfo::Instance().Title()));
    // Appear-Offline preference. shadNet handles us as offline for everyone else while set.
    req.set_appear_offline(m_appear_offline);
    // We understand Notification 12 and append the UDP binding token to every STUN ping, but
    // only advertise that when the token path is actually wired. If the server then sends no
    // Notification 12, HandleLoginReply asks it to use the legacy rules instead of never binding.
    // The game plane this build frames (compat_gate.h). An older client sends nothing, which is
    // how the server and the other players recognise it; a server whose minimum we do not meet
    // refuses us instead of letting two wire formats meet in a room. The exact-FP bit is only
    // advertised when the loader really rewrote the RCP/RSQRT sites (#9).
    req.set_compat_bits(ShadNetCompat::Advertised(runtime_deterministic_fp() != 0));
    m_login_declared_udp_capable = UdpTokenPathWired();
    m_udp_legacy_sent = false;
    req.set_udp_token_capable(m_login_declared_udp_capable);
    // Proof of continuity for a room-seat resume: the token this process was issued last time.
    // 8 raw bytes, native order, exactly like the STUN ping and Notification 12 carry it. A
    // relaunched game has no token and therefore never presents one.
    if (m_resume_token != 0) {
        std::string resume;
        for (int i = 0; i < 8; ++i) resume.push_back(static_cast<char>(m_resume_token >> (8 * i)));
        req.set_resume_token(resume);
    }

    const u64 id = m_pkt_counter.fetch_add(1);
    if (!SendAll(BuildPacket(CommandType::Login, id, MakeProtoPayload(req)))) {
        LOG_ERROR(ShadNet, "ShadNet: Failed to send Login packet");
        m_state = ShadNetState::FailureOther;
        SignalAuthenticated(false);
        return;
    }
    LOG_INFO(ShadNet, "Login packet sent for '{}'", m_npid);
}

void ShadNetClient::ReaderThread() {
    Common::SetCurrentThreadName("ShadNet:Reader");
    while (!m_terminate) {
        u8 hdr[SHAD_HEADER_SIZE];
        if (!RecvN(hdr, SHAD_HEADER_SIZE)) {
            if (!m_terminate)
                LOG_WARNING(ShadNet, "Reader header recv failed, disconnecting");
            break;
        }
        const auto ptype = static_cast<PacketType>(hdr[0]);
        const u16 cmd_raw = GetLE16(hdr + 1);
        const u32 total_sz = GetLE32(hdr + 3);
        const u64 pkt_id = GetLE64(hdr + 7);

        if (total_sz < SHAD_HEADER_SIZE || total_sz > SHAD_MAX_PACKET_SIZE) {
            LOG_ERROR(ShadNet, "Corrupt packet (total_sz={})", total_sz);
            m_state = ShadNetState::FailureProtocol;
            break;
        }
        std::vector<u8> payload;
        const u32 payload_sz = total_sz - static_cast<u32>(SHAD_HEADER_SIZE);
        if (payload_sz > 0) {
            payload.resize(payload_sz);
            if (!RecvN(payload.data(), payload_sz)) {
                if (!m_terminate)
                    LOG_WARNING(ShadNet, "Reader payload recv failed");
                break;
            }
        }
        DispatchPacket(ptype, cmd_raw, pkt_id, payload);
    }

    if (!m_authenticated) {
        if (m_state == ShadNetState::Ok)
            m_state = ShadNetState::FailureOther;
    }
    m_connected = false;
    // Auth and feature waiters must not stay blocked on a dead session; the failure publish
    // also wakes feature waiters because their predicate observes !authenticated.
    SignalAuthenticated(false);
    LOG_INFO(ShadNet, "ReaderThread exiting");
}

void ShadNetClient::WriterThread() {
    Common::SetCurrentThreadName("ShadNet:Writer");
    while (!m_terminate) {
        std::unique_lock lock(m_mutex_send_queue);
        m_cv_send_queue.wait(lock, [&] { return m_terminate.load() || !m_send_queue.empty(); });
        if (m_terminate)
            break;
        std::vector<std::vector<u8>> batch;
        std::swap(batch, m_send_queue);
        lock.unlock();
        for (auto& pkt : batch) {
            if (!m_connected)
                break;
            if (!SendAll(pkt)) {
                LOG_ERROR(ShadNet, "WriterThread send failed");
                return;
            }
        }
    }
}

// Connect / Disconnect

bool ShadNetClient::DoConnect() {
    m_state = ShadNetState::Ok; // reset; this attempt sets a failure code only on error
    struct addrinfo hints{}, *res_list = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    if (::getaddrinfo(m_host.c_str(), std::to_string(m_port).c_str(), &hints, &res_list) != 0 ||
        !res_list) {
        LOG_ERROR(ShadNet, "DNS resolution failed for '{}'", m_host);
        m_state = ShadNetState::FailureResolve;
        return false;
    }

    const ShadSocketHandle sock = ::socket(res_list->ai_family, SOCK_STREAM, IPPROTO_TCP);
    if (sock == SHAD_INVALID_SOCK) {
        ::freeaddrinfo(res_list);
        m_state = ShadNetState::FailureConnect;
        return false;
    }
    m_socket.Set(sock);
    if (m_terminate.load()) {
        ::freeaddrinfo(res_list);
        m_socket.Close();
        m_state = ShadNetState::FailureOther;
        return false;
    }

    // Use non-blocking connect + select() so we time out instead of hanging
    // for the OS default TCP timeout (75 s on Linux, >20 s on Windows).
#ifdef _WIN32
    {
        u_long nb = 1;
        ::ioctlsocket(sock, FIONBIO, &nb);
    }
#else
    {
        int fl = ::fcntl(sock, F_GETFL, 0);
        ::fcntl(sock, F_SETFL, fl | O_NONBLOCK);
    }
#endif

    const int cr = ::connect(sock, res_list->ai_addr, static_cast<int>(res_list->ai_addrlen));
    ::freeaddrinfo(res_list);

    bool connected = false;
#ifdef _WIN32
    const bool in_progress = (cr < 0 && WSAGetLastError() == WSAEWOULDBLOCK);
#else
    const bool in_progress = (cr < 0 && errno == EINPROGRESS);
#endif
    if (cr == 0 || in_progress) {
        // Slice the connect wait so Cancel()/Stop() is observed promptly instead of waiting
        // the full 10 s select deadline.
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(SHAD_CONNECT_TIMEOUT_MS);
        while (!m_terminate.load() && std::chrono::steady_clock::now() < deadline) {
#ifdef _WIN32
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(sock, &wfds);
            struct timeval tv{0, 100'000}; // 100 ms
            const int ready = ::select(0, nullptr, &wfds, nullptr, &tv);
#else
            // poll() is indexed by array slot, not by descriptor value, so it has no
            // FD_SETSIZE limit when the process already has more than 1023 descriptors open.
            struct pollfd pfd{static_cast<int>(sock), POLLOUT, 0};
            const int ready = ::poll(&pfd, 1, 100); // 100 ms
#endif
            if (ready > 0) {
                int err = 0;
                socklen_t len = sizeof(err);
                ::getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len);
                connected = (err == 0);
                break;
            }
            if (ready < 0) {
#ifdef _WIN32
                if (WSAGetLastError() == WSAEINTR)
                    continue;
#else
                if (errno == EINTR)
                    continue;
#endif
                break;
            }
        }
    }
    if (!connected || m_terminate.load()) {
        if (m_terminate.load())
            m_state = ShadNetState::FailureOther;
        else
            m_state = ShadNetState::FailureConnect;
        LOG_ERROR(ShadNet, "connect() timed out, failed or was cancelled for {}:{}", m_host,
                  m_port);
        m_socket.Close();
        return false;
    }

    // Restore blocking mode for RecvN / SendAll
#ifdef _WIN32
    {
        u_long nb = 0;
        ::ioctlsocket(sock, FIONBIO, &nb);
    }
#else
    {
        int fl = ::fcntl(sock, F_GETFL, 0);
        ::fcntl(sock, F_SETFL, fl & ~O_NONBLOCK);
    }
#endif

    struct sockaddr_in local{};
    socklen_t alen = sizeof(local);
    if (::getsockname(sock, reinterpret_cast<struct sockaddr*>(&local), &alen) == 0)
        m_addr_local.store(local.sin_addr.s_addr);

    struct sockaddr_in peer{};
    socklen_t plen = sizeof(peer);
    if (::getpeername(sock, reinterpret_cast<struct sockaddr*>(&peer), &plen) == 0)
        m_addr_server.store(peer.sin_addr.s_addr);

    LOG_INFO(ShadNet, "TCP connected to {}:{}", m_host, m_port);
    EnableTcpKeepAlive(sock);

    // Apply receive timeout for the ServerInfo handshake.
    // Cleared after success so ReaderThread's RecvN blocks indefinitely as intended.
#ifdef _WIN32
    DWORD so_rcv = static_cast<DWORD>(SHAD_CONNECT_TIMEOUT_MS);
#else
    struct timeval so_rcv{static_cast<long>(SHAD_CONNECT_TIMEOUT_MS / 1000),
                          static_cast<long>((SHAD_CONNECT_TIMEOUT_MS % 1000) * 1000)};
#endif
    ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&so_rcv),
                 sizeof(so_rcv));

    // ServerInfo handshake. One deadline covers header + payload, so a slow-drip server
    // cannot extend the handshake by resetting the per-recv timeout byte by byte.
    const auto handshake_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(SHAD_CONNECT_TIMEOUT_MS);
    u8 hdr[SHAD_HEADER_SIZE];
    if (!RecvNWithDeadline(hdr, SHAD_HEADER_SIZE, handshake_deadline)) {
        LOG_ERROR(ShadNet, "Timeout reading ServerInfo header");
        DoDisconnect();
        m_state = ShadNetState::FailureServerInfo;
        return false;
    }
    if (static_cast<PacketType>(hdr[0]) != PacketType::ServerInfo) {
        LOG_ERROR(ShadNet, "Expected ServerInfo, got packet type {:02x}", hdr[0]);
        DoDisconnect();
        m_state = ShadNetState::FailureServerInfo;
        return false;
    }
    const u32 total_sz = GetLE32(hdr + 3);
    // The server controls this field. Refuse anything that is not a complete, bounded frame
    // before allocating or reading the payload; the reader loop applies the same cap.
    if (total_sz < SHAD_HEADER_SIZE || total_sz > SHAD_MAX_PACKET_SIZE) {
        LOG_ERROR(ShadNet, "Invalid ServerInfo size {}", total_sz);
        DoDisconnect();
        m_state = ShadNetState::FailureServerInfo;
        return false;
    }
    const u32 payload_sz = total_sz - SHAD_HEADER_SIZE;
    if (payload_sz < sizeof(u32)) {
        LOG_ERROR(ShadNet, "Truncated ServerInfo payload ({} bytes)", payload_sz);
        DoDisconnect();
        m_state = ShadNetState::FailureServerInfo;
        return false;
    }
    std::vector<u8> si_payload(payload_sz);
    if (!RecvNWithDeadline(si_payload.data(), payload_sz, handshake_deadline)) {
        LOG_ERROR(ShadNet, "Timeout reading ServerInfo payload");
        DoDisconnect();
        m_state = ShadNetState::FailureServerInfo;
        return false;
    }
    {
        const u32 server_ver = GetLE32(si_payload.data());
        m_server_protocol_version.store(server_ver);
        if (server_ver != SHAD_PROTOCOL_VERSION) {
            LOG_ERROR(ShadNet, "Protocol version mismatch server={} client={}", server_ver,
                      SHAD_PROTOCOL_VERSION);
            DoDisconnect();
            m_state = ShadNetState::FailureProtocol;
            return false;
        }
    }
    LOG_INFO(ShadNet, "ServerInfo OK (protocol v{})", SHAD_PROTOCOL_VERSION);

    // Clear the receive timeout ReaderThread handles the socket from here.
#ifdef _WIN32
    DWORD no_timeout = 0;
#else
    struct timeval no_timeout{0, 0};
#endif
    ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&no_timeout),
                 sizeof(no_timeout));

    m_connected = true;
    return true;
}

void ShadNetClient::DoDisconnect() {
    m_socket.Close();
}

bool ShadNetClient::RecvN(u8* buf, u32 n) {
    const ShadSocketHandle sock = m_socket.Get();
    if (sock == SHAD_INVALID_SOCK)
        return false;
    u32 received = 0;
    while (received < n) {
        if (m_terminate)
            return false;
        const int r = static_cast<int>(::recv(sock, reinterpret_cast<char*>(buf + received),
                                              static_cast<int>(n - received), 0));
        if (r <= 0)
            return false;
        received += static_cast<u32>(r);
    }
    return true;
}

// Total (not per-recv) handshake deadline. SO_RCVTIMEO alone lets a server send one byte per
// timeout window and hold the connect thread for the whole frame size. poll()/select() bounds the
// wait to the single deadline and is also woken by Cancel()'s Shutdown().
bool ShadNetClient::RecvNWithDeadline(u8* buf, u32 n,
                                      std::chrono::steady_clock::time_point deadline) {
    const ShadSocketHandle sock = m_socket.Get();
    if (sock == SHAD_INVALID_SOCK)
        return false;
    u32 received = 0;
    while (received < n) {
        if (m_terminate)
            return false;
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return false;
        const auto remaining =
            std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
#ifdef _WIN32
        struct timeval tv{};
        tv.tv_sec = static_cast<long>(remaining / 1'000'000);
        tv.tv_usec = static_cast<long>(remaining % 1'000'000);
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        const int ready = ::select(0, &rfds, nullptr, nullptr, &tv);
#else
        // poll() has no FD_SETSIZE limit; the timeout is the remaining time to the single
        // handshake deadline, not a per-recv timeout.
        const int timeout_ms = static_cast<int>((remaining + 999) / 1000);
        struct pollfd pfd{static_cast<int>(sock), POLLIN, 0};
        const int ready = ::poll(&pfd, 1, timeout_ms < 1 ? 1 : timeout_ms);
#endif
        if (ready == 0)
            continue;
        if (ready < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEINTR)
                continue;
#else
            if (errno == EINTR)
                continue;
#endif
            return false;
        }
        const int r = static_cast<int>(::recv(sock, reinterpret_cast<char*>(buf + received),
                                              static_cast<int>(n - received), 0));
        if (r <= 0)
            return false;
        received += static_cast<u32>(r);
    }
    return true;
}

bool ShadNetClient::SendAll(const std::vector<u8>& data) {
    std::lock_guard lock(m_mutex_send_direct);
    const ShadSocketHandle sock = m_socket.Get();
    if (sock == SHAD_INVALID_SOCK)
        return false;
    int sent = 0;
    const int total = static_cast<int>(data.size());
    while (sent < total) {
        const int r = static_cast<int>(
            ::send(sock, reinterpret_cast<const char*>(data.data() + sent), total - sent, 0));
        if (r < 0) {
            LOG_ERROR(ShadNet, "send() failed");
            return false;
        }
        sent += r;
    }
    return true;
}

std::vector<u8> ShadNetClient::BuildPacket(CommandType cmd, u64 id,
                                           const std::vector<u8>& payload) const {
    const u32 total = static_cast<u32>(SHAD_HEADER_SIZE + payload.size());
    std::vector<u8> out(SHAD_HEADER_SIZE);
    out[0] = static_cast<u8>(PacketType::Request);
    PutLE16(out, 1, static_cast<u16>(cmd));
    PutLE32(out, 3, total);
    PutLE64(out, 7, id);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

u64 ShadNetClient::ReservePacketId() {
    return m_pkt_counter.fetch_add(1);
}

bool ShadNetClient::SubmitRequestWithId(CommandType cmd, u64 pkt_id,
                                        const std::vector<u8>& payload) {
    std::vector<u8> pkt;
    try {
        pkt = BuildPacket(cmd, pkt_id, payload);
    } catch (...) {
        LOG_ERROR(ShadNet, "SubmitRequestWithId: packet build failed pkt_id={}", pkt_id);
        return false;
    }
    {
        std::lock_guard lock(m_mutex_send_queue);
        if (m_terminate)
            return false;
        try {
            m_send_queue.push_back(std::move(pkt));
        } catch (...) {
            return false;
        }
    }
    // Before waking the writer: a test can model an immediate reply here and must already see
    // the caller's pending registration (production leaves this empty).
    if (onRequestQueued)
        onRequestQueued(cmd, pkt_id);
    m_cv_send_queue.notify_all();
    return true;
}

u64 ShadNetClient::SubmitRequest(CommandType cmd, const std::vector<u8>& payload) {
    const u64 pkt_id = ReservePacketId();
    return SubmitRequestWithId(cmd, pkt_id, payload) ? pkt_id : 0;
}

u64 ShadNetClient::AddFriend(const std::string& npid) {
    shadnet::FriendCommandRequest req;
    req.set_npid(npid);
    return SubmitRequest(CommandType::AddFriend, MakeProtoPayload(req));
}

u64 ShadNetClient::RemoveFriend(const std::string& npid) {
    shadnet::FriendCommandRequest req;
    req.set_npid(npid);
    return SubmitRequest(CommandType::RemoveFriend, MakeProtoPayload(req));
}

u64 ShadNetClient::AddBlock(const std::string& npid) {
    shadnet::FriendCommandRequest req;
    req.set_npid(npid);
    return SubmitRequest(CommandType::AddBlock, MakeProtoPayload(req));
}

u64 ShadNetClient::RemoveBlock(const std::string& npid) {
    shadnet::FriendCommandRequest req;
    req.set_npid(npid);
    return SubmitRequest(CommandType::RemoveBlock, MakeProtoPayload(req));
}

u64 ShadNetClient::SetAppearOffline(bool enable) {
    m_appear_offline = enable; // cache so the (re)login packet carries the current state
    if (!IsAuthenticated())
        return 0; // not connected yet -> login will carry the cached value
    shadnet::SetAppearOfflineRequest req;
    req.set_appear_offline(enable);
    return SubmitRequest(CommandType::SetAppearOffline, MakeProtoPayload(req));
}

bool ShadNetClient::RequestServerFeatures() {
    const u64 pkt_id = m_pkt_counter.fetch_add(1);
    std::vector<u8> empty_payload;
    std::vector<u8> pkt = BuildPacket(CommandType::GetServerFeatures, pkt_id, empty_payload);
    {
        std::lock_guard lock(m_mutex_send_queue);
        m_send_queue.push_back(std::move(pkt));
    }
    m_cv_send_queue.notify_one();
    LOG_DEBUG(ShadNet, "GetServerFeatures request fired pkt_id={}", pkt_id);
    return true;
}

// EXMBO_CLIENT_VERSION replaces the default, for a server whose clientversions.cfg expects
// another format.
std::string ShadNetClient::BuildVersionString() {
    if (const char* version = std::getenv("EXMBO_CLIENT_VERSION"); version && *version)
        return version;
    return "shadPS4 bbport";
}

u64 ShadNetClient::ReportClientVersion() {
    shadnet::SetClientVersionRequest req;
    req.set_version(BuildVersionString());
    LOG_INFO(ShadNet, "Reporting client version '{}'", req.version());
    return SubmitRequest(CommandType::SetClientVersion, MakeProtoPayload(req));
}

// Packet dispatch

void ShadNetClient::DispatchPacket(PacketType type, u16 cmd_raw, u64 pkt_id,
                                   const std::vector<u8>& payload) {
    switch (type) {
    case PacketType::Reply:
        switch (static_cast<CommandType>(cmd_raw)) {
        case CommandType::Login:
            HandleLoginReply(payload);
            break;
        case CommandType::GetToken:
            HandleGetTokenReply(payload);
            break;
        case CommandType::GetServerFeatures:
            HandleServerFeaturesReply(payload);
            break;
        case CommandType::SetClientVersion:
            // Nobody waits for this reply; a refusal arrives as a ClientRejected notification.
            if (!payload.empty() && static_cast<ErrorType>(payload[0]) != ErrorType::NoError)
                LOG_WARNING(ShadNet, "SetClientVersion returned error={}",
                            static_cast<int>(payload[0]));
            break;
        default:
            if (onAsyncReply) {
                // Every reply body starts with an ErrorType byte.
                ErrorType err =
                    payload.empty() ? ErrorType::Malformed : static_cast<ErrorType>(payload[0]);
                std::vector<u8> body;
                if (payload.size() > 1) {
                    body.assign(payload.begin() + 1, payload.end());
                }
                onAsyncReply(static_cast<CommandType>(cmd_raw), pkt_id, err, body);
            } else {
                LOG_DEBUG(ShadNet, "Unhandled reply cmd={} pkt_id={}", cmd_raw, pkt_id);
            }
            break;
        }
        break;
    case PacketType::Notification:
        HandleNotification(cmd_raw, payload);
        break;
    case PacketType::ServerInfo:
        LOG_DEBUG(ShadNet, "ServerInfo update received");
        break;
    case PacketType::Request:
        LOG_WARNING(ShadNet, "Unexpected Request from server");
        break;
    }
}

// Login reply

void ShadNetClient::HandleLoginReply(const std::vector<u8>& payload) {
    LoginResult res;

    if (payload.empty()) {
        res.error = ErrorType::Malformed;
        LOG_ERROR(ShadNet, "Empty Login reply");
    } else {
        res.error = static_cast<ErrorType>(payload[0]);

        if (res.error == ErrorType::NoError) {
            // payload[0]   = ErrorType byte
            // payload[1..] = u32 LE blob size + LoginReply proto bytes
            shadnet::LoginReply pb;
            const std::string blob = ExtractBlob(payload, 1);
            if (!blob.empty() && pb.ParseFromString(blob)) {
                // Mixed-version refusal at sign-in: a server that requires a game plane this build
                // does not frame would give the guest a stream it cannot parse. Refuse online play
                // with a message the player (and the launcher) can act on.
                const ShadNetCompat::Verdict gate = ShadNetCompat::AtSignIn(
                    ShadNetCompat::Advertised(runtime_deterministic_fp() != 0),
                    pb.min_compat());
                if (gate != ShadNetCompat::Verdict::kOk) {
                    res.error = ErrorType::InvalidInput;
                    m_state = ShadNetState::FailureAuth;
                    // The refusal names the side that lacks a bit; when it is this build, print why
                    // the loader withheld it instead of "update to rc14" to a build already on rc14.
                    const std::string why = ShadNetCompat::Message(
                        gate, runtime_deterministic_fp_reason());
                    LOG_ERROR(ShadNet, "Refusing this server: {}", why);
                    std::printf("Online: %s\n", why.c_str());
                    std::fflush(stdout);
                    SignalAuthenticated(false);
                    Cancel();
                    if (onLoginResult) onLoginResult(res);
                    return;
                }
                // The minimum this server published, for the matching room check (never a constant).
                m_server_min_compat.store(pb.min_compat());
                res.avatarUrl = pb.avatar_url();
                res.userId = pb.user_id();
                for (const auto& f : pb.friends()) {
                    FriendEntry fe;
                    fe.npid = f.npid();
                    fe.online = f.online();
                    res.friends.push_back(std::move(fe));
                }
                for (const auto& n : pb.friend_requests_sent())
                    res.requestsSent.push_back(n);
                for (const auto& n : pb.friend_requests_received())
                    res.requestsReceived.push_back(n);
                for (const auto& n : pb.blocked())
                    res.blocked.push_back(n);

                m_avatar_url = res.avatarUrl;
                m_user_id = res.userId;
                {
                    std::lock_guard lock(m_mutex_friends);
                    m_friends = res.friends;
                }
                SignalAuthenticated(true);
                LOG_INFO(ShadNet, "Logged in npid='{}' userId={} friends={}", m_npid, m_user_id,
                         m_friends.size());

                // A capable login that received no token must not be left unable to bind. The
                // token notification is sent before this reply, so a zero here means it is not
                // coming; ask the server to use the legacy rules for this session.
                if (m_login_declared_udp_capable && m_udp_token.load() == 0 &&
                    !m_udp_legacy_sent) {
                    m_udp_legacy_sent = true;
                    // Stop appending a token the server has just stopped accepting; the session
                    // is legacy now.
                    m_udp_token.store(0);
                    SubmitRequest(CommandType::DeclareUdpLegacy, {});
                    LOG_WARNING(ShadNet,
                                "No UDP session token in the login reply; using legacy binding");
                }

                // First, before the server's version timeout runs out.
                ReportClientVersion();

                const u64 pkt_id = m_pkt_counter.fetch_add(1);
                std::vector<u8> empty_payload;
                std::vector<u8> pkt = BuildPacket(CommandType::GetToken, pkt_id, empty_payload);
                {
                    std::lock_guard lock(m_mutex_send_queue);
                    m_send_queue.push_back(std::move(pkt));
                }
                m_cv_send_queue.notify_one();
                LOG_DEBUG(ShadNet, "GetToken request fired pkt_id={}", pkt_id);
            } else {
                res.error = ErrorType::Malformed;
                LOG_ERROR(ShadNet, "Failed to parse LoginReply proto");
                m_state = ShadNetState::FailureProtocol;
                SignalAuthenticated(false);
                Cancel(); // no close from the reader thread; Stop() owns the close/join
            }
        } else {
            switch (res.error) {
            case ErrorType::LoginAlreadyLoggedIn:
                m_state = ShadNetState::FailureAlreadyIn;
                break;
            case ErrorType::LoginInvalidUsername:
                m_state = ShadNetState::FailureUsername;
                break;
            case ErrorType::LoginInvalidPassword:
                m_state = ShadNetState::FailurePassword;
                break;
            case ErrorType::LoginInvalidToken:
                m_state = ShadNetState::FailureToken;
                break;
            default:
                m_state = ShadNetState::FailureAuth;
                break;
            }
            LOG_ERROR(ShadNet, "Login rejected error code {}", static_cast<u8>(res.error));
            SignalAuthenticated(false);
            Cancel(); // no close from the reader thread; Stop() owns the close/join
        }
    }

    if (onLoginResult)
        onLoginResult(res);
}

void ShadNetClient::HandleGetTokenReply(const std::vector<u8>& payload) {
    if (payload.empty()) {
        LOG_ERROR(ShadNet, "Empty GetToken reply");
        RequestServerFeatures();
        return;
    }
    const ErrorType err = static_cast<ErrorType>(payload[0]);
    if (err != ErrorType::NoError) {
        LOG_WARNING(ShadNet, "GetToken returned error={} — WebAPI calls will be unauthenticated",
                    static_cast<int>(err));
        RequestServerFeatures();
        return;
    }
    shadnet::GetTokenReply pb;
    const std::string blob = ExtractBlob(payload, 1);
    if (blob.empty() || !pb.ParseFromString(blob)) {
        LOG_ERROR(ShadNet, "Failed to parse GetTokenReply proto");
        RequestServerFeatures();
        return;
    }
    {
        std::lock_guard lock(m_mutex_bearer);
        m_bearer_token = pb.token();
    }
    LOG_INFO(ShadNet, "Bearer token captured ({} chars) for accountID={} canonical npid='{}'",
             pb.token().size(), pb.user_id(), pb.npid());
    RequestServerFeatures();
}

void ShadNetClient::HandleServerFeaturesReply(const std::vector<u8>& payload) {
    bool matching2_enabled = false;
    bool parsed = false;

    if (!payload.empty()) {
        const ErrorType err = static_cast<ErrorType>(payload[0]);
        if (err == ErrorType::NoError) {
            shadnet::ServerFeaturesReply pb;
            const std::string blob = ExtractBlob(payload, 1);
            if (!blob.empty() && pb.ParseFromString(blob)) {
                matching2_enabled = pb.matching2_enabled();
                parsed = true;
            }
        } else {
            LOG_WARNING(ShadNet,
                        "GetServerFeatures returned error={} - assuming Matching2 disabled",
                        static_cast<int>(err));
        }
    }

    // Publish the capability value before marking the negotiation settled; a waiter that
    // acquires m_mutex_features below sees the same value it is about to read.
    m_matching2_enabled.store(matching2_enabled);
    m_server_features_received.store(parsed);
    {
        std::lock_guard lock(m_mutex_features);
        m_features_settled = true;
    }
    NotifyFeatureWaiters();
    LOG_INFO(ShadNet, "Server features: matching2_enabled={}{}",
             matching2_enabled ? "true" : "false", parsed ? "" : " (defaulted)");
}

// Notifications

void ShadNetClient::HandleNotification(u16 cmd_raw, const std::vector<u8>& payload) {
    // Notification payload = u32 LE blob size + proto bytes
    const std::string blob = ExtractBlob(payload, 0);
    if (blob.empty() &&
        static_cast<NotificationType>(cmd_raw) != NotificationType::WebApiPushEvent) {
        // WebApiPushEvent is multi-field,its first field (service name) may be empty
        // legitimately, so it parses its own payload below rather than relying on blob.
        LOG_WARNING(ShadNet, "Empty notification payload type={}", cmd_raw);
        return;
    }

    switch (static_cast<NotificationType>(cmd_raw)) {
    case NotificationType::FriendQuery: {
        shadnet::NotifyFriendQuery pb;
        if (!pb.ParseFromString(blob)) {
            LOG_WARNING(ShadNet, "FriendQuery parse error");
            break;
        }
        NotifyFriendQuery n;
        n.fromNpid = pb.from_npid();
        LOG_DEBUG(ShadNet, "FriendQuery from '{}'", n.fromNpid);
        if (onFriendQuery)
            onFriendQuery(n);
        break;
    }
    case NotificationType::FriendNew: {
        shadnet::NotifyFriendNew pb;
        if (!pb.ParseFromString(blob)) {
            LOG_WARNING(ShadNet, "FriendNew parse error");
            break;
        }
        NotifyFriendNew n;
        n.npid = pb.npid();
        n.online = pb.online();
        LOG_DEBUG(ShadNet, "FriendNew '{}' ({})", n.npid, n.online ? "online" : "offline");
        if (onFriendNew)
            onFriendNew(n);
        break;
    }
    case NotificationType::FriendLost: {
        shadnet::NotifyFriendLost pb;
        if (!pb.ParseFromString(blob)) {
            LOG_WARNING(ShadNet, "FriendLost parse error");
            break;
        }
        NotifyFriendLost n;
        n.npid = pb.npid();
        LOG_DEBUG(ShadNet, "FriendLost '{}'", n.npid);
        if (onFriendLost)
            onFriendLost(n);
        break;
    }
    case NotificationType::FriendStatus: {
        shadnet::NotifyFriendStatus pb;
        if (!pb.ParseFromString(blob)) {
            LOG_WARNING(ShadNet, "FriendStatus parse error");
            break;
        }
        NotifyFriendStatus n;
        n.npid = pb.npid();
        n.online = pb.online();
        n.timestamp = pb.timestamp();
        LOG_DEBUG(ShadNet, "FriendStatus '{}' is {}", n.npid, n.online ? "online" : "offline");
        if (onFriendStatus)
            onFriendStatus(n);
        break;
    }
    case NotificationType::RoomEvent: {
        shadnet::NotifyRoomEvent pb;
        if (!pb.ParseFromString(blob)) {
            LOG_WARNING(ShadNet, "RoomEvent parse error");
            break;
        }
        NotifyRoomEvent n;
        n.ctx_id = pb.ctx_id();
        n.room_id = pb.room_id();
        n.event = pb.event();
        n.event_cause = pb.event_cause();
        n.error_code = pb.error_code();
        n.flags = pb.flags();
        n.has_passwd_mask = pb.has_passwd_mask();
        n.passwd_slot_mask = pb.passwd_slot_mask();
        if (pb.has_member()) {
            const auto& m = pb.member();
            n.member_npid = m.npid();
            n.member_account_id = m.account_id();
            n.member_platform = m.platform();
            n.member_id = m.member_id();
            n.member_team_id = m.team_id();
            n.member_is_owner = m.is_owner();
            n.member_join_date = m.join_date();
            n.member_nat_type = m.nat_type();
            n.member_flag_attr = m.flag_attr();
            n.member_compat_bits = m.compat_bits();
            n.member_group_id = m.group_id();
            n.member_addr = m.addr();
            n.member_port = m.port();
            for (const auto& a : m.bin_attrs_internal()) {
                MatchingBinAttr ba;
                ba.attr_id = a.attr_id();
                ba.update_date = a.update_date();
                ba.update_member_id = a.update_member_id();
                ba.data.assign(a.data().begin(), a.data().end());
                n.member_bin_attrs.push_back(std::move(ba));
            }
        }
        for (const auto& a : pb.bin_attrs()) {
            MatchingBinAttr ba;
            ba.attr_id = a.attr_id();
            ba.update_date = a.update_date();
            ba.update_member_id = a.update_member_id();
            ba.data.assign(a.data().begin(), a.data().end());
            n.bin_attrs.push_back(std::move(ba));
        }
        LOG_DEBUG(ShadNet, "RoomEvent room_id={} event={:#x} cause={}", n.room_id, n.event,
                  n.event_cause);
        if (onRoomEvent)
            onRoomEvent(n);
        break;
    }
    case NotificationType::RoomMessage: {
        shadnet::NotifyRoomMessage pb;
        if (!pb.ParseFromString(blob)) {
            break;
        }
        NotifyRoomMessage n;
        n.ctx_id = pb.ctx_id();
        n.room_id = pb.room_id();
        n.src_member_id = pb.src_member_id();
        n.event = pb.event();
        n.cast_type = pb.cast_type();
        for (const u32 member_id : pb.dst_member_ids()) {
            n.dst_member_ids.push_back(member_id);
        }
        n.src_npid = pb.src_npid();
        n.src_account_id = pb.src_account_id();
        n.src_platform = pb.src_platform();
        n.msg.assign(pb.msg().begin(), pb.msg().end());
        if (onRoomMessage)
            onRoomMessage(n);
        break;
    }
    case NotificationType::WebApiPushEvent: {
        // Length-prefixed fields: npServiceName, npServiceLabel(u32 LE), dataType,
        // data, fromNpid, toNpid. ExtractBlob returns {} past the end, so a short
        // payload degrades to empty trailing fields rather than reading OOB.
        NotifyWebApiPushEvent n;
        size_t off = 0;
        n.npServiceName = ExtractBlob(payload, off);
        off += 4 + n.npServiceName.size();
        if (off <= payload.size() && payload.size() - off >= 4) {
            n.npServiceLabel = GetLE32(payload.data() + off);
            off += 4;
        }
        n.dataType = ExtractBlob(payload, off);
        off += 4 + n.dataType.size();
        n.data = ExtractBlob(payload, off);
        off += 4 + n.data.size();
        n.fromNpid = ExtractBlob(payload, off);
        off += 4 + n.fromNpid.size();
        n.toNpid = ExtractBlob(payload, off);
        off += 4 + n.toNpid.size();
        // Optional extended-data section appended after toNpid: u32 LE count, then
        // (blob key, blob value) per pair. Absent on older servers -> no bytes left ->
        // zero pairs. Length-guarded throughout; count capped to avoid runaway on a
        // malformed packet.
        if (off <= payload.size() && payload.size() - off >= 4) {
            const u32 count = GetLE32(payload.data() + off);
            off += 4;
            for (u32 i = 0; i < count && i < 256; ++i) {
                if (off > payload.size() || payload.size() - off < 4)
                    break;
                std::string key = ExtractBlob(payload, off);
                off += 4 + key.size();
                if (off > payload.size() || payload.size() - off < 4)
                    break;
                std::string val = ExtractBlob(payload, off);
                off += 4 + val.size();
                n.extdData.emplace_back(std::move(key), std::move(val));
            }
        }
        LOG_INFO(ShadNet, "WebApiPushEvent svc='{}' type='{}' from='{}' bytes={} extd={}",
                 n.npServiceName, n.dataType, n.fromNpid, n.data.size(), n.extdData.size());
        if (onWebApiPushEvent)
            onWebApiPushEvent(n);
        break;
    }
    case NotificationType::ClientRejected: {
        shadnet::NotifyClientRejected pb;
        if (!pb.ParseFromString(blob)) {
            LOG_WARNING(ShadNet, "ClientRejected parse error");
            break;
        }
        LOG_ERROR(ShadNet, "Server rejected this client (reason={}, version='{}'): {}",
                  pb.reason(), pb.version(), pb.message());
        m_rejected = true;
        // bbport: for the launcher, which tells the player (the game only says it is signed out).
        std::printf("Online: the shadNet server %s does not accept this build: %s\n", m_host.c_str(),
                    pb.message().c_str());
        std::fflush(stdout);
        break;
    }
    case NotificationType::StunToken: {
        // The payload's blob is exactly the 8-byte little-endian u64 token. It is a fresh
        // per-login secret (the server rotates it on every login/reconnect), sent in clear TCP
        // and replayed in clear UDP. Explicit non-claim: it defends the UDP binding against an
        // off-path same-public-IP attacker, not an on-path observer who can read and replay it.
        if (blob.size() < 8) {
            LOG_WARNING(ShadNet, "StunToken notification too short ({} bytes)", blob.size());
            break;
        }
        const u64 token = GetLE64(reinterpret_cast<const u8*>(blob.data()));
        m_udp_token.store(token);
        LOG_DEBUG(ShadNet, "Received UDP session token");
        break;
    }
    default:
        LOG_DEBUG(ShadNet, "Unknown notification type {}", cmd_raw);
        break;
    }
}

void ShadNetClient::PutLE16(std::vector<u8>& b, size_t off, u16 v) {
    b[off] = static_cast<u8>(v);
    b[off + 1] = static_cast<u8>(v >> 8);
}
void ShadNetClient::PutLE32(std::vector<u8>& b, size_t off, u32 v) {
    b[off] = static_cast<u8>(v);
    b[off + 1] = static_cast<u8>(v >> 8);
    b[off + 2] = static_cast<u8>(v >> 16);
    b[off + 3] = static_cast<u8>(v >> 24);
}
void ShadNetClient::PutLE64(std::vector<u8>& b, size_t off, u64 v) {
    for (int i = 0; i < 8; ++i)
        b[off + i] = static_cast<u8>(v >> (8 * i));
}
u16 ShadNetClient::GetLE16(const u8* p) {
    return static_cast<u16>(p[0]) | (static_cast<u16>(p[1]) << 8);
}
u32 ShadNetClient::GetLE32(const u8* p) {
    return static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) | (static_cast<u32>(p[2]) << 16) |
           (static_cast<u32>(p[3]) << 24);
}
u64 ShadNetClient::GetLE64(const u8* p) {
    u64 v = 0;
    for (int i = 0; i < 8; ++i)
        v |= static_cast<u64>(p[i]) << (8 * i);
    return v;
}

} // namespace ShadNet
