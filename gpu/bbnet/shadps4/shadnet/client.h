// SPDX-FileCopyrightText: Copyright 2019-2026 rpcs3 Project
// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "common/types.h"
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using ShadSocketHandle = SOCKET;
static constexpr ShadSocketHandle SHAD_INVALID_SOCK = INVALID_SOCKET;
#define SHAD_CLOSE(s) ::closesocket(s)
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using ShadSocketHandle = int;
static constexpr ShadSocketHandle SHAD_INVALID_SOCK = -1;
#define SHAD_CLOSE(s) ::close(s)
#endif

namespace ShadNet {

// Protocol constants
static constexpr u32 SHAD_HEADER_SIZE = 15;
static constexpr u32 SHAD_CONNECT_TIMEOUT_MS = 10000; // 10 second connect/handshake timeout
// MAX_ATTEMPTS * CONNECT_TIMEOUT + sum(backoffs).
static constexpr u32 SHAD_CONNECT_MAX_ATTEMPTS = 4;
static constexpr u32 SHAD_CONNECT_RETRY_BACKOFF_MS =
    1000; // base backoff, doubled per retry (cap 8s)
static constexpr u32 SHAD_PROTOCOL_VERSION = 1;
static constexpr u32 SHAD_MAX_PACKET_SIZE = 0x800000; // 8 MiB
// Bounded wait for the GetServerFeatures reply. A conforming server answers it during sign-in;
// a server that predates the command keeps the conservative default (Matching2 disabled) after
// this timeout instead of blocking the game forever.
static constexpr u32 SHAD_FEATURES_TIMEOUT_MS = 3000;
// Upper bound for the login reply. Cancellation (Stop/Cancel) still wakes this immediately;
// the bound only prevents a silent server from pinning a caller forever.
static constexpr u32 SHAD_AUTH_TIMEOUT_MS = 15000;

// One owning wrapper for the TCP descriptor. Get() is only a snapshot: the owning client
// thread joins its reader/writer/connect threads before Close(), so the descriptor cannot be
// closed and reused underneath select/recv/send. Shutdown() is the only cross-thread operation
// (no close) and is safe for cancellation.
class SocketHandle {
public:
    SocketHandle() = default;
    ~SocketHandle() {
        Close();
    }
    SocketHandle(const SocketHandle&) = delete;
    SocketHandle& operator=(const SocketHandle&) = delete;

    void Set(ShadSocketHandle handle) {
        std::lock_guard lock(mutex_);
        if (handle_ != SHAD_INVALID_SOCK)
            SHAD_CLOSE(handle_);
        handle_ = handle;
    }
    ShadSocketHandle Get() const {
        std::lock_guard lock(mutex_);
        return handle_;
    }
    void Shutdown() {
        std::lock_guard lock(mutex_);
        if (handle_ == SHAD_INVALID_SOCK)
            return;
#ifdef _WIN32
        ::shutdown(handle_, SD_BOTH);
#else
        ::shutdown(handle_, SHUT_RDWR);
#endif
    }
    void Close() {
        std::lock_guard lock(mutex_);
        const ShadSocketHandle handle = handle_;
        handle_ = SHAD_INVALID_SOCK;
        if (handle != SHAD_INVALID_SOCK)
            SHAD_CLOSE(handle);
    }

private:
    mutable std::mutex mutex_;
    ShadSocketHandle handle_ = SHAD_INVALID_SOCK;
};

// Protocol enumerations (must match shadnet server protocol.h)
enum class PacketType : u8 {
    Request = 0,
    Reply = 1,
    Notification = 2,
    ServerInfo = 3,
};

enum class CommandType : u16 {
    Login = 0,
    Terminate = 1,
    Create = 2,
    Delete = 3,
    SendToken = 4,
    SendResetToken = 5,
    ResetPassword = 6,
    ResetState = 7,
    AddFriend = 8,
    RemoveFriend = 9,
    AddBlock = 10,
    RemoveBlock = 11,
    GetServerFeatures = 12,
    SetClientVersion = 13,
    GetBoardInfos = 30,
    RecordScore = 31,
    RecordScoreData = 32,
    GetScoreData = 33,
    GetScoreRange = 34,
    GetScoreFriends = 35,
    GetScoreNpid = 36,
    GetScoreAccountId = 37,
    GetScoreGameDataByAccId = 38,
    GetToken = 39,
    SetAppearOffline = 40,
    // bbport: this capable client did not receive Notification 12, so it asks the server to
    // use the legacy UDP binding rules for this session instead of never binding.
    DeclareUdpLegacy = 41,
    // Matchmaking
    ContextStart = 100,
    CreateRoom = 101,
    JoinRoom = 102,
    LeaveRoom = 103,
    SearchRoom = 104,
    RequestSignalingInfos = 105,
    ContextStop = 106,
    SetUserInfo = 107,
    SetRoomDataInternal = 108,
    SetRoomDataExternal = 109,
    KickoutRoomMember = 110,
    GetWorldInfoList = 111,
    GetRoomDataExternalList = 112,
    GetUserInfoList = 113,
    GetRoomMemberDataExternalList = 114,
    SendRoomMessage = 115,
};

enum class NotificationType : u16 {
    FriendQuery = 5,
    FriendNew = 6,
    FriendLost = 7,
    FriendStatus = 8,
    RoomEvent = 10,
    RoomMessage = 11,
    StunToken = 12,       // 8 raw bytes: our per-session UDP binding token (u64 LE)
    WebApiPushEvent = 17, // Generic NP WebApi push event
    ClientRejected = 19,  // The server is signing this client out and says why
};

enum class ErrorType : uint8_t {
    NoError = 0,
    Malformed = 1,
    Invalid = 2,
    InvalidInput = 3,
    TooSoon = 4,
    LoginError = 5,
    LoginAlreadyLoggedIn = 6,
    LoginInvalidUsername = 7,
    LoginInvalidPassword = 8,
    LoginInvalidToken = 9,
    CreationError = 10,
    CreationExistingUsername = 11,
    CreationBannedEmailProvider = 12,
    CreationExistingEmail = 13,
    RoomMissing = 14,
    RoomAlreadyJoined = 15,
    RoomFull = 16,
    RoomPasswordMismatch = 17,
    RoomPasswordMissing = 18,
    RoomGroupNoJoinLabel = 19,
    RoomGroupFull = 20,
    RoomGroupJoinLabelNotFound = 21,
    RoomGroupMaxSlotMismatch = 22,
    Unauthorized = 23,
    DbFail = 24,
    EmailFail = 25,
    NotFound = 26,
    Blocked = 27,
    AlreadyFriend = 28,
    ScoreNotBest = 29,
    ScoreInvalid = 30,
    ScoreHasData = 31,
    CondFail = 32,
    Unsupported = 33,
};

enum class ShadNetState {
    Ok,
    FailureInput,
    FailureResolve,
    FailureConnect,
    FailureServerInfo,
    FailureAuth,
    FailureAlreadyIn,
    FailureUsername,
    FailurePassword,
    FailureToken,
    FailureProtocol,
    FailureOther,
};

// Callback data structures

struct FriendEntry {
    std::string npid;
    bool online = false;
};

struct LoginResult {
    ErrorType error = ErrorType::Malformed;
    std::string avatarUrl;
    u64 userId = 0;
    std::vector<FriendEntry> friends;
    std::vector<std::string> requestsSent;
    std::vector<std::string> requestsReceived;
    std::vector<std::string> blocked;
};

struct NotifyFriendQuery {
    std::string fromNpid;
};
struct NotifyFriendNew {
    std::string npid;
    bool online = false;
};
struct NotifyFriendLost {
    std::string npid;
};
struct NotifyFriendStatus {
    std::string npid;
    bool online = false;
    u64 timestamp = 0;
};
struct NotifyWebApiPushEvent {
    std::string npServiceName; // may be empty (catch-all listeners match any)
    u32 npServiceLabel = 0;
    std::string dataType; // e.g. "np:service:..."
    std::string data;     // raw event body (typically PSN-format JSON)
    std::string fromNpid; // may be empty
    std::string toNpid;   // may be empty
    // Optional extended-data (key,value) pairs (e.g. friendlist trigger/additionalTrigger,
    // presence gameStatus/gameData). Empty when the server sends none / is older.
    std::vector<std::pair<std::string, std::string>> extdData;
};

struct MatchingBinAttr {
    u32 attr_id = 0;
    u64 update_date = 0;
    u32 update_member_id = 0;
    std::vector<u8> data;
};

struct NotifyRoomEvent {
    u32 ctx_id = 0;
    u64 room_id = 0;
    u32 event = 0;
    u32 event_cause = 0;
    s32 error_code = 0;
    u32 flags = 0;
    bool has_passwd_mask = false;
    u64 passwd_slot_mask = 0;

    std::string member_npid;
    u64 member_account_id = 0;
    u32 member_platform = 0;
    u32 member_id = 0;
    u32 member_team_id = 0;
    bool member_is_owner = false;
    u64 member_join_date = 0;
    u32 member_nat_type = 0;
    u32 member_flag_attr = 0;
    u32 member_compat_bits = 0;   // the member's advertised game-plane bits (compat_gate.h)
    u32 member_group_id = 0;
    std::string member_addr;
    u32 member_port = 0;
    std::vector<MatchingBinAttr> member_bin_attrs;

    std::vector<MatchingBinAttr> bin_attrs;
};

struct NotifyRoomMessage {
    u32 ctx_id = 0;
    u64 room_id = 0;
    u32 src_member_id = 0;
    u32 event = 0;
    u32 cast_type = 0;
    std::vector<u32> dst_member_ids;
    std::string src_npid;
    u64 src_account_id = 0;
    u32 src_platform = 0;
    std::vector<u8> msg;
};

// ShadNetClient

class ShadNetClient {
public:
    ShadNetClient();
    ~ShadNetClient();
    ShadNetClient(const ShadNetClient&) = delete;
    ShadNetClient& operator=(const ShadNetClient&) = delete;

    // `resume_token` is the *previous* session's UDP binding token, kept in memory by the caller
    // across a reconnect. It is sent in the login request and is what lets the server move a room
    // seat from the earlier connection to this one: only the process that held that session has
    // it, so a relaunched game (which starts with nothing) cannot claim somebody's seat.
    void Start(const std::string& host, u16 port, const std::string& npid,
               const std::string& password, const std::string& token = {},
               u64 resume_token = 0);
    /// Cancel without joining: sets the stop flag, wakes both ordered waits and shuts the
    /// socket down so a blocked connect/recv returns. Safe from a disconnect/shutdown thread;
    /// the owning ConnectUser/Stop caller still performs the joins.
    void Cancel();
    void Stop();

    ShadNetState WaitForConnection(u32 timeout_ms = 60'000);
    ShadNetState WaitForAuthenticated(u32 timeout_ms = SHAD_AUTH_TIMEOUT_MS);
    /// Wait until the GetServerFeatures reply has been processed, or the bounded timeout,
    /// disconnect or Stop() ends the wait. False means "not negotiated in time": the caller must
    /// keep the conservative capability default (Matching2 disabled), never assume a feature.
    bool WaitForServerFeatures(u32 timeout_ms);
    /// Whether a GetServerFeatures reply has been processed (parsed, error or defaulted).
    bool IsServerFeaturesSettled() const;

    bool IsConnected() const;
    /// The server refused this client's version (ClientRejected): signing in again cannot help.
    bool WasRejected() const {
        return m_rejected.load();
    }
    bool IsAuthenticated() const;
    ShadNetState GetState() const;

    const std::string& GetAvatarUrl() const;
    u64 GetUserId() const;
    u32 GetServerProtocolVersion() const {
        return m_server_protocol_version.load();
    }
    // The game-plane minimum the server published at sign-in (LoginReply.min_compat). 0 until a
    // reply arrives, and 0 from a server that predates the field. The matching room check judges
    // this build against what the server actually said, never against a compile-time constant: a
    // hardcoded floor refused every room on an rc13 server (review 5, finding 1).
    u32 GetServerMinCompat() const {
        return m_server_min_compat.load();
    }
    u32 GetAddrLocal() const;
    u32 GetAddrServer() const;
    bool IsMatching2Enabled() const;
    // Per-session UDP binding token from the server (0 = none). The matching2 STUN ping appends
    // it so only this authenticated session can create or move our UDP mapping.
    u64 UdpToken() const { return m_udp_token.load(); }
    // The login only advertises token capability when the client token path is wired. The
    // default is true (the code path is compiled in); a test or a reduced build can clear it.
    static void SetUdpTokenPathWired(bool wired);
    static bool UdpTokenPathWired();
    u32 GetNumFriends() const;
    std::optional<std::string> GetFriendNpid(u32 index) const;

    std::string GetBearerToken() const;

    // Callbacks
    std::function<void(const LoginResult&)> onLoginResult;
    std::function<void(const NotifyFriendQuery&)> onFriendQuery;
    std::function<void(const NotifyFriendNew&)> onFriendNew;
    std::function<void(const NotifyFriendLost&)> onFriendLost;
    std::function<void(const NotifyFriendStatus&)> onFriendStatus;
    std::function<void(const NotifyRoomEvent&)> onRoomEvent;
    std::function<void(const NotifyRoomMessage&)> onRoomMessage;
    std::function<void(const NotifyWebApiPushEvent&)> onWebApiPushEvent;
    // Async reply callback.
    //   cmd    —command this reply is for (matches the request's cmd)
    //   pkt_id —packet id echoed back from the original request header
    //   error  —ErrorType byte that prefixes every reply body
    //   body   —reply payload AFTER the error byte (may be empty)
    std::function<void(CommandType cmd, u64 pkt_id, ErrorType error, const std::vector<u8>& body)>
        onAsyncReply;

    // Deterministic test hook: runs after the packet is queued and before the writer is
    // notified, so a test can model a reply that arrives before SubmitRequestWithId returns.
    // Empty in production.
    std::function<void(CommandType cmd, u64 pkt_id)> onRequestQueued;

    // Reserve the packet id without sending. Needed when the caller must register a pending
    // entry before the packet becomes visible to the reply thread.
    u64 ReservePacketId();

    // Build and queue a request with an already-reserved packet id. False when the client is
    // stopping or the packet could not be queued; the caller rolls back its pending entry.
    bool SubmitRequestWithId(CommandType cmd, u64 pkt_id, const std::vector<u8>& payload);

    // Submit a Request packet for async processing.
    // Allocates a packet id, builds the packet, pushes it to the writer queue.
    // Returns the packet id so callers can correlate the eventual reply (0 if it failed).
    u64 SubmitRequest(CommandType cmd, const std::vector<u8>& payload);

    // Friend / block commands.
    u64 AddFriend(const std::string& npid);
    u64 RemoveFriend(const std::string& npid);
    u64 AddBlock(const std::string& npid);
    u64 RemoveBlock(const std::string& npid);
    // Set the Appear-Offline preference mid-session (server handles us as offline while set).
    u64 SetAppearOffline(bool enable);

    // Bounded u32-LE-prefixed proto blob reader. Exposed for the parser regression.
    static std::string ExtractBlob(const std::vector<u8>& p, size_t pos);

private:
    void ConnectThread();
    void ReaderThread();
    void WriterThread();
    bool DoConnect();
    void DoDisconnect();
    bool RecvN(u8* buf, u32 n);
    bool RecvNWithDeadline(u8* buf, u32 n, std::chrono::steady_clock::time_point deadline);
    bool SendAll(const std::vector<u8>& data);
    // Publish the final connection outcome (success or failure) to WaitForConnection().
    void SignalConnection();
    // Publish a final authentication outcome (success or failure) to WaitForAuthenticated().
    // A failure also wakes WaitForServerFeatures(), whose predicate observes !authenticated.
    void SignalAuthenticated(bool authenticated);
    void NotifyFeatureWaiters();
    std::vector<u8> BuildPacket(CommandType cmd, u64 id, const std::vector<u8>& payload) const;
    void DispatchPacket(PacketType type, u16 cmd_raw, u64 pkt_id, const std::vector<u8>& payload);
    void HandleLoginReply(const std::vector<u8>& payload);
    void HandleGetTokenReply(const std::vector<u8>& payload);
    void HandleServerFeaturesReply(const std::vector<u8>& payload);
    void HandleNotification(u16 cmd_raw, const std::vector<u8>& payload);
    bool RequestServerFeatures();
    // Tell the server which client this is; a shadNet server may deny clients that stay silent.
    u64 ReportClientVersion();
    static std::string BuildVersionString();

    static void PutLE16(std::vector<u8>& b, size_t off, u16 v);
    static void PutLE32(std::vector<u8>& b, size_t off, u32 v);
    static void PutLE64(std::vector<u8>& b, size_t off, u64 v);
    static u16 GetLE16(const u8* p);
    static u32 GetLE32(const u8* p);
    static u64 GetLE64(const u8* p);

    SocketHandle m_socket;
    std::string m_host;
    u16 m_port = 31313;
    std::string m_npid;
    std::string m_password;
    std::string m_token;
    // Previous session's UDP token, reused as the "same process resuming" proof (0 = none).
    u64 m_resume_token = 0;
    bool m_appear_offline = false; // user's Appear-Offline preference (sent at login)

    std::atomic<bool> m_terminate{false};
    std::atomic<bool> m_cancelled{false}; // Cancel() did the one socket teardown
    std::atomic<bool> m_connected{false};
    std::atomic<bool> m_rejected{false};
    std::atomic<bool> m_authenticated{false};
    std::atomic<ShadNetState> m_state{ShadNetState::Ok};

    // Connection, authentication and feature negotiation are separate ordered steps. All three
    // use a predicate + condition variable so a waiter observes success, failure or Cancel()
    // without depending on a semaphore token count (which could be over-released or left over
    // from a previous Start()).
    std::mutex m_mutex_connected;
    std::condition_variable m_cv_connected;
    bool m_connect_settled = false; // guarded by m_mutex_connected
    std::mutex m_mutex_authenticated;
    std::condition_variable m_cv_authenticated;
    bool m_auth_settled = false; // guarded by m_mutex_authenticated

    std::thread m_thread_connect;
    std::thread m_thread_reader;
    std::thread m_thread_writer;

    std::mutex m_mutex_send_direct;
    std::mutex m_mutex_send_queue;
    std::condition_variable m_cv_send_queue;
    std::vector<std::vector<u8>> m_send_queue;

    std::string m_avatar_url;
    u64 m_user_id = 0;
    mutable std::mutex m_mutex_bearer;
    std::string m_bearer_token;
    std::atomic<u32> m_addr_local{0};
    std::atomic<u32> m_addr_server{0};
    std::atomic<u32> m_server_protocol_version{0};
    // LoginReply.min_compat: the game-plane floor this server published (0 = it predates the field).
    std::atomic<u32> m_server_min_compat{0};
    // Per-session UDP binding token from the server's StunToken notification. 0 until it
    // arrives (or when the server/older server does not issue one).
    std::atomic<u64> m_udp_token{0};
    bool m_login_declared_udp_capable = false;
    bool m_udp_legacy_sent = false;
    std::atomic<bool> m_matching2_enabled{false};
    std::atomic<bool> m_server_features_received{false};
    // Publishes the settled feature state. HandleServerFeaturesReply stores the capability
    // atomics before taking this lock, so a successful WaitForServerFeatures() synchronizes
    // with the exact flag value the caller is about to read.
    mutable std::mutex m_mutex_features;
    std::condition_variable m_cv_features;
    bool m_features_settled = false; // guarded by m_mutex_features

    mutable std::mutex m_mutex_friends;
    std::vector<FriendEntry> m_friends;

    std::atomic<u64> m_pkt_counter{1};
};

} // namespace ShadNet
