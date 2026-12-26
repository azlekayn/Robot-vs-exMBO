// SPDX-License-Identifier: GPL-2.0-or-later
// gvnet-server: a small shadNet server for playing two (or more) instances of the game against or
// with each other on one computer or a LAN: the online modes' matchmaking (NpMatching2 rooms) and
// the players' addresses for their peer-to-peer connection (the UDP "STUN" port). It speaks the
// protocol of the online module's shadNet client (shadps4/shadnet/client.cpp, shadnet.proto).
//
// What a public server does and this one does not: accounts (any name signs in, no password),
// friends lists kept anywhere (everyone signed in is everyone's friend), scores (every score
// request answers "not found"), the WebAPI. Rooms, members and their data live in memory.
//
// The room logic follows Wozzardman/shadnet-p2p's cmd_matching.cpp (GPL-2.0-or-later): member ids
// (slot << 4 | counter), room events (0x1101 joined, 0x1102 left, 0x1103 kicked out, 0x1106 room
// data), owner succession, slot counts and the search filters.
//
// On top of the game protocol it serves the launcher and the people playing:
//
//   * a read-only HTTP status endpoint (--status-port, loopback by default, optional bearer token)
//     and an atomically replaced JSON status file (--status-file) for the launcher;
//   * LAN discovery (--announce): a "GVNET1 {...}" UDP broadcast every two seconds plus answers to
//     a unicast "GVNET1 ?" query (--discovery-port, no player names or addresses in it);
//   * one room list per server: the sign-in token is a room code that admits an INTERNET client and
//     nothing else (case-insensitive, dashes and spaces ignored; empty = no code, LOCAL peers).
//     INTERNET peers need a strong code registered by a LOCAL sign-in. Every signed-in client sees
//     the same rooms, names and endpoints; groups that must not meet use separate servers;
//   * an optional server password (--password) that the game's sign-in password must match.
//
// It also answers the invite page (GET /join/<CODE>) that turns a code into an exmbo:// deep link.
//
//   gvnet-server [--port 31333] [--bind 127.0.0.1] [--name NAME] [--verbose]
//                [--status-port 31336|0] [--status-bind 127.0.0.1] [--status-token T]
//                [--status-file PATH] [--announce] [--discovery-port 31337]
//                [--password PW] [--public-url URL]
//
//   UDP is on port + 1. SIGTERM/SIGINT close every socket, remove the status file and exit 0.

#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

#include "platform.h"
#include "public_addr.h"
#include "sha256.h"
#include "upnp_map.h"
#include "shadnet.pb.h"
#include "shadnet/compat_gate.h"

namespace platform = gvnet::platform;

namespace {

constexpr uint32_t kProtocolVersion = 1;
// One room list per server (USER-DECISIONS 2026-12-04; OI-11 section 4, option A): the room code
// admits an *internet* client at sign-in (CmdLogin) and nothing else. Lobby privacy is the game's
// own room passwords. Every server-wide table (rooms, names, attributes, UDP bindings) keys its
// scope with this one constant, so two clients with different codes (and one with none) see the
// same rooms. Client::lobby / Room::lobby survive only as operator status ("signed in with a
// code").
const std::string kServerScope;
constexpr size_t kHeaderSize = 15;
// The game's matching messages are small; a 256 KiB packet is already generous. Room chat and
// attribute payloads have their own, smaller limits below.
constexpr uint32_t kMaxPacket = 256 * 1024;
constexpr size_t kMaxRoomMessage = 16 * 1024;
constexpr size_t kMaxAttrData = 64 * 1024;
constexpr size_t kMaxBinAttrs = 32;
// Aggregate storage budgets. A single client can otherwise publish 32 x 64 KiB per name and
// cycling names can retain gigabytes. These bounds are independent of the wire format:
// legitimate attributes are kept, and eviction is oldest-first over the one server namespace.
constexpr size_t kMaxUserInfoEntryBytes = 256 * 1024;
constexpr size_t kMaxUserInfoBytesGlobal = 32 * 1024 * 1024;
// All binary attributes attached to one room (member, internal, external and search) share this
// budget. 128 KiB is far more than the matching messages use and keeps a full room reply well
// inside one protocol frame.
constexpr size_t kMaxRoomAttrBytes = 128 * 1024;
constexpr size_t kMaxTitle = 128;
constexpr size_t kMaxNpid = 64;
constexpr size_t kMaxListItems = 256;
constexpr const char* kServerVersion = "gvnet-server 3";
constexpr uint16_t kDefaultPort = 31333, kDefaultStatusPort = 31336, kDefaultDiscoveryPort = 31337;
constexpr size_t kMaxHttpRequest = 8192;
constexpr size_t kMaxLobbyCode = 64;
constexpr uint64_t kAnnounceIntervalUsec = 2000000;
constexpr uint64_t kStatusFileIntervalUsec = 2000000;
constexpr uint64_t kHttpTimeoutUsec = 5000000;
// A client that does not drain its socket is disconnected at this much queued output.
constexpr size_t kMaxClientOut = 1 << 20;
constexpr size_t kMaxHttpOut = 1 << 20;
// Largest reply message that still fits one protocol frame: header, one error byte and the
// 4-byte protobuf length are part of the frame. Handlers check this before Blob() so a reply is
// never serialized just to be discarded by the per-client output cap.
constexpr size_t kMaxReplyMessage = kMaxPacket - kHeaderSize - 5;
constexpr size_t kMaxHttpConnections = 64;
constexpr size_t kMaxClientsDefault = 256;
constexpr size_t kMaxClientsPerIpDefault = 8;
// Unauthenticated sockets are the cheapest for an attacker to hold: cap how many may exist at
// once, how fast one address may open them, and how long a connection may stay unauthenticated
// (counted from accept, so a slow trickle of partial frames cannot reset it).
constexpr size_t kMaxUnauthenticatedClientsDefault = 32;
constexpr size_t kMaxUnauthPerSourceDefault = 2;
constexpr size_t kMaxAcceptBuckets = 4096;
constexpr uint32_t kLoginTimeoutDefaultSec = 10;
constexpr uint32_t kConnRateDefaultPerMin = 60; // sustained connections per IP
constexpr uint32_t kConnBurstDefault = 20;
// A game connection sends a handful of commands per second; 600/s with a 1200 burst leaves
// matching joins/leaves and chat far below the limit while stopping a command flood.
constexpr uint32_t kCmdRateDefaultPerSec = 600;
constexpr uint32_t kCmdBurstDefault = 1200;
// Room codes for internet clients: the new 12-character 57-bit code and the old 16-character
// 80-bit code are both strong. The fingerprint table keeps a keyed SHA-256/HMAC, never the code
// itself, and is capped independently of the code length.
constexpr size_t kStrongCodeChars = 16;
constexpr size_t kShortStrongCodeChars = 12;
constexpr size_t kMaxRegisteredCodes = 1024;
constexpr size_t kMaxCodeFailures = 4096;
constexpr uint64_t kInterfaceRefreshUsec = 30'000'000;
constexpr uint64_t kMissRefreshUsec = 5'000'000;
constexpr uint64_t kRouteCacheUsec = 30'000'000;
constexpr size_t kMaxRouteCache = 4096;
constexpr uint64_t kCodeBackoffCapUsec = 300'000'000;
constexpr uint64_t kUnauthenticatedTimeoutUsec = 10'000'000;
constexpr uint32_t kIdleTimeoutDefaultSec = 1800; // authenticated clients; see docs
// How long a kept room seat waits for the client to prove it is using it. A resumed client is in
// its room already and issues room-scoped commands (a signaling resolve alone comes within a
// second), but an idle client waiting alone in a room may send none for a while, so the grace is
// twice the 30 s relay grant. The seat is still released (and the peers told) afterwards.
constexpr uint64_t kSeatResumeUsec = 60'000'000;
constexpr uint64_t kUdpTtlUsec = 120'000'000;
// A join uses the client's live UDP binding only when it was confirmed by a signed-in STUN ping
// recently (the game pings every 5 s). An older entry may belong to a previous room/session or
// to a NAT mapping that has since expired; the join then publishes (peer_ip, 0) and the first
// ping repairs it, with a member-data update pushed to the room. Never advertise a stale endpoint.
constexpr uint64_t kBindingFreshUsec = 20'000'000;
// A token-bearing STUN ping leaves a binding token-bound; a token-less (older) client can then
// no longer move it (it may still refresh the same endpoint). Rebind churn is additionally
// limited per NPID and per UDP ping.
constexpr uint64_t kMinRebindIntervalUsec = 2'000'000;
// A member's live endpoint is pushed to the room at most this often; a change inside the window
// is coalesced and the latest binding is sent when the window expires.
constexpr uint64_t kPushIntervalUsec = 1'000'000;
constexpr double kUdpPingPerSecond = 50.0;
constexpr double kUdpPingBurst = 100.0;
// Invalid/no-op pings are charged to the *source* address, never to the victim's per-NPID
// bucket: a same-NAT attacker must not be able to starve the victim's valid token pings. The
// table is bounded and expires idle sources; an attacker only exhausts its own budget.
constexpr size_t kMaxInvalidPingSources = 4096;
constexpr uint64_t kInvalidPingSourceTtlUsec = 60'000'000;
constexpr double kInvalidPingPerSecond = 20.0;
constexpr double kInvalidPingBurst = 40.0;
constexpr size_t kMaxUdpEntries = 1024;
// One namespace per server means one bucket for these tables; the global caps below are the only
// bound (per-source fairness stays where it always was: accept buckets, cmd/STUN rate limiter).
constexpr size_t kMaxUserInfoEntries = 1024;
constexpr size_t kMaxUserIdsGlobal = 4096;
constexpr size_t kMaxStatusDetailItems = 200;
constexpr size_t kMaxDiscoveryRepliesPerSecond = 10;
constexpr uint64_t kDiscoveryPerSourceUsec = 2'000'000;

enum PacketType : uint8_t { Request = 0, Reply = 1, Notification = 2, ServerInfo = 3 };
enum Command : uint16_t {
    Login = 0, Terminate = 1, Create = 2, Delete = 3, AddFriend = 8, RemoveFriend = 9,
    AddBlock = 10, RemoveBlock = 11, GetServerFeatures = 12, SetClientVersion = 13,
    GetBoardInfos = 30, GetScoreGameDataByAccId = 38, GetToken = 39, SetAppearOffline = 40,
    DeclareUdpLegacy = 41,
    ContextStart = 100, CreateRoom = 101, JoinRoom = 102, LeaveRoom = 103, SearchRoom = 104,
    RequestSignalingInfos = 105, ContextStop = 106, SetUserInfo = 107, SetRoomDataInternal = 108,
    SetRoomDataExternal = 109, KickoutRoomMember = 110, GetWorldInfoList = 111,
    GetRoomDataExternalList = 112, GetUserInfoList = 113, GetRoomMemberDataExternalList = 114,
    SendRoomMessage = 115,
};
enum Notify : uint16_t {
    FriendNew = 6,
    FriendStatus = 8,
    RoomEvent = 10,
    RoomMessage = 11,
    // 8 raw bytes: the per-session STUN token (little-endian u64), sent once after a successful
    // login reply. An older client ignores an unknown notification type.
    StunToken = 12,
    // Notification 19: sign this client out and say why. reason 1 = client version, 2 = the
    // client's game plane (compat bits) is not this server's; message is for the player.
    ClientRejected = 19,
};
enum Error : uint8_t {
    NoError = 0, Malformed = 1, Invalid = 2, InvalidInput = 3, LoginInvalidPassword = 8,
    RoomMissing = 14, RoomAlreadyJoined = 15, RoomFull = 16, Unauthorized = 23, NotFound = 26,
    Blocked = 27,
};

#ifdef GVNET_TEST
// Fault injection for the predicate binary only. It lets the regression suite exercise the
// exception boundary and JoinRoom rollback without an allocator failure.
bool g_test_fail_next_handle = false;
bool g_test_fail_after_join_insert = false;
#endif

constexpr uint32_t kEventMemberJoined = 0x1101, kEventMemberLeft = 0x1102,
                   kEventKickedOut = 0x1103, kEventRoomDataInternal = 0x1106,
                   kEventMemberDataInternal = 0x1107;
constexpr uint32_t kCauseLeave = 1, kCauseKickout = 2, kCauseServer = 4;
constexpr uint32_t kRoomFlagFull = 0x20000000, kRoomFlagHidden = 0x10000000,
                   kRoomFlagNatRestriction = 0x04000000, kMemberFlagOwner = 0x80000000;
constexpr uint16_t kIntAttr1 = 0x4C, kIntAttr8 = 0x53, kSearchBinAttr = 0x54, kExtBinAttr1 = 0x55,
                   kExtBinAttr2 = 0x56, kIntBinAttr1 = 0x57, kIntBinAttr2 = 0x58;
constexpr int32_t kKickedOutStatus = static_cast<int32_t>(0xFF000019u);

bool g_verbose = false;
#define LOG(...) do { std::printf("gvnet: " __VA_ARGS__); std::printf("\n"); std::fflush(stdout); } while (0)
#define VLOG(...) do { if (g_verbose) LOG(__VA_ARGS__); } while (0)

uint64_t NowUsec() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count());
}

// ---- configuration (set once in main, read everywhere else) ----

platform::StopFlag g_stop;
std::string g_name;                 // --name, shown by discovery and /status
// Default announced name. Never the machine host name: it would leak a private name to LAN
// peers and the status page.
constexpr const char* kDefaultServerName = "Robot vs exMBO host";
std::string g_bind_addr = "127.0.0.1";
uint16_t g_port = kDefaultPort;
uint16_t g_status_port = kDefaultStatusPort;
std::string g_status_bind = "127.0.0.1";
std::string g_status_token;         // empty = no bearer check
std::string g_status_file;          // empty = no status file
bool g_status_trust_loopback = false; // --status-trust-loopback: direct loopback peers see detail
bool g_announce = false;
// UPnP is on by default for a non-loopback host; --no-upnp and either legacy/current env name
// set to 0 disable it.
bool g_upnp = true;
uint16_t g_discovery_port = kDefaultDiscoveryPort;
std::string g_password;             // empty = open server
std::string g_public_url;           // authority used for the /join exmbo:// link, if given
// The host's public IPv4 for internet peers that need a LAN member: --public-ip or the IGD's
// GetExternalIPAddress. Empty means unknown; the member address is then left alone and a warning
// is printed once.
std::string g_public_ip;
#ifdef GVNET_TEST
// The predicate test uses TEST-NET addresses; the shipping server must never advertise one.
constexpr bool kAllowDocumentationAddresses = true;
#else
constexpr bool kAllowDocumentationAddresses = false;
#endif
uint32_t g_started_unix = 0;
size_t g_max_clients = kMaxClientsDefault;
size_t g_max_clients_per_ip = kMaxClientsPerIpDefault;
size_t g_max_unauth_clients = kMaxUnauthenticatedClientsDefault;
size_t g_max_unauth_per_source = kMaxUnauthPerSourceDefault;
bool g_container_source_guard = false;
bool g_all_peers_internet = false;   // --all-peers-internet: every peer needs a room code
bool g_generate_room_code = false;   // --generate-room-code: write one fresh code at startup
std::string g_room_code_out;         // --room-code-out (path for the generated code)
std::vector<std::string> g_startup_codes; // --room-code (repeatable)
std::string g_room_codes_file;       // --room-codes-file
uint32_t g_login_timeout_sec = kLoginTimeoutDefaultSec;
uint32_t g_conn_rate_per_min = kConnRateDefaultPerMin;
uint32_t g_conn_burst = kConnBurstDefault;
uint32_t g_cmd_rate_per_sec = kCmdRateDefaultPerSec;
uint32_t g_cmd_burst = kCmdBurstDefault;
uint32_t g_idle_timeout_sec = kIdleTimeoutDefaultSec;
bool g_stun_any_source = false; // --stun-any-source / GVNET_STUN_ANY_SOURCE=1
platform::Socket g_status_listener = platform::kInvalidSocket;
platform::Socket g_discovery_fd = platform::kInvalidSocket; // receive + unicast replies
platform::Socket g_announce_fd = platform::kInvalidSocket;  // SO_BROADCAST, announce only
std::map<uint32_t, uint64_t> g_discovery_last_reply; // source IPv4 -> last reply (rate limit)
uint64_t g_discovery_window_start = 0;               // global reply budget
uint32_t g_discovery_window_count = 0;

std::string JsonQuote(const std::string& s) {
    std::string out = "\"";
    for (const unsigned char ch : s) {
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '/': out += "\\/"; break;
        case '<': out += "\\u003c"; break;
        case '>': out += "\\u003e"; break;
        case '&': out += "\\u0026"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (ch < 0x20) {
                char buf[7];
                std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
                out += buf;
            } else {
                out.push_back(static_cast<char>(ch));
            }
        }
    }
    out.push_back('"');
    return out;
}

std::string HtmlEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (const char ch : s) {
        switch (ch) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&#39;"; break;
        case '/': out += "&#x2F;"; break;
        case '`': out += "&#x60;"; break;
        case '=': out += "&#x3D;"; break;
        default: out.push_back(ch);
        }
    }
    return out;
}

// A room code is the sign-in token in a strict alphabet: upper-case A-Z and 0-9, no dashes or
// spaces. Anything else is not a code (login rejects it; /join answers 400 without echoing it).
std::optional<std::string> NormalizeCode(const std::string& in) {
    std::string out;
    for (const unsigned char ch : in) {
        if (ch == '-' || ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
        if (!std::isalnum(ch)) return std::nullopt;
        out.push_back(static_cast<char>(std::toupper(ch)));
        if (out.size() > kMaxLobbyCode) return std::nullopt;
    }
    return out;
}

// MBON ships per-region SKUs that are the same game to players and speak the same matching
// protocol: JP CUSA15000, EU CUSA18683, US CUSA18758, Asia CUSA15006. Room ids, names, friend
// lists and signalling are scoped by this canonical key (the only scope there is; the room code
// is not one) so those SKUs find each other. Every other title keeps its own key, so unrelated
// games stay isolated exactly as before. CUSA15001 (premium JP) is deliberately not listed until
// its networking/version is verified to match.
//
// The two namespaces are disjoint and the fallback is injective: a recognized title is
// "group:mbon", every other raw title is "title:" + title. A client that reports the raw title
// "MBON", "group:mbon" or "title:CUSA18758" therefore becomes "title:MBON",
// "title:group:mbon" or "title:title:CUSA18758" and can never collide with the real group or
// with another title.
std::string GameKey(const std::string& title) {
    if (title == "CUSA15000" || title == "CUSA18683" || title == "CUSA18758" ||
        title == "CUSA15006")
        return "group:mbon";
    return "title:" + title;
}

// Status/compatibility label only; never used as an isolation key (the internal key above is).
std::string GameLabel(const std::string& title) {
    return GameKey(title) == "group:mbon" ? "MBON" : title;
}

bool IsLoopbackAddr(const std::string& addr) {
    return platform::IsLoopbackAddress(addr);
}

// S11: compare fixed-length SHA-256 digests instead of the strings, then fold all 32 bytes.
// An early `size()` return (the old code) leaks the secret length; hashing both inputs first
// also makes the loop length independent of the input length, so a password/token cannot be
// recovered by timing. A SHA-256 collision is not a practical password guess.
// Fixed-width token comparison with no early exit (the same reasoning as ConstantTimeEqual,
// without the SHA-256 dependency for an opaque 64-bit session token).
bool ConstantTimeEqualU64(uint64_t a, uint64_t b) {
    uint64_t diff = a ^ b;
    diff |= diff >> 32;
    diff |= diff >> 16;
    diff |= diff >> 8;
    diff |= diff >> 4;
    diff |= diff >> 2;
    diff |= diff >> 1;
    return (diff & 1u) == 0;
}

bool ConstantTimeEqual(const std::string& a, const std::string& b) {
    std::uint8_t da[32];
    std::uint8_t db[32];
    gvnet::Sha256Digest(a.data(), a.size(), da);
    gvnet::Sha256Digest(b.data(), b.size(), db);
    unsigned char diff = 0;
    for (size_t i = 0; i < sizeof(da); ++i) {
        diff = static_cast<unsigned char>(diff | (da[i] ^ db[i]));
    }
    return diff == 0;
}

// One token bucket. `rate` is tokens per second and `burst` is the bucket size. The clock is
// microseconds from NowUsec(); the first call fills the bucket, so a fresh peer gets the burst.
struct TokenBucket {
    double tokens = 0.0;
    uint64_t last = 0;

    bool Take(uint64_t now, double rate, double burst) {
        if (last == 0) {
            tokens = burst;
            last = now;
        } else if (now > last) {
            tokens = std::min(burst, tokens + static_cast<double>(now - last) * rate / 1'000'000.0);
            last = now;
        }
        if (tokens < 1.0) {
            return false;
        }
        tokens -= 1.0;
        return true;
    }
};

// ---- source classification (LAN vs internet) ------------------------------------------------
//
// A LOCAL source is the local machine or the LAN: loopback, link-local, RFC1918/ULA, an
// IPv4-mapped form of those, or an address inside one of this host's interface subnets (which is
// what makes VPNs such as tailscale0/zt*/wg*/utun local). Everything else is INTERNET.
//
// 100.64/10 (Tailscale's CGNAT range) and fd7a:115c:a1e0::/48 are deliberately NOT local by
// range: they are local only when an interface subnet says so. Ranges alone would let any
// internet host in those spaces look like a LAN peer.

enum class SourceClass { Local, Internet };

struct SourceNet {
    int family = AF_INET;
    std::array<uint8_t, 16> addr{};
    unsigned prefix = 0;
    bool trusted = false; // interface address is private/ULA/link-local, or VPN-class
};

bool PrefixMatch(const uint8_t* a, const uint8_t* net, size_t bytes, unsigned prefix) {
    if (prefix > bytes * 8) return false;
    const size_t whole = prefix / 8;
    if (whole != 0 && std::memcmp(a, net, whole) != 0) return false;
    const unsigned bits = prefix % 8;
    if (bits == 0) return true;
    const uint8_t mask = static_cast<uint8_t>(0xFFu << (8 - bits));
    return (a[whole] & mask) == (net[whole] & mask);
}

bool IPv4LocalRange(const uint8_t* b) {
    return b[0] == 127 ||                                  // 127/8 loopback
           (b[0] == 169 && b[1] == 254) ||                 // 169.254/16 link-local
           b[0] == 10 ||                                   // 10/8
           (b[0] == 172 && b[1] >= 16 && b[1] <= 31) ||    // 172.16/12
           (b[0] == 192 && b[1] == 168);                   // 192.168/16
}

bool IPv6LocalRange(const uint8_t* b) {
    static const uint8_t loopback[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                                         0, 0, 0, 0, 0, 0, 0, 1};
    if (std::memcmp(b, loopback, sizeof(loopback)) == 0) return true; // ::1
    if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) return true;           // fe80::/10
    // Tailscale's fd7a:115c:a1e0::/48 is inside fc00::/7 but is only local through an interface
    // subnet, never by range alone (same rule as 100.64/10).
    static const uint8_t tailscale[6] = {0xfd, 0x7a, 0x11, 0x5c, 0xa1, 0xe0};
    if (std::memcmp(b, tailscale, sizeof(tailscale)) == 0) return false;
    if ((b[0] & 0xfe) == 0xfc) return true;                           // fc00::/7 ULA
    return false;
}

SourceClass ClassifyIPv4(const uint8_t* b, const std::vector<SourceNet>& nets) {
    if (IPv4LocalRange(b)) return SourceClass::Local;
    for (const auto& net : nets) {
        if (net.family == AF_INET && net.trusted &&
            PrefixMatch(b, net.addr.data(), 4, net.prefix)) {
            return SourceClass::Local;
        }
    }
    return SourceClass::Internet;
}

SourceClass ClassifyAddress(const std::string& ip, const std::vector<SourceNet>& nets) {
    std::array<uint8_t, 16> b{};
    if (inet_pton(AF_INET, ip.c_str(), b.data()) == 1) {
        return ClassifyIPv4(b.data(), nets);
    }
    if (inet_pton(AF_INET6, ip.c_str(), b.data()) == 1) {
        // IPv4-mapped IPv6 (::ffff:a.b.c.d): classify the embedded IPv4 address, including
        // interface subnets, so a dual-stack loopback/LAN peer is not treated as internet.
        static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        if (std::memcmp(b.data(), mapped, sizeof(mapped)) == 0) {
            return ClassifyIPv4(b.data() + 12, nets);
        }
        if (IPv6LocalRange(b.data())) return SourceClass::Local;
        for (const auto& net : nets) {
            if (net.family == AF_INET6 && PrefixMatch(b.data(), net.addr.data(), 16, net.prefix)) {
                return SourceClass::Local;
            }
        }
        return SourceClass::Internet;
    }
    return SourceClass::Internet;
}

// Per-source state key. IPv4 uses the exact address; IPv6 is aggregated to /64 so a single
// client cannot rotate the low 64 bits to evade per-IP connection/code limits. IPv4-mapped IPv6
// normalises to the IPv4 form.
std::string SourceKey(const std::string& ip) {
    std::array<uint8_t, 16> bytes{};
    if (inet_pton(AF_INET6, ip.c_str(), bytes.data()) != 1) return ip;
    static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    if (std::memcmp(bytes.data(), mapped, sizeof(mapped)) == 0) {
        char text[INET_ADDRSTRLEN]{};
        if (inet_ntop(AF_INET, bytes.data() + 12, text, sizeof(text))) return text;
    }
    for (size_t i = 8; i < bytes.size(); ++i) bytes[i] = 0;
    char text[INET6_ADDRSTRLEN]{};
    if (inet_ntop(AF_INET6, bytes.data(), text, sizeof(text))) return std::string(text) + "/64";
    return ip;
}

// The route rule closes the Tailscale/ZeroTier gap: their interfaces are usually /32 or /128
// host routes, so the interface-subnet test above does not match their peers. A route is local
// only if it is more specific than /1 (a default route never is) and either on-link or on a
// VPN-class interface. An exit-node full tunnel installs a /0 via tailscale0; the /1 guard keeps
// that internet, while a tailnet peer's /32 stays local.
bool RouteInfoIsLocal(const platform::RouteInfo& route) {
    return route.found && route.prefix_len > 1 &&
           (route.vpn_interface || (route.on_link && route.local_interface));
}

SourceClass ApplyRoute(SourceClass from_ranges, const platform::RouteInfo& route) {
    return from_ranges == SourceClass::Internet && RouteInfoIsLocal(route) ? SourceClass::Local
                                                                          : from_ranges;
}

// Refreshes the interface snapshot every 30 s, and again (rate-limited to 5 s) when a source is
// classified as internet: a VPN or DHCP address may have appeared since the last refresh.
struct SourceClassifier {
    std::vector<SourceNet> nets;
    uint64_t refreshed = 0;
    uint64_t last_miss = 0;
    bool initialized = false;

    struct RouteCacheEntry {
        bool local = false;
        uint64_t expires = 0;
        uint64_t seen = 0;
    };
    std::map<std::string, RouteCacheEntry> route_cache;
    TokenBucket route_budget; // global lookup limiter (fail closed when exhausted)
    std::function<platform::RouteInfo(const std::string&)> route_lookup =
        [](const std::string& ip) { return platform::QueryRoute(ip); };

    void Refresh(uint64_t now) {
        std::vector<SourceNet> next;
        for (const auto& iface : platform::Interfaces()) {
            in_addr a{};
            if (!platform::ParseIPv4(iface.ip, &a) || a.s_addr == 0) continue;
            SourceNet net;
            net.family = AF_INET;
            std::memcpy(net.addr.data(), &a.s_addr, 4);
            // A zero prefix from an unusual adapter would otherwise match every address; keep
            // the conservative exact-address fallback instead.
            net.prefix = (iface.prefix == 0 || iface.prefix > 32) ? 32 : iface.prefix;
            net.trusted = iface.vpn || IPv4LocalRange(reinterpret_cast<const uint8_t*>(&a.s_addr));
            next.push_back(net);
        }
        nets = std::move(next);
        refreshed = now;
        initialized = true;
    }

    SourceClass Classify(const std::string& ip, uint64_t now) {
        if (!initialized || now < refreshed || now - refreshed >= kInterfaceRefreshUsec) {
            Refresh(now);
        }
        SourceClass result = ClassifyAddress(ip, nets);
        if (result == SourceClass::Internet && RouteLocal(ip, now)) {
            result = SourceClass::Local;
        }
        if (result == SourceClass::Internet &&
            (last_miss == 0 || now < last_miss || now - last_miss >= kMissRefreshUsec)) {
            last_miss = now;
            Refresh(now);
            result = ClassifyAddress(ip, nets);
            if (result == SourceClass::Internet && RouteLocal(ip, now)) {
                result = SourceClass::Local;
            }
        }
        return result;
    }

    // Cache positive and negative route answers for a short TTL. The global token bucket bounds
    // netlink/route-socket work; when it is empty, return "internet" (fail closed).
    bool RouteLocal(const std::string& ip, uint64_t now) {
        const auto it = route_cache.find(ip);
        if (it != route_cache.end() && now >= it->second.seen && now < it->second.expires) {
            it->second.seen = now;
            return it->second.local;
        }
        if (!route_budget.Take(now, 200.0, 400.0)) return false;
        std::string lookup_ip = ip;
        std::array<uint8_t, 16> mapped{};
        static const uint8_t prefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        if (inet_pton(AF_INET6, ip.c_str(), mapped.data()) == 1 &&
            std::memcmp(mapped.data(), prefix, sizeof(prefix)) == 0) {
            char text[INET_ADDRSTRLEN]{};
            if (inet_ntop(AF_INET, mapped.data() + 12, text, sizeof(text))) lookup_ip = text;
        }
        const bool local = RouteInfoIsLocal(route_lookup(lookup_ip));
        if (route_cache.size() >= kMaxRouteCache) {
            for (auto old = route_cache.begin(); old != route_cache.end();) {
                if (now >= old->second.expires) old = route_cache.erase(old);
                else ++old;
            }
            while (route_cache.size() >= kMaxRouteCache) {
                auto oldest = std::min_element(
                    route_cache.begin(), route_cache.end(),
                    [](const auto& a, const auto& b) { return a.second.seen < b.second.seen; });
                route_cache.erase(oldest);
            }
        }
        route_cache[ip] = RouteCacheEntry{local, now + kRouteCacheUsec, now};
        return local;
    }

    void SetNetsForTest(std::vector<SourceNet> injected, uint64_t now) {
        nets = std::move(injected);
        refreshed = now;
        initialized = true;
    }

    void SetRouteForTest(std::function<platform::RouteInfo(const std::string&)> fn) {
        route_lookup = std::move(fn);
        route_cache.clear();
    }
};

SourceClassifier g_source_classifier;

SourceNet MakeSourceNet(const char* ip, unsigned prefix, bool trusted = false) {
    SourceNet net;
    net.trusted = trusted;
    std::array<uint8_t, 16> b{};
    if (inet_pton(AF_INET, ip, b.data()) == 1) {
        net.family = AF_INET;
        net.prefix = prefix;
    } else if (inet_pton(AF_INET6, ip, b.data()) == 1) {
        net.family = AF_INET6;
        net.prefix = prefix;
    }
    net.addr = b;
    return net;
}

// ---- room-code registry (internet entry) -----------------------------------------------------
//
// The code is a sign-in credential and nothing else (one room list per server): a LOCAL client
// that signs in with a strong code registers that code for internet entry; an internet client
// must present a registered code, so an internet client can never enter without one. What the
// code does NOT do is partition the room list, names, attributes or UDP bindings; see
// kServerScope. Only a keyed HMAC-SHA-256 of the normalised code is kept, never the code.

std::array<uint8_t, 32> g_code_key{};
bool g_code_key_ready = false;

bool InitializeCodeKey() {
    if (!g_code_key_ready) {
        if (!platform::RandomBytes(g_code_key.data(), g_code_key.size())) return false;
        g_code_key_ready = true;
    }
    return true;
}

constexpr const char* kBase32Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
// Crockford base32 for the short code: no I, L, O or U, and a dotted/slashed zero in the font.
constexpr const char* kShortCodeAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

bool IsStrongCode(const std::string& canonical) {
    const char* alphabet = nullptr;
    if (canonical.size() == kShortStrongCodeChars) {
        alphabet = kShortCodeAlphabet;
    } else if (canonical.size() == kStrongCodeChars) {
        alphabet = kBase32Alphabet;
    } else {
        return false;
    }
    // Exact alphabet and length. '\0' is not a member (strchr would return the terminator), and
    // a code of one repeated character is trivially guessable: the server's generator never
    // produces one, so refuse it even if a host asks for it explicitly.
    const char first = canonical.front();
    bool all_same = true;
    for (const char ch : canonical) {
        if (ch == '\0' || std::strchr(alphabet, ch) == nullptr) return false;
        if (ch != first) all_same = false;
    }
    return !all_same;
}

// 57 bits from the OS CSPRNG in 12 human-typable Crockford characters, grouped 4-4-4 for
// display. The top 3 of the 60 bits stay zero, matching the launcher's short room-code format.
std::string GenerateRoomCode() {
    std::uint8_t raw[8]{};
    if (!platform::RandomBytes(raw, sizeof(raw))) return {};
    std::uint64_t word = 0;
    for (const std::uint8_t byte : raw) word = (word << 8) | byte;
    constexpr std::uint64_t kShortMask = (1ull << 57) - 1;
    word &= kShortMask;
    std::string out;
    out.reserve(12);
    for (int i = 0; i < static_cast<int>(kShortStrongCodeChars); ++i) {
        const int shift = 60 - 5 * (i + 1);
        out.push_back(kShortCodeAlphabet[(word >> shift) & 0x1f]);
    }
    std::string grouped;
    for (size_t i = 0; i < out.size(); ++i) {
        if (i != 0 && i % 4 == 0) grouped.push_back('-');
        grouped.push_back(out[i]);
    }
    return grouped;
}

bool CodeDigest(const std::string& canonical, std::array<uint8_t, 32>* out) {
    if (!InitializeCodeKey()) return false;
    gvnet::HmacSha256(g_code_key.data(), g_code_key.size(), canonical.data(), canonical.size(),
                      out->data());
    return true;
}

std::string HexDigest(const std::array<uint8_t, 32>& digest) {
    static const char digits[] = "0123456789abcdef";
    std::string out(digest.size() * 2, '0');
    for (size_t i = 0; i < digest.size(); ++i) {
        out[i * 2] = digits[digest[i] >> 4];
        out[i * 2 + 1] = digits[digest[i] & 15];
    }
    return out;
}

// The in-memory lobby/lookup key for a strong code is its keyed fingerprint, not the code. Short
// legacy LAN labels stay as-is (they are not internet-reachable and never entered the registry).
std::string LobbyKey(const std::string& canonical) {
    if (!IsStrongCode(canonical)) return canonical;
    std::array<uint8_t, 32> digest{};
    if (!CodeDigest(canonical, &digest)) return {};
    return "code:" + HexDigest(digest);
}

bool DigestEqual(const std::array<uint8_t, 32>& a, const std::array<uint8_t, 32>& b) {
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff = static_cast<unsigned char>(diff | (a[i] ^ b[i]));
    return diff == 0;
}

struct CodeEntry {
    std::array<uint8_t, 32> digest{};
    uint64_t created = 0;
};

std::vector<CodeEntry> g_codes;
// The launcher-style --room-codes-file may advertise its code in a LOCAL discovery reply, but
// only when that file held exactly one valid code. This is the only plaintext copy the server
// keeps; it is never logged.
size_t g_room_codes_file_count = 0;
std::string g_room_codes_file_code;

// Registers a code a LOCAL client signed in with. Duplicate registrations are ignored, and the
// oldest entry is evicted at the cap: hosts normally have a handful of live lobbies.
bool RegisterCode(const std::string& canonical, uint64_t now) {
    std::array<uint8_t, 32> digest{};
    if (!CodeDigest(canonical, &digest)) return false;
    for (const auto& entry : g_codes) {
        if (DigestEqual(entry.digest, digest)) return true;
    }
    if (g_codes.size() >= kMaxRegisteredCodes) {
        auto oldest = std::min_element(
            g_codes.begin(), g_codes.end(),
            [](const CodeEntry& a, const CodeEntry& b) { return a.created < b.created; });
        g_codes.erase(oldest);
    }
    g_codes.push_back(CodeEntry{digest, now});
    return true;
}

// Constant-time over every registered digest; the number of codes is not a secret.
bool CodeRegistered(const std::string& canonical) {
    std::array<uint8_t, 32> digest{};
    if (!CodeDigest(canonical, &digest)) return false;
    bool found = false;
    for (const auto& entry : g_codes) {
        found = DigestEqual(entry.digest, digest) || found;
    }
    return found;
}

// Per-IP failure back-off for internet code guesses: 1 s, 2 s, 4 s ... capped at 5 minutes. The
// table is bounded and pruned; a successful login clears the source's entry.
struct CodeFailure {
    uint32_t count = 0;
    uint64_t blocked_until = 0;
    uint64_t last = 0;
};

std::map<std::string, CodeFailure> g_code_failures;

uint64_t CodeBackoffDelay(uint32_t count) {
    if (count == 0) return 0;
    const uint32_t shift = std::min<uint32_t>(count - 1, 9);
    return std::min<uint64_t>(1'000'000ull << shift, kCodeBackoffCapUsec);
}

bool CodeBackoffActive(const std::string& ip, uint64_t now) {
    const auto it = g_code_failures.find(ip);
    return it != g_code_failures.end() && it->second.blocked_until > now;
}

void CodeFailed(const std::string& ip, uint64_t now) {
    CodeFailure& f = g_code_failures[ip];
    f.count = std::min<uint32_t>(f.count + 1, 16);
    f.blocked_until = now + CodeBackoffDelay(f.count);
    f.last = now;
    if (g_code_failures.size() > kMaxCodeFailures) {
        for (auto it = g_code_failures.begin(); it != g_code_failures.end();) {
            if (it->second.blocked_until <= now) it = g_code_failures.erase(it);
            else ++it;
        }
        while (g_code_failures.size() > kMaxCodeFailures) {
            auto oldest = std::min_element(
                g_code_failures.begin(), g_code_failures.end(),
                [](const auto& a, const auto& b) { return a.second.last < b.second.last; });
            g_code_failures.erase(oldest);
        }
    }
}

void CodeSucceeded(const std::string& ip) {
    g_code_failures.erase(ip);
}

void OnStopSignal() { g_stop.Set(); }

struct BinSlot {
    bool set = false;
    uint16_t attr_id = 0;
    std::string data;
    uint64_t update_date = 0;
    uint16_t update_member = 0;
};

struct Member {
    std::string npid;
    uint64_t user_id = 0;
    uint16_t member_id = 0;
    uint8_t team_id = 0, group_id = 0;
    uint32_t flag_attr = 0;
    uint64_t join_date = 0;
    std::string addr;
    uint16_t port = 0;
    // When addr/port were last confirmed by a signed-in STUN ping (0 = never). MemberData and
    // CmdSignalingInfos publish an endpoint only while it is fresh, the same rule SelfAddr uses.
    uint64_t endpoint_seen = 0;
    // How the server classified this member's own connection when they joined. Kept so an
    // address can be rewritten per recipient without re-classifying a stale observation.
    SourceClass source = SourceClass::Local;
    // The game-plane capabilities this member advertised at join (compat_gate.h). Kept on the
    // member so MemberData can publish them and CmdJoinRoom can apply the same exact-FP equality
    // the clients do, even after the member's connection is gone.
    uint32_t compat_bits = 0;
    BinSlot bin;
};

struct Group {
    uint8_t group_id = 0;
    uint32_t slots = 0, members = 0;
    bool password = false;
    std::optional<std::string> label;
};

struct Room {
    uint64_t room_id = 0;
    // The capability mask every joiner must carry (compat_gate.h RoomMask). Published in every
    // create/join reply so a client can check the room before it starts.
    uint32_t min_compat = 0;
    uint16_t max_slot = 1;
    uint32_t server_id = 1, world_id = 1, lobby_id = 0, flags = 0;
    std::string title;  // title id of the creator (scopes client lookups)
    // The creator's sign-in code class ("" = no strong code). Operator status only: rooms are
    // server-wide and this value never scopes a lookup (see kServerScope).
    std::string lobby;
    uint64_t passwd_mask = 0;
    uint32_t public_slots = 0, private_slots = 0, open_public = 0, open_private = 0;
    uint16_t owner = 0, counter = 0;
    std::map<uint16_t, Member> members;
    std::vector<Group> groups;
    BinSlot search_int[8]; // value in data as 4 bytes
    uint32_t search_int_value[8]{};
    BinSlot search_bin, ext_bin[2], int_bin[2];
    size_t attr_bytes = 0; // sum of all attached binary attribute payloads (room budget)
    std::vector<std::string> allowed, blocked;

    uint16_t AllocMemberId() {
        uint16_t slot = 1;
        for (; slot <= 64; ++slot) {
            bool taken = false;
            for (const auto& [id, m] : members) taken = taken || (id >> 4) == slot;
            if (!taken) break;
        }
        counter = static_cast<uint16_t>((counter + 1) & 0xF);
        return static_cast<uint16_t>((slot << 4) | counter);
    }
    uint64_t JoinedMask() const {
        uint64_t mask = 0;
        for (const auto& [id, m] : members) {
            const uint16_t slot = id >> 4;
            if (slot > 0 && slot <= 64) mask |= 1ull << (slot - 1);
        }
        return mask;
    }
    Member* ByNpid(const std::string& npid) {
        for (auto& [id, m] : members) if (m.npid == npid) return &m;
        return nullptr;
    }
    void Recount() {
        const uint64_t valid = max_slot >= 64 ? ~0ull : (1ull << max_slot) - 1;
        uint64_t priv = passwd_mask & valid;
        if (!priv) {
            uint16_t base = 0;
            for (const auto& g : groups) {
                const uint32_t n = g.slots ? g.slots : max_slot;
                for (uint32_t i = 0; i < n && base < max_slot; ++i, ++base)
                    if (g.password) priv |= 1ull << base;
            }
            priv &= valid;
        }
        const uint64_t pub = valid & ~priv, joined = JoinedMask() & valid;
        public_slots = __builtin_popcountll(pub);
        private_slots = __builtin_popcountll(priv);
        open_public = __builtin_popcountll(pub & ~joined);
        open_private = __builtin_popcountll(priv & ~joined);
    }
};

struct Client {
    platform::Socket fd = platform::kInvalidSocket;
    // Game-plane capabilities this client advertised at sign-in (compat_gate.h); 0 = a build
    // that predates the field, i.e. one whose game datagrams carry no input ordinal.
    uint32_t compat_bits = 0;
    std::string in;
    std::string out;   // bounded output queue, drained on POLLOUT
    bool authed = false;
    bool dead = false;
    std::string npid, title;
    // Sign-in code class from the token ("" = none, "code:<hmac>" = strong, a short label =
    // legacy LAN). Operator status only; it never scopes rooms, names or UDP bindings.
    std::string lobby;
    uint64_t user_id = 0;
    uint32_t ctx_id = 0;
    uint64_t room_id = 0;
    std::string peer_ip;
    std::string source_key; // IPv4 exact, IPv6 aggregated to /64
    SourceClass source = SourceClass::Local; // classification of peer_ip at accept time
    bool close_after_reply = false;          // send the error, then close (internet code failure)
    uint64_t accepted = 0;     // login deadline is measured from here, not from last_rx
    uint64_t last_rx = 0;
    // Per-session secret issued over this authenticated TCP connection and carried in every STUN
    // ping. 0 when the platform CSPRNG failed (the session then keeps the legacy rules).
    uint64_t udp_token = 0;
    // True when the login explicitly declared that this client speaks Notification 12. Such a
    // session may never create, refresh or move a binding with a token-less ping; only a session
    // marked legacy at login (an older client, or a CSPRNG failure) may use the legacy path.
    bool udp_token_capable = false;
    // Successful-login time (usec). `DeclareUdpLegacy` is a fallback for that login, not a
    // mid-session switch, so it is only accepted inside a short window (review v4-1).
    uint64_t login_usec = 0;
    // Last refused-downgrade warning (usec), so a client repeating cmd 41 cannot flood the log
    // (review n5-3).
    uint64_t legacy_refusal_log_usec = 0;
    // Why this member has no published UDP endpoint. Every gate that drops a STUN ping is silent
    // (it must answer nothing to an unauthenticated datagram), so the counts are kept here and
    // printed once when the client joins a room without a binding: that line is what made the
    // 2026-12-09 36-minute port-0 session diagnosable, instead of 19 identical "no endpoint yet"
    // lines with no cause. `udp_pings_dropped_source` counts pings whose UDP source address is
    // not the TCP peer address (a NAT/VPN mapping the two differently), `udp_pings_dropped_token`
    // a ping whose session token is not this login's.
    uint32_t udp_pings_accepted = 0;
    uint32_t udp_pings_dropped_source = 0;
    uint32_t udp_pings_dropped_token = 0;
    uint64_t missing_endpoint_log_usec = 0; // rate limit for the "joined without endpoint" line
    // A room seat a resume moved onto this connection, until the client proves it is really back
    // in that room (any room-scoped command for it). 0 = nothing pending. A seat whose resume is
    // never confirmed is released, so a reconnected client that never returns to the room cannot
    // leave a ghost seat behind (see ReleaseUnresumedSeats).
    uint64_t seat_pending_room = 0;
    uint64_t seat_kept_usec = 0;
    TokenBucket cmd_bucket;    // per-connection command rate
};

// An HTTP request being read and answered (one request, then close). Output is queued so a slow
// reader never blocks the poll loop.
struct HttpConn {
    std::string in;
    std::string out;
    std::string peer_ip;
    uint64_t deadline = 0;
    bool close_after_flush = false;
};

struct UdpEntry {
    std::string ip;
    uint16_t port = 0;
    std::string client_ip;
    uint64_t seen = 0;
    uint64_t last_log = 0;
    // Session token bound by the first token-bearing ping. Once non-zero a token-less ping can
    // never move this binding (an older client cannot take over a newer session's endpoint).
    uint64_t bound_token = 0;
    uint64_t last_move = 0;
    uint64_t last_push = 0;
    bool push_pending = false;
    TokenBucket ping_bucket; // per-NPID UDP ping rate
};

std::map<platform::Socket, Client> g_clients;                           // by socket
// Per-source accept limiter. Bounded by pruning old entries; TCP source addresses cannot be
// spoofed, so this is a real per-host limit even though an attacker with many hosts can rotate.
struct IpAcceptBucket {
    TokenBucket bucket;
    uint64_t seen = 0;
};
std::map<std::string, IpAcceptBucket> g_accept_buckets;
std::map<platform::Socket, HttpConn> g_http;                            // status/invite requests being read
std::map<std::pair<std::string, uint64_t>, Room> g_rooms;  // (canonical game key, room id)
// (canonical game key, server scope, npid) -> observed UDP endpoint. Only authenticated clients
// can create entries. The scope component is kServerScope for every client (one room list), and a
// keep-warm future change must keep this key server-wide: a lobby-keyed binding is invisible to a
// peer that signed in with another code.
std::map<std::tuple<std::string, std::string, std::string>, UdpEntry> g_udp;
struct UserInfoEntry {
    std::vector<BinSlot> attrs;
    uint64_t updated = 0;
};
// (canonical game key, server scope, npid) -> published attributes; global caps with oldest-first
// eviction (one namespace per server, so there is no per-group share to keep fair).
std::map<std::tuple<std::string, std::string, std::string>, UserInfoEntry> g_user_info;

struct UserIdEntry {
    uint64_t id = 0;
    std::string title, lobby; // canonical game key and the sign-in code class (status only)
    uint64_t created = 0;
};
std::map<std::string, UserIdEntry> g_user_ids;
uint64_t g_next_room = 1;

// ---- packets ----

void PutLE(std::string& out, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) out.push_back(static_cast<char>(v >> (8 * i)));
}
uint64_t GetLE(const char* p, int bytes) {
    uint64_t v = 0;
    for (int i = 0; i < bytes; ++i) v |= static_cast<uint64_t>(static_cast<uint8_t>(p[i])) << (8 * i);
    return v;
}
std::string Packet(PacketType type, uint16_t cmd, uint64_t id, const std::string& payload) {
    std::string out;
    out.push_back(static_cast<char>(type));
    PutLE(out, cmd, 2);
    PutLE(out, kHeaderSize + payload.size(), 4);
    PutLE(out, id, 8);
    return out + payload;
}
template <typename T>
std::string Blob(const T& msg) {
    const std::string s = msg.SerializeAsString();
    std::string out;
    PutLE(out, s.size(), 4);
    return out + s;
}
// Preflight without serializing. Call after building a reply and before Blob(), or while adding
// list entries to stop at the frame budget.
template <typename T>
bool ReplyFits(const T& msg) {
    return msg.ByteSizeLong() <= kMaxReplyMessage;
}
// Never call send() on a game client outside FlushClient: every socket is non-blocking and any
// pending bytes wait in Client::out for POLLOUT. A client that queues more than kMaxClientOut is
// disconnected (dead, shutdown, reaped by the loop).
void KillClient(Client& c) {
    if (c.dead) return;
    c.dead = true;
    c.out.clear();
    platform::ShutdownBoth(c.fd);
}
bool QueueClient(Client& c, const std::string& data) {
    if (c.dead) return false;
    if (c.out.size() + data.size() > kMaxClientOut) {
        LOG("%s: output queue over %zu bytes, disconnecting", c.npid.empty() ? "client" : c.npid.c_str(),
            kMaxClientOut);
        KillClient(c);
        return false;
    }
    c.out += data;
    return true;
}
// Legacy name used by the command handlers: find the game client and queue.
void SendRaw(platform::Socket fd, const std::string& data) {
    const auto it = g_clients.find(fd);
    if (it != g_clients.end()) QueueClient(it->second, data);
}
void FlushClient(Client& c) {
    while (!c.dead && !c.out.empty()) {
        const int n = platform::Send(c.fd, c.out.data(), c.out.size());
        if (n > 0) {
            c.out.erase(0, static_cast<size_t>(n));
        } else if (n < 0 && platform::WouldBlock(platform::GetSocketError())) {
            return;
        } else {
            KillClient(c);
            return;
        }
    }
    // An internet login error is queued first, then the connection is closed: the client gets the
    // same error as a bad code, and nothing else can be read from that socket.
    if (c.close_after_reply && c.out.empty()) {
        KillClient(c);
    }
}
template <typename T>
bool Decode(T& msg, const std::string& payload) {
    if (payload.size() < 4) return false;
    const uint32_t len = static_cast<uint32_t>(GetLE(payload.data(), 4));
    // Compare in size_t. `4 + len` in uint32_t wraps for len=0xFFFFFFFF, which used to pass a
    // short payload to ParseFromArray with an int(-1) length and abort the process.
    if (static_cast<size_t>(len) > payload.size() - 4) return false;
    return msg.ParseFromArray(payload.data() + 4, static_cast<int>(len));
}

// Every signed-in client of this server is one namespace: the room code is a sign-in credential
// (CmdLogin) and does not scope room or name lookups. Regional SKUs of MBON share the canonical
// game key, so the same player name is the same player between them.
bool SameServer(const Client& a, const Client& b) {
    return GameKey(a.title) == GameKey(b.title);
}

// Names are server-wide: the same npid is one identity here (a duplicate sign-in replaces the
// earlier session, see CmdLogin). Regional SKUs of MBON share the canonical key.
Client* ClientByNpid(const std::string& title, const std::string& npid) {
    const std::string game = GameKey(title);
    for (auto& [fd, c] : g_clients)
        if (c.authed && GameKey(c.title) == game && c.npid == npid) return &c;
    return nullptr;
}

// Why a STUN ping found no owner. Kept as a value so the drop can be counted against the right
// client and described once, instead of the datagram vanishing without a trace.
enum class UdpOwnerMiss : uint8_t { kNone, kNoSession, kOtherSource, kAmbiguous };

// Finds the client a STUN ping belongs to. The protocol ping carries only the npid and no title,
// so the same name signed in twice (the same npID in two game titles, one address) is ambiguous:
// dropping it is safer than assigning one account's endpoint to the other (the two instances then
// need distinct names). Strict mode also requires the UDP source IP to equal the TCP peer IP.
// --stun-any-source relaxes only the first binding when there is exactly one authenticated owner.
Client* FindUdpOwner(const std::string& npid, const std::string& ip, bool* ambiguous,
                     UdpOwnerMiss* missed, Client** same_name = nullptr) {
    Client* exact = nullptr;
    Client* any = nullptr;
    int exact_count = 0, any_count = 0;
    for (auto& [fd, c] : g_clients) {
        if (!c.authed || c.npid != npid) continue;
        ++any_count;
        any = &c;
        if (c.peer_ip == ip) {
            ++exact_count;
            exact = &c;
        }
    }
    *ambiguous = false;
    if (missed) *missed = UdpOwnerMiss::kNone;
    // The signed-in owner of this name, even when the source does not match: its counters are
    // the only place the "why" of a missing endpoint can be recorded.
    if (same_name) *same_name = any;
    if (exact_count == 1) return exact;
    if (exact_count > 1) {
        *ambiguous = true;
        if (missed) *missed = UdpOwnerMiss::kAmbiguous;
        return nullptr;
    }
    if (!g_stun_any_source) {
        if (missed) *missed = any_count ? UdpOwnerMiss::kOtherSource : UdpOwnerMiss::kNoSession;
        return nullptr;
    }
    if (any_count == 1) return any;
    if (any_count > 1) {
        *ambiguous = true;
        if (missed) *missed = UdpOwnerMiss::kAmbiguous;
    } else if (missed) {
        *missed = UdpOwnerMiss::kNoSession;
    }
    return nullptr;
}

// A STUN binding may move only when the ping still comes from the bound source, or from the
// owner's current TCP peer address. The second case is the N2 NAT-rebinding recovery: the peer
// is authenticated on TCP and may replace a relaxed/old UDP endpoint. Any other source waits for
// the 120 s TTL and cannot steal the binding (even with --stun-any-source).
//
// Known same-NAT limitation: players behind one public NAT share the same public source IP, so
// this IP-only predicate cannot distinguish them; a same-IP STUN packet can move the binding
// within that public address. The server still matches the STUN NPID to a signed-in TCP owner and
// keeps the (title, npid) key, so two players behind one NAT need distinct public UDP endpoints
// (or must wait for the TTL); this predicate deliberately does not widen beyond that.
bool UdpBindingMayMove(const std::string& known_client_ip, const std::string& source_ip,
                       const std::string& owner_peer_ip) {
    return known_client_ip == source_ip || source_ip == owner_peer_ip;
}

void EraseUdpFor(const std::string& title, const std::string& npid) {
    g_udp.erase({GameKey(title), kServerScope, npid});
}
void DoLeave(Client& c, uint64_t room_id, uint32_t cause);

// A kept seat is a promise that the same client will keep using it. If no room-scoped command for
// that room arrives within kSeatResumeUsec, the client is either gone or no longer interested, and
// the room must not keep a member that nobody is driving: leave it (which also tells the other
// members) and drop the marker.
void ReleaseUnresumedSeats(uint64_t now) {
    for (auto& [fd, c] : g_clients) {
        if (c.seat_pending_room == 0) continue;
        if (c.room_id != c.seat_pending_room) {
            c.seat_pending_room = 0; // leave/create/join already moved it
            continue;
        }
        if (now < c.seat_kept_usec || now - c.seat_kept_usec < kSeatResumeUsec) continue;
        const uint64_t room_id = c.seat_pending_room;
        c.seat_pending_room = 0;
        LOG("%s did not resume room %llu within %llu s; releasing the kept seat",
            c.npid.c_str(), static_cast<unsigned long long>(room_id),
            static_cast<unsigned long long>(kSeatResumeUsec / 1'000'000ull));
        // This runs from the maintenance pass, outside Handle's boundary: a failed allocation in
        // the member-left event must not terminate the server. One client failing loses its
        // cleanup, not everybody else's.
        try {
            DoLeave(c, room_id, kCauseLeave);
            // DoLeave leaves room_id alone when the room is already gone; the client must not
            // keep pointing at a room that no longer exists.
            if (c.room_id == room_id) c.room_id = 0;
        } catch (const std::exception& e) {
            LOG("%s: releasing the kept seat failed (%s); dropping the marker", c.npid.c_str(),
                e.what());
            c.room_id = 0;
        } catch (...) {
            LOG("%s: releasing the kept seat failed; dropping the marker", c.npid.c_str());
            c.room_id = 0;
        }
    }
}

void PurgeUdp(uint64_t now) {
    for (auto it = g_udp.begin(); it != g_udp.end();) {
        if (now > it->second.seen + kUdpTtlUsec) it = g_udp.erase(it);
        else ++it;
    }
}

// A binding is publishable only while a signed-in STUN ping confirmed it recently. The client
// pings every 5 s; 20 s tolerates three missed pings and still refuses a mapping that belongs to
// a previous room/session.
bool FreshBinding(const UdpEntry& entry, uint64_t now) {
    return !entry.ip.empty() && entry.port != 0 && entry.seen != 0 &&
           now <= entry.seen + kBindingFreshUsec;
}

// A live binding may be published only when it can be attributed to that member's *current*
// connection: the address its STUN pings are accepted from is its TCP peer address, or the token
// it confirmed the binding with is the token of this session. A binding kept across a sign-in
// therefore never lends a previous machine's endpoint to a new session with the same name (the
// same (game, lobby, npid) from another machine): that session is published as
// (TCP address):0 until its own ping confirms its mapping. Moving the entry was already guarded;
// this also guards publishing it.
bool BindingBelongsTo(const UdpEntry& entry, const std::string& peer_ip, uint64_t udp_token) {
    if (!entry.client_ip.empty() && entry.client_ip == peer_ip) return true;
    return udp_token != 0 && entry.bound_token != 0 && entry.bound_token == udp_token;
}

constexpr bool PushDue(uint64_t last_push, uint64_t now) {
    return last_push == 0 || now >= last_push + kPushIntervalUsec;
}

// The coalesced member-update fan-out decision: a change that arrives inside the window only marks
// a push pending; the latest binding is sent when the window expires.
constexpr bool ShouldPushMemberUpdate(bool endpoint_changed, bool push_pending,
                                      uint64_t last_push, uint64_t now) {
    return (endpoint_changed || push_pending) && PushDue(last_push, now);
}

// Per-login secret: every successful CmdLogin calls this, EndSession clears it, and a reconnect
// is a new Client/login, so a captured token dies with its session. This is a defence against an
// off-path same-public-IP attacker only. The token travels in clear UDP and in the clear TCP
// Notification 12, so an on-path observer can read and replay it from the same public IP; there
// is no nonce/challenge or per-ping MAC. Do not claim on-path protection.
uint64_t NewUdpToken() {
    uint64_t token = 0;
    while (token == 0) {
        if (!platform::RandomBytes(&token, sizeof(token))) return 0;
    }
    return token;
}

// Invalid/no-op pings are charged to the *source* address, never to the victim's per-NPID
// bucket. The table is bounded; idle entries expire and, at the cap, the oldest is evicted. A
// valid ping never calls this, so an attacker's flood only exhausts its own budget.
struct InvalidPingSource {
    TokenBucket bucket;
    uint64_t last = 0;
};
std::map<std::string, InvalidPingSource> g_invalid_ping_sources;
uint64_t g_invalid_ping_calls = 0;

void PurgeInvalidPingSources(uint64_t now) {
    for (auto it = g_invalid_ping_sources.begin(); it != g_invalid_ping_sources.end();) {
        if (now > it->second.last + kInvalidPingSourceTtlUsec) {
            it = g_invalid_ping_sources.erase(it);
        } else {
            ++it;
        }
    }
}

bool ChargeInvalidPingSource(const std::string& source, uint64_t now) {
    if (++g_invalid_ping_calls % 256 == 0) PurgeInvalidPingSources(now);
    auto it = g_invalid_ping_sources.find(source);
    if (it == g_invalid_ping_sources.end()) {
        if (g_invalid_ping_sources.size() >= kMaxInvalidPingSources) {
            auto oldest = g_invalid_ping_sources.begin();
            for (auto cur = g_invalid_ping_sources.begin();
                 cur != g_invalid_ping_sources.end(); ++cur) {
                if (cur->second.last < oldest->second.last) oldest = cur;
            }
            g_invalid_ping_sources.erase(oldest);
        }
        it = g_invalid_ping_sources.emplace(source, InvalidPingSource{}).first;
    }
    it->second.last = now;
    return it->second.bucket.Take(now, kInvalidPingPerSecond, kInvalidPingBurst);
}

// The per-source diagnostic gate: true when the source is inside its invalid-ping budget, false
// when it is over budget. The caller drops an invalid ping either way; this budget only
// rate-limits the warning. The per-NPID entry and bucket are never touched here, so a flood
// cannot starve the victim (review v4-3; wording n5-2).
bool AdmitInvalidPingSource(const std::string& source, uint64_t now) {
    if (ChargeInvalidPingSource(source, now)) return true;
    static uint64_t last_log = 0;
    if (now > last_log + 10'000'000) {
        LOG("dropping invalid STUN pings from %s (per-source budget %.0f/s, burst %.0f)",
            source.c_str(), kInvalidPingPerSecond, kInvalidPingBurst);
        last_log = now;
    }
    return false;
}

// What a STUN ping may do to the NPID's binding. `token_present` is the new 29-byte ping,
// `token_valid` is that token compared (constant time) with the one issued to the signed-in TCP
// session that owns this NPID.
enum class UdpBindAction : uint8_t { kIgnore, kRefresh, kBind, kMove };

// The binding decision, kept pure so the predicate test can drive every case.
//
// - A token-bearing ping from an older client (no token) cannot move a binding once it is
//   token-bound: the entry stays where the authenticated session put it.
// - A token-bearing ping also cannot move a binding that belongs to another session's token when
//   the endpoint is unchanged; a new authenticated session (a legitimate re-login) can re-bind,
//   because the server issues that session its own token.
// - A legacy move (no token authority) is only accepted once the previous binding has gone stale
//   and never faster than kMinRebindIntervalUsec. That closes the same-public-IP race against a
//   victim's fresh 5 s pings for older clients.
UdpBindAction DecideUdpBinding(bool have_entry, const UdpEntry& entry, bool token_present,
                               bool token_valid, bool token_capable, const std::string& ip,
                               uint16_t port, uint64_t now) {
    if (!have_entry) {
        if (token_present && !token_valid) return UdpBindAction::kIgnore;
        // A token-capable session may never create a binding with a token-less ping. An older
        // client declared itself legacy at login, and only that session may use the legacy path.
        if (token_capable && !token_valid) return UdpBindAction::kIgnore;
        return UdpBindAction::kBind;
    }
    const bool same_endpoint = entry.ip == ip && entry.port == port;
    if (same_endpoint) {
        // A wrong token from the same endpoint would only let a same-IP attacker keep the
        // victim's mapping alive; still refuse it, the victim's own pings do that. A capable
        // session must send its token even to refresh.
        if (token_present && !token_valid) return UdpBindAction::kIgnore;
        if (token_capable && !token_valid) return UdpBindAction::kIgnore;
        return UdpBindAction::kRefresh;
    }
    if (token_valid) {
        // A valid token lets the session reclaim an unbound (legacy) entry immediately; a move
        // between two token-bound endpoints still respects the per-NPID interval.
        if (entry.bound_token == 0) return UdpBindAction::kMove;
        if (now < entry.last_move + kMinRebindIntervalUsec) return UdpBindAction::kIgnore;
        return UdpBindAction::kMove;
    }
    // From here there is no token authority. A capable session cannot move without one.
    if (token_capable) return UdpBindAction::kIgnore;
    if (now < entry.last_move + kMinRebindIntervalUsec) return UdpBindAction::kIgnore;
    if (entry.bound_token != 0) return UdpBindAction::kIgnore;
    // Legacy client: never move a binding that a signed-in ping confirmed seconds ago.
    if (entry.seen != 0 && now <= entry.seen + kBindingFreshUsec) return UdpBindAction::kIgnore;
    return UdpBindAction::kMove;
}

enum class UdpPingVerdict : uint8_t { kAdmitted, kIgnored, kRateLimited };

// Ordering matters: an ignored/invalid ping is never charged to the victim's per-NPID bucket.
// Only a ping that will act consumes that bucket; the caller charges the per-source bucket for
// `kIgnored`.
UdpPingVerdict ClassifyUdpPing(UdpEntry& known, bool have_entry, bool token_present,
                               bool token_valid, bool token_capable, const std::string& ip,
                               uint16_t port, uint64_t now, UdpBindAction* out_action) {
    const UdpBindAction action = DecideUdpBinding(have_entry, known, token_present, token_valid,
                                                  token_capable, ip, port, now);
    if (action == UdpBindAction::kIgnore) return UdpPingVerdict::kIgnored;
    if (!known.ping_bucket.Take(now, kUdpPingPerSecond, kUdpPingBurst)) {
        return UdpPingVerdict::kRateLimited;
    }
    if (out_action) *out_action = action;
    return UdpPingVerdict::kAdmitted;
}

std::string RawBlob(const std::string& body) {
    std::string out;
    PutLE(out, body.size(), 4);
    return out + body;
}

// Oldest-first over the one server namespace. The global caps are the only bound now; the
// per-source accept buckets and command/STUN rate limiters are what stop one client filling them.
void EvictOldestUserId() {
    auto oldest = g_user_ids.end();
    for (auto it = g_user_ids.begin(); it != g_user_ids.end(); ++it) {
        if (oldest == g_user_ids.end() || it->second.created < oldest->second.created) oldest = it;
    }
    if (oldest != g_user_ids.end()) g_user_ids.erase(oldest);
}
size_t UserInfoEntryBytes(const UserInfoEntry& entry) {
    size_t total = 0;
    for (const auto& attr : entry.attrs) total += attr.data.size();
    return total;
}
bool EvictOldestUserInfo() {
    auto oldest = g_user_info.end();
    for (auto it = g_user_info.begin(); it != g_user_info.end(); ++it) {
        if (oldest == g_user_info.end() || it->second.updated < oldest->second.updated) oldest = it;
    }
    if (oldest == g_user_info.end()) return false;
    g_user_info.erase(oldest);
    return true;
}
// Make room for one new/updated entry. Entry count and aggregate byte budget are both enforced,
// oldest first. A publish that alone exceeds the aggregate budget is still stored: it is already
// bounded by kMaxUserInfoEntryBytes, and the alternative (dropping a legitimate publish) is worse
// than one entry above the soft aggregate cap.
void TrimUserInfoForNewEntry(size_t incoming_bytes) {
    while (true) {
        size_t global_bytes = 0;
        for (const auto& entry : g_user_info) global_bytes += UserInfoEntryBytes(entry.second);
        if (g_user_info.size() >= kMaxUserInfoEntries ||
            global_bytes + incoming_bytes > kMaxUserInfoBytesGlobal) {
            if (EvictOldestUserInfo()) continue;
        }
        break;
    }
}

// Room ids are server-wide: g_rooms is already keyed by (canonical game, room id), so any
// signed-in client of this server can look up any room of the same title. Names are filtered by
// the game's own room password/allow/block lists when the client joins.
Room* FindRoom(Client& c, uint64_t room_id) {
    const auto it = g_rooms.find({GameKey(c.title), room_id});
    if (it == g_rooms.end()) return nullptr;
    return &it->second;
}
// Kept as a symbol so the two list loops read the same as before; the room list is one per
// server and the loop's game key already filters by title.
bool Visible(const Room&, const Client&) { return true; }

// ---- room data in the protocol's shape ----

void FillBin(shadnet::MatchingBinAttr* a, const BinSlot& s) {
    a->set_attr_id(s.attr_id);
    a->set_data(s.data);
    a->set_update_date(s.update_date);
    a->set_update_member_id(s.update_member);
}
void FillGroup(shadnet::MatchingRoomGroup* g, const Group& s) {
    g->set_group_id(s.group_id);
    g->set_has_passwd(s.password);
    g->set_has_label(s.label.has_value());
    if (s.label) g->set_label(*s.label);
    g->set_slot_count(s.slots);
    g->set_num_members(s.members);
}
// An internet peer cannot route to a LAN member's private address. The host's public address is
// the same forwarded P2P port; warn once when it is not known instead of guessing.
void WarnMissingPublicIpOnce() {
    static bool warned = false;
    if (warned) return;
    warned = true;
    LOG("warning: internet players can't reach LAN members; set --public-ip or enable UPnP");
}

// --all-peers-internet is an access-control override: it also classifies LAN members as INTERNET,
// so the public-address substitution never runs. Keep the text in one place so the startup notice
// and its test cannot drift.
const char* AllPeersInternetWarning() {
    return "--all-peers-internet also treats LAN members as INTERNET, so their addresses are not "
           "rewritten for internet peers; internet players may not reach LAN members";
}

// --public-ip is authoritative. Otherwise the UPnP mapper owns the IGD handle and publishes the
// GetExternalIPAddress result; there is no second discovery or second mapper here.
std::string PublicIpForMembers() {
    if (!g_public_ip.empty()) return g_public_ip;
    // Belt and braces: the mapper clears the value on a failed/private refresh, and this gate
    // refuses anything that is not a currently usable public unicast address, so a stale or
    // bogus IGD answer is never published or turned into an invite code.
    const std::string external = UpnpMap::ExternalIp();
    if (!external.empty() &&
        UpnpMap::ExternalAddressUsable(1, external, kAllowDocumentationAddresses)) {
        return external;
    }
    return {};
}

// Where /status's public_ip came from: the operator's --public-ip or the IGD. An empty string is
// "not known yet"; the launcher uses this to avoid blaming the router for a missing address.
const char* PublicIpSourceName() {
    if (!g_public_ip.empty()) return "argument";
    if (!UpnpMap::ExternalIp().empty() &&
        UpnpMap::ExternalAddressUsable(1, UpnpMap::ExternalIp(),
                                       kAllowDocumentationAddresses)) {
        return "upnp";
    }
    return "";
}

// The WAN address class: "public", "private", "cgnat" or "unknown". This is a classification,
// never the address, so /status can explain carrier-grade NAT without publishing it.
const char* WanClassName() {
    if (!g_public_ip.empty()) return UpnpMap::AddressClass(g_public_ip);
    return UpnpMap::ExternalAddressClass();
}

// Do not warn while UPnP is still searching: the address may arrive a moment later.
bool PublicIpWarningAllowed() {
    if (!g_upnp) return true;
    return std::strcmp(UpnpMap::StateName(), "searching") != 0;
}

shadnet::MatchingRoomMemberData MemberData(const Member& m, const Client& recipient) {
    shadnet::MatchingRoomMemberData pb;
    pb.set_npid(m.npid);
    pb.set_member_id(m.member_id);
    pb.set_team_id(m.team_id);
    pb.set_is_owner((m.flag_attr & kMemberFlagOwner) != 0);
    pb.set_join_date(m.join_date);
    pb.set_flag_attr(m.flag_attr);
    // The endpoint is fixed when a member joins, but the STUN ping that registers it can arrive
    // after the join (the member is then published with port 0 and peers cannot reach it) or be
    // replaced by a NAT rebinding. Publish the live binding whenever the server has one, so a
    // client is never handed a stale port or a port of 0.
    const uint64_t now = NowUsec();
    std::string ip = m.addr;
    uint16_t port = m.port;
    uint64_t seen = m.endpoint_seen;
    // Same attribution rule as SelfAddr: only a binding that belongs to this member's current
    // session may replace the room copy (see BindingBelongsTo).
    const Client* owner = ClientByNpid(recipient.title, m.npid);
    if (const auto it = g_udp.find({GameKey(recipient.title), kServerScope, m.npid});
        it != g_udp.end() && FreshBinding(it->second, now) && owner != nullptr &&
        BindingBelongsTo(it->second, owner->peer_ip, owner->udp_token)) {
        ip = it->second.ip;
        port = it->second.port;
        seen = it->second.seen;
    }
    // The room copy obeys the same freshness rule as the live binding: an endpoint last
    // confirmed more than kBindingFreshUsec ago is published as an address with no port, never
    // as a mapping that may have died (or belong to the peer's previous session).
    if (seen == 0 || now > seen + kBindingFreshUsec) {
        port = 0;
    }
    // The member's advertised game-plane capabilities (0 = an older build). A client refuses a
    // room whose member list contains a 0, which is how mixed rc12/rc13 is kept apart; a member
    // that disagrees about the exact-FP bit is refused too (compat_gate.h PeersAgree).
    pb.set_compat_bits(m.compat_bits);
    const std::string public_ip = PublicIpForMembers();
    if (m.source == SourceClass::Local && recipient.source == SourceClass::Internet &&
        PublicAddr::ValidIPv4(ip) && public_ip.empty() && PublicIpWarningAllowed()) {
        WarnMissingPublicIpOnce();
    }
    const std::string advertised = PublicAddr::ForRecipient(
        m.source == SourceClass::Local, recipient.source == SourceClass::Internet, ip, public_ip);
    pb.set_addr(advertised);
    // A redacted (empty) address must not keep a usable port: the member is not reachable from
    // this recipient until the operator configures --public-ip or UPnP.
    pb.set_port(advertised.empty() ? 0 : port);
    pb.set_group_id(m.group_id);
    pb.set_account_id(m.user_id);
    pb.set_platform(3);
    if (m.bin.set) FillBin(pb.add_bin_attrs_internal(), m.bin);
    return pb;
}
shadnet::MatchingRoomDataInternal RoomInternal(const Room& r) {
    shadnet::MatchingRoomDataInternal pb;
    pb.set_public_slots(r.public_slots);
    pb.set_private_slots(r.private_slots);
    pb.set_open_public_slots(r.open_public);
    pb.set_open_private_slots(r.open_private);
    pb.set_max_slot(r.max_slot);
    pb.set_server_id(r.server_id);
    pb.set_world_id(r.world_id);
    pb.set_lobby_id(r.lobby_id);
    pb.set_room_id(r.room_id);
    pb.set_passwd_slot_mask(r.passwd_mask);
    pb.set_joined_slot_mask(static_cast<uint32_t>(r.JoinedMask()));
    for (const auto& g : r.groups) FillGroup(pb.add_groups(), g);
    pb.set_flags(r.flags);
    for (const auto& s : r.int_bin) if (s.set) FillBin(pb.add_bin_attrs_internal(), s);
    return pb;
}
shadnet::CreateJoinRoomResponse CreateJoin(const Room& r, uint16_t me, const Client& recipient) {
    shadnet::CreateJoinRoomResponse pb;
    *pb.mutable_room_data() = RoomInternal(r);
    for (const auto& [id, m] : r.members) *pb.add_members() = MemberData(m, recipient);
    pb.set_me_member_id(me);
    pb.set_owner_member_id(r.owner);
    pb.set_min_compat(r.min_compat);
    return pb;
}
bool Wanted(const google::protobuf::RepeatedField<uint32_t>& ids, uint16_t attr) {
    return ids.empty() || std::find(ids.begin(), ids.end(), attr) != ids.end();
}
shadnet::MatchingRoomDataExternal RoomExternal(const Room& r,
                                               const google::protobuf::RepeatedField<uint32_t>& ids) {
    shadnet::MatchingRoomDataExternal pb;
    pb.set_max_slot(r.max_slot);
    pb.set_cur_members(static_cast<uint32_t>(r.members.size()));
    pb.set_flags(r.flags);
    pb.set_server_id(r.server_id);
    pb.set_world_id(r.world_id);
    pb.set_lobby_id(r.lobby_id);
    pb.set_room_id(r.room_id);
    pb.set_passwd_slot_mask(r.passwd_mask);
    pb.set_joined_slot_mask(r.JoinedMask());
    pb.set_public_slots(r.public_slots);
    pb.set_private_slots(r.private_slots);
    pb.set_open_public_slots(r.open_public);
    pb.set_open_private_slots(r.open_private);
    for (const auto& g : r.groups) FillGroup(pb.add_groups(), g);
    for (int i = 0; i < 8; ++i) {
        if (!r.search_int[i].set || !Wanted(ids, r.search_int[i].attr_id)) continue;
        auto* a = pb.add_external_search_int_attrs();
        a->set_attr_id(r.search_int[i].attr_id);
        a->set_attr_value(r.search_int_value[i]);
    }
    if (r.search_bin.set && Wanted(ids, r.search_bin.attr_id))
        FillBin(pb.add_external_search_bin_attrs(), r.search_bin);
    for (const auto& s : r.ext_bin)
        if (s.set && Wanted(ids, s.attr_id)) FillBin(pb.add_external_bin_attrs(), s);
    const auto owner = r.members.find(r.owner);
    if (owner != r.members.end()) {
        pb.set_owner_npid(owner->second.npid);
        pb.set_owner_account_id(owner->second.user_id);
        pb.set_owner_platform(3);
    }
    return pb;
}

// Room events to every member but one (their own matching context in each).
void NotifyMembers(const Room& r, shadnet::NotifyRoomEvent ev, const std::string& except = {}) {
    for (const auto& [id, m] : r.members) {
        if (m.npid == except) continue;
        Client* c = ClientByNpid(r.title, m.npid);
        if (!c || !c->ctx_id) continue;
        ev.set_ctx_id(c->ctx_id);
        SendRaw(c->fd, Packet(Notification, RoomEvent, 0, Blob(ev)));
    }
}
void MemberEvent(const Room& r, uint32_t event, uint32_t cause, const Member& m,
                 const std::string& except = {}) {
    // Build one event per recipient: a LAN member is advertised to an internet peer with the
    // host's public address, while the same member keeps its private address for LAN peers.
    for (const auto& [id, member] : r.members) {
        if (member.npid == except) continue;
        Client* c = ClientByNpid(r.title, member.npid);
        if (!c || !c->ctx_id) continue;
        shadnet::NotifyRoomEvent ev;
        ev.set_room_id(r.room_id);
        ev.set_event(event);
        ev.set_event_cause(cause);
        *ev.mutable_member() = MemberData(m, *c);
        ev.set_ctx_id(c->ctx_id);
        SendRaw(c->fd, Packet(Notification, RoomEvent, 0, Blob(ev)));
    }
}

// A member's join-time endpoint. Only a live, recently confirmed STUN binding is reused: the
// room copy of a rejoin must never inherit a mapping from a previous room or session (the
// 2026-12-07 playtest published a 50-minute-old endpoint that no peer could reach).
void SelfAddr(const Client& c, std::string& addr, uint16_t& port, uint64_t* seen = nullptr) {
    addr = c.peer_ip;
    port = 0;
    if (seen) *seen = 0;
    const auto it = g_udp.find({GameKey(c.title), kServerScope, c.npid});
    if (it == g_udp.end() || !FreshBinding(it->second, NowUsec()) ||
        !BindingBelongsTo(it->second, c.peer_ip, c.udp_token)) {
        return;
    }
    addr = it->second.ip;
    port = it->second.port;
    if (seen) *seen = it->second.seen;
}

// One line per member that enters a room with no publishable endpoint, with the ping counters
// that explain why. Peers get (tcp address):0 and cannot dial it; the alternative was a line per
// re-join with no cause (2026-12-09: 19 identical lines, 36 minutes, no diagnosis). Rate-limited
// per connection so a re-join loop cannot flood the log.
constexpr uint64_t kMissingEndpointLogUsec = 60'000'000;
void LogJoinedWithoutEndpoint(Client& c, uint64_t room_id) {
    const uint64_t now = NowUsec();
    if (c.missing_endpoint_log_usec != 0 && now < c.missing_endpoint_log_usec + kMissingEndpointLogUsec)
        return;
    c.missing_endpoint_log_usec = now;
    LOG("%s joined room %llu with no UDP endpoint yet (%s:0): %u STUN ping(s) accepted, %u "
        "dropped from a different source address than the TCP connection, %u dropped with an "
        "unknown or stale session token. Peers get port 0 until an accepted ping registers it "
        "(blocked UDP, a NAT that maps UDP and TCP differently, or a firewall).",
        c.npid.c_str(), static_cast<unsigned long long>(room_id), c.peer_ip.c_str(),
        c.udp_pings_accepted, c.udp_pings_dropped_source, c.udp_pings_dropped_token);
}

bool ApplyBin(Room& r, const shadnet::MatchingBinAttr& a, uint16_t member, uint64_t date) {
    const uint16_t id = static_cast<uint16_t>(a.attr_id());
    BinSlot* s = id == kIntBinAttr1 ? &r.int_bin[0] : id == kIntBinAttr2 ? &r.int_bin[1]
               : id == kExtBinAttr1 ? &r.ext_bin[0] : id == kExtBinAttr2 ? &r.ext_bin[1]
               : id == kSearchBinAttr ? &r.search_bin : nullptr;
    if (!s || a.data().size() > kMaxAttrData) return false;
    // Copy before touching the room. If the copy throws, no accounting or slot has changed.
    std::string data = a.data();
    const size_t new_bytes = data.size();
    const size_t before = s->set ? s->data.size() : 0;
    const size_t base = r.attr_bytes >= before ? r.attr_bytes - before : 0;
    if (base > kMaxRoomAttrBytes || new_bytes > kMaxRoomAttrBytes - base) return false;
    // swap() is noexcept, so the room's stored data and its accounted size change together.
    s->data.swap(data);
    s->set = true;
    s->attr_id = id;
    s->update_date = date;
    s->update_member = member;
    r.attr_bytes = base + new_bytes;
    return true;
}
void ApplyInt(Room& r, const shadnet::MatchingIntAttr& a) {
    const uint16_t id = static_cast<uint16_t>(a.attr_id());
    if (id < kIntAttr1 || id > kIntAttr8) return;
    r.search_int[id - kIntAttr1].set = true;
    r.search_int[id - kIntAttr1].attr_id = id;
    r.search_int_value[id - kIntAttr1] = a.attr_value();
}

// Leaves a room (request or disconnect): the owner passes to the next member, an empty room goes.
void DoLeave(Client& c, uint64_t room_id, uint32_t cause) {
    auto it = g_rooms.find({GameKey(c.title), room_id});
    if (it == g_rooms.end()) return;
    Room& r = it->second;
    Member* me = r.ByNpid(c.npid);
    if (!me) return;
    Member left = *me;
    const bool owner = left.member_id == r.owner;
    r.members.erase(left.member_id);
    if (left.bin.set && left.bin.data.size() <= r.attr_bytes) r.attr_bytes -= left.bin.data.size();
    if (c.room_id == room_id) c.room_id = 0;
    if (c.seat_pending_room == room_id) c.seat_pending_room = 0; // nothing left to resume
    if (r.members.empty()) {
        LOG("room %llu closed", static_cast<unsigned long long>(room_id));
        g_rooms.erase(it);
        return;
    }
    r.Recount();
    r.flags &= ~kRoomFlagFull;
    if (owner) {
        r.owner = r.members.begin()->first;
        r.members.begin()->second.flag_attr |= kMemberFlagOwner;
    }
    LOG("%s left room %llu", c.npid.c_str(), static_cast<unsigned long long>(room_id));
    MemberEvent(r, kEventMemberLeft, cause, left);
}

// ---- commands ----

bool CleanName(const std::string& s, size_t max) {
    if (s.size() > max) return false;
    for (const unsigned char ch : s)
        if (ch < 0x20 || ch == 0x7f) return false;
    return true;
}

void NotifyFriendsStatus(const Client& subject, bool online) {
    for (auto& [fd, other] : g_clients) {
        if (!other.authed || other.fd == subject.fd || !SameServer(other, subject)) continue;
        shadnet::NotifyFriendStatus n;
        n.set_npid(subject.npid);
        n.set_online(online);
        n.set_timestamp(NowUsec() * 1000);
        SendRaw(other.fd, Packet(Notification, FriendStatus, 0, Blob(n)));
    }
}

constexpr uint64_t kUdpLegacyWindowUsec = 10'000'000; // 10 s after a successful login

// True once this session's own binding carries its token. A downgrade after that would only
// weaken a live session, so it is refused (review v4-1).
bool UdpSessionTokenBound(const Client& c) {
    const auto it = g_udp.find({GameKey(c.title), kServerScope, c.npid});
    return it != g_udp.end() && it->second.bound_token != 0;
}

// A repeated refused downgrade is a log-flood nuisance, not an authority issue, so a connection
// logs at most one refused attempt per interval even if it keeps sending cmd 41 (review n5-3).
constexpr uint64_t kLegacyRefusalLogIntervalUsec = 10'000'000; // 10 s

bool ShouldLogLegacyRefusal(Client& c, uint64_t now) {
    if (c.legacy_refusal_log_usec != 0 &&
        now < c.legacy_refusal_log_usec + kLegacyRefusalLogIntervalUsec) {
        return false;
    }
    c.legacy_refusal_log_usec = now;
    return true;
}

// A capable client that received no Notification 12 asks for the legacy rules rather than never
// binding. This can only downgrade the sender's own session; the victim's client cannot be made
// legacy by another host (review v3-3). It is accepted only for a token-capable session inside
// its login window and before its binding is token-bound; anything else is ignored and the
// warning is rate-limited per connection (review v4-1, n5-3).
void ApplyUdpLegacyDowngrade(Client& c) {
    const uint64_t now = NowUsec();
    const bool in_window = c.login_usec != 0 && now >= c.login_usec &&
                           now - c.login_usec <= kUdpLegacyWindowUsec;
    const bool token_bound = UdpSessionTokenBound(c);
    if (!c.udp_token_capable || !in_window || token_bound) {
        if (ShouldLogLegacyRefusal(c, now)) {
            LOG("ignoring legacy downgrade for %s (capable=%d in_window=%d token_bound=%d)",
                c.npid.c_str(), c.udp_token_capable ? 1 : 0, in_window ? 1 : 0,
                token_bound ? 1 : 0);
        }
        return;
    }
    LOG("%s declared UDP legacy for this login (%llu us after login)", c.npid.c_str(),
        static_cast<unsigned long long>(now - c.login_usec));
    c.udp_token = 0;
    c.udp_token_capable = false;
}

// Whether ending a session also gives up the player's room seat. A duplicate sign-in from the
// same player is a *transport* change, not a leave: the seat is moved to the new connection so
// the player is not evicted from the room (and the other members never see a leave/join pair).
enum class EndMode : uint8_t { kLeaveRoom, kKeepSeat };

// Ends the current session on this fd/socket before the identity changes (a re-login, a takeover
// or a disconnect): leaves the room, drops a stale UDP endpoint and tells this lobby the name went
// offline. Without this a same-connection re-login left a ghost room with an unreachable member.
//
// The UDP binding is erased together with the session except when the seat is kept: there the
// very same process is about to continue (it proved continuity with its previous token), so its
// binding still describes the socket it owns. Every other end erases it, because a relaunched
// game or a player who quit must not leave an endpoint the server would keep publishing for up to
// the 20 s freshness window while nobody is behind it (2026-12-07: a stale endpoint blocked a
// 2v2 pair). The client re-pings within 1 s after its next login (net-2), so the port-0 window a
// fresh join opens is short.
void EndSession(Client& c, EndMode mode = EndMode::kLeaveRoom) {
    if (!c.authed) return;
    if (mode == EndMode::kLeaveRoom) {
        if (c.room_id) DoLeave(c, c.room_id, kCauseLeave);
        NotifyFriendsStatus(c, false);
    }
    c.room_id = 0;
    c.ctx_id = 0;
    c.seat_pending_room = 0;
    c.seat_kept_usec = 0;
    c.udp_token = 0;
    c.udp_token_capable = false;
    if (mode == EndMode::kLeaveRoom) {
        EraseUdpFor(c.title, c.npid);
    }
    c.authed = false;
}

Error CmdLogin(Client& c, const std::string& in, std::string& out) {
    shadnet::LoginRequest req;
    if (!Decode(req, in) || req.npid().empty()) return Malformed;
    if (!CleanName(req.npid(), kMaxNpid) || !CleanName(req.title_id(), kMaxTitle)) return Malformed;
    if (req.password().size() > 256 || req.token().size() > 256) return Malformed;
    // Mixed-version refusal at sign-in (compat_gate.h): this server's matching plane only pairs
    // builds whose game datagrams carry the input ordinal. The exact-FP bit is NOT a server
    // minimum (review 5, finding 1): it is a peer capability, checked between the players in a
    // room, so an rc13 build and a build whose exact-FP rewrite is off both sign in and may play -
    // with each other. The check is on the advertised bits, never on a version string; the message
    // names the exact-FP bit when a server with a higher minimum is the one refusing.
    if (!ShadNetCompat::Covers(req.compat_bits(), ShadNetCompat::kServerMinimum)) {
        shadnet::NotifyClientRejected rej;
        rej.set_reason(2);
        const auto missing = req.compat_bits() == 0
                                 ? ShadNetCompat::Verdict::kOurBuildTooOld
                                 : ShadNetCompat::MissingBits(req.compat_bits(),
                                                              ShadNetCompat::kServerMinimum);
        rej.set_message(ShadNetCompat::Message(missing));
        SendRaw(c.fd, Packet(Notification, ClientRejected, 0, Blob(rej)));
        LOG("%s sign-in rejected: game plane %#x below the server minimum %#x", req.npid().c_str(),
            req.compat_bits(), ShadNetCompat::kServerMinimum);
        c.close_after_reply = true;
        return InvalidInput;
    }
    const auto code = NormalizeCode(req.token());
    const uint64_t login_now = NowUsec();
    const std::string source_key = c.source_key.empty() ? SourceKey(c.peer_ip) : c.source_key;
    if (c.source == SourceClass::Internet) {
        // Internet entry requires a strong code registered by a local host. Every failure is the
        // same error and closes the connection after the reply; no lobby/room/member state is
        // touched before this check. A wrong server password uses the same error so an attacker
        // cannot use error 8 as a "this code exists" oracle.
        if (CodeBackoffActive(source_key, login_now)) {
            LOG("%s: internet sign-in rejected (source is backing off)", req.npid().c_str());
            c.close_after_reply = true;
            return InvalidInput;
        }
        if (!code || !IsStrongCode(*code) || !CodeRegistered(*code)) {
            CodeFailed(source_key, login_now);
            LOG("%s: internet sign-in rejected (registered room code required)",
                req.npid().c_str());
            c.close_after_reply = true;
            return InvalidInput;
        }
        if (!g_password.empty() && !ConstantTimeEqual(req.password(), g_password)) {
            CodeFailed(source_key, login_now);
            LOG("%s: internet sign-in rejected", req.npid().c_str());
            c.close_after_reply = true;
            return InvalidInput;
        }
        CodeSucceeded(source_key);
    } else {
        if (!g_password.empty() && !ConstantTimeEqual(req.password(), g_password)) {
            LOG("%s: sign-in rejected (wrong server password)", req.npid().c_str());
            return LoginInvalidPassword;
        }
        // A local/LAN host registers its strong code on its own sign-in. Short LAN labels and the
        // no-code class are not registered, so internet clients cannot enter with them.
        if (code && IsStrongCode(*code) && !RegisterCode(*code, login_now)) {
            LOG("%s: sign-in rejected (room-code registry unavailable)", req.npid().c_str());
            return InvalidInput;
        }
    }
    if (!code) {
        LOG("%s: sign-in rejected (invalid room code; A-Z, 0-9, -, space only)", req.npid().c_str());
        return InvalidInput;
    }
    // A strong code is never stored as plaintext: the lobby key is its keyed fingerprint.
    const std::string lobby_key = LobbyKey(*code);
    if (IsStrongCode(*code) && lobby_key.empty()) {
        LOG("%s: sign-in rejected (room-code hash unavailable)", req.npid().c_str());
        return InvalidInput;
    }
    // A re-login on the same connection is a new session: clean the old one up first.
    EndSession(c);
    const std::string title = req.title_id(), lobby = lobby_key;
    const std::string game = GameKey(title);
    c.npid = req.npid();
    c.title = title;
    c.lobby = lobby;
    // A second sign-in for the same player on the same server replaces the earlier connection:
    // names are one namespace per server now (kServerScope), so the duplicate is a reconnect, not
    // a second seat, exactly as it already was inside one code group. A seat is only kept when
    // the new connection *proves it is the same running client*:
    //
    //   * the same remote address (the new socket is from the same machine);
    //   * it presents the previous session's UDP token in the login request (`resume_token`).
    //
    // The room code is no longer part of that proof: it admits an internet client at sign-in and
    // nothing else, and a player who knows a victim's npid could already replace that player's
    // session from the same address inside one code group. One server is one player namespace;
    // an operator who needs separate namespaces runs separate servers (docs/online-server.md).
    //
    // The token is issued per login over the authenticated connection and only ever lives in the
    // memory of the process that received it, so presenting it means "the process that held that
    // seat is still running". A relaunched game (the common crash + restart case) has no token
    // and is therefore treated exactly as before: the earlier connection is closed and its seat
    // is given up. Keeping a seat the new process knows nothing about would be a ghost: other
    // members would see a member that never sends traffic, the game's next CreateRoom/JoinRoom
    // would collide with it, and the old member id's relay grants and UDP binding would stay
    // attached to a client that no longer exists.
    uint64_t seat_room = 0;
    bool keep_seat = false;
    const bool has_resume_field = req.resume_token().size() == sizeof(uint64_t);
    if (Client* old = ClientByNpid(title, req.npid()); old && old->fd != c.fd) {
        const bool same_addr = !c.peer_ip.empty() && old->peer_ip == c.peer_ip;
        const uint64_t presented =
            has_resume_field ? GetLE(req.resume_token().data(), 8) : 0;
        const bool presented_ok = has_resume_field && old->udp_token != 0 &&
                                  ConstantTimeEqualU64(old->udp_token, presented);
        keep_seat = old->room_id != 0 && same_addr && presented_ok;
        seat_room = old->room_id;
        if (keep_seat) {
            LOG("%s signs in again from %s with its previous session token: the earlier "
                "connection is closed and its room %llu seat is moved to the new connection",
                req.npid().c_str(), c.peer_ip.c_str(), static_cast<unsigned long long>(seat_room));
        } else {
            LOG("%s signs in again from %s (earlier connection from %s): the earlier connection "
                "is closed and no seat is kept (%s)",
                req.npid().c_str(), c.peer_ip.c_str(), old->peer_ip.c_str(),
                old->room_id == 0            ? "it was not in a room"
                : !same_addr                 ? "different address"
                : !has_resume_field          ? "no previous session token (a new process)"
                                             : "the session token did not match");
        }
        EndSession(*old, keep_seat ? EndMode::kKeepSeat : EndMode::kLeaveRoom);
        KillClient(*old);
        if (keep_seat) {
            // The member row is now owned by this connection, but the login is not finished. If
            // anything below throws, Disconnect must give the seat up (see the non-authenticated
            // branch there) instead of leaving a member no connection drives.
            c.room_id = seat_room;
        }
    }
    auto id = g_user_ids.find(c.npid);
    if (id == g_user_ids.end()) {
        // The same account id for a name every time (title user storage and saves keyed by it
        // stay with the player whatever the order they sign in): FNV-1a of the name.
        uint64_t h = 1469598103934665603ull;
        for (unsigned char ch : c.npid) h = (h ^ ch) * 1099511628211ull;
        uint64_t uid = 0x100000000ull + (h & 0x7fffffff);
        for (bool taken = true; taken;) {
            taken = false;
            for (const auto& [name, other] : g_user_ids) if (other.id == uid) { taken = true; ++uid; }
        }
        // One namespace, one bound: the oldest name goes at the global cap. The per-source
        // accept/command limits keep one client from cycling names fast enough to evict the rest.
        if (g_user_ids.size() >= kMaxUserIdsGlobal) EvictOldestUserId();
        id = g_user_ids.emplace(c.npid, UserIdEntry{uid, game, lobby, NowUsec()}).first;
    }
    c.user_id = id->second.id;
    c.authed = true;
    // A fresh per-session secret for the STUN binding. It is delivered over this authenticated
    // TCP connection right after the login reply, never in a UDP datagram, so a same-public-IP
    // attacker cannot learn it. A CSPRNG failure leaves it 0 and the session keeps legacy rules.
    c.udp_token = NewUdpToken();
    c.udp_token_capable = req.udp_token_capable() && c.udp_token != 0;
    c.login_usec = NowUsec();
    if (req.udp_token_capable() && c.udp_token == 0) {
        // The CSPRNG failed. Keep online play working by marking the session legacy, and say so;
        // this is the only token-capable login that is allowed to fall back.
        LOG("warning: no session token for %s; its UDP binding uses the legacy rules",
            c.npid.c_str());
    }
    c.compat_bits = req.compat_bits();
    shadnet::LoginReply rep;
    rep.set_min_compat(ShadNetCompat::kServerMinimum);
    rep.set_user_id(c.user_id);
    for (auto& [fd, other] : g_clients) {
        if (!other.authed || other.fd == c.fd || !SameServer(other, c)) continue;
        auto* f = rep.add_friends();
        f->set_npid(other.npid);
        f->set_online(true);
        // A kept seat is a transport change for a player who is already signed in here: nobody
        // else needs a "now your friend" notice. Repeating it on every reconnect is what made
        // the same name pop up six times per peer in the 2026-12-09 session.
        if (keep_seat) continue;
        shadnet::NotifyFriendNew n;
        n.set_npid(c.npid);
        n.set_online(true);
        SendRaw(other.fd, Packet(Notification, FriendNew, 0, Blob(n)));
    }
    // Give the player their room seat back. The member row lives in the room, keyed by npid, and
    // carries its member id, attributes, group/team and the owner flag, so nothing has to be
    // re-created and no member-left/joined event is sent: the other players keep seeing the same
    // member id, which is also what stops the client's peer/handshake state from resetting.
    if (keep_seat) {
        Room* seat = FindRoom(c, seat_room);
        Member* m = seat ? seat->ByNpid(c.npid) : nullptr;
        if (m) {
            // Refresh the endpoint from this connection's live binding. With no fresh binding the
            // member is published as (tcp address):0, exactly like a fresh join: publishing the
            // previous connection's mapping would hand peers an endpoint nobody confirmed.
            std::string addr;
            uint16_t port = 0;
            uint64_t seen = 0;
            SelfAddr(c, addr, port, &seen);
            m->addr = addr;
            m->port = port;
            m->endpoint_seen = seen;
            // A resume brings this connection's advertised bits; the room decision must use the
            // ones the member now runs with (a player who changed EXMBO_DETERMINISTIC_FP).
            m->compat_bits = c.compat_bits;
            c.room_id = seat_room;
            // Pending until a room-scoped command for this room arrives; ReleaseUnresumedSeats
            // gives the seat back if the client never returns to it.
            c.seat_pending_room = seat_room;
            c.seat_kept_usec = NowUsec();
            LOG("%s kept room %llu member %#x on the new connection (%s:%u)", c.npid.c_str(),
                static_cast<unsigned long long>(seat_room), m->member_id, m->addr.c_str(),
                m->port);
        } else {
            c.room_id = 0;
            c.seat_pending_room = 0;
            c.seat_kept_usec = 0;
            LOG("%s: the seat in room %llu is gone; the new connection starts outside a room",
                c.npid.c_str(), static_cast<unsigned long long>(seat_room));
        }
    }
    LOG("%s signed in (%s, user %llu)", c.npid.c_str(), c.title.c_str(),
        static_cast<unsigned long long>(c.user_id));
    out = Blob(rep);
    return NoError;
}

Error CmdCreateRoom(Client& c, const std::string& in, std::string& out) {
    shadnet::CreateRoomRequest req;
    if (!Decode(req, in)) return Malformed;
    if (c.room_id) DoLeave(c, c.room_id, kCauseLeave);
    Room r;
    r.room_id = g_next_room++;
    r.min_compat = ShadNetCompat::RoomMask();
    r.title = c.title;
    r.lobby = c.lobby;
    r.max_slot = static_cast<uint16_t>(std::min<uint32_t>(64, std::max<uint32_t>(1, req.max_slots())));
    r.world_id = req.world_id() ? req.world_id() : 1;
    r.lobby_id = req.lobby_id();
    r.flags = req.flags() & ~kRoomFlagFull;
    for (const auto& s : req.allowed_online_ids())
        if (r.allowed.size() < kMaxListItems && s.size() <= kMaxNpid) r.allowed.push_back(s);
    for (const auto& s : req.blocked_online_ids())
        if (r.blocked.size() < kMaxListItems && s.size() <= kMaxNpid) r.blocked.push_back(s);
    if (req.has_passwd_slot_mask()) r.passwd_mask = req.passwd_slot_mask();
    uint32_t groups = req.group_configs_size() ? req.group_configs_size() : req.group_config_count();
    if (groups > 64) groups = 64;
    for (uint32_t g = 0; g < groups; ++g) {
        Group grp;
        grp.group_id = static_cast<uint8_t>(g + 1);
        if (g < static_cast<uint32_t>(req.group_configs_size())) {
            const auto& cfg = req.group_configs(static_cast<int>(g));
            grp.slots = std::min<uint32_t>(64, cfg.slot_count());
            grp.password = cfg.has_passwd();
            if (cfg.has_label() && cfg.label().size() <= 128) grp.label = cfg.label();
        } else {
            grp.password = req.room_password_present();
            if (!req.join_group_label().empty() && req.join_group_label().size() <= 128)
                grp.label = req.join_group_label();
        }
        r.groups.push_back(grp);
    }
    for (const auto& a : req.external_search_int_attrs()) ApplyInt(r, a);
    Member owner;
    owner.npid = c.npid;
    owner.user_id = c.user_id;
    owner.source = c.source;
    owner.compat_bits = c.compat_bits;
    SelfAddr(c, owner.addr, owner.port, &owner.endpoint_seen);
    owner.join_date = NowUsec();
    owner.team_id = static_cast<uint8_t>(req.team_id());
    owner.flag_attr = kMemberFlagOwner;
    if (!r.groups.empty()) {
        Group* pick = &r.groups.front();
        for (auto& g : r.groups) if (g.label && *g.label == req.join_group_label() && !req.join_group_label().empty()) pick = &g;
        owner.group_id = pick->group_id;
        pick->members++;
    }
    if (req.member_bin_attrs_size() && req.member_bin_attrs(0).data().size() <= kMaxAttrData &&
        req.member_bin_attrs(0).data().size() <= kMaxRoomAttrBytes) {
        owner.bin.set = true;
        owner.bin.attr_id = static_cast<uint16_t>(req.member_bin_attrs(0).attr_id());
        owner.bin.data = req.member_bin_attrs(0).data();
        owner.bin.update_date = owner.join_date;
        r.attr_bytes += owner.bin.data.size();
    }
    owner.member_id = r.AllocMemberId();
    r.owner = owner.member_id;
    r.members[owner.member_id] = owner;
    for (const auto& a : req.internal_bin_attrs()) ApplyBin(r, a, owner.member_id, owner.join_date);
    for (const auto& a : req.external_search_bin_attrs()) ApplyBin(r, a, owner.member_id, owner.join_date);
    for (const auto& a : req.external_bin_attrs()) ApplyBin(r, a, owner.member_id, owner.join_date);
    r.Recount();
    c.room_id = r.room_id;
    shadnet::CreateRoomReply rep;
    rep.set_room_id(r.room_id);
    rep.set_server_id(r.server_id);
    rep.set_world_id(r.world_id);
    rep.set_lobby_id(r.lobby_id);
    rep.set_member_id(owner.member_id);
    rep.set_max_slots(r.max_slot);
    rep.set_flags(r.flags);
    rep.set_cur_members(1);
    *rep.mutable_details() = CreateJoin(r, owner.member_id, c);
    if (!ReplyFits(rep)) {
        c.room_id = 0;
        LOG("%s create reply over budget", c.npid.c_str());
        return InvalidInput;
    }
    out = Blob(rep);
    LOG("%s created room %llu (%u slots, world %u, flags %#x, %s:%u)", c.npid.c_str(),
        static_cast<unsigned long long>(r.room_id), r.max_slot, r.world_id, r.flags,
        owner.addr.c_str(), owner.port);
    // The owner's own endpoint is published to joiners the same way a joiner's is: an owner
    // without a binding makes the room unreachable from the start, so say why.
    if (owner.port == 0) LogJoinedWithoutEndpoint(c, r.room_id);
    g_rooms[{GameKey(c.title), r.room_id}] = std::move(r);
    return NoError;
}

Error CmdJoinRoom(Client& c, const std::string& in, std::string& out) {
    shadnet::JoinRoomRequest req;
    if (!Decode(req, in)) return Malformed;
    Room* found = FindRoom(c, req.room_id());
    if (!found) return RoomMissing;
    Room& r = *found;
    // Mixed-version refusal (compat_gate.h): a client whose game datagrams carry no input ordinal
    // cannot play in a room that needs one. The exact-FP bit is not part of the room mask (a peer
    // capability), so it is checked here as equality over every member's advertised bits: the
    // server is the one party that sees them all, and without this an rc13 joiner would be seated
    // beside a rewriting creator (one client refuses, the other plays). The same predicate the
    // clients use, from the joiner's point of view, and the same message. Refuse before any member
    // state is created, and tell the player why (Notification 19 reaches the launcher and the log).
    if (!ShadNetCompat::Covers(c.compat_bits, r.min_compat)) {
        shadnet::NotifyClientRejected rej;
        rej.set_reason(2);
        const auto missing =
            c.compat_bits == 0
                ? ShadNetCompat::Verdict::kOurBuildTooOld
                : ShadNetCompat::MissingBits(c.compat_bits, r.min_compat);
        rej.set_message(ShadNetCompat::Message(missing));
        SendRaw(c.fd, Packet(Notification, ClientRejected, 0, Blob(rej)));
        LOG("%s join of room %llu refused: compat %#x, room needs %#x", c.npid.c_str(),
            static_cast<unsigned long long>(r.room_id), c.compat_bits, r.min_compat);
        return InvalidInput;
    }
    {
        // Every other member's bits plus this one's; the exact-FP bit must be equal across them.
        std::vector<uint32_t> members;
        for (const auto& [id, member] : r.members) {
            if (member.npid != c.npid) members.push_back(member.compat_bits);
        }
        members.push_back(c.compat_bits);
        const ShadNetCompat::Verdict peers = ShadNetCompat::PeersAgree(c.compat_bits, members);
        if (!ShadNetCompat::Allowed(peers)) {
            shadnet::NotifyClientRejected rej;
            rej.set_reason(2);
            rej.set_message(ShadNetCompat::Message(peers));
            SendRaw(c.fd, Packet(Notification, ClientRejected, 0, Blob(rej)));
            LOG("%s join of room %llu refused: compat %#x disagrees with the room's exact-FP "
                "setting", c.npid.c_str(),
                static_cast<unsigned long long>(r.room_id), c.compat_bits);
            return InvalidInput;
        }
    }
    if (c.room_id == r.room_id) {
        // The client is already in this room (a seat a resume moved onto this connection, and the
        // game re-asserted its membership after reconnecting). Answer idempotently with the seat
        // it already has: no new member id, no leave/join event for the other players.
        Member* me = r.ByNpid(c.npid);
        if (!me) return RoomMissing;
        shadnet::JoinRoomReply rep;
        rep.set_room_id(r.room_id);
        rep.set_member_id(me->member_id);
        rep.set_max_slots(r.max_slot);
        rep.set_flags(r.flags);
        rep.set_cur_members(static_cast<uint32_t>(r.members.size()));
        *rep.mutable_details() = CreateJoin(r, me->member_id, c);
        if (!ReplyFits(rep)) return InvalidInput; // same preflight as a fresh join
        out = Blob(rep);
        c.seat_pending_room = 0; // resumed
        LOG("%s re-asserted room %llu as member %#x (kept seat)", c.npid.c_str(),
            static_cast<unsigned long long>(r.room_id), me->member_id);
        return NoError;
    }
    if (r.members.size() >= r.max_slot) return RoomFull;
    if (r.ByNpid(c.npid)) return RoomAlreadyJoined;
    if ((!r.allowed.empty() && std::find(r.allowed.begin(), r.allowed.end(), c.npid) == r.allowed.end()) ||
        std::find(r.blocked.begin(), r.blocked.end(), c.npid) != r.blocked.end())
        return Blocked;
    // Build the member and its reply before committing anything to the room. If any allocation
    // or serialization below throws, the room, its attr_bytes and its member counter are restored
    // and the client stays where it was (the old room is left only after the new join commits).
    const size_t attr_before = r.attr_bytes;
    const uint32_t flags_before = r.flags;
    const uint16_t counter_before = r.counter;
    uint16_t new_member_id = 0;
    bool inserted = false;
    Member m;
    try {
        m.npid = c.npid;
        m.user_id = c.user_id;
        m.source = c.source;
        m.compat_bits = c.compat_bits;
        SelfAddr(c, m.addr, m.port, &m.endpoint_seen);
        if (m.port == 0) {
            // The server has no UDP mapping for this client yet, so peers get (addr, 0) and cannot
            // dial it. The first accepted STUN ping fills the room entry in (HandleUdpOnce); the
            // line says which gate is dropping that client's pings.
            LogJoinedWithoutEndpoint(c, r.room_id);
        }
        m.join_date = NowUsec();
        m.team_id = static_cast<uint8_t>(req.team_id());
        if (req.member_bin_attrs_size() && req.member_bin_attrs(0).data().size() <= kMaxAttrData &&
            r.attr_bytes <= kMaxRoomAttrBytes &&
            req.member_bin_attrs(0).data().size() <= kMaxRoomAttrBytes - r.attr_bytes) {
            m.bin.set = true;
            m.bin.attr_id = static_cast<uint16_t>(req.member_bin_attrs(0).attr_id());
            m.bin.data = req.member_bin_attrs(0).data();
            m.bin.update_date = m.join_date;
            r.attr_bytes += m.bin.data.size();
        }
        m.member_id = r.AllocMemberId();
        new_member_id = m.member_id;
        r.members.emplace(m.member_id, m);
        inserted = true;
#ifdef GVNET_TEST
        if (g_test_fail_after_join_insert) {
            g_test_fail_after_join_insert = false;
            throw std::runtime_error("injected JoinRoom failure");
        }
#endif
        r.Recount();
        if (r.members.size() >= r.max_slot) r.flags |= kRoomFlagFull;
        shadnet::JoinRoomReply rep;
        rep.set_room_id(r.room_id);
        rep.set_member_id(m.member_id);
        rep.set_max_slots(r.max_slot);
        rep.set_flags(r.flags);
        rep.set_cur_members(static_cast<uint32_t>(r.members.size()));
        *rep.mutable_details() = CreateJoin(r, m.member_id, c);
        if (!ReplyFits(rep)) {
            // Explicit rollback below; a client that could not receive the join reply must not
            // be left in the room.
            if (inserted) r.members.erase(new_member_id);
            inserted = false;
            r.attr_bytes = attr_before;
            r.flags = flags_before;
            r.counter = counter_before;
            r.Recount();
            LOG("%s join reply over budget", c.npid.c_str());
            return InvalidInput;
        }
        out = Blob(rep);
        if (c.room_id && c.room_id != r.room_id) DoLeave(c, c.room_id, kCauseLeave);
        c.room_id = r.room_id;
    } catch (...) {
        if (inserted) r.members.erase(new_member_id);
        r.attr_bytes = attr_before;
        r.flags = flags_before;
        r.counter = counter_before;
        r.Recount();
        throw;
    }
    LOG("%s joined room %llu as member %#x (%s:%u)", c.npid.c_str(),
        static_cast<unsigned long long>(r.room_id), m.member_id, m.addr.c_str(), m.port);
    MemberEvent(r, kEventMemberJoined, kCauseServer, m, c.npid);
    return NoError;
}

Error CmdLeaveRoom(Client& c, const std::string& in, std::string& out) {
    shadnet::LeaveRoomRequest req;
    if (!Decode(req, in)) return Malformed;
    Room* found = FindRoom(c, req.room_id());
    if (!found || !found->ByNpid(c.npid)) return RoomMissing;
    DoLeave(c, req.room_id(), kCauseLeave);
    shadnet::LeaveRoomReply rep;
    rep.set_room_id(req.room_id());
    out = Blob(rep);
    return NoError;
}

Error CmdKickout(Client& c, const std::string& in, std::string& out) {
    shadnet::KickoutRoomMemberRequest req;
    if (!Decode(req, in)) return Malformed;
    Room* found = FindRoom(c, req.room_id());
    if (!found) return RoomMissing;
    Room& r = *found;
    Member* me = r.ByNpid(c.npid);
    if (!me) return RoomMissing;
    if (me->member_id != r.owner) return Unauthorized;
    const auto target = r.members.find(static_cast<uint16_t>(req.target_member_id()));
    if (target == r.members.end() || target->first == me->member_id) return NotFound;
    Member gone = target->second;
    if (req.block_kick_flag() && r.blocked.size() < kMaxListItems &&
        std::find(r.blocked.begin(), r.blocked.end(), gone.npid) == r.blocked.end())
        r.blocked.push_back(gone.npid);
    r.members.erase(target);
    if (gone.bin.set && gone.bin.data.size() <= r.attr_bytes)
        r.attr_bytes -= gone.bin.data.size();
    r.Recount();
    r.flags &= ~kRoomFlagFull;
    if (Client* t = ClientByNpid(r.title, gone.npid)) {
        if (t->room_id == r.room_id) t->room_id = 0;
        shadnet::NotifyRoomEvent ev;
        ev.set_ctx_id(t->ctx_id);
        ev.set_room_id(r.room_id);
        ev.set_event(kEventKickedOut);
        ev.set_event_cause(kCauseKickout);
        ev.set_error_code(kKickedOutStatus);
        SendRaw(t->fd, Packet(Notification, RoomEvent, 0, Blob(ev)));
    }
    MemberEvent(r, kEventMemberLeft, kCauseKickout, gone, gone.npid);
    shadnet::KickoutRoomMemberReply rep;
    rep.set_room_id(r.room_id);
    out = Blob(rep);
    return NoError;
}

bool IntFilter(uint32_t op, uint32_t room, uint32_t value) {
    switch (op) {
    case 1: return room == value;
    case 2: return room != value;
    case 3: return room < value;
    case 4: return room <= value;
    case 5: return room > value;
    case 6: return room >= value;
    default: return false;
    }
}
bool Matches(const Room& r, const shadnet::SearchRoomRequest& req) {
    if (r.flags & kRoomFlagHidden) return false;
    const uint32_t filter = req.flag_filter() & ~kRoomFlagNatRestriction;
    if ((r.flags & filter) != (req.flag_attr() & ~kRoomFlagNatRestriction)) return false;
    for (const auto& f : req.int_filters()) {
        const uint16_t id = static_cast<uint16_t>(f.attr_id());
        if (!id) continue;
        if (id < kIntAttr1 || id > kIntAttr8) return false;
        if (!IntFilter(f.op(), r.search_int_value[id - kIntAttr1], f.attr_value())) return false;
    }
    for (const auto& f : req.bin_filters()) {
        if (!f.attr_id()) continue;
        if (f.attr_id() != kSearchBinAttr) return false;
        const bool eq = r.search_bin.data == f.data();
        if ((f.op() == 1 && !eq) || (f.op() == 2 && eq)) return false;
    }
    return true;
}

Error CmdSearchRoom(Client& c, const std::string& in, std::string& out) {
    shadnet::SearchRoomRequest req;
    if (!Decode(req, in)) return Malformed;
    const uint32_t start = std::max<uint32_t>(1, req.range_filter_start());
    uint32_t max = req.range_filter_max();
    if (!max || max > 20) max = 20;
    std::vector<const Room*> found;
    for (const auto& [key, r] : g_rooms) {
        if (key.first != GameKey(c.title) || !Visible(r, c)) continue;
        if (req.world_id() && r.world_id != req.world_id()) continue;
        if (!req.world_id() && req.lobby_id() && r.lobby_id != req.lobby_id()) continue;
        if (Matches(r, req)) found.push_back(&r);
    }
    shadnet::SearchRoomReply rep;
    size_t used = rep.ByteSizeLong();
    constexpr size_t kRangeOverhead = 64;
    for (uint32_t i = start - 1, n = 0; i < found.size() && n < max; ++i) {
        auto room = RoomExternal(*found[i], req.attr_ids());
        const size_t room_bytes = room.ByteSizeLong() + 8;
        if (used > kMaxReplyMessage - kRangeOverhead ||
            room_bytes > kMaxReplyMessage - kRangeOverhead - used)
            break;
        *rep.add_rooms() = std::move(room);
        used += room_bytes;
        ++n;
    }
    rep.set_range_start(start);
    rep.set_range_total(static_cast<uint32_t>(found.size()));
    rep.set_range_result(static_cast<uint32_t>(rep.rooms_size()));
    if (!ReplyFits(rep)) return InvalidInput;
    out = Blob(rep);
    LOG("%s searched world %u: %zu room(s), %u returned", c.npid.c_str(), req.world_id(),
        found.size(), rep.rooms_size());
    return NoError;
}

Error CmdRoomExternalList(Client& c, const std::string& in, std::string& out) {
    shadnet::GetRoomDataExternalListRequest req;
    if (!Decode(req, in)) return Malformed;
    shadnet::GetRoomDataExternalListReply rep;
    uint32_t count = 0;
    size_t used = rep.ByteSizeLong();
    for (const auto id : req.room_ids()) {
        if (++count > kMaxListItems) break;
        Room* r = FindRoom(c, id);
        if (!r) continue;
        auto room = RoomExternal(*r, req.attr_ids());
        const size_t room_bytes = room.ByteSizeLong() + 8;
        if (used > kMaxReplyMessage || room_bytes > kMaxReplyMessage - used) break;
        *rep.add_rooms() = std::move(room);
        used += room_bytes;
    }
    if (!ReplyFits(rep)) return InvalidInput;
    out = Blob(rep);
    return NoError;
}

Error CmdMemberExternalList(Client& c, const std::string& in, std::string& out) {
    shadnet::GetRoomMemberDataExternalListRequest req;
    if (!Decode(req, in)) return Malformed;
    Room* room = FindRoom(c, req.room_id());
    // RPCN room_manager.rs:1485-1496: any caller of the same game may read the list as long as
    // the room exists (FindRoom scopes ids to the caller's game title, one room list per server);
    // room existence is still required. The reply carries npids, member ids, account ids, platform,
    // join dates and roles, never signaling addresses.
    if (!room) return RoomMissing;
    shadnet::GetRoomMemberDataExternalListReply rep;
    size_t used = rep.ByteSizeLong();
    for (const auto& [id, m] : room->members) {
        const size_t member_bytes = m.npid.size() + 48;
        if (used > kMaxReplyMessage || member_bytes > kMaxReplyMessage - used) break;
        auto* d = rep.add_members();
        d->set_npid(m.npid);
        d->set_member_id(id);
        d->set_account_id(m.user_id);
        d->set_platform(3);
        d->set_join_date(m.join_date);
        d->set_role(id == room->owner ? 2 : 1);
        used += member_bytes;
    }
    if (!ReplyFits(rep)) return InvalidInput;
    out = Blob(rep);
    return NoError;
}

Error CmdSetUserInfo(Client& c, const std::string& in, std::string& out) {
    shadnet::SetUserInfoRequest req;
    if (!Decode(req, in)) return Malformed;
    std::vector<BinSlot> attrs;
    size_t attr_bytes = 0;
    for (const auto& a : req.user_bin_attrs()) {
        if (attrs.size() >= kMaxBinAttrs) break;
        const size_t bytes = a.data().size();
        if (bytes > kMaxAttrData) continue;
        // Stop adding once this name's own budget is reached; small legitimate attributes keep
        // working and no single entry can retain 32 x 64 KiB.
        if (attr_bytes > kMaxUserInfoEntryBytes || bytes > kMaxUserInfoEntryBytes - attr_bytes)
            break;
        BinSlot s;
        s.set = true; s.attr_id = static_cast<uint16_t>(a.attr_id()); s.data = a.data();
        attrs.push_back(std::move(s));
        attr_bytes += bytes;
    }
    const std::string game = GameKey(c.title);
    const auto key = std::make_tuple(game, kServerScope, c.npid);
    const uint64_t now = NowUsec();
    // Replace, not accumulate: the old entry's bytes must not count against the new budget.
    g_user_info.erase(key);
    TrimUserInfoForNewEntry(attr_bytes);
    auto entry = g_user_info.emplace(key, UserInfoEntry{}).first;
    entry->second.attrs = std::move(attrs);
    entry->second.updated = now;
    shadnet::SetUserInfoReply rep;
    if (!ReplyFits(rep)) return InvalidInput;
    out = Blob(rep);
    return NoError;
}

Error CmdGetUserInfoList(Client& c, const std::string& in, std::string& out) {
    shadnet::GetUserInfoListRequest req;
    if (!Decode(req, in)) return Malformed;
    shadnet::GetUserInfoListReply rep;
    uint32_t count = 0;
    const std::string game = GameKey(c.title);
    // Conservative wire estimate: stop adding users/attributes before the reply could exceed
    // one protocol frame. The final ByteSizeLong() is a preflight check, not a serialization.
    size_t used = rep.ByteSizeLong();
    constexpr size_t kEntryOverhead = 24;
    constexpr size_t kAttrOverhead = 24;
    for (const auto& npid : req.npids()) {
        if (++count > kMaxListItems) break;
        if (npid.size() > kMaxNpid) continue;
        // Names are visible across the whole server of the requester's canonical game (the room
        // code no longer scopes them); another game's names stay invisible.
        Client* visible = ClientByNpid(c.title, npid);
        const auto info = g_user_info.find({game, kServerScope, npid});
        if (!visible && info == g_user_info.end()) continue;
        const size_t entry_bytes = kEntryOverhead + npid.size();
        if (used > kMaxReplyMessage || entry_bytes > kMaxReplyMessage - used) break;
        auto* u = rep.add_users();
        u->set_npid(npid);
        size_t entry_used = entry_bytes;
        if (visible) {
            u->set_account_id(visible->user_id);
            u->set_platform(3);
        }
        if (info != g_user_info.end()) {
            for (const auto& s : info->second.attrs) {
                if (!Wanted(req.attr_ids(), s.attr_id)) continue;
                const size_t attr_bytes = kAttrOverhead + s.data.size();
                if (used + entry_used > kMaxReplyMessage ||
                    attr_bytes > kMaxReplyMessage - used - entry_used)
                    break;
                auto* a = u->add_user_bin_attrs();
                a->set_attr_id(s.attr_id);
                a->set_data(s.data);
                entry_used += attr_bytes;
            }
        }
        used += entry_used;
    }
    if (!ReplyFits(rep)) return InvalidInput;
    out = Blob(rep);
    return NoError;
}

Error CmdSignalingInfos(Client& c, const std::string& in, std::string& out) {
    shadnet::RequestSignalingInfosRequest req;
    if (!Decode(req, in)) return Malformed;
    // P2P needs the addresses of the people in the same room, nothing else. A client outside a
    // room gets nothing; the global UDP table is not a directory.
    if (!c.room_id) return NotFound;
    Room* room = FindRoom(c, c.room_id);
    if (!room) return NotFound;
    const Member* me = room->ByNpid(c.npid);
    const Member* target = room->ByNpid(req.target_npid());
    if (!me || !target) return NotFound;
    // Only the live UDP binding is an answer. The room's join-time copy is not: it can predate a
    // NAT rebinding or belong to the peer's previous room, and a client that caches it dials a
    // dead mapping for the whole handshake budget. If there is no live binding the member is
    // simply not addressable yet; the client re-requests with backoff and the first STUN ping
    // (plus the member-data update pushed there) repairs it.
    std::string ip;
    uint16_t port = 0;
    const Client* target_client = ClientByNpid(room->title, target->npid);
    const auto binding =
        g_udp.find({GameKey(room->title), kServerScope, target->npid});
    if (binding != g_udp.end() && FreshBinding(binding->second, NowUsec()) &&
        target_client != nullptr &&
        BindingBelongsTo(binding->second, target_client->peer_ip, target_client->udp_token)) {
        ip = binding->second.ip;
        port = binding->second.port;
    }
    if (ip.empty() || !port) {
        // The member is in the room but the server has no UDP mapping for it yet: its STUN ping
        // has not arrived (or was rejected as ambiguous / from another source address). Do not
        // publish a guess; the client retries and gets the live endpoint once it exists.
        VLOG("%s has no UDP endpoint yet; cannot answer %s's signaling request", target->npid.c_str(),
             c.npid.c_str());
        return NotFound;
    }
    // Signaling info is another member-address egress. Use the same per-recipient rule as the
    // room member data; the port is unchanged.
    const std::string public_ip = PublicIpForMembers();
    if (target->source == SourceClass::Local && c.source == SourceClass::Internet &&
        PublicAddr::ValidIPv4(ip) && public_ip.empty() && PublicIpWarningAllowed()) {
        WarnMissingPublicIpOnce();
    }
    ip = PublicAddr::ForRecipient(target->source == SourceClass::Local,
                                  c.source == SourceClass::Internet, ip, public_ip);
    if (ip.empty()) {
        // Same redaction as MemberData: no public address, so no endpoint to hand out.
        port = 0;
    }
    shadnet::RequestSignalingInfosReply rep;
    rep.set_target_npid(req.target_npid());
    rep.set_target_ip(ip);
    rep.set_target_port(port);
    rep.set_target_member_id(target->member_id);
    out = Blob(rep);
    VLOG("%s asked for %s's address: %s:%u", c.npid.c_str(), req.target_npid().c_str(), ip.c_str(), port);
    return NoError;
}

Error CmdSendRoomMessage(Client& c, const std::string& in, std::string& out) {
    shadnet::SendRoomMessageRequest req;
    if (!Decode(req, in)) return Malformed;
    if (req.msg().size() > kMaxRoomMessage) return InvalidInput;
    Room* found = FindRoom(c, req.room_id());
    if (!found) return RoomMissing;
    Room& r = *found;
    const Member* src = r.ByNpid(c.npid);
    if (!src) return RoomMissing;
    std::vector<const Member*> targets;
    const auto add = [&](uint32_t id) {
        const auto m = r.members.find(static_cast<uint16_t>(id));
        if (m != r.members.end() && m->second.npid != c.npid) targets.push_back(&m->second);
    };
    if (req.cast_type() == 1) for (const auto& [id, m] : r.members) add(id);
    else if (req.cast_type() == 2 && req.dst_member_ids_size()) add(req.dst_member_ids(0));
    else if (req.cast_type() == 3) for (const auto id : req.dst_member_ids()) add(id);
    else return InvalidInput;
    shadnet::NotifyRoomMessage n;
    n.set_room_id(r.room_id);
    n.set_src_member_id(src->member_id);
    n.set_event(0x2102);
    n.set_cast_type(req.cast_type());
    n.set_src_npid(src->npid);
    n.set_src_account_id(src->user_id);
    n.set_src_platform(3);
    n.set_msg(req.msg());
    for (const Member* t : targets) n.add_dst_member_ids(t->member_id);
    for (const Member* t : targets) {
        Client* tc = ClientByNpid(r.title, t->npid);
        if (!tc || !tc->ctx_id) continue;
        n.set_ctx_id(tc->ctx_id);
        SendRaw(tc->fd, Packet(Notification, RoomMessage, 0, Blob(n)));
    }
    shadnet::SendRoomMessageReply rep;
    rep.set_room_id(r.room_id);
    out = Blob(rep);
    return NoError;
}

Error CmdSetRoomDataInternal(Client& c, const std::string& in, std::string& out) {
    shadnet::SetRoomDataInternalRequest req;
    if (!Decode(req, in)) return Malformed;
    Room* found = FindRoom(c, req.room_id());
    if (!found) return RoomMissing;
    Room& r = *found;
    // RPCN src/server/room_manager.rs:1558-1631: membership is required; flags and the
    // password mask are owner-only, but the internal bin attrs are applied for every member.
    // A non-member of an existing room gets NotFound (room_manager.rs:720-727).
    const Member* setter = r.ByNpid(c.npid);
    if (!setter) return NotFound;
    const bool is_owner = setter->member_id == r.owner;
    bool changed = false;
    if (is_owner) {
        const uint32_t old_flags = r.flags;
        const uint64_t old_mask = r.passwd_mask;
        const uint32_t filter = req.flag_filter() & ~kRoomFlagFull;
        r.flags = (r.flags & ~filter) | (req.flag_attr() & filter);
        if (req.has_passwd_mask()) {
            r.passwd_mask = req.passwd_slot_mask();
            r.Recount();
        }
        changed = r.flags != old_flags || r.passwd_mask != old_mask;
    }
    const uint64_t now = NowUsec();
    bool changed_bin[2] = {false, false};
    for (const auto& a : req.bin_attrs()) {
        const uint16_t id = static_cast<uint16_t>(a.attr_id());
        if (id != kIntBinAttr1 && id != kIntBinAttr2) continue;
        if (ApplyBin(r, a, setter->member_id, now)) {
            changed_bin[id - kIntBinAttr1] = true;
            changed = true;
        }
    }
    if (changed) {
        shadnet::NotifyRoomEvent ev;
        ev.set_room_id(r.room_id);
        ev.set_event(kEventRoomDataInternal);
        ev.set_event_cause(kCauseServer);
        ev.set_flags(r.flags);
        if (is_owner && req.has_passwd_mask()) {
            ev.set_has_passwd_mask(true);
            ev.set_passwd_slot_mask(req.passwd_slot_mask());
        }
        for (int i = 0; i < 2; ++i)
            if (changed_bin[i])
                FillBin(ev.add_bin_attrs(), r.int_bin[i]);
        NotifyMembers(r, ev, c.npid);
    }
    shadnet::SetRoomDataInternalReply rep;
    rep.set_room_id(r.room_id);
    out = Blob(rep);
    return NoError;
}

Error CmdSetRoomDataExternal(Client& c, const std::string& in, std::string& out) {
    shadnet::SetRoomDataExternalRequest req;
    if (!Decode(req, in)) return Malformed;
    Room* found = FindRoom(c, req.room_id());
    if (!found) return RoomMissing;
    Room& r = *found;
    // RPCN room_manager.rs:1498-1510: external/search room data is owner-only; a non-member
    // gets NotFound from get_member_id (room_manager.rs:720-727).
    const Member* setter = r.ByNpid(c.npid);
    if (!setter) return NotFound;
    if (setter->member_id != r.owner) return Unauthorized;
    for (const auto& a : req.search_int_attrs()) ApplyInt(r, a);
    for (const auto& a : req.search_bin_attrs()) if (a.attr_id() == kSearchBinAttr) ApplyBin(r, a, 0, 0);
    for (const auto& a : req.ext_bin_attrs())
        if (a.attr_id() == kExtBinAttr1 || a.attr_id() == kExtBinAttr2) ApplyBin(r, a, 0, 0);
    shadnet::SetRoomDataExternalReply rep;
    rep.set_room_id(r.room_id);
    out = Blob(rep);
    return NoError;
}

Error CmdWorldInfoList(Client& c, const std::string& in, std::string& out) {
    shadnet::GetWorldInfoListRequest req;
    if (!Decode(req, in)) return Malformed;
    // Worlds 1..n (GVNET_WORLDS, default 10), plus any a room is in. GUNDAM VERSUS keeps a table of
    // ten worlds and indexes it by world id - 1: with fewer it read an empty entry and threw
    // std::out_of_range (an uncaught C++ exception) while logging in.
    static const uint32_t world_count = [] {
        const char* env = std::getenv("GVNET_WORLDS");
        const long parsed = env ? std::strtol(env, nullptr, 10) : 10;
        return static_cast<uint32_t>(std::clamp<long>(parsed, 1, 1024));
    }();
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> worlds;
    for (uint32_t w = 1; w <= world_count; ++w) worlds[w] = {0, 0};
    for (const auto& [key, r] : g_rooms) {
        if (key.first != GameKey(c.title) || !Visible(r, c)) continue;
        auto& w = worlds[r.world_id];
        ++w.first;
        w.second += static_cast<uint32_t>(r.members.size());
    }
    shadnet::GetWorldInfoListReply rep;
    LOG("%s asked for the worlds of server %u: %zu", c.npid.c_str(), req.server_id(), worlds.size());
    for (const auto& [id, counts] : worlds) {
        if (rep.ByteSizeLong() + 32 > kMaxReplyMessage) break;
        auto* w = rep.add_worlds();
        w->set_world_id(id);
        w->set_rooms_num(counts.first);
        w->set_room_members_num(counts.second);
    }
    if (!ReplyFits(rep)) return InvalidInput;
    out = Blob(rep);
    return NoError;
}

// Whether a command that has just succeeded proves the client is still driving its kept seat.
// Commands without an explicit room id are answered only for the client's current room (their
// handlers look the member up in c.room_id), so success is proof by itself. Commands that carry a
// room id are also legal outside a room, so they count only when the id is the held room.
bool SeatCommandConfirms(const Client& c, uint16_t cmd, const std::string& in) {
    const uint64_t held = c.seat_pending_room;
    if (held == 0) return false;
    const auto is_held = [held](uint64_t room_id) { return room_id == held; };
    switch (cmd) {
    case RequestSignalingInfos:
        return true;
    case SetRoomDataInternal: {
        shadnet::SetRoomDataInternalRequest r;
        return Decode(r, in) && is_held(r.room_id());
    }
    case SetRoomDataExternal: {
        shadnet::SetRoomDataExternalRequest r;
        return Decode(r, in) && is_held(r.room_id());
    }
    case SendRoomMessage: {
        shadnet::SendRoomMessageRequest r;
        return Decode(r, in) && is_held(r.room_id());
    }
    case KickoutRoomMember: {
        shadnet::KickoutRoomMemberRequest r;
        return Decode(r, in) && is_held(r.room_id());
    }
    case GetRoomMemberDataExternalList: {
        shadnet::GetRoomMemberDataExternalListRequest r;
        return Decode(r, in) && is_held(r.room_id());
    }
    case GetRoomDataExternalList: {
        shadnet::GetRoomDataExternalListRequest r;
        if (!Decode(r, in)) return false;
        for (const uint64_t room_id : r.room_ids()) {
            if (is_held(room_id)) return true;
        }
        return false;
    }
    default:
        return false;
    }
}

void Handle(Client& c, uint16_t cmd, uint64_t id, const std::string& in) {
    std::string body;
    Error err = NoError;
    try {
#ifdef GVNET_TEST
    if (g_test_fail_next_handle) {
        g_test_fail_next_handle = false;
        throw std::runtime_error("injected Handle failure");
    }
#endif
    if (cmd == Terminate) { platform::ShutdownBoth(c.fd); return; }
    if (!c.authed && cmd != Login && cmd != Create) {
        err = Unauthorized;
    } else switch (cmd) {
    case Login: err = CmdLogin(c, in, body); break;
    case GetToken: {
        shadnet::GetTokenReply rep;
        rep.set_token("gvnet-" + c.npid);
        rep.set_user_id(c.user_id);
        rep.set_npid(c.npid);
        body = Blob(rep);
        break;
    }
    case GetServerFeatures: {
        shadnet::ServerFeaturesReply rep;
        rep.set_matching2_enabled(true);
        body = Blob(rep);
        break;
    }
    case DeclareUdpLegacy: ApplyUdpLegacyDowngrade(c); break;
    case SetClientVersion: case SetAppearOffline: case AddFriend: case RemoveFriend:
    case AddBlock: case RemoveBlock: break;
    case ContextStart: {
        shadnet::ContextStartRequest req;
        if (!Decode(req, in)) { err = Malformed; break; }
        c.ctx_id = req.ctx_id();
        LOG("%s started matching context %u", c.npid.c_str(), c.ctx_id);
        break;
    }
    case ContextStop:
        if (c.room_id) DoLeave(c, c.room_id, kCauseLeave);
        c.ctx_id = 0;
        break;
    case CreateRoom: err = CmdCreateRoom(c, in, body); break;
    case JoinRoom: err = CmdJoinRoom(c, in, body); break;
    case LeaveRoom: err = CmdLeaveRoom(c, in, body); break;
    case SearchRoom: err = CmdSearchRoom(c, in, body); break;
    case RequestSignalingInfos: err = CmdSignalingInfos(c, in, body); break;
    case SetUserInfo: err = CmdSetUserInfo(c, in, body); break;
    case SetRoomDataInternal: err = CmdSetRoomDataInternal(c, in, body); break;
    case SetRoomDataExternal: err = CmdSetRoomDataExternal(c, in, body); break;
    case KickoutRoomMember: err = CmdKickout(c, in, body); break;
    case GetWorldInfoList: err = CmdWorldInfoList(c, in, body); break;
    case GetRoomDataExternalList: err = CmdRoomExternalList(c, in, body); break;
    case GetUserInfoList: err = CmdGetUserInfoList(c, in, body); break;
    case GetRoomMemberDataExternalList: err = CmdMemberExternalList(c, in, body); break;
    case SendRoomMessage: err = CmdSendRoomMessage(c, in, body); break;
    default:
        err = cmd >= GetBoardInfos && cmd <= GetScoreGameDataByAccId ? NotFound : Invalid;
        VLOG("%s: command %u answered %u", c.npid.c_str(), cmd, err);
        break;
    }
    } catch (const std::exception& e) {
        // A parser or allocator failure in one frame must drop that client, not the server.
        LOG("%s: command %u parse failure (%s); disconnecting", c.npid.c_str(), cmd, e.what());
        c.dead = true;
        c.out.clear();
        c.in.clear(); // no buffered frames after a failed handler
        platform::ShutdownBoth(c.fd);
        return;
    } catch (...) {
        LOG("%s: command %u unknown parse failure; disconnecting", c.npid.c_str(), cmd);
        c.dead = true;
        c.out.clear();
        c.in.clear();
        platform::ShutdownBoth(c.fd);
        return;
    }
    // A kept seat counts as resumed only after a command for that room succeeded. A malformed or
    // failed request must not confirm it (S3-3), so this runs after the handler, not before.
    if (err == NoError && SeatCommandConfirms(c, cmd, in)) c.seat_pending_room = 0;
    if (err != NoError && err != NotFound)
        LOG("%s: command %u failed with error %u", c.npid.c_str(), cmd, err);
    // The token goes before the login reply so a capable client has it before its first ping.
    // It is a fresh per-login secret; EndSession clears it and a reconnect logs in again.
    if (cmd == Login && err == NoError && c.udp_token != 0) {
        std::string token_bytes;
        PutLE(token_bytes, c.udp_token, 8);
        SendRaw(c.fd, Packet(Notification, StunToken, 0, RawBlob(token_bytes)));
    }
    std::string payload(1, static_cast<char>(err));
    if (err == NoError) payload += body;
    SendRaw(c.fd, Packet(Reply, cmd, id, payload));
}

void Disconnect(platform::Socket fd) {
    auto it = g_clients.find(fd);
    if (it == g_clients.end()) return;
    Client& c = it->second;
    try {
        if (c.authed) {
            LOG("%s signed out", c.npid.c_str());
            EndSession(c); // DoLeave/NotifyFriendsStatus may allocate
        } else if (c.room_id) {
            // A kept seat is committed before the login finishes (S3-5). A failure after that
            // leaves a member row that only this connection owns; EndSession does nothing until
            // authed, so give the seat up here.
            DoLeave(c, c.room_id, kCauseLeave);
            c.room_id = 0;
            c.seat_pending_room = 0;
        }
    } catch (const std::exception& e) {
        // Disconnect runs from the accept/read loop, not inside Handle's boundary. A failure
        // while tearing down one session must not terminate the server.
        LOG("%s: sign-out cleanup failed (%s); dropping the client", c.npid.c_str(), e.what());
        try {
            if (c.room_id) DoLeave(c, c.room_id, kCauseLeave);
        } catch (...) {
        }
    } catch (...) {
        LOG("%s: sign-out cleanup failed; dropping the client", c.npid.c_str());
        try {
            if (c.room_id) DoLeave(c, c.room_id, kCauseLeave);
        } catch (...) {
        }
    }
    platform::Close(fd);
    g_clients.erase(fd);
}

// The UDP port: a ping (cmd 1, online id, local address) behind the signaling vport header is
// answered with the address and port it came from. Only a signed-in game may register an
// endpoint, and only from the same IPv4 address as its TCP connection: a random datagram cannot
// insert entries, grow the table or point another player's name at an attacker.
//
// Two framings are accepted: the P2P transport's 4-byte [src vport][dst vport] header
// (FF FF FF FF) and real shadNet's 6-byte signaling header (FF 83 FF FF FF FF). The reply uses
// the same header as the request, so a client that speaks either framing is answered in kind.
bool HandleUdpOnce(platform::Socket sock) {
    char buf[2048];
    sockaddr_in from{};
    const int n = platform::RecvFrom(sock, buf, sizeof(buf), &from);
    if (n < 0) return false; // EAGAIN: the non-blocking socket is drained
    const size_t packet_size = static_cast<size_t>(n);
    size_t hdr = 0;
    if (packet_size >= 4 && std::memcmp(buf, "\xff\xff\xff\xff", 4) == 0) hdr = 4;
    else if (packet_size >= 6 && std::memcmp(buf, "\xff\x83\xff\xff\xff\xff", 6) == 0) hdr = 6;
    else return true;
    if (packet_size < hdr + 21 || buf[hdr] != 0x01) return true;
    char id[17]{};
    std::memcpy(id, buf + hdr + 1, 16);
    const std::string npid(id);
    if (npid.empty()) return true;
    const std::string ip = platform::IPv4ToString(from.sin_addr);
    const uint16_t port = ntohs(from.sin_port);
    const uint64_t now = NowUsec();
    bool ambiguous = false;
    UdpOwnerMiss missed = UdpOwnerMiss::kNone;
    Client* same_name = nullptr;
    Client* owner = FindUdpOwner(npid, ip, &ambiguous, &missed, &same_name);
    if (ambiguous) {
        static uint64_t last_log = 0;
        if (now > last_log + 10'000'000) {
            LOG("STUN for %s is ambiguous (same name from one address in more than one game "
                "title); two instances need distinct player names", npid.c_str());
            last_log = now;
        }
        return true;
    }
    if (!owner) {
        // Not a signed-in name, or a name whose UDP source is not its TCP address. Both are
        // dropped silently towards the client (an unauthenticated datagram must not be answered),
        // but the owner's counters remember why, and a rate-limited line says it out loud: this
        // is the only way to tell "UDP is blocked" apart from "the NAT maps UDP and TCP to
        // different public addresses" from the server log.
        if (same_name && missed == UdpOwnerMiss::kOtherSource) {
            ++same_name->udp_pings_dropped_source;
            static uint64_t last_source_log = 0;
            if (now > last_source_log + 10'000'000) {
                LOG("STUN ping for %s came from %s:%u but that name signed in from %s; the "
                    "binding needs both to be the same address (firewall, VPN split tunnel, or a "
                    "NAT that maps UDP and TCP differently)",
                    npid.c_str(), ip.c_str(), port, same_name->peer_ip.c_str());
                last_source_log = now;
            }
        }
        return true;
    }
    const auto key = std::make_tuple(GameKey(owner->title), kServerScope, npid);
    PurgeUdp(now);

    // A new client appends its per-session UDP token after the fixed 21-byte ping head. An older
    // client sends only the head; it keeps the legacy rules below but can never move a binding
    // that a token-bearing session has bound.
    uint64_t ping_token = 0;
    const bool token_present = packet_size >= hdr + 21 + 8;
    if (token_present) ping_token = GetLE(buf + hdr + 21, 8);
    const bool token_valid =
        token_present && owner->udp_token != 0 &&
        ConstantTimeEqualU64(owner->udp_token, ping_token);

    // A ping with no authority for this session is charged to the source, never to the victim's
    // per-NPID bucket. This gate runs before any per-NPID work or entry allocation.
    const bool no_token_authority =
        (token_present && !token_valid) || (!token_present && owner->udp_token_capable);
    if (no_token_authority) {
        // The invalid datagram is dropped regardless; the per-source budget only rate-limits the
        // warning. The victim's entry and bucket were never touched. The owner's counter records
        // it: a ping from a replaced or stale session is a likely cause of a member that never
        // gets a binding.
        ++owner->udp_pings_dropped_token;
        AdmitInvalidPingSource(ip, now);
        return true;
    }

    auto it = g_udp.find(key);
    const bool have_entry = it != g_udp.end() && it->second.seen != 0;
    UdpEntry empty_entry{};
    UdpEntry& known = have_entry ? it->second : empty_entry;
    if (have_entry && !UdpBindingMayMove(known.client_ip, ip, owner->peer_ip)) {
        // --stun-any-source only accepts the first binding from another address; once an
        // endpoint exists, another source waits for the 120 s TTL instead of stealing it.
        // The datagram is dropped regardless; the per-source budget only rate-limits the warning.
        // The victim's entry/bucket are untouched.
        ++owner->udp_pings_dropped_source;
        AdmitInvalidPingSource(ip, now);
        return true;
    }
    UdpBindAction action = UdpBindAction::kIgnore;
    const UdpPingVerdict verdict =
        ClassifyUdpPing(known, have_entry, token_present, token_valid, owner->udp_token_capable,
                        ip, port, now, &action);
    if (verdict == UdpPingVerdict::kIgnored) {
        // The ping has authority but is interval/bound-limited (for example a valid token move
        // inside the 2 s window). It is not an invalid-source ping and is not charged to the
        // source bucket (review v3-4).
        return true;
    }
    if (verdict == UdpPingVerdict::kRateLimited) return true;
    if (!have_entry) {
        if (g_udp.size() >= kMaxUdpEntries) return true;
        it = g_udp.emplace(key, UdpEntry{}).first;
    }
    UdpEntry& entry = it->second;

    const bool changed = entry.ip != ip || entry.port != port;
    if (changed && now > entry.last_log + 5'000'000) {
        LOG("%s's address: %s:%u", npid.c_str(), ip.c_str(), port);
        entry.last_log = now;
    }
    if (action != UdpBindAction::kRefresh) {
        entry.last_move = now;
    }
    entry.ip = ip;
    entry.port = port;
    entry.client_ip = ip;
    entry.seen = now;
    ++owner->udp_pings_accepted;
    if (token_valid) {
        entry.bound_token = ping_token;
    }

    // The room's copy of this member's endpoint was captured when it joined. If its first STUN
    // ping arrived afterwards (or a NAT rebinding changed it), update the room now so every later
    // egress (a join reply, a member event, a signaling answer) carries the real endpoint instead
    // of port 0 or a stale one. This is what lets a pair that joined "too early" still connect.
    //
    // The member-data push is coalesced: at most one per member per kPushIntervalUsec, with the
    // latest binding winning. The room copy itself is updated immediately so signaling answers
    // are current; only the fan-out waits.
    if (owner->room_id) {
        if (Room* owner_room = FindRoom(*owner, owner->room_id)) {
            if (Member* member = owner_room->ByNpid(owner->npid)) {
                const bool member_changed = member->addr != ip || member->port != port;
                if (member_changed) {
                    member->addr = ip;
                    member->port = port;
                    member->endpoint_seen = now;
                    LOG("%s's room endpoint is now %s:%u", owner->npid.c_str(), ip.c_str(),
                        port);
                } else {
                    member->endpoint_seen = now;
                }
                if (member_changed || entry.push_pending) {
                    if (ShouldPushMemberUpdate(member_changed, entry.push_pending,
                                               entry.last_push, now)) {
                        // The member is sent only to its own room, and only to the other
                        // members (the owner already knows its own binding).
                        MemberEvent(*owner_room, kEventMemberDataInternal, kCauseServer, *member,
                                    owner->npid);
                        entry.last_push = now;
                        entry.push_pending = false;
                    } else {
                        entry.push_pending = true;
                    }
                }
                // The LAN/INTERNET class was captured at join. A NAT rebinding (or a first ping
                // from a different interface) can change it; the rewrite decision must use the
                // class of the endpoint actually being advertised, not the join-time one.
                const SourceClass live_source =
                    (g_all_peers_internet || g_container_source_guard)
                        ? SourceClass::Internet
                        : g_source_classifier.Classify(ip, now);
                if (member->source != live_source) {
                    member->source = live_source;
                    LOG("%s's source class is now %s", owner->npid.c_str(),
                        live_source == SourceClass::Local ? "LAN" : "INTERNET");
                }
            }
        }
    }
    // The game's matching thread pings UDP every 5 s and sends no TCP keepalive: a valid ping
    // keeps the signed-in session alive, so a player in a lobby is not dropped by --idle-timeout.
    // Invalid tokens returned above, so an attacker cannot keep a session alive with one.
    owner->last_rx = now;
    std::string reply(buf, hdr);
    reply.append(reinterpret_cast<const char*>(&from.sin_addr.s_addr), 4);
    reply.append(reinterpret_cast<const char*>(&from.sin_port), 2);
    platform::SendTo(sock, reply.data(), reply.size(), from);
    return true;
}
void HandleUdp(platform::Socket sock) {
    while (HandleUdpOnce(sock)) {
    }
}

// ---- status snapshot ----

std::string SnapshotJson(bool detail) {
    size_t players = 0, rooms = g_rooms.size();
    // Distinct sign-in code classes in use (operator information). `lobbies` counts how many kinds
    // of code are in play, not how many room lists: there is exactly one room list per server.
    std::set<std::string> lobbies;
    for (const auto& [fd, c] : g_clients) {
        if (!c.authed) continue;
        ++players;
        lobbies.insert(c.lobby);
    }
    for (const auto& [key, r] : g_rooms) lobbies.insert(r.lobby);

    std::string j = "{";
    j += "\"name\":" + JsonQuote(g_name);
    j += ",\"protocol\":1";
    j += ",\"version\":" + JsonQuote(kServerVersion);
    j += ",\"started_unix\":" + std::to_string(g_started_unix);
    j += ",\"bind\":" + JsonQuote(g_bind_addr);
    j += ",\"tcp_port\":" + std::to_string(g_port);
    j += ",\"udp_port\":" + std::to_string(static_cast<uint32_t>(g_port) + 1);
    j += ",\"udp_bound\":true";
    j += ",\"upnp\":" + JsonQuote(UpnpMap::StateName());
    j += ",\"upnp_retry_in\":" + std::to_string(UpnpMap::RetryInSeconds());
    j += ",\"lobbies\":" + std::to_string(lobbies.size());
    j += ",\"one_room_list\":true";
    j += ",\"totals\":{\"players\":" + std::to_string(players) +
         ",\"rooms\":" + std::to_string(rooms) + "}";
    // The arrays are personal data (names) and are only present when the operator asks for
    // detail on a loopback/token-protected endpoint. Lobby codes and addresses are never here.
    if (detail) {
        // --public-ip is authoritative; otherwise the UPnP mapper's IGD result is the address
        // internet peers and the launcher's invite auto-detect must see.
        j += ",\"public_ip\":" + JsonQuote(PublicIpForMembers());
        j += ",\"public_ip_source\":" + JsonQuote(PublicIpSourceName());
        j += ",\"wan\":" + JsonQuote(WanClassName());
        j += ",\"players\":[";
        bool first = true;
        size_t shown = 0;
        for (const auto& [fd, c] : g_clients) {
            if (!c.authed) continue;
            if (++shown > kMaxStatusDetailItems) break;
            if (!first) j += ",";
            first = false;
            j += "{\"npid\":" + JsonQuote(c.npid);
            j += ",\"title\":" + JsonQuote(c.title);
            j += ",\"game\":" + JsonQuote(GameLabel(c.title));
            j += ",\"room_id\":" + std::to_string(c.room_id);
            // "signed in with a strong code": operator information, not a list membership.
            j += ",\"lobby_set\":";
            j += c.lobby.empty() ? "false" : "true";
            j += "}";
        }
        j += "],\"rooms\":[";
        first = true;
        shown = 0;
        for (const auto& room_entry : g_rooms) {
            const Room& r = room_entry.second;
            if (++shown > kMaxStatusDetailItems) break;
            if (!first) j += ",";
            first = false;
            std::string owner;
            if (const auto m = r.members.find(r.owner); m != r.members.end()) owner = m->second.npid;
            j += "{\"room_id\":" + std::to_string(r.room_id);
            j += ",\"title\":" + JsonQuote(r.title);
            j += ",\"game\":" + JsonQuote(GameLabel(r.title));
            j += ",\"world\":" + std::to_string(r.world_id);
            j += ",\"owner\":" + JsonQuote(owner);
            j += ",\"cur\":" + std::to_string(r.members.size());
            j += ",\"max\":" + std::to_string(r.max_slot);
            j += ",\"lobby_set\":";
            j += r.lobby.empty() ? "false" : "true";
            j += "}";
        }
        j += "]";
    }
    j += "}";
    return j;
}

// ---- the status/invite HTTP server (one request per connection, read in the poll loop) ----

std::string LowerAscii(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}
std::string TrimAscii(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}
std::string HeaderValue(const std::string& request, const std::string& lower_name) {
    const size_t header_end = request.find("\r\n\r\n");
    const size_t limit = header_end == std::string::npos ? request.size() : header_end;
    size_t pos = request.find("\r\n");
    while (pos != std::string::npos && pos < limit) {
        const size_t start = pos + 2;
        const size_t end = request.find("\r\n", start);
        if (end == std::string::npos || end > limit) break;
        const std::string line = request.substr(start, end - start);
        const size_t colon = line.find(':');
        if (colon != std::string::npos && LowerAscii(TrimAscii(line.substr(0, colon))) == lower_name)
            return TrimAscii(line.substr(colon + 1));
        pos = end;
    }
    return {};
}
// Presence, not value: an empty Origin is still an Origin header and must be refused.
bool HeaderPresent(const std::string& request, const std::string& lower_name) {
    const size_t header_end = request.find("\r\n\r\n");
    const size_t limit = header_end == std::string::npos ? request.size() : header_end;
    size_t pos = request.find("\r\n");
    while (pos != std::string::npos && pos < limit) {
        const size_t start = pos + 2;
        const size_t end = request.find("\r\n", start);
        if (end == std::string::npos || end > limit) break;
        const std::string line = request.substr(start, end - start);
        const size_t colon = line.find(':');
        if (colon != std::string::npos && LowerAscii(TrimAscii(line.substr(0, colon))) == lower_name)
            return true;
        pos = end;
    }
    return false;
}
// The shutdown request is only accepted for the loopback authority the launcher uses.
bool ShutdownHostAllowed(const std::string& host, int port) {
    const std::string value = LowerAscii(TrimAscii(host));
    const std::string suffix = ":" + std::to_string(port);
    return value == "127.0.0.1" + suffix || value == "localhost" + suffix;
}
std::string PercentDecode(const std::string& in) {
    std::string out;
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size() && std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
            out.push_back(static_cast<char>(std::stoi(in.substr(i + 1, 2), nullptr, 16)));
            i += 2;
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}
// Only characters that can appear in a host name/IPv4 literal/[IPv6] are accepted; this keeps a
// forged Host header out of the exmbo:// link entirely.
// The --public-url authority (host[:port]) used for the exmbo:// link. The request Host header is
// never used: behind a reverse proxy it is attacker-controlled and would redirect the launcher to
// another server. Anything outside a host name/IPv4/[IPv6] and a numeric port is rejected.
std::string PublicAuthority(const std::string& url) {
    std::string s = url;
    if (const size_t scheme = s.find("://"); scheme != std::string::npos) s = s.substr(scheme + 3);
    if (const size_t slash = s.find('/'); slash != std::string::npos) s = s.substr(0, slash);
    if (const size_t at = s.rfind('@'); at != std::string::npos) s = s.substr(at + 1);
    if (s.empty() || s.size() > 253) return {};
    for (const unsigned char ch : s)
        if (!std::isalnum(ch) && ch != '.' && ch != '-' && ch != ':' && ch != '[' && ch != ']' &&
            ch != '_')
            return {};
    // A bracketless value may be host or host:port; a bracketed one may be [v6] or [v6]:port.
    const size_t colon = s.rfind(':');
    if (!s.empty() && s.front() != '[' && colon != std::string::npos &&
        colon + 1 < s.size()) {
        for (size_t i = colon + 1; i < s.size(); ++i)
            if (!std::isdigit(static_cast<unsigned char>(s[i]))) return {};
    }
    return s;
}
bool AuthorityHasPort(const std::string& authority) {
    if (authority.empty()) return false;
    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        return close != std::string::npos && close + 2 < authority.size() &&
               authority[close + 1] == ':' &&
               std::isdigit(static_cast<unsigned char>(authority[close + 2]));
    }
    const size_t colon = authority.rfind(':');
    return colon != std::string::npos && colon + 1 < authority.size() &&
           std::isdigit(static_cast<unsigned char>(authority[colon + 1]));
}

// The exmbo:// deep link shown by /join. It always names the server; empty when no public
// authority is known, so the page never offers a code-only link.
std::string JoinDeepLink(const std::string& code, std::string authority) {
    if (authority.empty()) return {};
    if (!AuthorityHasPort(authority)) authority += ":" + std::to_string(g_port);
    return "exmbo://join/" + code + "?server=" + authority;
}

const char* kJoinCss =
    "body{font:16px system-ui,sans-serif;background:#12151b;color:#e8ecf1;margin:0;"
    "display:flex;min-height:100vh;align-items:center;justify-content:center}"
    "main{max-width:26rem;padding:2rem;text-align:center}"
    "h1{font-size:1.4rem;margin:0 0 .4rem}p{color:#9aa7b5;margin:.6rem 0}"
    ".code{font:600 2rem ui-monospace,monospace;letter-spacing:.15em;background:#1d222b;"
    "border:1px solid #2e3644;border-radius:.6rem;padding:1rem;margin:1.2rem 0;"
    "user-select:all;-webkit-user-select:all}"
    "a,button{display:inline-block;font:inherit;background:#2f7de1;color:#fff;border:0;"
    "border-radius:.5rem;padding:.7rem 1.1rem;text-decoration:none;cursor:pointer}"
    "button{background:#2e3644;margin-left:.5rem}.hint{font-size:.9rem}";

// No server-controlled value is interpolated into this script: the code and link are read from the
// DOM (textContent/href), so the page can use a strict CSP without nonces or hashes.
const char* kJoinJs =
    "(function(){"
    "var code=document.getElementById('code');"
    "var open=document.getElementById('open');"
    "var copy=document.getElementById('copy');"
    "if(copy&&code){copy.addEventListener('click',function(){"
    "var t=code.textContent;"
    "if(navigator.clipboard&&navigator.clipboard.writeText){"
    "navigator.clipboard.writeText(t).then(function(){copy.textContent='Copied';},"
    "function(){copy.textContent='Select the code to copy';});"
    "}else{copy.textContent='Select the code to copy';}});}"
    "if(open){setTimeout(function(){window.location.href=open.href;},700);}"
    "})();";

void HttpSend(platform::Socket fd, int code, const char* reason, const char* type,
              const std::string& body, bool authenticate = false, const char* csp = nullptr) {
    const auto it = g_http.find(fd);
    if (it == g_http.end()) return;
    HttpConn& h = it->second;
    std::string out = "HTTP/1.1 " + std::to_string(code) + " " + reason + "\r\n";
    out += std::string("Content-Type: ") + type + "\r\n";
    out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    out += "Connection: close\r\nCache-Control: no-store\r\n";
    out += "X-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\n";
    if (csp) out += std::string("Content-Security-Policy: ") + csp + "\r\n";
    if (authenticate) out += "WWW-Authenticate: Bearer\r\n";
    out += "\r\n";
    out += body;
    if (h.out.size() + out.size() > kMaxHttpOut) {
        h.out.clear();
        h.close_after_flush = true;
        return;
    }
    h.out += out;
    h.close_after_flush = true;
}
void FlushHttp(platform::Socket fd) {
    auto it = g_http.find(fd);
    if (it == g_http.end()) return;
    HttpConn& h = it->second;
    while (!h.out.empty()) {
        const int n = platform::Send(fd, h.out.data(), h.out.size());
        if (n > 0) {
            h.out.erase(0, static_cast<size_t>(n));
        } else if (n < 0 && platform::WouldBlock(platform::GetSocketError())) {
            return;
        } else {
            platform::Close(fd);
            g_http.erase(it);
            return;
        }
    }
    if (h.close_after_flush) {
        platform::Close(fd);
        g_http.erase(it);
    }
}

std::string JoinPage(const std::string& code, const std::string& target, bool has_server) {
    const std::string shown = HtmlEscape(code);
    const std::string href = HtmlEscape(target);
    std::string body;
    body += "<!doctype html>\n<html lang=\"en\"><head><meta charset=\"utf-8\">";
    body += "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">";
    body += "<title>Join " + shown + " - Robot vs exMBO</title>";
    body += "<link rel=\"stylesheet\" href=\"/join.css\"></head><body><main>";
    body += "<h1>Join a Robot vs exMBO room</h1>";
    body += "<p>Room code</p><div class=\"code\" id=\"code\">" + shown + "</div>";
    body += "<p>";
    if (has_server) {
        body += "<a id=\"open\" href=\"" + href + "\">Open in Robot vs exMBO</a>";
    }
    body += "<button id=\"copy\" type=\"button\">Copy code</button></p>";
    body += "<p class=\"hint\">Don't have it? Paste this code in the launcher's Join field.</p>";
    if (!has_server) {
        body += "<p class=\"hint\">This server has no public address; ask the host for a full "
                "invite link.</p>";
    }
    body += "<script src=\"/join.js\" defer></script>";
    body += "</main></body></html>\n";
    return body;
}

bool BearerOk(const std::string& authorization) {
    if (authorization.size() < 7) return false;
    return LowerAscii(authorization.substr(0, 7)) == "bearer " &&
           ConstantTimeEqual(authorization.substr(7), g_status_token);
}

void HttpRequest(platform::Socket fd, const std::string& request) {
    auto conn = g_http.find(fd);
    if (conn == g_http.end()) return;
    const bool loopback_peer = IsLoopbackAddr(conn->second.peer_ip);
    const size_t line_end = request.find("\r\n");
    if (line_end == std::string::npos) { HttpSend(fd, 400, "Bad Request", "text/plain", "bad request\n"); return; }
    const std::string line = request.substr(0, line_end);
    const size_t first = line.find(' '), last = line.rfind(' ');
    if (first == std::string::npos || last == std::string::npos || last <= first) {
        HttpSend(fd, 400, "Bad Request", "text/plain", "bad request\n");
        return;
    }
    const std::string method = line.substr(0, first);
    const std::string target = line.substr(first + 1, last - first - 1);
    if (method != "GET" && method != "POST") {
        HttpSend(fd, 405, "Method Not Allowed", "text/plain", "GET or POST\n");
        return;
    }

    std::string path = target, query;
    if (const size_t q = target.find('?'); q != std::string::npos) {
        path = target.substr(0, q);
        query = target.substr(q + 1);
    }
    path = PercentDecode(path);
    if ((method == "POST" && path != "/shutdown") || (method == "GET" && path == "/shutdown")) {
        HttpSend(fd, 405, "Method Not Allowed", "text/plain", "method not allowed\n");
        return;
    }

    if (path == "/healthz") {
        HttpSend(fd, 200, "OK", "text/plain", "ok\n");
        return;
    }
    if (path == "/join.css") {
        HttpSend(fd, 200, "OK", "text/css; charset=utf-8", kJoinCss, false, "default-src 'none'");
        return;
    }
    if (path == "/join.js") {
        HttpSend(fd, 200, "OK", "text/javascript; charset=utf-8", kJoinJs, false,
                 "default-src 'none'");
        return;
    }
    if (path == "/shutdown") {
        if (!loopback_peer) {
            HttpSend(fd, 403, "Forbidden", "text/plain", "loopback only\n");
            return;
        }
        // No token means no shutdown channel at all. The launcher always generates one for the
        // bundled server; a headless/manual server keeps /shutdown closed.
        if (g_status_token.empty()) {
            HttpSend(fd, 403, "Forbidden", "text/plain", "shutdown requires a status token\n");
            return;
        }
        if (HeaderPresent(request, "origin")) {
            HttpSend(fd, 403, "Forbidden", "text/plain", "origin not allowed\n");
            return;
        }
        if (!ShutdownHostAllowed(HeaderValue(request, "host"), g_status_port)) {
            HttpSend(fd, 403, "Forbidden", "text/plain", "host not allowed\n");
            return;
        }
        if (!BearerOk(HeaderValue(request, "authorization"))) {
            HttpSend(fd, 401, "Unauthorized", "text/plain", "unauthorized\n", true);
            return;
        }
        HttpSend(fd, 200, "OK", "text/plain", "stopping\n");
        // Flush before setting the stop flag: the main loop exits without another poll pass.
        FlushHttp(fd);
        g_stop.Set();
        return;
    }
    if (path == "/status") {
        if (!g_status_token.empty() && !BearerOk(HeaderValue(request, "authorization"))) {
            HttpSend(fd, 401, "Unauthorized", "text/plain", "unauthorized\n", true);
            return;
        }
        bool wanted = true;
        for (size_t at = 0; at < query.size();) {
            const size_t amp = query.find('&', at);
            const std::string pair = query.substr(at, amp == std::string::npos ? std::string::npos : amp - at);
            if (pair == "detail=0" || pair == "detail=false") wanted = false;
            if (amp == std::string::npos) break;
            at = amp + 1;
        }
        // Detail needs a bearer token, or an explicit --status-trust-loopback for a direct
        // loopback client. A reverse proxy makes every request look like loopback, so without the
        // token it still only gets aggregate counts.
        const bool detail = wanted &&
                            (!g_status_token.empty() || (g_status_trust_loopback && loopback_peer));
        HttpSend(fd, 200, "OK", "application/json", SnapshotJson(detail) + "\n");
        return;
    }
    if (path.rfind("/join/", 0) == 0) {
        const auto code = NormalizeCode(path.substr(6));
        if (!code || code->empty()) {
            // No reflection: the invalid input is not echoed anywhere.
            HttpSend(fd, 400, "Bad Request", "text/plain", "invalid room code (A-Z, 0-9)\n");
            return;
        }
        std::string authority = PublicAuthority(g_public_url);
        if (authority.empty()) {
            // Prefer the configured public URL (it may be a reverse proxy); otherwise use the
            // address already published to peers (--public-ip or UPnP).
    const std::string public_ip = PublicIpForMembers();
            if (!public_ip.empty()) authority = public_ip + ":" + std::to_string(g_port);
        }
        const std::string link = JoinDeepLink(*code, authority);
        const bool has_server = !link.empty();
        HttpSend(fd, 200, "OK", "text/html; charset=utf-8", JoinPage(*code, link, has_server), false,
                 "default-src 'none'; style-src 'self'; script-src 'self'; img-src 'none'; "
                 "base-uri 'none'; form-action 'none'; frame-ancestors 'none'");
        return;
    }
    HttpSend(fd, 404, "Not Found", "text/plain", "not found\n");
}

static_assert(
    std::is_same_v<decltype(&HttpSend),
                   void (*)(platform::Socket, int, const char*, const char*, const std::string&,
                            bool, const char*)>,
    "HttpSend must take platform::Socket, never int (Win64 SOCKET is pointer-sized)");
static_assert(std::is_same_v<decltype(&HttpRequest),
                             void (*)(platform::Socket, const std::string&)>,
              "HttpRequest must take platform::Socket, never int");

void HttpAccept(platform::Socket listener) {
    sockaddr_in peer{};
    std::string error;
    const platform::Socket fd = platform::Accept(listener, &peer, &error);
    if (!platform::IsValid(fd)) return;
    if (g_http.size() >= kMaxHttpConnections) { platform::Close(fd); return; }
    if (!platform::SetNonBlocking(fd, &error)) {
        platform::Close(fd);
        return;
    }
    (void)platform::SetNoDelay(fd, &error);
    HttpConn h;
    h.peer_ip = platform::IPv4ToString(peer.sin_addr);
    h.deadline = NowUsec() + kHttpTimeoutUsec;
    g_http[fd] = std::move(h);
}
void HttpRead(platform::Socket fd) {
    auto it = g_http.find(fd);
    if (it == g_http.end()) return;
    char buf[2048];
    const int n = platform::Recv(fd, buf, sizeof(buf));
    if (n < 0 && platform::WouldBlock(platform::GetSocketError())) return;
    if (n <= 0) { platform::Close(fd); g_http.erase(it); return; }
    it->second.in.append(buf, static_cast<size_t>(n));
    if (it->second.in.size() > kMaxHttpRequest) {
        it->second.in.clear();
        HttpSend(fd, 431, "Request Header Fields Too Large", "text/plain", "request too large\n");
        return;
    }
    if (it->second.in.find("\r\n\r\n") == std::string::npos) return;
    const std::string request = it->second.in;
    it->second.in.clear();
    HttpRequest(fd, request);
}

// ---- LAN discovery ----

std::vector<platform::InterfaceBroadcast> Interfaces() {
    return platform::Interfaces();
}
std::string DiscoveryLine(const std::string& addr, const std::string& room_code = {}) {
    size_t players = 0;
    for (const auto& [fd, c] : g_clients) if (c.authed) ++players;
    std::string j = "GVNET1 {";
    j += "\"name\":" + JsonQuote(g_name);
    j += ",\"addr\":" + JsonQuote(addr);
    j += ",\"tcp\":" + std::to_string(g_port);
    j += ",\"udp\":" + std::to_string(static_cast<uint32_t>(g_port) + 1);
    j += ",\"players\":" + std::to_string(players);
    j += ",\"rooms\":" + std::to_string(g_rooms.size());
    j += ",\"protocol\":1";
    j += ",\"password\":";
    j += g_password.empty() ? "false" : "true";
    // Optional LAN shortcut: only a unicast reply to a LOCAL classifier hit, only when the
    // launcher-style codes file had exactly one code, and never in all-peers/container mode.
    if (!room_code.empty()) j += ",\"room_code\":" + JsonQuote(room_code);
    j += "}";
    return j;
}
void SendDiscovery(platform::Socket sock, const std::string& line, const in_addr& to) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(g_discovery_port);
    a.sin_addr = to;
    platform::SendTo(sock, line.data(), line.size(), a);
}
void Announce(platform::Socket sock) {
    if (!platform::IsValid(sock)) return;
    const auto interfaces = Interfaces();
    if (interfaces.empty()) {
        const std::string ip = g_bind_addr == "0.0.0.0" ? "127.0.0.1" : g_bind_addr;
        const std::string line = DiscoveryLine(ip);
        in_addr loop{};
        loop.s_addr = htonl(0x7fffffffu); // 127.255.255.255
        SendDiscovery(sock, line, loop);
        in_addr all{};
        all.s_addr = INADDR_BROADCAST;
        SendDiscovery(sock, line, all);
        return;
    }
    for (const auto& i : interfaces) {
        const std::string line = DiscoveryLine(i.ip);
        SendDiscovery(sock, line, i.broadcast);
        in_addr all{};
        all.s_addr = INADDR_BROADCAST;
        SendDiscovery(sock, line, all);
    }
}
std::string LocalAddrFor(const sockaddr_in& peer) {
    const std::string local = platform::LocalAddressFor(peer);
    if (!local.empty()) return local;
    return g_bind_addr == "0.0.0.0" ? "127.0.0.1" : g_bind_addr;
}
// Only direct LAN/VPN clients may ask; a spoofed-source query from the internet must not turn the
// discovery port into an amplification source. 127/8, 10/8, 172.16/12, 192.168/16, 169.254/16 and
// 100.64/10 (Tailscale and similar CGNAT) are accepted.
bool DiscoverySourceAllowed(const in_addr& addr) {
    const uint32_t host = ntohl(addr.s_addr);
    return (host >> 24) == 127 || (host >> 24) == 10 || (host >> 20) == 0xAC1 ||
           (host >> 16) == 0xC0A8 || (host >> 16) == 0xA9FE ||
           (host & 0xFFC00000u) == 0x64400000u;
}

// A discovery reply always goes back to `from`. Never answer a source that is not a unicast
// host: a spoofed subnet-broadcast source would otherwise make the reply (including the room
// code) a LAN broadcast, and 0.0.0.0/multicast/port 0 are not real reply destinations. The
// interface list is injected so the predicate is deterministic in tests.
bool DiscoverySourceIsUnicast(const sockaddr_in& from,
                              const std::vector<platform::InterfaceBroadcast>& interfaces) {
    if (from.sin_port == 0) return false;
    const uint32_t host = ntohl(from.sin_addr.s_addr);
    if (host == 0u || host == 0xFFFFFFFFu) return false;     // 0.0.0.0, limited broadcast
    if ((host & 0xF0000000u) == 0xE0000000u) return false;   // 224/4 multicast
    if (host == 0x7F000000u || host == 0x7FFFFFFFu) return false; // 127/8 network + broadcast
    for (const auto& iface : interfaces) {
        // /31 (RFC 3021) and /32 have no network or broadcast addresses; Windows still computes
        // a broadcast for them, so skip the whole rule before comparing it. Both /31 hosts are
        // valid reply destinations.
        if (iface.prefix == 0 || iface.prefix > 30) continue;
        const uint32_t mask = 0xFFFFFFFFu << (32 - iface.prefix);
        in_addr local{};
        if (!platform::ParseIPv4(iface.ip, &local) || local.s_addr == 0) continue;
        // Interfaces() reports the address itself when it has no distinct broadcast; only a
        // real broadcast address is rejected here.
        if (iface.broadcast.s_addr != 0 && iface.broadcast.s_addr != local.s_addr &&
            host == ntohl(iface.broadcast.s_addr)) {
            return false;
        }
        const uint32_t net = ntohl(local.s_addr) & mask;
        if (host == net || host == (net | ~mask)) return false;
    }
    return true;
}

bool DiscoverySourceIsUnicast(const sockaddr_in& from) {
    return DiscoverySourceIsUnicast(from, platform::Interfaces());
}

void HandleDiscovery(platform::Socket sock) {
    char buf[512];
    sockaddr_in from{};
    const int n = platform::RecvFrom(sock, buf, sizeof(buf), &from);
    if (n <= 0) return;
    std::string query(buf, static_cast<size_t>(n));
    while (!query.empty() && (query.back() == '\r' || query.back() == '\n' || query.back() == ' ' ||
                              query.back() == '\t'))
        query.pop_back();
    if (query != "GVNET1 ?" && query != "GVNET1?") return;
    if (!DiscoverySourceAllowed(from.sin_addr)) return;
    const uint64_t now = NowUsec();
    if (g_discovery_last_reply.size() > 4096) g_discovery_last_reply.clear();
    const auto seen = g_discovery_last_reply.find(from.sin_addr.s_addr);
    if (seen != g_discovery_last_reply.end() && now < seen->second + kDiscoveryPerSourceUsec) return;
    if (now > g_discovery_window_start + 1'000'000) {
        g_discovery_window_start = now;
        g_discovery_window_count = 0;
    }
    if (g_discovery_window_count >= kMaxDiscoveryRepliesPerSecond) return;
    ++g_discovery_window_count;
    g_discovery_last_reply[from.sin_addr.s_addr] = now;
    // Never build or send a reply to a non-unicast source. Discovery answers a unicast host
    // only: a spoofed subnet-broadcast source would turn the reply into a LAN broadcast, and
    // 0.0.0.0, multicast and port 0 are not reply destinations. The reply socket also has no
    // SO_BROADCAST (only g_announce_fd does), so the kernel is a second line of defence.
    if (!DiscoverySourceIsUnicast(from)) return;
    // The code is only for a source the accept path would call LOCAL. A spoofed UDP source is
    // sent the reply at that spoofed address, not to the sender; the reply always goes to the
    // packet source (`from`).
    const std::string source_ip = platform::IPv4ToString(from.sin_addr);
    const bool local_source =
        !(g_all_peers_internet || g_container_source_guard) &&
        g_source_classifier.Classify(source_ip, now) == SourceClass::Local;
    const std::string room_code =
        (local_source && g_room_codes_file_count == 1) ? g_room_codes_file_code : std::string{};
    const std::string line = DiscoveryLine(LocalAddrFor(from), room_code);
    platform::SendTo(sock, line.data(), line.size(), from);
}

// ---- status file ----

void WriteStatusFile() {
    if (g_status_file.empty()) return;
    static bool warned = false;
    const std::string body = SnapshotJson(true) + "\n";
    std::string error;
    if (!platform::AtomicWriteFile0600(g_status_file, body, &error)) {
        if (!warned) {
            std::fprintf(stderr, "gvnet: cannot write the status file %s: %s\n", g_status_file.c_str(),
                         error.c_str());
            warned = true;
        }
    }
}

} // namespace

namespace {

const char* kUsage =
    "usage: %s [--port 31333] [--bind 127.0.0.1] [--name NAME] [--verbose]\n"
    "          [--status-port 31336|0] [--status-bind 127.0.0.1]\n"
    "          [--status-token TOKEN | --status-token-file PATH]\n"
    "          [--status-trust-loopback] [--status-file PATH]\n"
    "          [--announce] [--discovery-port 31337]\n"
    "          [--password PW | --password-file PATH] [--public-url URL]\n"
    "          [--max-clients 256] [--max-clients-per-ip 8] [--idle-timeout 1800]\n"
    "          [--max-unauth 32] [--max-unauth-per-ip 2] [--login-timeout 10]\n"
    "          [--conn-rate 60] [--conn-burst 20] [--cmd-rate 600] [--cmd-burst 1200]\n"
    "          [--all-peers-internet] [--stun-any-source] [--public-ip A.B.C.D] [--no-upnp]\n"
    "          [--room-code CODE]... [--room-codes-file PATH]\n"
    "          [--generate-room-code [--room-code-out PATH]]\n"
    "\n"
    "  --port PORT          game TCP port (UDP is PORT + 1), default 31333\n"
    "  --bind ADDR          game TCP/UDP bind address, default 127.0.0.1 (0.0.0.0 for a LAN host)\n"
    "  --name NAME          name shown by LAN discovery and /status, default 'Robot vs exMBO host'\n"
    "  --status-port PORT   HTTP /status, /healthz, /join and /healthz port, 0 = off (default 31336)\n"
    "  --status-bind ADDR   HTTP bind address, default 127.0.0.1\n"
    "  --status-token T     require 'Authorization: Bearer T' for /status detail\n"
    "  --status-token-file P  read that bearer token from the first line of P\n"
    "  --status-trust-loopback  allow full /status detail to direct loopback clients without a\n"
    "                       token (a reverse proxy also looks like loopback: do not use behind one)\n"
    "  --status-file PATH   atomically rewrite a JSON snapshot there every two seconds (mode 0600)\n"
    "  --announce           announce on the LAN (UDP broadcast + query replies); off by default and\n"
    "                       meant for trusted LANs only\n"
    "  --discovery-port P   LAN discovery UDP port, default 31337\n"
    "  --password PW        require this as the game's sign-in password (default: open server)\n"
    "  --password-file P    read the sign-in password from the first line of P\n"
    "  --public-url URL     authority (host[:port]) used for the /join deep link; never the Host\n"
    "                       header. Without it the link has no server= and the page says to ask.\n"
    "  --public-ip ADDR     this host's public unicast IPv4, shown to internet peers in place of\n"
    "                       a LAN member's private address (the port is kept). Private, CGNAT,\n"
    "                       loopback, link-local, multicast and TEST-NET addresses are refused.\n"
    "                       UPnP is used when this is omitted and the mapper is enabled.\n"
    "  --max-clients N      maximum game connections (default 256)\n"
    "  --max-clients-per-ip N  maximum game connections from one address (default 8)\n"
    "  --idle-timeout SEC   drop signed-in clients idle that long, 0 = never (default 1800; an\n"
    "                       unauthenticated connection is always dropped after --login-timeout). A\n"
    "                       valid UDP matching ping counts as activity.\n"
    "  --max-unauth N       cap on concurrent unauthenticated connections (default 32)\n"
    "  --max-unauth-per-ip N  cap on unauthenticated connections from one source (IPv6 /64),\n"
    "                       default 2, so a few addresses cannot fill the global cap\n"
    "  --all-peers-internet  treat every peer as INTERNET (room code required). This also\n"
    "                       disables the LAN-member public-address rewrite, so internet players\n"
    "                       may not reach LAN members. Use behind -p, a TCP proxy,\n"
    "                       socat/stunnel, SSH -R or any source-NAT; a detected container always\n"
    "                       behaves this way (containers are codes-only)\n"
    "  --room-code CODE     register a strong 12- or 16-char base32 code at startup (repeatable). The\n"
    "                       code is never logged, but it is visible in ps; prefer --room-codes-file\n"
    "  --room-codes-file P  register every code in P (one per line, # comments allowed). Must be a\n"
    "                       regular file owned by this uid with mode 0600 (group/other bits or a\n"
    "                       symlink/FIFO are refused)\n"
    "  --generate-room-code create one fresh 57-bit code, write it to --room-code-out (default:\n"
    "                       <data-dir>/gvnet/room-code), and register it. The code is not printed;\n"
    "                       the path is, and the file is new (O_EXCL) and mode 0600\n"
    "  --room-code-out P    path for --generate-room-code (must not already exist)\n"
    "  --login-timeout SEC  time from accept to sign in (default 10); the timer is not reset by\n"
    "                       partial frames\n"
    "  --conn-rate N        sustained new connections per minute from one address (default 60)\n"
    "  --conn-burst N       burst of new connections from one address (default 20)\n"
    "  --cmd-rate N         sustained commands per second on one connection (default 600)\n"
    "  --cmd-burst N        command burst on one connection (default 1200)\n"
    "  --upnp / --no-upnp   open the matching TCP port, UDP port+1 and UDP 3658 on the router while\n"
    "                       hosting; on by default when bound to a non-loopback address\n"
    "  --stun-any-source    accept the first UDP endpoint of a signed-in npid even when its source\n"
    "                       IP differs from the TCP peer (dual-stack/CGNAT/multi-homed). Later\n"
    "                       changes from another source wait for the 120 s TTL. Off by default:\n"
    "                       strict binding prevents endpoint hijacking. GVNET_STUN_ANY_SOURCE=1\n"
    "                       is the environment form.\n"
    "  --verbose            log every request\n"
    "\n"
    "Secrets can also come from GVNET_PASSWORD and GVNET_STATUS_TOKEN (or the *-file options), so\n"
    "they do not appear in argv/ps. An explicit option wins over the environment.\n"
    "\n"
    "Room codes: the game's sign-in token is a room code (A-Z and 0-9; case-insensitive, dashes and\n"
    "spaces ignored). It admits an INTERNET client and nothing else: one server has ONE room list,\n"
    "so rooms, signaling, user info and friends are server-wide whatever code was used. Empty = no\n"
    "code (LOCAL only). INTERNET peers must present a strong (12 or 16 base32 character) code\n"
    "registered by a LOCAL host signing in with it or at startup (--room-code/--room-codes-file/\n"
    "--generate-room-code); otherwise the connection is refused and closed. A detected container\n"
    "treats every peer as INTERNET; run the server natively for LAN play.\n";

uint16_t ParsePort(const char* text) {
    errno = 0;
    const long v = std::strtol(text, nullptr, 10);
    if (errno || v < 0 || v > 65535) return 0xffff;
    return static_cast<uint16_t>(v);
}
bool ParseSize(const char* text, size_t* out) {
    errno = 0;
    const unsigned long long v = std::strtoull(text, nullptr, 10);
    if (errno || v > 4096) return false;
    *out = static_cast<size_t>(v);
    return true;
}
bool ParseU32(const char* text, uint32_t* out) {
    errno = 0;
    const unsigned long v = std::strtoul(text, nullptr, 10);
    if (errno || v > 86400ul * 7) return false;
    *out = static_cast<uint32_t>(v);
    return true;
}
void ReadSecretFile(const std::string& path, std::string& out, const char* what) {
    if (path.empty()) return;
    std::string value;
    std::string error;
    // A password/status token is a secret, so it gets the same owner-only rule as the room-codes
    // file: regular, not a reparse point, this user, 0600 (POSIX) or the owner-only DACL
    // (Windows). ReadTextFile alone would accept a world-readable file.
    if (!platform::ReadRoomCodesFile(path, &value, &error)) {
        std::fprintf(stderr, "gvnet: cannot read %s file %s: %s\n", what, path.c_str(),
                     error.c_str());
        std::exit(2);
    }
    if (value.size() > 4096) {
        std::fprintf(stderr, "gvnet: %s file %s is too large (limit 4096 bytes)\n", what,
                     path.c_str());
        std::exit(2);
    }
    if (value.empty()) {
        std::fprintf(stderr, "gvnet: %s file %s is empty\n", what, path.c_str());
        std::exit(2);
    }
    if (const size_t nl = value.find_first_of("\r\n"); nl != std::string::npos)
        value.resize(nl);
    out = value;
}


// ---- start-up, event loop and shutdown ----
//
// main() below is only a driver: parse the command line, resolve the configuration, bind the
// sockets, run the poll loop, close everything. Each step is the code the driver used to
// inline; the state it shares lives in the g_* globals above.

// Rebinds argv from the native UTF-16 command line on Windows (the ANSI entry point can
// misread non-ASCII --status-file/--password-file paths) and parses the options into the
// configuration globals. Returns the exit code when start-up must stop, or nullopt to go on.
std::optional<int> ParseArguments(int argc, char** argv, std::string& password_file,
                                  std::string& status_token_file) {
#ifdef _WIN32
    // The ANSI main() entry point can misread non-ASCII --status-file,
    // --password-file and --status-token-file paths. Rebuild argv from the
    // native UTF-16 command line; fall back to the ANSI argv if that fails.
    std::vector<std::string> utf8_args = platform::CommandLineUtf8();
    std::vector<char*> utf8_argv;
    if (!utf8_args.empty()) {
        utf8_argv.reserve(utf8_args.size());
        for (std::string& arg : utf8_args) utf8_argv.push_back(arg.data());
        argc = static_cast<int>(utf8_argv.size());
        argv = utf8_argv.data();
    }
#endif
    g_name = kDefaultServerName;
    g_started_unix = static_cast<uint32_t>(std::time(nullptr));
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        const auto value = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "gvnet: %s needs a value\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        if (!std::strcmp(arg, "--port")) g_port = ParsePort(value("--port"));
        else if (!std::strcmp(arg, "--bind")) g_bind_addr = value("--bind");
        else if (!std::strcmp(arg, "--name")) g_name = value("--name");
        else if (!std::strcmp(arg, "--status-port")) g_status_port = ParsePort(value("--status-port"));
        else if (!std::strcmp(arg, "--status-bind")) g_status_bind = value("--status-bind");
        else if (!std::strcmp(arg, "--status-token")) g_status_token = value("--status-token");
        else if (!std::strcmp(arg, "--status-token-file")) status_token_file = value("--status-token-file");
        else if (!std::strcmp(arg, "--status-trust-loopback")) g_status_trust_loopback = true;
        else if (!std::strcmp(arg, "--status-file")) g_status_file = value("--status-file");
        else if (!std::strcmp(arg, "--announce")) g_announce = true;
        else if (!std::strcmp(arg, "--discovery-port")) g_discovery_port = ParsePort(value("--discovery-port"));
        else if (!std::strcmp(arg, "--password")) g_password = value("--password");
        else if (!std::strcmp(arg, "--password-file")) password_file = value("--password-file");
        else if (!std::strcmp(arg, "--public-url")) g_public_url = value("--public-url");
        else if (!std::strcmp(arg, "--public-ip")) {
            g_public_ip = value("--public-ip");
            if (!PublicAddr::PublicUnicastIPv4(g_public_ip, kAllowDocumentationAddresses)) {
                std::fprintf(stderr,
                             "gvnet: --public-ip must be a public unicast IPv4 address\n");
                return 2;
            }
        }
        else if (!std::strcmp(arg, "--stun-any-source")) g_stun_any_source = true;
        else if (!std::strcmp(arg, "--upnp")) g_upnp = true;
        else if (!std::strcmp(arg, "--no-upnp")) g_upnp = false;
        else if (!std::strcmp(arg, "--max-clients")) {
            if (!ParseSize(value("--max-clients"), &g_max_clients) || !g_max_clients) {
                std::fprintf(stderr, "gvnet: bad --max-clients\n");
                return 2;
            }
        } else if (!std::strcmp(arg, "--max-clients-per-ip")) {
            if (!ParseSize(value("--max-clients-per-ip"), &g_max_clients_per_ip) ||
                !g_max_clients_per_ip) {
                std::fprintf(stderr, "gvnet: bad --max-clients-per-ip\n");
                return 2;
            }
        } else if (!std::strcmp(arg, "--max-unauth")) {
            if (!ParseSize(value("--max-unauth"), &g_max_unauth_clients) || !g_max_unauth_clients) {
                std::fprintf(stderr, "gvnet: bad --max-unauth\n");
                return 2;
            }
        } else if (!std::strcmp(arg, "--max-unauth-per-ip")) {
            if (!ParseSize(value("--max-unauth-per-ip"), &g_max_unauth_per_source) ||
                !g_max_unauth_per_source) {
                std::fprintf(stderr, "gvnet: bad --max-unauth-per-ip\n");
                return 2;
            }
        } else if (!std::strcmp(arg, "--all-peers-internet")) {
            g_all_peers_internet = true;
        } else if (!std::strcmp(arg, "--room-code")) {
            g_startup_codes.push_back(value("--room-code"));
        } else if (!std::strcmp(arg, "--room-codes-file")) {
            g_room_codes_file = value("--room-codes-file");
        } else if (!std::strcmp(arg, "--generate-room-code")) {
            g_generate_room_code = true;
        } else if (!std::strcmp(arg, "--room-code-out")) {
            g_room_code_out = value("--room-code-out");
        } else if (!std::strcmp(arg, "--login-timeout")) {
            if (!ParseU32(value("--login-timeout"), &g_login_timeout_sec) ||
                !g_login_timeout_sec) {
                std::fprintf(stderr, "gvnet: bad --login-timeout\n");
                return 2;
            }
        } else if (!std::strcmp(arg, "--conn-rate")) {
            if (!ParseU32(value("--conn-rate"), &g_conn_rate_per_min) || !g_conn_rate_per_min) {
                std::fprintf(stderr, "gvnet: bad --conn-rate\n");
                return 2;
            }
        } else if (!std::strcmp(arg, "--conn-burst")) {
            if (!ParseU32(value("--conn-burst"), &g_conn_burst) || !g_conn_burst) {
                std::fprintf(stderr, "gvnet: bad --conn-burst\n");
                return 2;
            }
        } else if (!std::strcmp(arg, "--cmd-rate")) {
            if (!ParseU32(value("--cmd-rate"), &g_cmd_rate_per_sec) || !g_cmd_rate_per_sec) {
                std::fprintf(stderr, "gvnet: bad --cmd-rate\n");
                return 2;
            }
        } else if (!std::strcmp(arg, "--cmd-burst")) {
            if (!ParseU32(value("--cmd-burst"), &g_cmd_burst) || !g_cmd_burst) {
                std::fprintf(stderr, "gvnet: bad --cmd-burst\n");
                return 2;
            }
        } else if (!std::strcmp(arg, "--idle-timeout")) {
            if (!ParseU32(value("--idle-timeout"), &g_idle_timeout_sec)) {
                std::fprintf(stderr, "gvnet: bad --idle-timeout\n");
                return 2;
            }
        } else if (!std::strcmp(arg, "--verbose")) g_verbose = true;
        else if (!std::strcmp(arg, "--help") || !std::strcmp(arg, "-h")) {
            std::printf(kUsage, argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, kUsage, argv[0]);
            return 2;
        }
        if (g_port == 0xffff || g_status_port == 0xffff || g_discovery_port == 0xffff) {
            std::fprintf(stderr, "gvnet: bad port number\n");
            return 2;
        }
    }
    return std::nullopt;
}

// Secrets (option > file > environment), the safe defaults, the container/internet notices and
// the room-code registration. Returns 0 to continue, or the exit code when start-up must stop.
int ResolveConfiguration(const std::string& password_file, const std::string& status_token_file) {
    // Secrets: explicit option > file > environment. The launcher should use the environment (or
    // a 0600 file) so they never appear in argv/ps or the systemd command line.
    if (g_password.empty() && !password_file.empty()) ReadSecretFile(password_file, g_password, "password");
    if (g_status_token.empty() && !status_token_file.empty())
        ReadSecretFile(status_token_file, g_status_token, "status token");
    if (g_password.empty()) {
        if (const char* env = std::getenv("GVNET_PASSWORD"); env && *env) g_password = env;
    }
    if (g_status_token.empty()) {
        if (const char* env = std::getenv("GVNET_STATUS_TOKEN"); env && *env) g_status_token = env;
    }
    if (const char* env = std::getenv("GVNET_STUN_ANY_SOURCE"); env && *env && std::strcmp(env, "0"))
        g_stun_any_source = true;
    // The rename rule: either spelling set to 0 always wins, whatever the toggle or safe default.
    for (const char* name : {"EXMBO_UPNP", "SANCTUARY_UPNP"}) {
        const char* env = std::getenv(name);
        if (env != nullptr && TrimAscii(env) == "0") g_upnp = false;
    }
    if (g_name.empty()) g_name = kDefaultServerName;
    if (g_bind_addr == "localhost") g_bind_addr = "127.0.0.1";
    if (g_status_bind == "localhost") g_status_bind = "127.0.0.1";

    // --public-ip is authoritative. Otherwise the UPnP mapper publishes the IGD's external
    // address after the sockets are bound; member/signaling serialization reads it from there.
    if (!g_public_ip.empty()) {
        // The address is user-supplied but still sensitive in a shared log; /status and the
        // invite link carry it, the log only records that it was set.
        LOG("public IP for internet peers is set");
    }

    // A detected container always treats every peer as INTERNET: a published port, pasta,
    // slirp, bridge NAT or a proxy rewrites the source address, and no heuristic can prove
    // otherwise. Containers are codes-only; LAN players run the server natively.
    const bool in_container = platform::InContainer();
    if (g_all_peers_internet) {
        LOG("all peers are treated as INTERNET; a registered room code is required");
        std::fprintf(stderr, "gvnet: warning: %s\n", AllPeersInternetWarning());
    } else if (in_container) {
        g_container_source_guard = true;
        std::fprintf(stderr,
                     "gvnet: notice: running in a container; every peer is treated as INTERNET "
                     "and a registered room code is required. Containers are codes-only; run the "
                     "server natively for LAN play.\n");
    }
    // A host-side forwarder cannot be detected from the peer address, and SSH -R/stunnel/socat
    // normally target loopback, so this notice is printed for every bind (except the explicit
    // internet-only mode).
    if (!g_all_peers_internet) {
        std::fprintf(stderr,
                     "gvnet: notice: binding to %s. A local reverse proxy, socat, stunnel, "
                     "SSH -R, WSL portproxy or source-NAT makes remote peers look LOCAL; use "
                     "--all-peers-internet when anything forwards to this port.\n",
                     g_bind_addr.c_str());
    }

    if (!InitializeCodeKey()) {
        std::fprintf(stderr, "gvnet: cannot initialise the room-code hash key from the OS CSPRNG\n");
        platform::Cleanup();
        return 1;
    }

    // Startup code registration for guarded containers and other no-LOCAL-client deployments.
    // Only fingerprints are stored; supplied codes are never logged. --generate-room-code writes
    // its one fresh code to a new 0600 file (O_EXCL|O_NOFOLLOW) and prints only the path.
    const auto add_startup_code = [](const std::string& raw, bool generated) -> bool {
        const auto canonical = NormalizeCode(raw);
        if (!canonical || !IsStrongCode(*canonical)) {
            if (!generated) {
                std::fprintf(stderr,
                             "gvnet: invalid room code (need 12 Crockford or 16 A-Z2-7 characters; "
                             "dashes and spaces are ignored)\n");
            }
            return false;
        }
        return RegisterCode(*canonical, NowUsec());
    };
    if (!g_startup_codes.empty()) {
        std::fprintf(stderr,
                     "gvnet: note: --room-code is visible in ps; prefer --room-codes-file or "
                     "--generate-room-code\n");
        for (const std::string& raw : g_startup_codes) {
            if (!add_startup_code(raw, false)) {
                platform::Cleanup();
                return 2;
            }
        }
        for (std::string& code : g_startup_codes) {
            std::fill(code.begin(), code.end(), '\0');
            code.clear();
        }
        std::vector<std::string>().swap(g_startup_codes);
    }
    if (g_generate_room_code) {
        std::string code = GenerateRoomCode();
        if (code.empty() || !add_startup_code(code, true)) {
            std::fprintf(stderr, "gvnet: cannot generate and register a room code\n");
            platform::Cleanup();
            return 1;
        }
        std::string path = g_room_code_out;
        if (path.empty()) {
            std::string data_dir;
            if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg) {
                data_dir = std::string(xdg) + "/gvnet";
#ifdef _WIN32
            } else if (const char* local = std::getenv("LOCALAPPDATA"); local && *local) {
                data_dir = std::string(local) + "/gvnet";
#endif
            } else if (const char* home = std::getenv("HOME"); home && *home) {
                data_dir = std::string(home) + "/.local/share/gvnet";
            } else {
                data_dir = "gvnet-data";
            }
            path = data_dir + "/room-code";
        }
        std::string write_error;
        if (!platform::WriteNewSecretFile(path, code + "\n", &write_error)) {
            std::fprintf(stderr, "gvnet: cannot write generated room code: %s\n",
                         write_error.c_str());
            std::fill(code.begin(), code.end(), '\0');
            platform::Cleanup();
            return 2;
        }
        std::printf("gvnet: generated room code written to %s (mode 0600); read it from there and "
                    "keep it secret\n",
                    path.c_str());
        std::fflush(stdout);
        std::fill(code.begin(), code.end(), '\0');
    }
    if (!g_room_codes_file.empty()) {
        std::string text;
        std::string error;
        if (!platform::ReadRoomCodesFile(g_room_codes_file, &text, &error)) {
            std::fprintf(stderr, "gvnet: refusing room-codes file %s: %s\n",
                         g_room_codes_file.c_str(), error.c_str());
            platform::Cleanup();
            return 2;
        }
        size_t start = 0;
        // Exactly one distinct valid code may be advertised; repeated lines for the same code
        // are still one lobby, two different codes are ambiguous and suppress the field.
        std::optional<std::string> only_code;
        bool ambiguous_code = false;
        while (start <= text.size()) {
            const size_t end = text.find('\n', start);
            std::string line = text.substr(start, end == std::string::npos ? std::string::npos
                                                                           : end - start);
            const auto first = line.find_first_not_of(" \t\r");
            const auto last = line.find_last_not_of(" \t\r");
            line = first == std::string::npos ? std::string{} : line.substr(first, last - first + 1);
            if (!line.empty() && line[0] != '#') {
                if (!add_startup_code(line, false)) {
                    platform::Cleanup();
                    return 2;
                }
                const std::string canonical = *NormalizeCode(line); // validated above
                if (!only_code) only_code = canonical;
                else if (*only_code != canonical) ambiguous_code = true;
            }
            if (end == std::string::npos) break;
            start = end + 1;
        }
        std::fill(text.begin(), text.end(), '\0');
        if (only_code && !ambiguous_code) {
            g_room_codes_file_count = 1;
            g_room_codes_file_code = *only_code;
        } else {
            g_room_codes_file_count = 0;
            g_room_codes_file_code.clear();
        }
    }
    return 0;
}

// Binds the matching TCP port and its UDP port + 1, then starts the UPnP mapper for a bind that
// can be reached from the internet. Returns 0, or the exit code after shutting platform down.
int OpenServerSockets(platform::Socket* listener_out, platform::Socket* udp_out) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(g_port);
    if (!platform::ParseIPv4(g_bind_addr, &addr.sin_addr)) {
        std::fprintf(stderr, "gvnet: bad bind address '%s'\n", g_bind_addr.c_str());
        platform::Cleanup();
        return 2;
    }
    const platform::Socket listener = platform::CreateTcp();
    std::string error;
    if (!platform::IsValid(listener) || !platform::SetReuseAddress(listener, &error) ||
        !platform::SetNonBlocking(listener, &error) || !platform::Bind(listener, addr, &error) ||
        !platform::Listen(listener, 64, &error)) {
        std::fprintf(stderr, "gvnet: TCP: %s\n", error.c_str());
        platform::Close(listener);
        platform::Cleanup();
        return 1;
    }
    const platform::Socket udp = platform::CreateUdp();
    addr.sin_port = htons(static_cast<uint16_t>(g_port + 1));
    if (!platform::IsValid(udp) || !platform::Bind(udp, addr, &error) ||
        !platform::SetNonBlocking(udp, &error)) {
        std::fprintf(stderr, "gvnet: UDP: %s\n", error.c_str());
        platform::Close(udp);
        platform::Close(listener);
        platform::Cleanup();
        return 1;
    }
    LOG("listening on %s, TCP %u and UDP %u", g_bind_addr.c_str(), g_port,
        static_cast<uint32_t>(g_port) + 1);
    // Map only a host that can be reached from the internet. Local play binds loopback and maps
    // nothing; the mapper is a background thread so discovery never delays the server.
    if (g_upnp && !IsLoopbackAddr(g_bind_addr)) {
        UpnpMap::Start(g_port, static_cast<int>(g_port) + 1, 3658);
    } else if (g_upnp) {
        LOG("upnp: skipped for the loopback bind");
    }
    if (!g_name.empty()) LOG("name: %s", g_name.c_str());
    if (!g_password.empty()) LOG("a server password is required to sign in");

    *listener_out = listener;
    *udp_out = udp;
    return 0;
}

// The optional read-only HTTP status endpoint: losing it must never stop online play, so only an
// unusable --status-bind is fatal. Returns 0, or the exit code for that case.
int OpenStatusEndpoint() {
    if (g_status_port) {
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(g_status_port);
        if (!platform::ParseIPv4(g_status_bind, &sa.sin_addr)) {
            std::fprintf(stderr, "gvnet: bad status bind address '%s'\n", g_status_bind.c_str());
            platform::Cleanup();
            return 2;
        }
        g_status_listener = platform::CreateTcp();
        std::string status_error;
        bool status_ok = platform::IsValid(g_status_listener);
        if (status_ok) status_ok = platform::SetReuseAddress(g_status_listener, &status_error);
        if (status_ok) status_ok = platform::SetNonBlocking(g_status_listener, &status_error);
        if (status_ok) status_ok = platform::Bind(g_status_listener, sa, &status_error);
        if (status_ok) status_ok = platform::Listen(g_status_listener, 16, &status_error);
        if (!status_ok) {
            // Optional service: losing the status port must not stop online play.
            platform::Close(g_status_listener);
            g_status_listener = platform::kInvalidSocket;
            if (status_error.empty()) status_error = "cannot create a socket";
            std::fprintf(stderr, "gvnet: status disabled (cannot listen on %s:%u: %s)\n",
                         g_status_bind.c_str(), g_status_port, status_error.c_str());
        } else {
            LOG("status on http://%s:%u (%s)", g_status_bind.c_str(), g_status_port,
                g_status_token.empty()
                    ? (g_status_trust_loopback ? "no token, loopback detail" : "no token, aggregates")
                    : "bearer token");
        }
    }

    return 0;
}

// The optional LAN discovery sockets: a unicast reply socket and a separate broadcast socket.
// A failure disables that part of discovery and is reported, never fatal.
void OpenDiscoverySockets() {
    if (g_announce) {
        g_discovery_fd = platform::CreateUdp();
        std::string discovery_error;
        bool discovery_ok = platform::IsValid(g_discovery_fd);
        if (discovery_ok) discovery_ok = platform::SetReuseAddress(g_discovery_fd, &discovery_error);
        if (discovery_ok) (void)platform::SetReusePort(g_discovery_fd, nullptr);
        if (discovery_ok) discovery_ok = platform::SetNonBlocking(g_discovery_fd, &discovery_error);
        if (discovery_ok) {
            sockaddr_in da{};
            da.sin_family = AF_INET;
            da.sin_port = htons(g_discovery_port);
            da.sin_addr.s_addr = INADDR_ANY;
            discovery_ok = platform::Bind(g_discovery_fd, da, &discovery_error);
        }
        if (!discovery_ok) {
            if (discovery_error.empty()) discovery_error = "cannot create a socket";
            std::fprintf(stderr, "gvnet: cannot set up discovery UDP %u: %s (queries disabled)\n",
                         g_discovery_port, discovery_error.c_str());
            platform::Close(g_discovery_fd);
            g_discovery_fd = platform::kInvalidSocket;
        } else {
            LOG("announcing on the LAN, UDP %u", g_discovery_port);
            // Announcements use their own broadcast socket. The reply socket above deliberately
            // has no SO_BROADCAST, so the kernel refuses a broadcast destination even if a
            // source check were ever bypassed.
            std::string announce_error;
            g_announce_fd = platform::CreateUdp();
            bool announce_ok = platform::IsValid(g_announce_fd);
            if (announce_ok) announce_ok = platform::SetBroadcast(g_announce_fd, &announce_error);
            if (announce_ok) announce_ok = platform::SetNonBlocking(g_announce_fd, &announce_error);
            if (!announce_ok) {
                if (announce_error.empty()) announce_error = "cannot create a socket";
                std::fprintf(stderr,
                             "gvnet: cannot create the announce socket: %s "
                             "(broadcasts disabled; discovery queries still answered)\n",
                             announce_error.c_str());
                platform::Close(g_announce_fd);
                g_announce_fd = platform::kInvalidSocket;
            }
        }
    }
}

// Accepts one pending game connection and queues the protocol server-info frame.
void AcceptClient(platform::Socket listener) {
    sockaddr_in peer{};
    std::string accept_error;
    const platform::Socket fd = platform::Accept(listener, &peer, &accept_error);
    if (!platform::IsValid(fd)) return;
    const std::string ip = platform::IPv4ToString(peer.sin_addr);
    const std::string source_key = SourceKey(ip);
    const uint64_t now = NowUsec();
    // Per-source connection rate. Hard-cap the table with LRU eviction; a botnet rotating
    // addresses must not grow it without bound between time-based prunes.
    auto bucket_it = g_accept_buckets.find(source_key);
    if (bucket_it == g_accept_buckets.end()) {
        if (g_accept_buckets.size() >= kMaxAcceptBuckets) {
            auto oldest = std::min_element(
                g_accept_buckets.begin(), g_accept_buckets.end(),
                [](const auto& a, const auto& b) { return a.second.seen < b.second.seen; });
            g_accept_buckets.erase(oldest);
        }
        bucket_it = g_accept_buckets.emplace(source_key, IpAcceptBucket{}).first;
    }
    IpAcceptBucket& bucket = bucket_it->second;
    bucket.seen = now;
    if (!bucket.bucket.Take(now, static_cast<double>(g_conn_rate_per_min) / 60.0,
                            static_cast<double>(g_conn_burst))) {
        platform::Close(fd);
        return;
    }
    size_t same_source = 0, unauth = 0, unauth_source = 0;
    for (const auto& [ofd, c] : g_clients) {
        if (c.source_key == source_key) ++same_source;
        if (!c.authed) {
            ++unauth;
            if (c.source_key == source_key) ++unauth_source;
        }
    }
    if (g_clients.size() >= g_max_clients || same_source >= g_max_clients_per_ip ||
        unauth >= g_max_unauth_clients || unauth_source >= g_max_unauth_per_source) {
        platform::Close(fd);
        return;
    }
    if (!platform::SetNonBlocking(fd, &accept_error)) {
        std::fprintf(stderr, "gvnet: accepted client cannot be non-blocking: %s\n",
                     accept_error.c_str());
        platform::Close(fd);
        return;
    }
    if (!platform::SetNoDelay(fd, &accept_error)) {
        std::fprintf(stderr, "gvnet: accepted client cannot set TCP_NODELAY: %s\n",
                     accept_error.c_str());
    }
    Client c;
    c.fd = fd;
    c.peer_ip = ip;
    c.source_key = source_key;
    c.source = (g_all_peers_internet || g_container_source_guard)
                   ? SourceClass::Internet
                   : g_source_classifier.Classify(ip, now);
    c.accepted = now;
    c.last_rx = now;
    g_clients[fd] = c;
    std::string version;
    PutLE(version, kProtocolVersion, 4);
    SendRaw(fd, Packet(ServerInfo, 0, 0, version));
}

// Waits up to 500 ms for socket activity and dispatches it. Returns false when poll fails and
// the loop must end.
enum class PollResult { kOk, kInterrupted, kFailed };

PollResult PollOnce(platform::Socket listener, platform::Socket udp) {
    std::string error;
    std::vector<platform::PollItem> fds;
    const auto poll_for = [&](platform::Socket fd, bool read, bool write) {
        platform::PollItem item;
        item.fd = fd;
        item.want_read = read;
        item.want_write = write;
        fds.push_back(item);
    };
    poll_for(listener, true, false);
    poll_for(udp, true, false);
    if (platform::IsValid(g_status_listener)) poll_for(g_status_listener, true, false);
    if (platform::IsValid(g_discovery_fd)) poll_for(g_discovery_fd, true, false);
    for (const auto& [fd, c] : g_clients) poll_for(fd, true, !c.out.empty());
    for (const auto& [fd, h] : g_http) poll_for(fd, true, !h.out.empty());
    int poll_error = 0;
    if (!platform::Poll(fds, 500, &poll_error, &error)) {
        if (platform::Interrupted(poll_error)) return PollResult::kInterrupted;
        std::fprintf(stderr, "gvnet: poll: %s\n", error.c_str());
        return PollResult::kFailed;
    }
    for (const platform::PollItem& p : fds) {
        if (!p.readable && !p.writable && !p.error && !p.hangup) continue;
        if (p.fd == listener) {
            AcceptClient(listener);
        } else if (p.fd == udp) {
            HandleUdp(udp);
        } else if (p.fd == g_status_listener) {
            HttpAccept(g_status_listener);
        } else if (p.fd == g_discovery_fd) {
            HandleDiscovery(g_discovery_fd);
        } else if (g_http.count(p.fd)) {
            if (p.writable) FlushHttp(p.fd);
            if (p.readable || p.hangup || p.error) HttpRead(p.fd);
        } else {
            const auto it = g_clients.find(p.fd);
            if (it == g_clients.end()) continue;
            Client& c = it->second;
            if (p.readable || p.hangup || p.error) {
                char buf[65536];
                const int n = platform::Recv(p.fd, buf, sizeof(buf));
                if (n < 0 && platform::WouldBlock(platform::GetSocketError())) {
                    // spurious readable, nothing to do
                } else if (n <= 0) {
                    Disconnect(p.fd);
                    continue;
                } else {
                    const uint64_t now_rx = NowUsec();
                    c.last_rx = now_rx;
                    c.in.append(buf, static_cast<size_t>(n));
                    bool bad = false;
                    while (c.in.size() >= kHeaderSize) {
                        const uint32_t size = static_cast<uint32_t>(GetLE(c.in.data() + 3, 4));
                        if (size < kHeaderSize || size > kMaxPacket) { bad = true; break; }
                        if (c.in.size() < size) break;
                        const uint16_t cmd = static_cast<uint16_t>(GetLE(c.in.data() + 1, 2));
                        const uint64_t id = GetLE(c.in.data() + 7, 8);
                        const std::string payload = c.in.substr(kHeaderSize, size - kHeaderSize);
                        c.in.erase(0, size);
                        if (!c.cmd_bucket.Take(now_rx, static_cast<double>(g_cmd_rate_per_sec),
                                               static_cast<double>(g_cmd_burst))) {
                            LOG("%s: command rate limit exceeded; disconnecting",
                                c.peer_ip.c_str());
                            c.dead = true;
                            c.out.clear();
                            c.in.clear();
                            platform::ShutdownBoth(c.fd);
                            break;
                        }
                        Handle(c, cmd, id, payload);
                        // The handler may have dropped this client (parse/allocation
                        // failure); do not parse frames already buffered after it.
                        if (c.dead || g_clients.find(p.fd) == g_clients.end()) break;
                    }
                    if (bad) { Disconnect(p.fd); continue; }
                }
            }
            if (p.writable) FlushClient(c);
            if (c.dead) Disconnect(p.fd);
        }
    }
    return PollResult::kOk;
}

// Time-based work: dead and idle clients, HTTP request timeouts, expired UDP bindings, the LAN
// announcement and the status file.
void RunMaintenance(uint64_t* next_announce, uint64_t* next_status_file) {
    const uint64_t now = NowUsec();
    // Clients killed by an overflowing output queue (a notification path, not their own fd).
    std::vector<platform::Socket> dead;
    for (const auto& [fd, c] : g_clients)
        if (c.dead) dead.push_back(fd);
    for (const platform::Socket fd : dead) Disconnect(fd);
    // Idle limits: an unauthenticated socket is cheap to cycle; a signed-in game is given the
    // configured slack so a quiet lobby is not kicked by mistake.
    for (const auto& [fd, c] : g_clients) {
        if (!c.authed) {
            // The login deadline starts at accept and is never extended by traffic, so a
            // slow trickle of partial frames cannot keep an unauthenticated slot forever.
            if (now > c.accepted + static_cast<uint64_t>(g_login_timeout_sec) * 1'000'000ull ||
                now > c.last_rx + kUnauthenticatedTimeoutUsec) {
                dead.push_back(fd);
            }
        } else if (g_idle_timeout_sec &&
                   now > c.last_rx + static_cast<uint64_t>(g_idle_timeout_sec) * 1'000'000ull) {
            dead.push_back(fd);
        }
    }
    for (const platform::Socket fd : dead) Disconnect(fd);
    ReleaseUnresumedSeats(now);
    for (auto it = g_http.begin(); it != g_http.end();) {
        if (now > it->second.deadline) {
            platform::Close(it->first);
            it = g_http.erase(it);
        } else {
            ++it;
        }
    }
    PurgeUdp(now);
    if (g_announce && platform::IsValid(g_announce_fd) && now >= *next_announce) {
        Announce(g_announce_fd);
        *next_announce = now + kAnnounceIntervalUsec;
    }
    if (!g_status_file.empty() && now >= *next_status_file) {
        WriteStatusFile();
        *next_status_file = now + kStatusFileIntervalUsec;
    }
}

// Runs the poll/dispatch loop until the stop flag is set.
void RunEventLoop(platform::Socket listener, platform::Socket udp) {
    uint64_t next_announce = 0, next_status_file = NowUsec() + kStatusFileIntervalUsec;
    while (!g_stop.IsSet()) {
        const PollResult polled = PollOnce(listener, udp);
        if (polled == PollResult::kFailed) break;
        // An interrupted poll goes straight back to the stop check, as the inline loop did.
        if (polled == PollResult::kInterrupted) continue;
        RunMaintenance(&next_announce, &next_status_file);
    }
}

// Closes every socket and removes the status file.
void Shutdown(platform::Socket listener, platform::Socket udp) {
    LOG("shutting down");
    UpnpMap::Stop();
    for (const auto& [fd, c] : g_clients) platform::Close(fd);
    for (const auto& [fd, h] : g_http) platform::Close(fd);
    g_clients.clear();
    g_http.clear();
    platform::Close(listener);
    platform::Close(udp);
    platform::Close(g_status_listener);
    platform::Close(g_discovery_fd);
    platform::Close(g_announce_fd);
    if (!g_status_file.empty()) platform::RemoveFile(g_status_file);
    if (!platform::UninstallTerminationHandler()) {
        std::fprintf(stderr, "gvnet: warning: could not remove the stop handler\n");
    }
    platform::Cleanup();
}

} // namespace

#ifndef GVNET_TEST
int main(int argc, char** argv) {
    std::string platform_error;
    if (!platform::Startup(&platform_error)) {
        std::fprintf(stderr, "gvnet: %s\n", platform_error.c_str());
        return 1;
    }
    std::string password_file, status_token_file;
    if (const std::optional<int> code =
            ParseArguments(argc, argv, password_file, status_token_file)) {
        return *code;
    }
    if (const int code = ResolveConfiguration(password_file, status_token_file)) return code;
    platform::Socket listener = platform::kInvalidSocket;
    platform::Socket udp = platform::kInvalidSocket;
    if (const int code = OpenServerSockets(&listener, &udp)) return code;
    if (const int code = OpenStatusEndpoint()) return code;
    OpenDiscoverySockets();

    WriteStatusFile();
    if (!platform::InstallTerminationHandler(OnStopSignal)) {
        std::fprintf(stderr,
                     "gvnet: warning: cannot install the stop handler; Ctrl+C may not stop "
                     "cleanly\n");
    }
    RunEventLoop(listener, udp);
    Shutdown(listener, udp);
    return 0;
}
#else
// -DGVNET_TEST: the predicate suite lives in tests/gvnet_server_test.cpp. It is included here
// rather than linked because it drives the file-local helpers and constants above.
#include "../../../tests/gvnet_server_test.cpp"
#endif
