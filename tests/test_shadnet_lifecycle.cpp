// Deterministic loopback fake-peer tests for ShadNetClient auth/feature ordering.
// Offline only: loopback TCP, no plugins, no SaveServ, no cloud/real endpoint.
//
// Build (net test target; needs protobuf + client.cpp + logging deps). See
// .agent-work/tmp/review/r3.md for the exact isolated command; the supervisor integrates this
// with the full net test target (not a shared build here).
#include "../gpu/bbnet/shadps4/shadnet/client.h"
#include "shadnet.pb.h"
#include <arpa/inet.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <functional>
#include <fcntl.h>
#include <netinet/in.h>
#include <random>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace ShadNet;

namespace {

void PutLE16(std::vector<u8>& b, size_t o, u16 v) {
    b[o] = static_cast<u8>(v);
    b[o + 1] = static_cast<u8>(v >> 8);
}
void PutLE32(std::vector<u8>& b, size_t o, u32 v) {
    for (int i = 0; i < 4; ++i)
        b[o + i] = static_cast<u8>(v >> (8 * i));
}
void PutLE64(std::vector<u8>& b, size_t o, u64 v) {
    for (int i = 0; i < 8; ++i)
        b[o + i] = static_cast<u8>(v >> (8 * i));
}
u16 GetLE16(const u8* p) {
    return static_cast<u16>(p[0] | (p[1] << 8));
}
u32 GetLE32(const u8* p) {
    return static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) |
           (static_cast<u32>(p[2]) << 16) | (static_cast<u32>(p[3]) << 24);
}
u64 GetLE64(const u8* p) {
    u64 v = 0;
    for (int i = 0; i < 8; ++i)
        v |= static_cast<u64>(p[i]) << (8 * i);
    return v;
}

std::vector<u8> ProtoPayload(const google::protobuf::MessageLite& msg) {
    const std::string body = msg.SerializeAsString();
    std::vector<u8> out(4 + body.size());
    PutLE32(out, 0, static_cast<u32>(body.size()));
    std::memcpy(out.data() + 4, body.data(), body.size());
    return out;
}

bool SendBytes(int fd, const std::vector<u8>& bytes) {
    size_t sent = 0;
    while (sent < bytes.size()) {
        const ssize_t n = ::send(fd, bytes.data() + sent, bytes.size() - sent, 0);
        if (n <= 0)
            return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool SendPacket(int fd, u8 type, u16 cmd, u64 id, const std::vector<u8>& payload) {
    std::vector<u8> pkt(SHAD_HEADER_SIZE + payload.size());
    pkt[0] = type;
    PutLE16(pkt, 1, cmd);
    PutLE32(pkt, 3, static_cast<u32>(pkt.size()));
    PutLE64(pkt, 7, id);
    if (!payload.empty())
        std::memcpy(pkt.data() + SHAD_HEADER_SIZE, payload.data(), payload.size());
    return SendBytes(fd, pkt);
}

bool RecvN(int fd, u8* buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        const ssize_t r = ::recv(fd, buf + got, n - got, 0);
        if (r <= 0)
            return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

struct Request {
    u8 type = 0;
    u16 cmd = 0;
    u64 id = 0;
    std::vector<u8> payload;
};

bool RecvPacket(int fd, Request& req) {
    u8 hdr[SHAD_HEADER_SIZE];
    if (!RecvN(fd, hdr, sizeof(hdr)))
        return false;
    req.type = hdr[0];
    req.cmd = GetLE16(hdr + 1);
    const u32 total = GetLE32(hdr + 3);
    req.id = GetLE64(hdr + 7);
    if (total < SHAD_HEADER_SIZE || total > 0x800000)
        return false;
    req.payload.resize(total - SHAD_HEADER_SIZE);
    return req.payload.empty() || RecvN(fd, req.payload.data(), req.payload.size());
}

enum class ServerInfoMode {
    Valid,
    Oversized,
    Undersized,
    Truncated,
    Silent,
};

class FakePeer {
public:
    using Handler = std::function<void(FakePeer&, int fd)>;
    explicit FakePeer(Handler handler, ServerInfoMode info_mode = ServerInfoMode::Valid)
        : handler_(std::move(handler)), info_mode_(info_mode) {}
    ~FakePeer() {
        Stop();
    }

    u16 Start() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        assert(listen_fd_ >= 0);
        int one = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        assert(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        socklen_t len = sizeof(addr);
        assert(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        port_ = ntohs(addr.sin_port);
        assert(::listen(listen_fd_, 2) == 0);
        thread_ = std::thread([this] { Run(); });
        return port_;
    }

    void Stop() {
        stop_.store(true);
        if (listen_fd_ >= 0) {
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
        if (thread_.joinable())
            thread_.join();
    }

    bool SendFeatures(bool enabled, bool error, int delay_ms) {
        if (delay_ms > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        const u64 id = features_id_;
        if (error) {
            std::vector<u8> p{static_cast<u8>(ErrorType::Invalid)};
            return SendPacket(client_fd_, 1, static_cast<u16>(CommandType::GetServerFeatures), id, p);
        }
        shadnet::ServerFeaturesReply pb;
        pb.set_matching2_enabled(enabled);
        std::vector<u8> p{static_cast<u8>(ErrorType::NoError)};
        const auto blob = ProtoPayload(pb);
        p.insert(p.end(), blob.begin(), blob.end());
        return SendPacket(client_fd_, 1, static_cast<u16>(CommandType::GetServerFeatures), id, p);
    }

    void CloseClient() {
        if (client_fd_ >= 0) {
            ::shutdown(client_fd_, SHUT_RDWR);
            ::close(client_fd_);
            client_fd_ = -1;
        }
    }

private:
    void Run() {
        const int fd = ::accept(listen_fd_, nullptr, nullptr);
        if (fd < 0)
            return;
        client_fd_ = fd;

        if (info_mode_ == ServerInfoMode::Silent) {
            while (!stop_.load())
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            CloseClient();
            return;
        }
        if (!SendServerInfo(fd))
            return;
        if (info_mode_ == ServerInfoMode::Truncated) {
            CloseClient();
            return;
        }

        while (!stop_.load()) {
            Request req;
            if (!RecvPacket(fd, req))
                break;
            if (req.type != 0)
                continue;
            switch (static_cast<CommandType>(req.cmd)) {
            case CommandType::Login:
                if (!HandleLogin(fd, req))
                    return;
                break;
            case CommandType::SetClientVersion:
                SendPacket(fd, 1, req.cmd, req.id, {static_cast<u8>(ErrorType::NoError)});
                break;
            case CommandType::GetToken: {
                shadnet::GetTokenReply pb;
                pb.set_token("test-token");
                pb.set_user_id(42);
                pb.set_npid("Player1");
                std::vector<u8> p{static_cast<u8>(ErrorType::NoError)};
                const auto blob = ProtoPayload(pb);
                p.insert(p.end(), blob.begin(), blob.end());
                SendPacket(fd, 1, req.cmd, req.id, p);
                break;
            }
            case CommandType::GetServerFeatures:
                features_id_ = req.id;
                handler_(*this, fd);
                break;
            default:
                break;
            }
        }
        CloseClient();
    }

    bool SendServerInfo(int fd) {
        switch (info_mode_) {
        case ServerInfoMode::Valid: {
            std::vector<u8> info(4);
            PutLE32(info, 0, SHAD_PROTOCOL_VERSION);
            return SendPacket(fd, 3, 0, 0, info);
        }
        case ServerInfoMode::Oversized: {
            std::vector<u8> hdr(SHAD_HEADER_SIZE, 0);
            hdr[0] = 3;
            PutLE32(hdr, 3, 0xffffffffu);
            return SendBytes(fd, hdr);
        }
        case ServerInfoMode::Undersized: {
            std::vector<u8> hdr(SHAD_HEADER_SIZE, 0);
            hdr[0] = 3;
            PutLE32(hdr, 3, 0);
            return SendBytes(fd, hdr);
        }
        case ServerInfoMode::Truncated: {
            std::vector<u8> hdr(SHAD_HEADER_SIZE, 0);
            hdr[0] = 3;
            PutLE32(hdr, 3, SHAD_HEADER_SIZE + 4);
            return SendBytes(fd, hdr);
        }
        case ServerInfoMode::Silent:
            return true;
        }
        return false;
    }

    bool HandleLogin(int fd, const Request& req) {
        // Capture the capability declaration the client put in the login request. The payload is
        // a u32 LE blob length followed by LoginRequest.
        login_seen.store(true);
        last_login_token_capable.store(false);
        if (req.payload.size() >= 4) {
            const u32 len = static_cast<u32>(req.payload[0]) |
                            (static_cast<u32>(req.payload[1]) << 8) |
                            (static_cast<u32>(req.payload[2]) << 16) |
                            (static_cast<u32>(req.payload[3]) << 24);
            if (len <= req.payload.size() - 4) {
                shadnet::LoginRequest lr;
                if (lr.ParseFromArray(req.payload.data() + 4, static_cast<int>(len))) {
                    last_login_token_capable.store(lr.udp_token_capable());
                }
            }
        }
        if (login_override_)
            return SendPacket(fd, 1, req.cmd, req.id, login_payload_override_);
        if (login_error_ != ErrorType::NoError) {
            std::vector<u8> p{static_cast<u8>(login_error_)};
            return SendPacket(fd, 1, req.cmd, req.id, p);
        }
        shadnet::LoginReply pb;
        pb.set_user_id(42);
        std::vector<u8> p{static_cast<u8>(ErrorType::NoError)};
        const auto blob = ProtoPayload(pb);
        p.insert(p.end(), blob.begin(), blob.end());
        return SendPacket(fd, 1, req.cmd, req.id, p);
    }

public:
    ErrorType login_error_ = ErrorType::NoError;
    bool login_override_ = false;
    std::vector<u8> login_payload_override_;
    std::atomic<bool> login_seen{false};
    std::atomic<bool> last_login_token_capable{false};

private:
    Handler handler_;
    ServerInfoMode info_mode_;
    std::atomic<bool> stop_{false};
    int listen_fd_ = -1;
    int client_fd_ = -1;
    u16 port_ = 0;
    u64 features_id_ = 0;
    std::thread thread_;
};

void TestExtractBlobBounds() {
    std::vector<u8> p(16, 0);
    const auto set_len = [&](u32 len) {
        PutLE32(p, 0, len);
        return ShadNetClient::ExtractBlob(p, 0);
    };
    assert(set_len(0).empty());
    assert(set_len(1).size() == 1);
    assert(set_len(12).size() == 12); // exactly size-4
    assert(set_len(13).empty());      // size-3
    assert(set_len(0x7FFFFFFFu).empty());
    assert(set_len(0xFFFFFFFFu).empty());
    assert(ShadNetClient::ExtractBlob(p, 100).empty());
    assert(ShadNetClient::ExtractBlob(p, static_cast<size_t>(-1)).empty());
    std::vector<u8> hostile(16, 0);
    hostile[0] = 0;
    PutLE32(hostile, 1, 0xFFFFFFFFu);
    assert(ShadNetClient::ExtractBlob(hostile, 1).empty());

    std::mt19937 rng(0x51ad1234);
    for (int i = 0; i < 5000; ++i) {
        const size_t length = rng() % 65;
        std::vector<u8> random(length, 0);
        for (u8& b : random) b = static_cast<u8>(rng() & 0xFF);
        const size_t pos = rng() % (length + 5);
        const std::string blob = ShadNetClient::ExtractBlob(random, pos);
        assert(blob.size() <= random.size());
    }
}

bool WaitOk(ShadNetClient& c, u32 ms = 2000) {
    return c.WaitForConnection() == ShadNetState::Ok &&
           c.WaitForAuthenticated(ms) == ShadNetState::Ok;
}

} // namespace

int main() {
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    // S4: hostile ServerInfo lengths must fail the handshake before allocating the payload.
    {
        FakePeer peer([](FakePeer&, int) {}, ServerInfoMode::Oversized);
        ShadNetClient c;
        c.Start("127.0.0.1", peer.Start(), "Player1", "local");
        assert(c.WaitForConnection() == ShadNetState::FailureServerInfo);
        c.Stop();
    }
    {
        FakePeer peer([](FakePeer&, int) {}, ServerInfoMode::Undersized);
        ShadNetClient c;
        c.Start("127.0.0.1", peer.Start(), "Player1", "local");
        assert(c.WaitForConnection() == ShadNetState::FailureServerInfo);
        c.Stop();
    }
    {
        FakePeer peer([](FakePeer&, int) {}, ServerInfoMode::Truncated);
        ShadNetClient c;
        c.Start("127.0.0.1", peer.Start(), "Player1", "local");
        assert(c.WaitForConnection() == ShadNetState::FailureServerInfo);
        c.Stop();
    }

    // The connection wait itself is bounded even if the server never sends a header.
    {
        FakePeer peer([](FakePeer&, int) {}, ServerInfoMode::Silent);
        ShadNetClient c;
        c.Start("127.0.0.1", peer.Start(), "Player1", "local");
        assert(c.WaitForConnection(500) == ShadNetState::FailureConnect);
        c.Stop();
    }

    // N2: hostile inner length in a Login reply must fail authentication, not allocate 4 GiB.
    {
        FakePeer peer([](FakePeer&, int) {});
        peer.login_override_ = true;
        peer.login_payload_override_ = {0, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0};
        ShadNetClient c;
        c.Start("127.0.0.1", peer.Start(), "Player1", "local");
        assert(c.WaitForConnection() == ShadNetState::Ok);
        assert(c.WaitForAuthenticated(1000) != ShadNetState::Ok);
        c.Stop();
    }
    TestExtractBlobBounds();

    // N-4: a socket whose descriptor is >= FD_SETSIZE must still connect and handshake.
    // poll() has no fd-value limit; the old FD_SET path aborted inside glibc.
#ifndef _WIN32
    {
        std::vector<int> fill;
        for (int i = 0; i < 1100; ++i) {
            const int fd = ::open("/dev/null", O_RDONLY);
            if (fd < 0)
                break;
            fill.push_back(fd);
        }
        const int highest = fill.empty() ? -1 : fill.back();
        if (highest >= FD_SETSIZE) {
            std::printf("fd-over-FD_SETSIZE: testing socket fd %d\n", highest);
            FakePeer peer([](FakePeer&, int) {});
            ShadNetClient c;
            c.Start("127.0.0.1", peer.Start(), "Player1", "local");
            assert(c.WaitForConnection(2000) == ShadNetState::Ok);
            c.Stop();
        } else {
            std::printf("fd-over-FD_SETSIZE: skipped (highest fd %d)\n", highest);
        }
        for (const int fd : fill)
            ::close(fd);
    }
#endif

    // Immediate features.
    {
        FakePeer peer([](FakePeer& p, int) { p.SendFeatures(true, false, 0); });
        ShadNetClient c;
        c.Start("127.0.0.1", peer.Start(), "Player1", "local");
        assert(WaitOk(c));
        assert(c.WaitForServerFeatures(1000));
        assert(c.IsMatching2Enabled());
        assert(c.IsServerFeaturesSettled());
        c.Stop();
    }

    // Delayed features: the wait synchronizes instead of reading the pre-negotiation default.
    {
        FakePeer peer([](FakePeer& p, int) { p.SendFeatures(true, false, 120); });
        ShadNetClient c;
        c.Start("127.0.0.1", peer.Start(), "Player1", "local");
        assert(WaitOk(c));
        assert(c.WaitForServerFeatures(1500));
        assert(c.IsMatching2Enabled());
        c.Stop();
    }

    // Auth failure: no feature/publication path.
    {
        FakePeer peer([](FakePeer&, int) {});
        peer.login_error_ = ErrorType::LoginInvalidPassword;
        ShadNetClient c;
        c.Start("127.0.0.1", peer.Start(), "Player1", "bad");
        assert(c.WaitForConnection() == ShadNetState::Ok);
        assert(c.WaitForAuthenticated(1000) != ShadNetState::Ok);
        assert(!c.WaitForServerFeatures(100));
        c.Stop();
    }

    // Logout/Stop during the feature wait.
    {
        FakePeer peer([](FakePeer&, int) {}); // never answers features
        ShadNetClient c;
        c.Start("127.0.0.1", peer.Start(), "Player1", "local");
        assert(WaitOk(c));
        std::atomic<bool> result{true};
        const auto t0 = std::chrono::steady_clock::now();
        std::thread waiter([&] { result.store(c.WaitForServerFeatures(3000)); });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        c.Cancel();
        waiter.join();
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        assert(!result.load());
        assert(elapsed < std::chrono::milliseconds(1000));
        c.Stop();
    }

    // Unsupported/error feature reply: settled but Matching2 false, no hang.
    {
        FakePeer peer([](FakePeer& p, int) { p.SendFeatures(false, true, 0); });
        ShadNetClient c;
        c.Start("127.0.0.1", peer.Start(), "Player1", "local");
        assert(WaitOk(c));
        assert(c.WaitForServerFeatures(1000));
        assert(!c.IsMatching2Enabled());
        assert(c.IsServerFeaturesSettled());
        c.Stop();
    }

    // Reconnect: Stop/Start resets auth/features and takes the new peer's capability.
    {
        FakePeer first([](FakePeer& p, int) { p.SendFeatures(true, false, 0); });
        ShadNetClient c;
        c.Start("127.0.0.1", first.Start(), "Player1", "local");
        assert(WaitOk(c));
        assert(c.WaitForServerFeatures(1000) && c.IsMatching2Enabled());
        c.Stop();

        FakePeer second([](FakePeer& p, int) { p.SendFeatures(false, false, 0); });
        c.Start("127.0.0.1", second.Start(), "Player1", "local");
        assert(WaitOk(c));
        assert(c.WaitForServerFeatures(1000));
        assert(!c.IsMatching2Enabled());
        c.Stop();
    }

    // v3-3: the login declares UDP token capability only when the token path is wired.
    {
        ShadNetClient::SetUdpTokenPathWired(false);
        FakePeer peer([](FakePeer&, int) {});
        ShadNetClient c;
        c.Start("127.0.0.1", peer.Start(), "Player1", "local");
        assert(c.WaitForAuthenticated() == ShadNetState::Ok);
        for (int i = 0; i < 200 && !peer.login_seen.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        assert(peer.login_seen.load());
        assert(!peer.last_login_token_capable.load());
        c.Stop();
        ShadNetClient::SetUdpTokenPathWired(true);
        assert(ShadNetClient::UdpTokenPathWired());
    }

    std::puts("shadnet lifecycle fake-peer: ok");
    return 0;
}
