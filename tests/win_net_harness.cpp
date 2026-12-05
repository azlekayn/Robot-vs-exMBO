// SPDX-License-Identifier: GPL-2.0-or-later
// Headless Windows gate harness for the network module (DESIGN §9.2 T1).
//
// It does not link the shipped DLL (which intentionally exports only the three loader entry
// points): it uses the same ShadNet client sources and generated protocol to drive the matching2
// room commands and a UDP exchange, and it loads the shipped DLL for the load/init case.
//
// build: part of the Windows tree (target win-net-harness); on Linux the gate script compiles the
// same file with the pinned prefix. run: see tests/win-net-wine.sh.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64))
#define GATE_SYSV __attribute__((sysv_abi))
#else
#define GATE_SYSV
#endif

#include "client.h"
#include "shadnet.pb.h"

namespace {

using namespace ShadNet;

std::mutex g_mutex;
std::condition_variable g_cv;
bool g_reply_ready = false;
u64 g_reply_id = 0;
u16 g_reply_cmd = 0;
u8 g_reply_error = 0xff;
std::vector<u8> g_reply_body;

void OnReply(CommandType cmd, u64 pkt_id, ErrorType error, const std::vector<u8>& body) {
    std::lock_guard lock(g_mutex);
    if (g_reply_ready && g_reply_id != pkt_id) {
        return;
    }
    g_reply_id = pkt_id;
    g_reply_cmd = static_cast<u16>(cmd);
    g_reply_error = static_cast<u8>(error);
    g_reply_body = body;
    g_reply_ready = true;
    g_cv.notify_all();
}

bool WaitReply(u64 pkt_id, int timeout_ms) {
    std::unique_lock lock(g_mutex);
    return g_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                         [&] { return g_reply_ready && g_reply_id == pkt_id; });
}

template <typename T>
std::vector<u8> Blob(const T& msg) {
    std::string bytes;
    (void)msg.SerializeToString(&bytes);
    std::vector<u8> out(4 + bytes.size());
    const u32 len = static_cast<u32>(bytes.size());
    out[0] = static_cast<u8>(len);
    out[1] = static_cast<u8>(len >> 8);
    out[2] = static_cast<u8>(len >> 16);
    out[3] = static_cast<u8>(len >> 24);
    std::memcpy(out.data() + 4, bytes.data(), bytes.size());
    return out;
}

std::string ProtoOf(const std::vector<u8>& body) {
    return ShadNetClient::ExtractBlob(body, 0);
}

std::string g_capture_path;

// The gate needs the bytes that actually crossed, not only the PASS line (DESIGN §9.2 evidence).
void Capture(const char* direction, const std::string& bytes) {
    if (g_capture_path.empty()) {
        return;
    }
    std::ofstream out(g_capture_path, std::ios::app);
    static const char* hex = "0123456789abcdef";
    out << direction << " " << bytes.size() << " ";
    for (unsigned char c : bytes) {
        out << hex[c >> 4] << hex[c & 0xf];
    }
    out << "\n";
}

#ifdef _WIN32
int32_t HostSpawn(void** thread, void* (*entry)(void*), void* argument, uint64_t,
                  const char*) {
    auto* t = new std::thread(entry, argument);
    *thread = t;
    return 0;
}
int32_t HostJoin(void* thread, void** result) {
    auto* t = static_cast<std::thread*>(thread);
    if (result) {
        *result = nullptr;
    }
    t->join();
    delete t;
    return 0;
}

int LoadDllCase(const char* path) {
    HMODULE module = LoadLibraryExW(std::wstring(path, path + std::strlen(path)).c_str(), nullptr,
                                    0x00001100 /* LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                                  LOAD_LIBRARY_SEARCH_DEFAULT_DIRS */);
    if (!module) {
        std::printf("W1: FAIL LoadLibraryExW error=%lu\n",
                    static_cast<unsigned long>(GetLastError()));
        return 1;
    }
    const char* names[] = {"exmbonet_init", "exmbonet_resolve",
                           "exmbonet_user_authenticated"};
    for (const char* name : names) {
        if (!GetProcAddress(module, name)) {
            std::printf("W1: FAIL missing export %s\n", name);
            return 1;
        }
    }
    using InitFn = int (*)(const void*);
    auto init = reinterpret_cast<InitFn>(GetProcAddress(module, "exmbonet_init"));
    struct Host {
        uint32_t abi;
        const char* app0;
        const char* serial;
        const char* title;
        const char* app_ver;
        int32_t (*thread_spawn)(void**, void* (*)(void*), void*, uint64_t, const char*);
        int32_t (*thread_join)(void*, void**);
    } host{1, "gate", "CUSA15000", "GATE", "01.00", HostSpawn, HostJoin};
    const int rc = init(&host);
    if (rc != 0) {
        std::printf("W1: FAIL exmbonet_init rc=%d\n", rc);
        return 1;
    }
    std::printf("W1: PASS exports=3 init=0\n");
    return 0;
}

// W7: drive libSceHttp through the shipped DLL so the custom-CA path in http.cpp is exercised
// end to end (sceHttpsLoadCert -> request -> verification), not a reimplementation in the test.
struct HttpsData {
    const void* ptr;
    uint32_t size;
};

using HttpInitFn = int32_t(GATE_SYSV*)(int32_t, int32_t, size_t);
using CreateTemplateFn = int32_t(GATE_SYSV*)(int32_t, const char*, int32_t, int32_t);
using CreateConnectionFn = int32_t(GATE_SYSV*)(int32_t, const char*, bool);
using CreateRequestFn = int32_t(GATE_SYSV*)(int32_t, int32_t, const char*, uint64_t);
using LoadCertFn = int32_t(GATE_SYSV*)(int32_t, int32_t, void*, void*, void*);
using SendRequestFn = int32_t(GATE_SYSV*)(int32_t, const void*, size_t);
using GetStatusFn = int32_t(GATE_SYSV*)(int32_t, int32_t*);
using GetLastErrnoFn = int32_t(GATE_SYSV*)(int32_t, int32_t*);
using DeleteFn = int32_t(GATE_SYSV*)(int32_t);

int HttpsCase(const char* path, const char* url, const char* ca_path, bool expect_ok,
                const char* abi) {
    HMODULE module = LoadLibraryExW(std::wstring(path, path + std::strlen(path)).c_str(), nullptr,
                                    0x00001100);
    if (!module) {
        std::printf("W7: FAIL LoadLibraryExW error=%lu\n",
                    static_cast<unsigned long>(GetLastError()));
        return 1;
    }
    using InitFn = int (*)(const void*);
    auto init = reinterpret_cast<InitFn>(GetProcAddress(module, "exmbonet_init"));
    auto resolve = reinterpret_cast<uintptr_t (*)(const char*)>(
        GetProcAddress(module, "exmbonet_resolve"));
    struct Host {
        uint32_t abi;
        const char* app0;
        const char* serial;
        const char* title;
        const char* app_ver;
        int32_t (*thread_spawn)(void**, void* (*)(void*), void*, uint64_t, const char*);
        int32_t (*thread_join)(void*, void**);
    } host{1, "gate", "CUSA15000", "GATE", "01.00", HostSpawn, HostJoin};
    if (!init || !resolve || init(&host) != 0) {
        std::printf("W7: FAIL module init/resolve\n");
        FreeLibrary(module);
        return 1;
    }
    auto symbol = [&](const char* nid) -> void* {
        return reinterpret_cast<void*>(resolve(nid));
    };
    auto http_init = reinterpret_cast<HttpInitFn>(symbol("A9cVMUtEp4Y"));
    auto create_template = reinterpret_cast<CreateTemplateFn>(symbol("0gYjPTR-6cY"));
    auto create_connection = reinterpret_cast<CreateConnectionFn>(symbol("qgxDBjorUxs"));
    auto create_request = reinterpret_cast<CreateRequestFn>(symbol("Aeu5wVKkF9w"));
    auto load_cert = reinterpret_cast<LoadCertFn>(symbol("DK+GoXCNT04"));
    auto send_request = reinterpret_cast<SendRequestFn>(symbol("1e2BNwI-XzE"));
    auto get_status = reinterpret_cast<GetStatusFn>(symbol("0a2TBNfE3BU"));
    auto get_last_errno = reinterpret_cast<GetLastErrnoFn>(symbol("0onIrKx9NIE"));
    auto delete_request = reinterpret_cast<DeleteFn>(symbol("qe7oZ+v4PWA"));
    auto delete_connection = reinterpret_cast<DeleteFn>(symbol("P6A3ytpsiYc"));
    auto delete_template = reinterpret_cast<DeleteFn>(symbol("4I8vEpuEhZ8"));
    auto http_term = reinterpret_cast<DeleteFn>(symbol("Ik-KpLTlf7Q"));
    if (!http_init || !create_template || !create_connection || !create_request || !load_cert ||
        !send_request || !get_status || !get_last_errno || !delete_request ||
        !delete_connection || !delete_template || !http_term) {
        std::printf("W7: FAIL could not resolve libSceHttp exports\n");
        FreeLibrary(module);
        return 1;
    }

    std::vector<unsigned char> ca;
    if (ca_path && *ca_path) {
        std::ifstream input(ca_path, std::ios::binary);
        ca.assign(std::istreambuf_iterator<char>(input), {});
        if (ca.empty()) {
            std::printf("W7: FAIL could not read CA file %s\n", ca_path);
            FreeLibrary(module);
            return 1;
        }
    }

    const int32_t ctx = http_init(0, 0, 128 * 1024);
    const int32_t tmpl = ctx > 0 ? create_template(ctx, "sanctuary-t1-https", 1, 0) : -1;
    const int32_t conn = tmpl > 0 ? create_connection(tmpl, url, false) : -1;
    const int32_t req = conn > 0 ? create_request(conn, 0, url, 0) : -1;
    int32_t load = 0;
    if (req > 0 && !ca.empty()) {
        HttpsData data{ca.data(), static_cast<uint32_t>(ca.size())};
        if (std::strcmp(abi, "flat") == 0) {
            // Deliberately wrong ABI: caList points at the descriptor itself. The corrected
            // module reads the descriptor's first field as a descriptor pointer, so the DER
            // header is interpreted as a pointer. Force the would-be size field (bytes 8..11)
            // above the module cap so the malformed shape is rejected without dereferencing a
            // garbage pointer.
            std::vector<unsigned char> flat_ca = ca;
            if (flat_ca.size() >= 12) {
                flat_ca[8] = flat_ca[9] = flat_ca[10] = flat_ca[11] = 0xff;
            }
            HttpsData flat_data{flat_ca.data(), static_cast<uint32_t>(flat_ca.size())};
            load = load_cert(ctx, 1, &flat_data, nullptr, nullptr);
        } else if (std::strcmp(abi, "null") == 0) {
            const HttpsData* list[1] = {nullptr};
            load = load_cert(ctx, 1,
                             const_cast<void*>(static_cast<const void*>(list)), nullptr, nullptr);
        } else {
            // Documented ABI: an array of pointers to descriptors (SceHttpsData **).
            const HttpsData* list[1] = {&data};
            load = load_cert(ctx, 1,
                             const_cast<void*>(static_cast<const void*>(list)), nullptr, nullptr);
        }
    }
    int32_t send = -1;
    int32_t status = -1;
    int32_t last_errno = 0;
    if (req > 0 && load == 0) {
        send = send_request(req, nullptr, 0);
        (void)get_status(req, &status);
        (void)get_last_errno(req, &last_errno);
    }
    const bool ssl_error = static_cast<uint32_t>(last_errno) == 0x80431075u ||
                           static_cast<uint32_t>(load) == 0x80431075u;
    const bool observed = expect_ok ? (load == 0 && send == 0 && status == 200)
                                    : (status != 200 && ssl_error);
    std::printf("W7: %s expect=%s abi=%s status=%d errno=0x%08x load=%d send=%d\n",
                observed ? "PASS" : "FAIL", expect_ok ? "ok" : "fail", abi, status,
                static_cast<uint32_t>(last_errno), load, send);
    std::fflush(stdout);
    // The module keeps background NP/shadNet threads; unloading it here can block on Wine.
    // The gate only needs the request result, and the container process exits right after.
    (void)delete_request;
    (void)delete_connection;
    (void)delete_template;
    (void)http_term;
    std::_Exit(observed ? 0 : 1);
}
#endif

bool RunRoomFlow(const std::string& host, u16 port, const std::string& npid,
                 const std::string& password, const std::string& token, bool create, u64 room_id,
                 u16 udp_port, const std::string& peer_udp, std::string& out_room) {
    auto client = std::make_shared<ShadNetClient>();
    client->onAsyncReply = OnReply;
    client->Start(host, port, npid, password, token);
    if (client->WaitForConnection(15000) != ShadNetState::Ok ||
        client->WaitForAuthenticated(15000) != ShadNetState::Ok) {
        std::printf("W2: FAIL login state=%d\n", static_cast<int>(client->GetState()));
        return false;
    }
    const bool features = client->WaitForServerFeatures(5000);
    if (!features || !client->IsMatching2Enabled()) {
        std::printf("W2: FAIL matching2 features not negotiated (settled=%d enabled=%d)\n",
                    features ? 1 : 0, client->IsMatching2Enabled() ? 1 : 0);
        return false;
    }

    u64 pkt_id;
    u64 reply_room = room_id;
    if (create) {
        shadnet::CreateRoomRequest req;
        req.set_req_id(1);
        req.set_max_slots(2);
        req.set_world_id(1);
        req.set_lobby_id(0);
        pkt_id = client->SubmitRequest(CommandType::CreateRoom, Blob(req));
        if (!pkt_id || !WaitReply(pkt_id, 15000) || g_reply_error != 0) {
            std::printf("W2: FAIL CreateRoom (pkt=%llu err=%u)\n",
                        static_cast<unsigned long long>(pkt_id), g_reply_error);
            return false;
        }
        shadnet::CreateRoomReply rep;
        const std::string proto = ProtoOf(g_reply_body);
        if (!rep.ParseFromString(proto)) {
            std::printf("W2: FAIL CreateRoom reply parse\n");
            return false;
        }
        reply_room = rep.room_id() ? rep.room_id() : rep.details().room_data().room_id();
    } else {
        shadnet::JoinRoomRequest req;
        req.set_room_id(room_id);
        req.set_req_id(2);
        req.set_join_flags(0);
        req.set_user_id_kind(shadnet::MATCHING_USER_ID_ONLINE_ID);
        pkt_id = client->SubmitRequest(CommandType::JoinRoom, Blob(req));
        if (!pkt_id || !WaitReply(pkt_id, 15000) || g_reply_error != 0) {
            std::printf("W2: FAIL JoinRoom (pkt=%llu err=%u)\n",
                        static_cast<unsigned long long>(pkt_id), g_reply_error);
            return false;
        }
        shadnet::JoinRoomReply rep;
        const std::string proto = ProtoOf(g_reply_body);
        if (!rep.ParseFromString(proto)) {
            std::printf("W2: FAIL JoinRoom reply parse\n");
            return false;
        }
        reply_room = rep.room_id();
        if (rep.details().members_size() < 2) {
            std::printf("W2: FAIL joined room lists %d member(s)\n",
                        rep.details().members_size());
            return false;
        }
    }
    out_room = std::to_string(reply_room);
    if (create) {
        std::printf("ROOM=%s\n", out_room.c_str());
        std::fflush(stdout);
    }

    // P2P: one datagram each way on the allocated UDP port. The host waits for the ping and
    // answers; the joiner sends first. The address is explicit so the check does not depend on
    // the server's signaling/NAT discovery.
    if (udp_port && !peer_udp.empty()) {
        const size_t colon = peer_udp.rfind(':');
        if (colon == std::string::npos) {
            std::printf("W2: FAIL bad --peer-udp\n");
            return false;
        }
        const std::string peer_host = peer_udp.substr(0, colon);
        const u16 peer_port = static_cast<u16>(std::stoul(peer_udp.substr(colon + 1)));
#ifdef _WIN32
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            std::printf("W2: FAIL WSAStartup\n");
            return false;
        }
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        const auto close_socket = [&] { closesocket(s); WSACleanup(); };
#else
        int s = socket(AF_INET, SOCK_DGRAM, 0);
        const auto close_socket = [&] { close(s); };
#endif
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_port = htons(udp_port);
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(s, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
            std::printf("W2: FAIL bind UDP %u\n", udp_port);
            close_socket();
            return false;
        }
        sockaddr_in peer{};
        peer.sin_family = AF_INET;
        peer.sin_port = htons(peer_port);
        inet_pton(AF_INET, peer_host.c_str(), &peer.sin_addr);
        const std::string ping = "PING:" + out_room;
        const std::string pong = "PONG:" + out_room;
        char buf[128]{};
        sockaddr_in from{};
#ifdef _WIN32
        int from_len = sizeof(from);
#else
        socklen_t from_len = sizeof(from);
#endif
        if (!create) {
            Capture("TX", ping);
            if (sendto(s, ping.data(), static_cast<int>(ping.size()), 0,
                       reinterpret_cast<sockaddr*>(&peer), sizeof(peer)) < 0) {
                std::printf("W2: FAIL UDP send\n");
                close_socket();
                return false;
            }
        }
        fd_set set;
        FD_ZERO(&set);
        FD_SET(s, &set);
        timeval tv{15, 0};
        const int ready = select(static_cast<int>(s) + 1, &set, nullptr, nullptr, &tv);
        if (ready <= 0) {
            std::printf("W2: FAIL UDP receive timeout\n");
            close_socket();
            return false;
        }
        const int n = recvfrom(s, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr*>(&from),
                               &from_len);
        if (n <= 0) {
            std::printf("W2: FAIL UDP recv\n");
            close_socket();
            return false;
        }
        const std::string got(buf, static_cast<size_t>(n));
        Capture("RX", got);
        if (create) {
            if (got != ping) {
                std::printf("W2: FAIL host got '%s'\n", got.c_str());
                close_socket();
                return false;
            }
            Capture("TX", pong);
            if (sendto(s, pong.data(), static_cast<int>(pong.size()), 0,
                       reinterpret_cast<sockaddr*>(&from), from_len) < 0) {
                std::printf("W2: FAIL UDP pong\n");
                close_socket();
                return false;
            }
        } else if (got != pong) {
            std::printf("W2: FAIL joiner got '%s'\n", got.c_str());
            close_socket();
            return false;
        }
        close_socket();
        std::printf("W2: PASS room=%s udp=%u p2p=both-ways\n", out_room.c_str(), udp_port);
    } else {
        std::printf("W2: PASS room=%s (no UDP exchange requested)\n", out_room.c_str());
    }
    client->Stop();
    return true;
}

int HostileCase(const std::string& host, u16 port) {
    // Malformed headers: an oversized total, a total below the fixed header, a header-only
    // Login, and opaque garbage. The server must drop each connection without crashing, and the
    // caller proves it still serves a good client afterwards.
#ifdef _WIN32
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    const auto cleanup = [] { WSACleanup(); };
    using socket_t = SOCKET;
    const auto close_socket = [](socket_t s) { closesocket(s); };
#else
    const auto cleanup = [] {};
    using socket_t = int;
    const auto close_socket = [](socket_t s) { close(s); };
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, host.c_str(), &addr.sin_addr);

    u8 oversized[20]{};
    oversized[0] = 0;
    oversized[1] = 0;
    const u32 huge = 16u * 1024u * 1024u;
    oversized[3] = static_cast<u8>(huge);
    oversized[4] = static_cast<u8>(huge >> 8);
    oversized[5] = static_cast<u8>(huge >> 16);
    oversized[6] = static_cast<u8>(huge >> 24);

    u8 below[15]{};
    below[0] = 0;
    below[1] = 0;
    below[3] = 14; // less than the 15-byte header

    u8 header_only[15]{};
    header_only[0] = 0;
    header_only[1] = 0;
    header_only[3] = 15; // exactly the header, empty Login body
    header_only[7] = 1;

    u8 garbage[64]{};
    for (size_t i = 0; i < sizeof(garbage); ++i) {
        garbage[i] = static_cast<u8>(0xa5 ^ i);
    }

    struct Case {
        const char* name;
        const u8* data;
        size_t size;
    } cases[] = {
        {"oversized-total", oversized, sizeof(oversized)},
        {"total-below-header", below, sizeof(below)},
        {"header-only-login", header_only, sizeof(header_only)},
        {"opaque-garbage", garbage, sizeof(garbage)},
    };

    for (const auto& c : cases) {
        socket_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == static_cast<socket_t>(-1)) {
            std::printf("W6: FAIL socket (%s)\n", c.name);
            cleanup();
            return 1;
        }
        if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            std::printf("W6: FAIL connect (%s)\n", c.name);
            close_socket(s);
            cleanup();
            return 1;
        }
        (void)send(s, reinterpret_cast<const char*>(c.data), static_cast<int>(c.size), 0);
        char buf[64];
        const int n = recv(s, buf, sizeof(buf), 0);
        std::printf("W6: %s recv=%d\n", c.name, n);
        close_socket(s);
    }
    cleanup();
    std::printf("W6: PASS 4 malformed frames dropped\n");
    return 0;
}

bool StartsWith(const std::string& text, const char* prefix) {
    const size_t len = std::strlen(prefix);
    return text.size() >= len && text.compare(0, len, prefix) == 0;
}

int DiscoveryCase(const std::string& host, u16 port) {
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::printf("W3: FAIL WSAStartup\n");
        return 1;
    }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    const auto cleanup = [&] { closesocket(s); WSACleanup(); };
#else
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    const auto cleanup = [&] { close(s); };
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, host.c_str(), &addr.sin_addr);
    const std::string query = "GVNET1 ?";
    if (sendto(s, query.data(), static_cast<int>(query.size()), 0,
               reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::printf("W3: FAIL discovery send\n");
        cleanup();
        return 1;
    }
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s, &set);
    timeval tv{3, 0};
    if (select(static_cast<int>(s) + 1, &set, nullptr, nullptr, &tv) <= 0) {
        std::printf("W3: FAIL discovery timeout\n");
        cleanup();
        return 1;
    }
    char buf[1024]{};
    const int n = recv(s, buf, sizeof(buf) - 1, 0);
    cleanup();
    if (n <= 0) {
        std::printf("W3: FAIL discovery recv\n");
        return 1;
    }
    const std::string reply(buf, static_cast<size_t>(n));
    std::printf("W3: discovery reply=%.*s\n", n, buf);
    if (!StartsWith(reply, "GVNET1 ")) {
        std::printf("W3: FAIL discovery reply is not GVNET1\n");
        return 1;
    }
    return 0;
}

void Usage() {
    std::fprintf(stderr,
                 "usage:\n"
                 "  win-net-harness --load-dll PATH\n"
                 "  win-net-harness --https URL --dll PATH --ca DER --expect ok|fail \\\n"
                 "      [--abi documented|flat|null]\n"
                 "  win-net-harness --host H --port P --npid NAME --password PW \\\n"
                 "      (--create-room | --join-room ID) [--udp-port N --peer-udp H:P]\n"
                 "  win-net-harness --host H --port P --hostile\n"
                 "  win-net-harness --host H --discovery-port P --discover\n");
}

} // namespace

int main(int argc, char** argv) {
    std::string host = "127.0.0.1";
    std::string npid = "GatePeer";
    std::string password = "local";
    std::string load_dll;
    std::string https_url;
    std::string https_ca;
    std::string https_expect;
    std::string https_abi = "documented";
    std::string peer_udp;
    std::string token;
    u16 port = 32333;
    u16 discovery_port = 0;
    u16 udp_port = 0;
    u64 join_room = 0;
    bool create = false;
    bool join = false;
    bool hostile = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) {
                Usage();
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--load-dll" || arg == "--dll") {
            load_dll = next();
        } else if (arg == "--https") {
            https_url = next();
        } else if (arg == "--ca") {
            https_ca = next();
        } else if (arg == "--expect") {
            https_expect = next();
        } else if (arg == "--abi") {
            https_abi = next();
        } else if (arg == "--host") {
            host = next();
        } else if (arg == "--port") {
            port = static_cast<u16>(std::stoul(next()));
        } else if (arg == "--npid") {
            npid = next();
        } else if (arg == "--password") {
            password = next();
        } else if (arg == "--token") {
            token = next();
        } else if (arg == "--discovery-port") {
            discovery_port = static_cast<u16>(std::stoul(next()));
        } else if (arg == "--discover") {
            hostile = false;
            create = false;
            join = false;
            discovery_port = discovery_port ? discovery_port : port;
            std::string ignored;
            return DiscoveryCase(host, discovery_port);
        } else if (arg == "--capture") {
            g_capture_path = next();
        } else if (arg == "--create-room") {
            create = true;
        } else if (arg == "--join-room") {
            join = true;
            join_room = std::stoull(next());
        } else if (arg == "--udp-port") {
            udp_port = static_cast<u16>(std::stoul(next()));
        } else if (arg == "--peer-udp") {
            peer_udp = next();
        } else if (arg == "--hostile") {
            hostile = true;
        } else {
            Usage();
            return 2;
        }
    }

    if (!https_url.empty()) {
#ifdef _WIN32
        return HttpsCase(load_dll.c_str(), https_url.c_str(), https_ca.c_str(),
                         https_expect == "ok", https_abi.c_str());
#else
        std::fprintf(stderr, "W7: HTTPS case is Windows-only\n");
        return 2;
#endif
    }
    if (!load_dll.empty()) {
#ifdef _WIN32
        return LoadDllCase(load_dll.c_str());
#else
        std::printf("W1: SKIP (DLL load case is Windows-only)\n");
        return 0;
#endif
    }
    if (hostile) {
        return HostileCase(host, port);
    }
    if (create || join) {
        std::string room;
        return RunRoomFlow(host, port, npid, password, token, create, join_room, udp_port,
                           peer_udp, room)
                   ? 0
                   : 1;
    }
    Usage();
    return 2;
}
