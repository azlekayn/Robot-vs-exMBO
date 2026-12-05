/* SPDX-License-Identifier: GPL-2.0-or-later */
/* gvnet-server platform adapter: the only place in the server that calls native
 * sockets, interface enumeration, signal/console control, or atomic file APIs.
 *
 * The server logic (protocol parser, queues, rooms, lobbies, limits, security
 * checks) uses this small interface instead of POSIX or Win32 directly.
 */
#ifndef GVNET_PLATFORM_H
#define GVNET_PLATFORM_H

#include <array>
#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace gvnet::platform {

#ifdef _WIN32
using Socket = SOCKET;
inline constexpr Socket kInvalidSocket = INVALID_SOCKET;
#else
using Socket = int;
inline constexpr Socket kInvalidSocket = -1;
#endif

/* Cross-thread stop flag. On Windows the console control handler runs on a
 * system thread, so a plain volatile sig_atomic_t is not enough; use a
 * lock-free atomic. On POSIX the signal handler must stay async-signal-safe,
 * so keep the stop flag itself as volatile sig_atomic_t and use only a
 * static_assert-ed lock-free atomic for the fixed callback pointer. */
class StopFlag {
public:
    StopFlag() = default;
    StopFlag(const StopFlag&) = delete;
    StopFlag& operator=(const StopFlag&) = delete;

    void Set() noexcept;
    bool IsSet() const noexcept;

private:
#ifdef _WIN32
    std::atomic<bool> flag_{false};
#else
    volatile std::sig_atomic_t flag_ = 0;
#endif
};

struct PollItem {
    Socket fd = kInvalidSocket;
    bool want_read = false;
    bool want_write = false;
    bool readable = false;
    bool writable = false;
    bool error = false;
    bool hangup = false;
};

struct InterfaceBroadcast {
    std::string ip;
    in_addr broadcast{};
    unsigned prefix = 32; // CIDR prefix for source-classification subnet matching
    std::string name;      // interface name (POSIX) / description (Windows)
    bool vpn = false;      // interface looks like Tailscale/ZeroTier/WireGuard/TAP/TUN/VPN
};

// The OS's best route to one destination. Used for the source-classification VPN rule: a
// Tailscale/ZeroTier/WireGuard interface is usually a /32 or /128 host route, so interface
// subnets alone do not recognize its peers. `prefix_len` is the matched route's prefix (0 for a
// default route); `on_link` means no gateway; `vpn_interface` is set from the interface name or
// the Windows adapter type/description. `found=false` is a failed lookup and must fail closed.
struct InterfaceAddress {
    int family = AF_INET;
    std::array<std::uint8_t, 16> addr{};
};

struct RouteInfo {
    bool found = false;
    unsigned prefix_len = 0;
    bool on_link = false;
    bool vpn_interface = false;
    // True only when the chosen interface's own address *inside the matched route prefix* is
    // private/ULA/link-local, or the interface is VPN-class. A private alias on the same NIC
    // must not re-trust a public on-link /24.
    bool local_interface = false;
    std::string interface_name;
};

// Best-effort container/namespace probe. `InContainer()` fills this from the real filesystem;
// tests populate it directly so every marker is exercised without those runtimes.
struct ContainerProbe {
    bool containerenv = false;       // /run/.containerenv
    bool dockerenv = false;          // /.dockerenv
    bool systemd_container = false;  // /run/systemd/container
    bool proc1_container_env = false; // container= in /proc/1/environ
    bool kubernetes_env = false;     // KUBERNETES_SERVICE_HOST
    bool kubernetes_secret = false;  // /var/run/secrets/kubernetes.io
    bool lxc_dev = false;            // /dev/.lxc or /dev/lxd
    bool wsl_osrelease = false;      // microsoft/WSL in /proc/sys/kernel/osrelease
    bool wsl_run = false;            // /run/WSL
    std::string cgroup;              // /proc/1/cgroup contents (cgroup v1 or v2)
};

/* Process-wide socket startup/cleanup. No-ops on POSIX; WSAStartup/WSACleanup on Windows. */
bool Startup(std::string* error);
void Cleanup();

bool IsValid(Socket fd);
Socket CreateTcp();
Socket CreateUdp();

bool SetNonBlocking(Socket fd, std::string* error);
/* POSIX: SO_REUSEADDR. Windows: SO_EXCLUSIVEADDRUSE (never the permissive Windows
 * SO_REUSEADDR). This is used for the game, status and discovery listeners. */
bool SetReuseAddress(Socket fd, std::string* error);
/* POSIX: SO_REUSEPORT when available. Windows: no-op. */
bool SetReusePort(Socket fd, std::string* error);
bool SetBroadcast(Socket fd, std::string* error);
bool SetNoDelay(Socket fd, std::string* error);

bool Bind(Socket fd, const sockaddr_in& addr, std::string* error);
bool Listen(Socket fd, int backlog, std::string* error);
bool Connect(Socket fd, const sockaddr_in& addr, std::string* error);
bool LocalAddress(Socket fd, sockaddr_in* out, std::string* error);
Socket Accept(Socket listener, sockaddr_in* peer, std::string* error);

/* These return the byte count, or a negative value. WouldBlock()/Interrupted()
 * decode the last socket error without the server knowing the platform. */
int Send(Socket fd, const void* data, size_t size);
int Recv(Socket fd, void* data, size_t size);
int SendTo(Socket fd, const void* data, size_t size, const sockaddr_in& to);
int RecvFrom(Socket fd, void* data, size_t size, sockaddr_in* from);

bool Poll(std::vector<PollItem>& items, int timeout_ms, int* error_code, std::string* error);
void Close(Socket fd);
void ShutdownBoth(Socket fd);

int GetSocketError();
bool WouldBlock(int error);
bool Interrupted(int error);
std::string ErrorText(int error);
std::string LastSocketErrorText();

bool RandomBytes(void* out, size_t len);
/* Best-effort, fail-closed container detection. Detection can be defeated by a runtime that
 * hides every marker; that limitation is documented, and the default when detected is INTERNET
 * for every peer. */
bool ContainerProbeHits(const ContainerProbe& probe);
bool InContainer();
/* True when an address on this host that lies inside destination/prefix_len is
 * private/ULA/link-local, or `vpn` is set. An address elsewhere on the same interface does not
 * count: a private alias must not re-trust a public on-link subnet. */
bool AddressesTrustPrefix(const std::vector<InterfaceAddress>& addresses, int family,
                          const std::string& destination, unsigned prefix_len, bool vpn);
std::vector<InterfaceAddress> InterfaceAddresses(const std::string& name);
RouteInfo QueryRoute(const std::string& ip);
/* Reads a room-codes file once: O_NOFOLLOW, fstat, regular file owned by the effective uid, and
 * no group/other permission bits. Any failure is a clear error; the caller refuses to start. */
bool ReadRoomCodesFile(const std::string& path, std::string* out, std::string* error);
/* Creates a new file (O_CREAT|O_EXCL|O_NOFOLLOW, 0600 on POSIX) and writes body. Never
 * overwrites an existing path; creates missing parent directories. */
bool WriteNewSecretFile(const std::string& path, const std::string& body, std::string* error);
bool ParseIPv4(const std::string& text, in_addr* out);
std::string IPv4ToString(const in_addr& addr);
bool IsLoopbackAddress(const std::string& text);
std::string Hostname();

std::vector<InterfaceBroadcast> Interfaces();
std::string LocalAddressFor(const sockaddr_in& peer);

/* Reads at most max bytes from the first line region; the caller applies its
 * own line trimming. */
bool ReadTextFile(const std::string& path, size_t max, std::string* out, std::string* error);
/* Atomically replaces path with body. POSIX uses mkstemp/fchmod/rename (0600);
 * Windows creates a same-directory CREATE_NEW temp with a protected owner-only
 * DACL, verifies it, then publishes with MoveFileEx. It never falls back to a
 * permissive replace/repair path: if the target is open or locked, the write
 * fails and the old contents stay in place. */
bool AtomicWriteFile0600(const std::string& path, const std::string& body, std::string* error);
void RemoveFile(const std::string& path);

#ifdef _WIN32
/* Validates a self-relative security descriptor of exactly length bytes:
 * protected DACL, one full-control ACE for the token user or the token's
 * default owner, no inherited/foreign ACE. Wine's synthetic SYSTEM-plus-user
 * DACL is accepted only when running under Wine. All ACE/SID reads are bounded
 * by the supplied buffer; malformed or truncated descriptors are rejected
 * without reading past it. */
bool IsOwnerOnlySecurityDescriptor(const void* descriptor, size_t length);
#endif

/* Installs SIGTERM/SIGINT (POSIX) or a console control handler (Windows). The
 * callback runs on the platform's control thread; it should only call
 * StopFlag::Set(). Returns false if the platform refused the handler; the
 * caller must still be able to stop by closing the process. Uninstall restores
 * the previous handlers, clears the callback pointer and returns whether the
 * platform accepted the removal. */
bool InstallTerminationHandler(void (*handler)());
bool UninstallTerminationHandler();

/* Windows: convert the native UTF-16 command line to UTF-8 so non-ASCII paths
 * in --status-file/--password-file/--status-token-file are not misread through
 * the ANSI entry point. Returns an empty vector on failure or on POSIX. */
std::vector<std::string> CommandLineUtf8();

} // namespace gvnet::platform

#endif
