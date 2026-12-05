/* SPDX-License-Identifier: GPL-2.0-or-later */
/* gvnet-server platform adapter implementation. Keep every native OS call in
 * this file; gvnet_server.cpp must stay platform-neutral. */
#include "platform.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#include <bcrypt.h>
#include <aclapi.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <mstcpip.h>
#include <mswsock.h>
#include <ntsecapi.h>
#include <sddl.h>
#include <shellapi.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef __linux__
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <sys/random.h>
#endif

#ifdef __APPLE__
#include <net/if_dl.h>
#include <net/route.h>
#endif

namespace gvnet::platform {
namespace {

#ifdef _WIN32
using NativeSockLen = int;
#else
using NativeSockLen = socklen_t;
#endif

std::string SystemErrorText(unsigned long code) {
#ifdef _WIN32
    return std::error_code(static_cast<int>(code), std::system_category()).message();
#else
    return std::error_code(static_cast<int>(code), std::generic_category()).message();
#endif
}

std::string LastSystemErrorText() {
#ifdef _WIN32
    return SystemErrorText(GetLastError());
#else
    return SystemErrorText(static_cast<unsigned long>(errno));
#endif
}

bool SetSockOptInt(Socket fd, int level, int name, int value, std::string* error) {
#ifdef _WIN32
    const BOOL option = value ? TRUE : FALSE;
    if (::setsockopt(fd, level, name, reinterpret_cast<const char*>(&option), sizeof(option)) != 0) {
#else
    if (::setsockopt(fd, level, name, &value, sizeof(value)) != 0) {
#endif
        if (error) *error = LastSocketErrorText();
        return false;
    }
    return true;
}

#ifdef _WIN32
using TerminationHandler = void (*)();
static_assert(std::atomic<TerminationHandler>::is_always_lock_free,
              "termination handler pointer must be lock-free for the signal path");
std::atomic<TerminationHandler> g_termination_handler{nullptr};
std::atomic<bool> g_handler_installed{false};

BOOL WINAPI ConsoleHandler(DWORD type) {
    switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT: {
        const TerminationHandler handler =
            g_termination_handler.load(std::memory_order_relaxed);
        if (handler) handler();
        return TRUE;
    }
    default:
        return FALSE;
    }
}
#else
using TerminationHandler = void (*)();
static_assert(std::atomic<TerminationHandler>::is_always_lock_free,
              "termination handler pointer must be lock-free for the signal path");
std::atomic<TerminationHandler> g_termination_handler{nullptr};
volatile std::sig_atomic_t g_handler_installed = 0;
struct sigaction g_old_sigterm {};
struct sigaction g_old_sigint {};

void PosixSignalHandler(int) {
    const TerminationHandler handler = g_termination_handler.load(std::memory_order_relaxed);
    if (handler) handler();
}
#endif

#ifdef _WIN32
/* Return one SID from the current token. `TokenUser` is the account; `TokenOwner` is the
 * default owner Windows gives a new object when its security descriptor has no owner. They are
 * usually equal, but an elevated administrator token's default owner is often
 * BUILTIN\Administrators, and Wine's default owner differs from its user. */
bool CurrentTokenSid(TOKEN_INFORMATION_CLASS cls, std::vector<unsigned char>* storage, PSID* sid) {
    if (!storage || !sid) return false;
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD needed = 0;
    (void)::GetTokenInformation(token, cls, nullptr, 0, &needed);
    if (needed == 0) {
        ::CloseHandle(token);
        return false;
    }
    storage->resize(needed);
    const BOOL ok = ::GetTokenInformation(token, cls, storage->data(), needed, &needed);
    ::CloseHandle(token);
    if (!ok) return false;
    *sid = cls == TokenUser ? reinterpret_cast<TOKEN_USER*>(storage->data())->User.Sid
                            : reinterpret_cast<TOKEN_OWNER*>(storage->data())->Owner;
    return *sid != nullptr;
}

bool CurrentUserSid(std::vector<unsigned char>* storage, PSID* sid) {
    return CurrentTokenSid(TokenUser, storage, sid);
}

bool CurrentOwnerSid(std::vector<unsigned char>* storage, PSID* sid) {
    return CurrentTokenSid(TokenOwner, storage, sid);
}

bool IsAdministratorsSid(PSID sid) {
    PSID admin = nullptr;
    if (!sid || !::ConvertStringSidToSidW(L"S-1-5-32-544", &admin)) return false;
    const bool equal = ::EqualSid(sid, admin) != 0;
    ::LocalFree(admin);
    return equal;
}

/* "This user" is the token user, or BUILTIN\Administrators when that is the token's default
 * owner. A service/impersonation token's unrelated default owner is not accepted. */
bool IsThisUser(PSID sid) {
    if (!sid) return false;
    std::vector<unsigned char> user_storage, owner_storage;
    PSID user = nullptr, owner = nullptr;
    if (!CurrentUserSid(&user_storage, &user) || !CurrentOwnerSid(&owner_storage, &owner))
        return false;
    return ::EqualSid(sid, user) != 0 ||
           (IsAdministratorsSid(owner) && ::EqualSid(sid, owner) != 0);
}

/* Wine (including the pinned T1 image) cannot persist a native DACL; it returns a synthetic
 * SYSTEM-plus-user DACL. Native Windows does not export wine_get_version. */
bool RunningUnderWine() {
    static const bool wine = [] {
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        return ntdll != nullptr && ::GetProcAddress(ntdll, "wine_get_version") != nullptr;
    }();
    return wine;
}

bool IsSystemSid(PSID sid) {
    PSID system = nullptr;
    if (!sid || !::ConvertStringSidToSidW(L"S-1-5-18", &system)) return false;
    const bool equal = ::EqualSid(sid, system) != 0;
    ::LocalFree(system);
    return equal;
}

/* FAT32/exFAT report no FILE_PERSISTENT_ACLS: an owner-only DACL cannot be stored there. Callers
 * fail closed rather than accept a DACL that disappears at unmount. */
bool VolumeHasPersistentAcls(HANDLE file) {
    DWORD flags = 0;
    wchar_t filesystem[64]{};
    if (!::GetVolumeInformationByHandleW(file, nullptr, 0, nullptr, nullptr, &flags, filesystem,
                                         64))
        return false;
    return (flags & FILE_PERSISTENT_ACLS) != 0;
}

/* Wine's CRT _wchmod only toggles the DOS read-only bit. Get the Unix descriptor behind the
 * exact handle, then use the Linux/Proton fchmod and statx syscalls synchronously: the mode is
 * set and read back on the same inode. A Wine host that is not Linux fails closed. Native Windows
 * never enters this path; its DACL is the guarantee. */
bool WineHostIsLinux() {
    static const bool linux = [] {
        // wine_get_host_version needs no Z: drive and cannot be spoofed by a prefix file.
        using HostVersion = void(CDECL*)(char**, char**);
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        const auto get_host = ntdll ? reinterpret_cast<HostVersion>(
                                          ::GetProcAddress(ntdll, "wine_get_host_version"))
                                    : nullptr;
        if (!get_host) return false;
        char* sysname = nullptr;
        char* release = nullptr;
        get_host(&sysname, &release);
        return sysname != nullptr && std::strcmp(sysname, "Linux") == 0;
    }();
    return linux;
}

#if defined(__GNUC__) && defined(__x86_64__)
long long UnixSyscall2(long long number, long long a, long long b) {
    long long result;
    __asm__ volatile("syscall"
                     : "=a"(result)
                     : "a"(number), "D"(a), "S"(b)
                     : "rcx", "r11", "memory");
    return result;
}

long long UnixSyscall5(long long number, long long a, long long b, long long c, long long d,
                       long long e) {
    long long result;
    register long long r10 __asm__("r10") = d;
    register long long r8 __asm__("r8") = e;
    __asm__ volatile("syscall"
                     : "=a"(result)
                     : "a"(number), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8)
                     : "rcx", "r11", "memory");
    return result;
}
#else
long long UnixSyscall2(long long, long long, long long) { return -38; /* -ENOSYS */ }
long long UnixSyscall5(long long, long long, long long, long long, long long, long long) {
    return -38;
}
#endif

bool WineHandleToFd(HANDLE handle, int* fd, std::string* error) {
    if (sizeof(void*) != 8) {
        if (error) *error = "Wine host mode checks require an x86-64 build";
        return false;
    }
    using HandleToFd = long(CDECL*)(HANDLE, unsigned int, int*, unsigned int*);
    HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    const auto convert =
        ntdll ? reinterpret_cast<HandleToFd>(::GetProcAddress(ntdll, "wine_server_handle_to_fd"))
              : nullptr;
    if (!convert) {
        if (error) *error = "Wine is missing wine_server_handle_to_fd";
        return false;
    }
    unsigned int options = 0;
    const long status = convert(handle, 0, fd, &options);
    if (status != 0 || *fd < 0) {
        if (error)
            *error = "Wine handle-to-fd failed (NTSTATUS " + std::to_string(status) + ")";
        return false;
    }
    return true;
}

struct WineStat {
    unsigned long long inode = 0;
    unsigned int dev_major = 0;
    unsigned int dev_minor = 0;
    unsigned int mode = 0;
};

bool WineStatxFd(int fd, WineStat* out, std::string* error) {
    constexpr long long kStatx = 332;
    constexpr long long kAtEmptyPath = 0x1000;
    constexpr long long kStatxBasic = 0x103; // TYPE | MODE | INO
    unsigned char buffer[256]{};
    const char empty[] = "";
    const long long rc = UnixSyscall5(kStatx, fd, reinterpret_cast<long long>(empty),
                                      kAtEmptyPath, kStatxBasic,
                                      reinterpret_cast<long long>(buffer));
    if (rc < 0) {
        if (error) *error = "host statx failed: " + std::string(std::strerror(-rc));
        return false;
    }
    out->mode = static_cast<unsigned int>(buffer[28] | (buffer[29] << 8));
    std::memcpy(&out->inode, buffer + 32, sizeof(out->inode));
    std::memcpy(&out->dev_major, buffer + 136, sizeof(out->dev_major));
    std::memcpy(&out->dev_minor, buffer + 140, sizeof(out->dev_minor));
    return true;
}

bool WineStatxPath(const char* path, WineStat* out, std::string* error) {
    constexpr long long kStatx = 332;
    constexpr long long kAtFdCwd = -100;
    constexpr long long kAtSymlinkNoFollow = 0x100;
    constexpr long long kStatxBasic = 0x103;
    unsigned char buffer[256]{};
    const long long rc = UnixSyscall5(kStatx, kAtFdCwd, reinterpret_cast<long long>(path),
                                      kAtSymlinkNoFollow, kStatxBasic,
                                      reinterpret_cast<long long>(buffer));
    if (rc < 0) {
        if (error) *error = "host statx failed: " + std::string(std::strerror(-rc));
        return false;
    }
    out->mode = static_cast<unsigned int>(buffer[28] | (buffer[29] << 8));
    std::memcpy(&out->inode, buffer + 32, sizeof(out->inode));
    std::memcpy(&out->dev_major, buffer + 136, sizeof(out->dev_major));
    std::memcpy(&out->dev_minor, buffer + 140, sizeof(out->dev_minor));
    return true;
}

bool WineGetUnixPath(const std::filesystem::path& path, std::string* unix_path,
                     std::string* error) {
    using UnixName = char*(CDECL*)(const wchar_t*);
    HMODULE kernel32 = ::GetModuleHandleW(L"kernel32.dll");
    const auto get_name = kernel32 ? reinterpret_cast<UnixName>(
                                         ::GetProcAddress(kernel32, "wine_get_unix_file_name"))
                                   : nullptr;
    if (!get_name) {
        if (error) *error = "Wine is missing wine_get_unix_file_name";
        return false;
    }
    std::wstring native = path.wstring();
    // Wine's name mapper takes a DOS path; the launcher/server may pass the \?\ form.
    if (native.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        native = L"\\\\" + native.substr(8);
    } else if (native.rfind(L"\\\\?\\", 0) == 0) {
        native = native.substr(4);
    }
    char* raw = get_name(native.c_str());
    if (!raw) {
        if (error) *error = "Wine cannot map " + path.string() + " to a Unix path";
        return false;
    }
    *unix_path = raw;
    ::HeapFree(::GetProcessHeap(), 0, raw);
    return true;
}

void WineFdClose(int fd);

/* FILE_FLAG_OPEN_REPARSE_POINT does not stop Wine from following an ordinary Unix symlink.
 * lstat the converted path with AT_SYMLINK_NOFOLLOW, reject a symlink, and require the path's
 * st_dev/st_ino to match the already-open handle. */
bool WineVerifyHandlePath(HANDLE handle, const std::filesystem::path& path, bool directory,
                          std::string* error) {
    if (!RunningUnderWine()) return true;
    if (!WineHostIsLinux()) {
        if (error) *error = "Wine host mode checks require a Linux/Proton host";
        return false;
    }
    std::string unix;
    if (!WineGetUnixPath(path, &unix, error)) return false;
    WineStat path_stat{};
    if (!WineStatxPath(unix.c_str(), &path_stat, error)) return false;
    if ((path_stat.mode & 0170000u) == 0120000u) {
        if (error) *error = path.string() + ": refusing a Unix symlink";
        return false;
    }
    int fd = -1;
    if (!WineHandleToFd(handle, &fd, error)) return false;
    WineStat fd_stat{};
    const bool stat_ok = WineStatxFd(fd, &fd_stat, error);
    WineFdClose(fd);
    if (!stat_ok) return false;
    if (fd_stat.inode != path_stat.inode || fd_stat.dev_major != path_stat.dev_major ||
        fd_stat.dev_minor != path_stat.dev_minor) {
        if (error) *error = path.string() + ": changed while it was being opened";
        return false;
    }
    const unsigned int wanted = directory ? 0040000u : 0100000u;
    if ((fd_stat.mode & 0170000u) != wanted) {
        if (error)
            *error = path.string() + (directory ? ": not a folder" : ": not a regular file");
        return false;
    }
    return true;
}

bool WineFdChmod(int fd, unsigned int mode, std::string* error) {
    constexpr long long kFchmod = 91;
    const long long rc = UnixSyscall2(kFchmod, fd, mode);
    if (rc < 0) {
        if (error) *error = "host fchmod failed: " + std::string(std::strerror(-rc));
        return false;
    }
    return true;
}

void WineFdClose(int fd) {
    constexpr long long kClose = 3;
    (void)UnixSyscall2(kClose, fd, 0);
}

bool WineSetHandleMode(HANDLE handle, unsigned int mode, std::string* error) {
    if (!RunningUnderWine()) return true;
    if (!WineHostIsLinux()) {
        if (error) *error = "Wine host mode checks require a Linux/Proton host";
        return false;
    }
    int fd = -1;
    if (!WineHandleToFd(handle, &fd, error)) return false;
    bool ok = WineFdChmod(fd, mode, error);
    if (ok) {
        WineStat after{};
        ok = WineStatxFd(fd, &after, error) && (after.mode & 0777u) == mode;
        if (ok) {
            // exactly the requested mode
        } else if (error && error->empty()) {
            *error = "Unix mode did not stick";
        }
    }
    WineFdClose(fd);
    return ok;
}

/* On read, only the patch-11 0640 file / 0750 folder shape is tightened. Group or world WRITE
 * is refused outright: another account may already have changed the contents. World read or
 * execute is refused too. Wine's synthetic DACL cannot see group bits, so this is the real rule. */
bool WineCheckHandleMode(HANDLE handle, unsigned int mode, std::string* error,
                         bool* tightened) {
    if (tightened) *tightened = false;
    if (!RunningUnderWine()) return true;
    if (!WineHostIsLinux()) {
        if (error) *error = "Wine host mode checks require a Linux/Proton host";
        return false;
    }
    int fd = -1;
    if (!WineHandleToFd(handle, &fd, error)) return false;
    bool ok = true;
    WineStat current{};
    if (!WineStatxFd(fd, &current, error)) {
        ok = false;
    } else {
        const unsigned int bits = current.mode & 0777u;
        if (bits == mode) {
            ok = true;
        } else if ((bits & 0022u) != 0) {
            if (error) {
                char text[32]{};
                std::snprintf(text, sizeof(text), "%04o", bits);
                *error = std::string("Unix mode is ") + text +
                         "; group or world write is not allowed (want " +
                         std::to_string(mode) + ")";
            }
            ok = false;
        } else if ((bits & 0007u) != 0) {
            if (error) {
                char text[32]{};
                std::snprintf(text, sizeof(text), "%04o", bits);
                *error = std::string("Unix mode is ") + text +
                         "; world access is not allowed (want " + std::to_string(mode) + ")";
            }
            ok = false;
        } else if (bits == (mode | 0040u) || bits == (mode | 0050u) ||
                   (mode == 00600u && bits == 00750u)) {
            ok = WineFdChmod(fd, mode, error);
            if (ok) {
                WineStat after{};
                ok = WineStatxFd(fd, &after, error) && (after.mode & 0777u) == mode;
                if (ok && tightened) *tightened = true;
            }
        } else {
            if (error) {
                char text[32]{};
                std::snprintf(text, sizeof(text), "%04o", bits);
                *error = std::string("Unix mode is ") + text + "; expected " +
                         std::to_string(mode);
            }
            ok = false;
        }
    }
    WineFdClose(fd);
    return ok;
}

bool WineCheckHandleMode(HANDLE handle, unsigned int mode, std::string* error) {
    return WineCheckHandleMode(handle, mode, error, nullptr);
}

bool WineSetDirectoryMode(const std::filesystem::path& path, unsigned int mode,
                          std::string* error) {
    if (!RunningUnderWine()) return true;
    HANDLE handle = ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                  nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        if (error) *error = "cannot open " + path.string() + ": " + LastSystemErrorText();
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const bool real = ::GetFileInformationByHandle(handle, &info) &&
                      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
    if (!real || !WineVerifyHandlePath(handle, path, true, error)) {
        ::CloseHandle(handle);
        if (real && error) *error = "refusing a symlinked secret folder";
        return false;
    }
    int fd = -1;
    bool ok = WineHandleToFd(handle, &fd, error);
    WineStat current{};
    if (ok) {
        ok = WineStatxFd(fd, &current, error);
        WineFdClose(fd);
    }
    if (ok && (current.mode & 0022u) != 0) {
        if (error) {
            char text[32]{};
            std::snprintf(text, sizeof(text), "%04o", current.mode & 0777u);
            *error = std::string("Unix mode is ") + text +
                     "; group or world write is not allowed on the secret folder";
        }
        ok = false;
    }
    if (ok && (current.mode & 0777u) != mode) {
        ok = WineSetHandleMode(handle, mode, error);
    }
    ::CloseHandle(handle);
    return ok;
}

/* A protected DACL with one full-control ACE for the token user, and an explicit owner so the
 * file owner and its ACE agree. Creating the file with this SECURITY_ATTRIBUTES applies both at
 * CREATE_NEW time, so there is no inherited-permission window and no separate ACL write. */
bool MakeOwnerOnlySecurityDescriptor(PSECURITY_DESCRIPTOR* descriptor) {
    if (!descriptor) return false;
    std::vector<unsigned char> storage;
    PSID user = nullptr;
    if (!CurrentUserSid(&storage, &user)) return false;
    LPWSTR text = nullptr;
    if (!::ConvertSidToStringSidW(user, &text)) return false;
    const std::wstring sid(text);
    ::LocalFree(text);
    const std::wstring sddl = L"O:" + sid + L"D:PAI(A;;FA;;;" + sid + L")";
    return ::ConvertStringSecurityDescriptorToSecurityDescriptorW(
               sddl.c_str(), SDDL_REVISION_1, descriptor, nullptr) != 0;
}

/* Bounds-check a SID inside [begin, end) and only then use IsValidSid /
 * GetLengthSid. The caller must already know the pointer is inside the buffer. */
bool SafeSid(const unsigned char* begin, const unsigned char* end, const void* sid_ptr,
             PSID* sid_out, DWORD* length_out) {
    if (!begin || !end || !sid_ptr || !sid_out || begin >= end) return false;
    const auto* p = static_cast<const unsigned char*>(sid_ptr);
    if (p < begin || p >= end) return false;
    const size_t available = static_cast<size_t>(end - p);
    if (available < 8) return false; // SID header: revision, count, authority
    const auto* sid = reinterpret_cast<const SID*>(p);
    const size_t sid_length = 8 + 4ull * sid->SubAuthorityCount;
    if (sid_length > available) return false;
    SID* mutable_sid = const_cast<SID*>(sid);
    if (!::IsValidSid(mutable_sid)) return false;
    if (static_cast<size_t>(::GetLengthSid(mutable_sid)) != sid_length) return false;
    *sid_out = mutable_sid;
    if (length_out) *length_out = static_cast<DWORD>(sid_length);
    return true;
}

bool IsOwnerOnlyHandle(HANDLE file, bool* tightened = nullptr,
                       std::string* mode_error = nullptr);

/* Verify a file is owned by the token's default owner and has exactly one
 * protected allow ACE for that owner with full control. A NULL DACL or any
 * inherited or foreign ACE is rejected. */
bool IsOwnerOnlyDacl(const wchar_t* path) {
    // The path-based check is used after a temp file is closed; open it without following a
    // reparse point and verify the DACL and Unix mode on that same handle.
    HANDLE file = ::CreateFileW(path, READ_CONTROL | FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const bool ok = WineVerifyHandlePath(file, path, false, nullptr) &&
                    IsOwnerOnlyHandle(file);
    ::CloseHandle(file);
    return ok;
}

/* Same rule as IsOwnerOnlyDacl(), but on an already-open handle so a path swap
 * or reparse-point race cannot substitute a different file. */
bool IsOwnerOnlyHandle(HANDLE file, bool* tightened, std::string* mode_error) {
    if (tightened) *tightened = false;
    if (::GetFileType(file) != FILE_TYPE_DISK) {
        if (mode_error) *mode_error = "not a disk file";
        return false;
    }
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PSID owner = nullptr;
    PACL dacl = nullptr;
    const DWORD rc = ::GetSecurityInfo(file, SE_FILE_OBJECT,
                                       OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                       &owner, nullptr, &dacl, nullptr, &descriptor);
    if (rc != ERROR_SUCCESS || descriptor == nullptr) {
        if (descriptor) ::LocalFree(descriptor);
        return false;
    }
    // A FAT32/exFAT volume cannot persist the DACL, even if Wine or a filter driver reports one
    // for the handle. Refuse it before the secret is trusted.
    if (!VolumeHasPersistentAcls(file)) {
        ::LocalFree(descriptor);
        return false;
    }
    const DWORD length = ::GetSecurityDescriptorLength(descriptor);
    const bool ok = length >= sizeof(SECURITY_DESCRIPTOR) &&
                    IsOwnerOnlySecurityDescriptor(descriptor, length) &&
                    WineCheckHandleMode(file, 0600, mode_error, tightened);
    ::LocalFree(descriptor);
    return ok;
}

std::filesystem::path PathFromUtf8(const std::string& path) {
    return std::filesystem::path(std::u8string(path.begin(), path.end()));
}
#else
std::filesystem::path PathFromUtf8(const std::string& path) {
    return std::filesystem::path(path);
}
#endif

} // namespace

#ifdef _WIN32
bool IsOwnerOnlySecurityDescriptor(const void* descriptor, size_t length) {
    if (!descriptor || length < sizeof(SECURITY_DESCRIPTOR)) return false;
    const auto* base = static_cast<const unsigned char*>(descriptor);
    const auto* end = base + length;
    auto* sd = static_cast<PSECURITY_DESCRIPTOR>(const_cast<void*>(descriptor));

    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    if (!::GetSecurityDescriptorControl(sd, &control, &revision)) return false;
    if ((control & SE_SELF_RELATIVE) == 0) return false;
    const bool protected_dacl = (control & SE_DACL_PROTECTED) != 0;
    const bool wine = RunningUnderWine();
    // Native Windows must have a protected DACL. Wine always returns its synthetic unprotected
    // two-ACE DACL; only that exact shape is accepted, never a loose one-ACE DACL.
    if (!protected_dacl && !wine) return false;

    PSID owner = nullptr;
    BOOL owner_defaulted = FALSE;
    if (!::GetSecurityDescriptorOwner(sd, &owner, &owner_defaulted) || !owner) return false;
    PSID owner_sid = nullptr;
    if (!SafeSid(base, end, owner, &owner_sid, nullptr)) return false;
    if (!IsThisUser(owner_sid)) return false;

    BOOL present = FALSE;
    PACL dacl = nullptr;
    BOOL dacl_defaulted = FALSE;
    if (!::GetSecurityDescriptorDacl(sd, &present, &dacl, &dacl_defaulted) || !present || !dacl)
        return false;

    const auto* dacl_bytes = reinterpret_cast<const unsigned char*>(dacl);
    if (dacl_bytes < base || dacl_bytes >= end) return false;
    const size_t dacl_available = static_cast<size_t>(end - dacl_bytes);
    if (dacl_available < sizeof(ACL)) return false;

    const WORD acl_size = dacl->AclSize;
    if (acl_size < sizeof(ACL) || static_cast<size_t>(acl_size) > dacl_available) return false;
    // IsValidAcl only walks within AclSize, which is bounded by the caller's
    // buffer above. Run it before GetAclInformation/GetAce so a malformed
    // AceCount/AceSize chain cannot make those helpers read past the DACL.
    if (!::IsValidAcl(dacl)) return false;

    ACL_SIZE_INFORMATION info{};
    if (!::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) return false;
    if (info.AclBytesInUse < sizeof(ACL) || info.AclBytesInUse > acl_size) return false;
    if (protected_dacl ? info.AceCount != 1 : info.AceCount != 2) return false;

    const auto* acl_end = dacl_bytes + info.AclBytesInUse;
    unsigned user_aces = 0, system_aces = 0;
    for (DWORD index = 0; index < info.AceCount; ++index) {
        LPVOID ace = nullptr;
        if (!::GetAce(dacl, index, &ace) || !ace) return false;
        const auto* ace_bytes = static_cast<const unsigned char*>(ace);
        if (ace_bytes < dacl_bytes + sizeof(ACL) || ace_bytes >= acl_end) return false;
        if (static_cast<size_t>(acl_end - ace_bytes) < sizeof(ACE_HEADER)) return false;

        const auto* header = reinterpret_cast<const ACE_HEADER*>(ace_bytes);
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) return false;
        if ((header->AceFlags & INHERITED_ACE) != 0) return false;
        if (header->AceSize < sizeof(ACE_HEADER)) return false;
        if (static_cast<size_t>(header->AceSize) >
            static_cast<size_t>(acl_end - ace_bytes)) {
            return false;
        }

        const size_t prefix = FIELD_OFFSET(ACCESS_ALLOWED_ACE, SidStart);
        if (header->AceSize < prefix + 8) return false; // minimum SID header
        const auto* allowed = reinterpret_cast<const ACCESS_ALLOWED_ACE*>(ace_bytes);
        if ((allowed->Mask & FILE_ALL_ACCESS) != FILE_ALL_ACCESS) return false;

        const auto* ace_end = ace_bytes + header->AceSize;
        PSID ace_sid = nullptr;
        DWORD ace_sid_length = 0;
        if (!SafeSid(ace_bytes, ace_end, &allowed->SidStart, &ace_sid, &ace_sid_length))
            return false;
        if (prefix + ace_sid_length > header->AceSize) return false;
        if (IsThisUser(ace_sid)) {
            ++user_aces;
        } else if (!protected_dacl && IsSystemSid(ace_sid)) {
            ++system_aces;
        } else {
            return false;
        }
    }
    return user_aces == 1 && (protected_dacl ? system_aces == 0 : system_aces == 1);
}
#endif

bool Startup(std::string* error) {
#ifdef _WIN32
    WSADATA data{};
    const int rc = WSAStartup(MAKEWORD(2, 2), &data);
    if (rc != 0) {
        if (error) *error = "WSAStartup failed: " + ErrorText(rc);
        return false;
    }
#else
    std::signal(SIGPIPE, SIG_IGN);
#endif
    return true;
}

void Cleanup() {
#ifdef _WIN32
    WSACleanup();
#endif
}

void StopFlag::Set() noexcept {
#ifdef _WIN32
    flag_.store(true, std::memory_order_relaxed);
#else
    flag_ = 1;
#endif
}

bool StopFlag::IsSet() const noexcept {
#ifdef _WIN32
    return flag_.load(std::memory_order_relaxed);
#else
    return flag_ != 0;
#endif
}

bool IsValid(Socket fd) {
    return fd != kInvalidSocket;
}

Socket CreateTcp() {
    return ::socket(AF_INET, SOCK_STREAM, 0);
}

Socket CreateUdp() {
    const Socket fd = ::socket(AF_INET, SOCK_DGRAM, 0);
#ifdef _WIN32
    if (fd != kInvalidSocket) {
        // Windows otherwise reports an ICMP port-unreachable as WSAECONNRESET on
        // the next recvfrom(), which would disturb STUN and discovery loops.
        BOOL disabled = FALSE;
        DWORD returned = 0;
        (void)::WSAIoctl(fd, SIO_UDP_CONNRESET, &disabled, sizeof(disabled), nullptr, 0,
                         &returned, nullptr, nullptr);
    }
#endif
    return fd;
}

bool SetNonBlocking(Socket fd, std::string* error) {
#ifdef _WIN32
    u_long enabled = 1;
    if (::ioctlsocket(fd, FIONBIO, &enabled) != 0) {
        if (error) *error = LastSocketErrorText();
        return false;
    }
#else
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        if (error) *error = LastSocketErrorText();
        return false;
    }
#endif
    return true;
}

bool SetReuseAddress(Socket fd, std::string* error) {
#ifdef _WIN32
    // Windows SO_REUSEADDR lets another socket bind the same port. Exclusive
    // binding is the safe listener behaviour and matches POSIX reuse intent.
    return SetSockOptInt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1, error);
#else
    return SetSockOptInt(fd, SOL_SOCKET, SO_REUSEADDR, 1, error);
#endif
}

bool SetReusePort(Socket fd, std::string* error) {
#ifdef _WIN32
    (void)fd;
    (void)error;
    return true;
#else
#ifdef SO_REUSEPORT
    return SetSockOptInt(fd, SOL_SOCKET, SO_REUSEPORT, 1, error);
#else
    (void)fd;
    (void)error;
    return true;
#endif
#endif
}

bool SetBroadcast(Socket fd, std::string* error) {
    return SetSockOptInt(fd, SOL_SOCKET, SO_BROADCAST, 1, error);
}

bool SetNoDelay(Socket fd, std::string* error) {
    return SetSockOptInt(fd, IPPROTO_TCP, TCP_NODELAY, 1, error);
}

bool Bind(Socket fd, const sockaddr_in& addr, std::string* error) {
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (error) *error = LastSocketErrorText();
        return false;
    }
    return true;
}

bool Listen(Socket fd, int backlog, std::string* error) {
    if (::listen(fd, backlog) != 0) {
        if (error) *error = LastSocketErrorText();
        return false;
    }
    return true;
}

bool Connect(Socket fd, const sockaddr_in& addr, std::string* error) {
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (error) *error = LastSocketErrorText();
        return false;
    }
    return true;
}

bool LocalAddress(Socket fd, sockaddr_in* out, std::string* error) {
    if (!out) return false;
    NativeSockLen length = sizeof(*out);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(out), &length) != 0) {
        if (error) *error = LastSocketErrorText();
        return false;
    }
    return true;
}

Socket Accept(Socket listener, sockaddr_in* peer, std::string* error) {
    sockaddr_in local_peer{};
    NativeSockLen length = sizeof(local_peer);
    const Socket fd =
        ::accept(listener, reinterpret_cast<sockaddr*>(&local_peer), &length);
    if (!IsValid(fd)) {
        if (error) *error = LastSocketErrorText();
        return kInvalidSocket;
    }
    if (peer) *peer = local_peer;
    return fd;
}

int Send(Socket fd, const void* data, size_t size) {
#ifdef _WIN32
    return ::send(fd, reinterpret_cast<const char*>(data), static_cast<int>(size), 0);
#else
    return static_cast<int>(::send(fd, data, size, MSG_NOSIGNAL));
#endif
}

int Recv(Socket fd, void* data, size_t size) {
#ifdef _WIN32
    return ::recv(fd, reinterpret_cast<char*>(data), static_cast<int>(size), 0);
#else
    return static_cast<int>(::recv(fd, data, size, 0));
#endif
}

int SendTo(Socket fd, const void* data, size_t size, const sockaddr_in& to) {
#ifdef _WIN32
    return ::sendto(fd, reinterpret_cast<const char*>(data), static_cast<int>(size), 0,
                    reinterpret_cast<const sockaddr*>(&to), sizeof(to));
#else
    return static_cast<int>(::sendto(fd, data, size, MSG_NOSIGNAL,
                                     reinterpret_cast<const sockaddr*>(&to), sizeof(to)));
#endif
}

int RecvFrom(Socket fd, void* data, size_t size, sockaddr_in* from) {
    sockaddr_in local_from{};
    NativeSockLen length = sizeof(local_from);
#ifdef _WIN32
    const int result = ::recvfrom(fd, reinterpret_cast<char*>(data), static_cast<int>(size), 0,
                                  reinterpret_cast<sockaddr*>(&local_from), &length);
#else
    const int result = static_cast<int>(
        ::recvfrom(fd, data, size, 0, reinterpret_cast<sockaddr*>(&local_from), &length));
#endif
    if (result >= 0 && from) *from = local_from;
    return result;
}

bool Poll(std::vector<PollItem>& items, int timeout_ms, int* error_code, std::string* error) {
    if (error_code) *error_code = 0;
    for (PollItem& item : items) {
        item.readable = item.writable = item.error = item.hangup = false;
    }
#ifdef _WIN32
    std::vector<WSAPOLLFD> polled;
    polled.reserve(items.size());
    for (const PollItem& item : items) {
        WSAPOLLFD entry{};
        entry.fd = item.fd;
        entry.events = static_cast<SHORT>((item.want_read ? POLLRDNORM : 0) |
                                          (item.want_write ? POLLWRNORM : 0));
        polled.push_back(entry);
    }
    const int ready = ::WSAPoll(polled.data(), static_cast<ULONG>(polled.size()), timeout_ms);
    if (ready == SOCKET_ERROR) {
        const int code = GetSocketError();
        if (error_code) *error_code = code;
        if (error) *error = ErrorText(code);
        return false;
    }
    for (size_t i = 0; i < items.size() && i < polled.size(); ++i) {
        const SHORT re = polled[i].revents;
        items[i].readable = (re & (POLLRDNORM | POLLIN)) != 0;
        items[i].writable = (re & (POLLWRNORM | POLLOUT)) != 0;
        items[i].error = (re & (POLLERR | POLLNVAL)) != 0;
        items[i].hangup = (re & POLLHUP) != 0;
    }
#else
    std::vector<pollfd> polled;
    polled.reserve(items.size());
    for (const PollItem& item : items) {
        pollfd entry{};
        entry.fd = item.fd;
        entry.events = static_cast<short>((item.want_read ? POLLIN : 0) |
                                          (item.want_write ? POLLOUT : 0));
        polled.push_back(entry);
    }
    const int ready = ::poll(polled.data(), polled.size(), timeout_ms);
    if (ready < 0) {
        const int code = GetSocketError();
        if (error_code) *error_code = code;
        if (error) *error = ErrorText(code);
        return false;
    }
    for (size_t i = 0; i < items.size() && i < polled.size(); ++i) {
        const short re = polled[i].revents;
        items[i].readable = (re & (POLLIN | POLLRDNORM | POLLHUP | POLLERR)) != 0;
        items[i].writable = (re & (POLLOUT | POLLWRNORM | POLLERR)) != 0;
        items[i].error = (re & (POLLERR | POLLNVAL)) != 0;
        items[i].hangup = (re & POLLHUP) != 0;
    }
#endif
    return true;
}

void Close(Socket fd) {
    if (!IsValid(fd)) return;
#ifdef _WIN32
    ::closesocket(fd);
#else
    ::close(fd);
#endif
}

void ShutdownBoth(Socket fd) {
    if (!IsValid(fd)) return;
#ifdef _WIN32
    ::shutdown(fd, SD_BOTH);
#else
    ::shutdown(fd, SHUT_RDWR);
#endif
}

int GetSocketError() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

bool WouldBlock(int error) {
#ifdef _WIN32
    return error == WSAEWOULDBLOCK;
#else
    return error == EAGAIN || error == EWOULDBLOCK;
#endif
}

bool Interrupted(int error) {
#ifdef _WIN32
    return error == WSAEINTR;
#else
    return error == EINTR;
#endif
}

std::string ErrorText(int error) {
#ifdef _WIN32
    if (error == 0) return "success";
    LPSTR buffer = nullptr;
    const DWORD length = ::FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, static_cast<DWORD>(error), 0, reinterpret_cast<LPSTR>(&buffer), 0, nullptr);
    std::string text = length && buffer ? std::string(buffer, length) : std::string{};
    if (buffer) ::LocalFree(buffer);
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' '))
        text.pop_back();
    if (text.empty()) return "socket error " + std::to_string(error);
    return text;
#else
    return std::strerror(error);
#endif
}

std::string LastSocketErrorText() {
    return ErrorText(GetSocketError());
}

bool ParseIPv4(const std::string& text, in_addr* out) {
    if (!out) return false;
#ifdef _WIN32
    return ::InetPtonA(AF_INET, text.c_str(), out) == 1;
#else
    return ::inet_pton(AF_INET, text.c_str(), out) == 1;
#endif
}

std::string IPv4ToString(const in_addr& addr) {
    char buffer[INET_ADDRSTRLEN] = {};
#ifdef _WIN32
    if (!::InetNtopA(AF_INET, &addr, buffer, sizeof(buffer))) return {};
#else
    if (!::inet_ntop(AF_INET, &addr, buffer, sizeof(buffer))) return {};
#endif
    return buffer;
}

bool IsLoopbackAddress(const std::string& text) {
    if (text == "localhost") return true;
    in_addr addr{};
    if (!ParseIPv4(text, &addr)) return false;
    return (ntohl(addr.s_addr) >> 24) == 127;
}

std::string Hostname() {
    char buffer[256] = {};
#ifdef _WIN32
    if (::gethostname(buffer, sizeof(buffer) - 1) == 0 && buffer[0]) return buffer;
#else
    if (::gethostname(buffer, sizeof(buffer) - 1) == 0 && buffer[0]) return buffer;
#endif
    return "gvnet-server";
}

bool RandomBytes(void* out, size_t len) {
    if (len == 0) return true;
#ifdef _WIN32
    return ::BCryptGenRandom(nullptr, static_cast<PUCHAR>(out), static_cast<ULONG>(len),
                            BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
#else
    auto* p = static_cast<unsigned char*>(out);
#ifdef __linux__
    // getrandom(2) has no /dev dependency, so the server also works in a minimal chroot.
    while (len != 0) {
        const ssize_t n = ::getrandom(p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == ENOSYS) break; // old kernel: fall back to /dev/urandom
            return false;
        }
        p += n;
        len -= static_cast<size_t>(n);
    }
    if (len == 0) return true;
#endif
    int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    while (len != 0) {
        const ssize_t n = ::read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (n == 0) {
            ::close(fd);
            return false;
        }
        p += n;
        len -= static_cast<size_t>(n);
    }
    ::close(fd);
    return true;
#endif
}

std::string LowerCopy(const std::string& text) {
    std::string out = text;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

bool VpnInterfaceName(const std::string& name) {
    const std::string n = LowerCopy(name);
    return n.rfind("tailscale", 0) == 0 || n.rfind("zt", 0) == 0 ||
           n.rfind("wg", 0) == 0 || n.rfind("utun", 0) == 0 ||
           n.rfind("tun", 0) == 0 || n.rfind("tap", 0) == 0;
}

bool PrivateV4(const std::uint8_t* b) {
    return b[0] == 127 || (b[0] == 169 && b[1] == 254) || b[0] == 10 ||
           (b[0] == 172 && b[1] >= 16 && b[1] <= 31) ||
           (b[0] == 192 && b[1] == 168);
}

bool PrivateV6(const std::uint8_t* b) {
    static const std::uint8_t loopback[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                                              0, 0, 0, 0, 0, 0, 0, 1};
    if (std::memcmp(b, loopback, sizeof(loopback)) == 0) return true;
    if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) return true;
    return (b[0] & 0xfe) == 0xfc;
}

bool PrefixMatchBytes(const std::uint8_t* a, const std::uint8_t* net, size_t bytes,
                      unsigned prefix) {
    if (prefix > bytes * 8) return false;
    const size_t whole = prefix / 8;
    if (whole != 0 && std::memcmp(a, net, whole) != 0) return false;
    const unsigned bits = prefix % 8;
    if (bits == 0) return true;
    const std::uint8_t mask = static_cast<std::uint8_t>(0xFFu << (8 - bits));
    return (a[whole] & mask) == (net[whole] & mask);
}

// Trust only the address that actually belongs to the matched route's subnet. A private alias
// elsewhere on the same NIC (for example 192.168.50.1/24 next to a public 203.0.113.1/24) does
// not make the public on-link neighbours local. CGNAT is only trusted for VPN-class interfaces.
bool AddressesTrustPrefix(const std::vector<InterfaceAddress>& addresses, int family,
                          const std::string& destination, unsigned prefix_len, bool vpn) {
    if (vpn) return true;
    const size_t bytes = family == AF_INET ? 4 : 16;
    if (prefix_len == 0 || prefix_len > bytes * 8) return false;
    std::array<std::uint8_t, 16> dest{};
    const int af = family == AF_INET ? AF_INET : AF_INET6;
    if (inet_pton(af, destination.c_str(), dest.data()) != 1) return false;
    for (const auto& address : addresses) {
        if (address.family != family) continue;
        if (!PrefixMatchBytes(address.addr.data(), dest.data(), bytes, prefix_len)) continue;
        if (family == AF_INET && PrivateV4(address.addr.data())) return true;
        if (family == AF_INET6 && PrivateV6(address.addr.data())) return true;
    }
    return false;
}

#ifndef _WIN32
std::vector<InterfaceAddress> InterfaceAddresses(const std::string& name) {
    std::vector<InterfaceAddress> out;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_name || name != i->ifa_name || !i->ifa_addr) continue;
        InterfaceAddress entry;
        if (i->ifa_addr->sa_family == AF_INET) {
            const auto* sin = reinterpret_cast<const sockaddr_in*>(i->ifa_addr);
            entry.family = AF_INET;
            std::memcpy(entry.addr.data(), &sin->sin_addr, 4);
            out.push_back(entry);
        } else if (i->ifa_addr->sa_family == AF_INET6) {
            const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(i->ifa_addr);
            entry.family = AF_INET6;
            std::memcpy(entry.addr.data(), &sin6->sin6_addr, 16);
            out.push_back(entry);
        }
    }
    freeifaddrs(list);
    return out;
}
#endif

#ifndef _WIN32
bool ReadRoomCodesFile(const std::string& path, std::string* out, std::string* error) {
    if (out) out->clear();
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
#ifdef O_NONBLOCK
    // A FIFO must not block startup; fstat() below rejects anything non-regular.
    flags |= O_NONBLOCK;
#endif
    const int fd = ::open(path.c_str(), flags);
    if (fd < 0) {
        if (error) *error = "cannot open " + path + ": " + LastSystemErrorText();
        return false;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        if (error) *error = "cannot fstat " + path + ": " + LastSystemErrorText();
        ::close(fd);
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        if (error) *error = path + " is not a regular file";
        ::close(fd);
        return false;
    }
    if (st.st_uid != ::geteuid()) {
        if (error) {
            *error = path + " is owned by uid " + std::to_string(st.st_uid) + ", expected " +
                     std::to_string(::geteuid());
        }
        ::close(fd);
        return false;
    }
    if ((st.st_mode & 077u) != 0) {
        char mode[8]{};
        std::snprintf(mode, sizeof(mode), "%04o", static_cast<unsigned>(st.st_mode & 07777));
        if (error)
            *error = path + " has mode " + mode + "; must be 0600 (run: chmod 600 \"" + path + "\")";
        ::close(fd);
        return false;
    }
    std::string data;
    char buffer[4096];
    for (;;) {
        const ssize_t read = ::read(fd, buffer, sizeof(buffer));
        if (read < 0) {
            if (errno == EINTR) continue;
            if (error) *error = "cannot read " + path + ": " + LastSystemErrorText();
            ::close(fd);
            return false;
        }
        if (read == 0) break;
        data.append(buffer, static_cast<size_t>(read));
        if (data.size() > 256 * 1024) {
            if (error) *error = path + " is too large (limit 256 KiB)";
            ::close(fd);
            return false;
        }
    }
    ::close(fd);
    if (out) *out = std::move(data);
    return true;
}

bool WriteNewSecretFile(const std::string& path, const std::string& body, std::string* error) {
    const std::filesystem::path native(path);
    const std::filesystem::path parent = native.parent_path();
    if (!parent.empty()) {
        std::error_code exists_ec;
        const bool existed = std::filesystem::exists(parent, exists_ec);
        if (exists_ec) {
            if (error)
                *error = "cannot inspect " + parent.string() + ": " + exists_ec.message();
            return false;
        }
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            if (error) *error = "cannot create " + parent.string() + ": " + ec.message();
            return false;
        }
        // Only a directory this call created is tightened. --room-code-out may name a shared
        // user-owned parent; changing that parent is not ours to do.
        if (!existed) {
            if (::chmod(parent.c_str(), 0700) != 0) {
                if (error)
                    *error = "cannot set mode 0700 on created folder " + parent.string() + ": " +
                             LastSystemErrorText();
                return false;
            }
            struct stat parent_stat {};
            if (::stat(parent.c_str(), &parent_stat) != 0 ||
                (parent_stat.st_mode & 0777) != 0700) {
                if (error)
                    *error = "the filesystem did not keep mode 0700 on " + parent.string();
                return false;
            }
        }
    }
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int fd = ::open(path.c_str(), flags, 0600);
    if (fd < 0) {
        if (error) *error = "cannot create " + path + ": " + LastSystemErrorText();
        return false;
    }
    if (::fchmod(fd, 0600) != 0) {
        if (error) *error = "cannot set mode 0600 on " + path + ": " + LastSystemErrorText();
        ::close(fd);
        ::unlink(path.c_str());
        return false;
    }
    struct stat created_stat {};
    if (::fstat(fd, &created_stat) != 0 || (created_stat.st_mode & 0777) != 0600) {
        if (error) *error = "the filesystem did not keep mode 0600 on " + path;
        ::close(fd);
        ::unlink(path.c_str());
        return false;
    }
    size_t written = 0;
    while (written < body.size()) {
        const ssize_t n = ::write(fd, body.data() + written, body.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (error) *error = "cannot write " + path + ": " + LastSystemErrorText();
            ::close(fd);
            ::unlink(path.c_str());
            return false;
        }
        written += static_cast<size_t>(n);
    }
    if (::close(fd) != 0) {
        if (error) *error = "cannot close " + path + ": " + LastSystemErrorText();
        ::unlink(path.c_str());
        return false;
    }
    return true;
}
#else
bool ReadRoomCodesFile(const std::string& path, std::string* out, std::string* error) {
    if (out) out->clear();
    const std::filesystem::path native = PathFromUtf8(path);
    HANDLE file = ::CreateFileW(native.c_str(),
                                GENERIC_READ | READ_CONTROL | FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error) *error = "cannot open " + path + ": " + LastSystemErrorText();
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(file, &info)) {
        if (error) *error = "cannot stat " + path + ": " + LastSystemErrorText();
        ::CloseHandle(file);
        return false;
    }
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        ::GetFileType(file) != FILE_TYPE_DISK) {
        if (error) *error = path + " is not a regular file (reparse point or non-disk)";
        ::CloseHandle(file);
        return false;
    }
    if (!WineVerifyHandlePath(file, native, false, error)) {
        ::CloseHandle(file);
        return false;
    }
    // Owner and DACL are checked on this handle, not by path: the file must be owned by the
    // current token user and have a protected DACL with exactly its full-control ACE (the same
    // rule as the status file). No Everyone/Users/Authenticated Users/Administrators ACE.
    bool tightened = false;
    std::string mode_error;
    if (!IsOwnerOnlyHandle(file, &tightened, &mode_error)) {
        if (error) {
            if (!mode_error.empty()) {
                *error = path + ": " + mode_error +
                         "; fix it with chmod 600 on Wine/Proton or icacls on native Windows";
            } else {
                *error = path +
                         " is not owned by the current user or its DACL is not owner-only; create "
                         "it with: icacls \"" +
                         path + "\" /inheritance:r /grant:r \"%USERNAME%\":F";
            }
        }
        ::CloseHandle(file);
        return false;
    }
    if (tightened) {
        std::fprintf(stderr,
                     "gvnet: warning: %s was group-readable; it was tightened to 0600. Rotate "
                     "your room code if it was shared.\n",
                     path.c_str());
    }
    std::vector<char> buffer(256 * 1024);
    DWORD read = 0;
    const BOOL ok = ::ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read,
                               nullptr);
    ::CloseHandle(file);
    if (!ok) {
        if (error) *error = "cannot read " + path + ": " + LastSystemErrorText();
        return false;
    }
    if (out) out->assign(buffer.data(), static_cast<size_t>(read));
    return true;
}

bool WriteNewSecretFile(const std::string& path, const std::string& body, std::string* error) {
    const std::filesystem::path native = PathFromUtf8(path);
    const std::filesystem::path parent = native.parent_path();
    bool parent_created = false;
    if (!parent.empty()) {
        std::error_code exists_ec;
        parent_created = !std::filesystem::exists(parent, exists_ec);
        if (exists_ec) {
            if (error)
                *error = "cannot inspect " + parent.string() + ": " + exists_ec.message();
            return false;
        }
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            if (error) *error = "cannot create " + parent.string() + ": " + ec.message();
            return false;
        }
        if (parent_created) {
            std::string dir_error;
            if (!WineSetDirectoryMode(parent, 0700, &dir_error)) {
                if (error) *error = dir_error;
                return false;
            }
        }
    }
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!MakeOwnerOnlySecurityDescriptor(&descriptor)) {
        if (error) *error = "cannot build the owner-only room-code file DACL";
        return false;
    }
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = descriptor;
    attributes.bInheritHandle = FALSE;
    HANDLE file = ::CreateFileW(
        native.c_str(), GENERIC_WRITE | READ_CONTROL | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &attributes, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    const DWORD create_error = ::GetLastError();
    ::LocalFree(descriptor);
    if (file == INVALID_HANDLE_VALUE) {
        ::SetLastError(create_error);
        if (error) *error = "cannot create " + path + ": " + LastSystemErrorText();
        return false;
    }
    // The path may be a raw Unix symlink that Wine followed despite the reparse flag.
    std::string chmod_error;
    if (!WineVerifyHandlePath(file, native, false, &chmod_error)) {
        if (error) *error = chmod_error;
        ::CloseHandle(file);
        ::DeleteFileW(native.c_str());
        return false;
    }
    // Set and verify the Unix mode on this exact handle before the secret is written, then
    // confirm the protected owner-only DACL and mode together.
    if (!WineSetHandleMode(file, 0600, &chmod_error)) {
        if (error) *error = chmod_error;
        ::CloseHandle(file);
        ::DeleteFileW(native.c_str());
        return false;
    }
    if (!IsOwnerOnlyHandle(file)) {
        if (error) *error = path + " was created with a DACL or Unix mode that is not owner-only";
        ::CloseHandle(file);
        ::DeleteFileW(native.c_str());
        return false;
    }
    DWORD written = 0;
    const BOOL ok = ::WriteFile(file, body.data(), static_cast<DWORD>(body.size()), &written,
                                nullptr);
    ::CloseHandle(file);
    if (!ok || written != body.size()) {
        if (error) *error = "cannot write " + path + ": " + LastSystemErrorText();
        ::DeleteFileW(native.c_str());
        return false;
    }
    return true;
}
#endif



#ifdef _WIN32
bool VpnDescription(const std::wstring& description) {
    std::wstring d = description;
    std::transform(d.begin(), d.end(), d.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return d.find(L"tailscale") != std::wstring::npos ||
           d.find(L"zerotier") != std::wstring::npos ||
           d.find(L"wireguard") != std::wstring::npos ||
           d.find(L"wintun") != std::wstring::npos ||
           d.find(L"openvpn") != std::wstring::npos ||
           d.find(L"tap-windows") != std::wstring::npos ||
           d.find(L"vpn") != std::wstring::npos;
}

bool NextHopUnspecified(const SOCKADDR_INET& next) {
    if (next.si_family == AF_UNSPEC) return true;
    if (next.si_family == AF_INET) return next.Ipv4.sin_addr.S_un.S_addr == 0;
    if (next.si_family == AF_INET6) {
        static const IN6_ADDR zero{};
        return std::memcmp(&next.Ipv6.sin6_addr, &zero, sizeof(zero)) == 0;
    }
    return true;
}
#endif

#ifdef __linux__
bool AddRouteAttr(nlmsghdr* nlh, size_t max, int type, const void* data, size_t len) {
    const size_t needed = NLMSG_ALIGN(nlh->nlmsg_len) + RTA_ALIGN(RTA_LENGTH(len));
    if (needed > max) return false;
    auto* attr = reinterpret_cast<rtattr*>(reinterpret_cast<char*>(nlh) +
                                           NLMSG_ALIGN(nlh->nlmsg_len));
    attr->rta_type = static_cast<unsigned short>(type);
    attr->rta_len = static_cast<unsigned short>(RTA_LENGTH(len));
    std::memcpy(RTA_DATA(attr), data, len);
    nlh->nlmsg_len = static_cast<unsigned int>(needed);
    return true;
}

// RTM_GETROUTE answers with the destination length the caller asked for, not the matched
// route's prefix, so a VPN /0 or /1 cannot be detected from that reply alone. Dump the table the
// lookup used and find the longest-prefix route that actually contains the destination. This is
// what keeps a Tailscale exit-node full tunnel from making every source LOCAL while a tailnet
// /32 peer stays LOCAL even when an exit node is also installed.
bool RouteTableLookup(unsigned table, int family, const std::uint8_t* destination,
                      unsigned* prefix_len, bool* on_link) {
    const int fd = ::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) return false;
    timeval timeout{};
    timeout.tv_usec = 150'000;
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    struct Request {
        nlmsghdr nlh;
        rtmsg rtm;
        char attributes[32];
    } request{};
    request.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(rtmsg));
    request.nlh.nlmsg_type = RTM_GETROUTE;
    request.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    request.nlh.nlmsg_seq = 2;
    request.rtm.rtm_family = static_cast<unsigned char>(family);
    // A table filter on RTM_GETROUTE dumps is not honoured consistently. `table == 0` asks for
    // every table (the caller wants the longest-prefix match across policy tables); otherwise
    // dump all and filter by rtm_table/RTA_TABLE below.
    request.rtm.rtm_table = RT_TABLE_UNSPEC;
    if (table != 0 &&
        !AddRouteAttr(&request.nlh, sizeof(request), RTA_TABLE, &table, sizeof(table))) {
        ::close(fd);
        return false;
    }
    sockaddr_nl kernel{};
    kernel.nl_family = AF_NETLINK;
    if (::sendto(fd, &request, request.nlh.nlmsg_len, 0,
                 reinterpret_cast<sockaddr*>(&kernel), sizeof(kernel)) < 0) {
        ::close(fd);
        return false;
    }
    const unsigned addr_bytes = family == AF_INET ? 4 : 16;
    unsigned best_prefix = 0;
    bool best_on_link = false;
    bool found = false;
    bool saw_done = false;
    std::array<char, 16384> response{};
    for (int round = 0; round < 64 && !saw_done; ++round) {
        const ssize_t received = ::recv(fd, response.data(), response.size(), 0);
        if (received <= 0) break;
        int remaining_bytes = static_cast<int>(received);
        for (nlmsghdr* nlh = reinterpret_cast<nlmsghdr*>(response.data());
             NLMSG_OK(nlh, static_cast<unsigned int>(remaining_bytes));
             nlh = NLMSG_NEXT(nlh, remaining_bytes)) {
            if (nlh->nlmsg_type == NLMSG_DONE) {
                saw_done = true;
                break;
            }
            if (nlh->nlmsg_type != RTM_NEWROUTE) continue;
            const auto* rtm = static_cast<const rtmsg*>(NLMSG_DATA(nlh));
            if (rtm->rtm_family != family || rtm->rtm_type != RTN_UNICAST) continue;
            std::array<std::uint8_t, 16> network{};
            bool gateway = false;
            bool multipath = false;
            bool wrong_table = false;
            int attr_bytes = RTM_PAYLOAD(nlh);
            for (rtattr* attr = RTM_RTA(rtm); RTA_OK(attr, attr_bytes);
                 attr = RTA_NEXT(attr, attr_bytes)) {
                if (attr->rta_type == RTA_DST &&
                    RTA_PAYLOAD(attr) >= addr_bytes) {
                    std::memcpy(network.data(), RTA_DATA(attr), addr_bytes);
                }
                if (attr->rta_type == RTA_GATEWAY) gateway = true;
                if (attr->rta_type == RTA_MULTIPATH) multipath = true;
                if (attr->rta_type == RTA_TABLE && RTA_PAYLOAD(attr) >= sizeof(unsigned)) {
                    unsigned row_table = 0;
                    std::memcpy(&row_table, RTA_DATA(attr), sizeof(row_table));
                    wrong_table = row_table != table;
                }
            }
            if ((table != 0 && rtm->rtm_table != 0 && rtm->rtm_table != table) ||
                (table != 0 && wrong_table) || multipath ||
                rtm->rtm_dst_len > addr_bytes * 8) {
                continue;
            }
            // Prefix containment (network and destination in host byte order bytes).
            const unsigned whole = rtm->rtm_dst_len / 8;
            const unsigned bits = rtm->rtm_dst_len % 8;
            bool contains = std::memcmp(destination, network.data(), whole) == 0;
            if (contains && bits != 0) {
                const std::uint8_t mask = static_cast<std::uint8_t>(0xFFu << (8 - bits));
                contains = (destination[whole] & mask) == (network[whole] & mask);
            }
            if (!contains) continue;
            if (!found || rtm->rtm_dst_len > best_prefix) {
                found = true;
                best_prefix = rtm->rtm_dst_len;
                best_on_link = !gateway;
            }
        }
    }
    ::close(fd);
    if (!found) return false;
    *prefix_len = best_prefix;
    *on_link = best_on_link;
    return true;
}
#endif

bool ContainerProbeHits(const ContainerProbe& probe) {
    if (probe.containerenv || probe.dockerenv || probe.systemd_container ||
        probe.proc1_container_env || probe.kubernetes_env || probe.kubernetes_secret ||
        probe.lxc_dev || probe.wsl_osrelease || probe.wsl_run) {
        return true;
    }
    const std::string cgroup = LowerCopy(probe.cgroup);
    for (const char* marker : {"docker", "libpod", "kubepods", "containerd", "lxc", "machine-",
                               "nspawn", "kubelet"}) {
        if (cgroup.find(marker) != std::string::npos) return true;
    }
    return false;
}

bool InContainer() {
#ifdef _WIN32
    return false;
#else
#if defined(GVNET_TEST_ALLOW_HOST_OVERRIDE)
    // Compiled only into the test build configured by the security suite, which runs inside
    // Podman. It lets LAN scenarios exercise native host classification.
    if (const char* env = std::getenv("GVNET_TEST_ASSUME_HOST"); env && *env &&
        std::strcmp(env, "0") != 0) {
        return false;
    }
#endif
    ContainerProbe probe;
    probe.containerenv = ::access("/run/.containerenv", F_OK) == 0;
    probe.dockerenv = ::access("/.dockerenv", F_OK) == 0;
    probe.systemd_container = ::access("/run/systemd/container", F_OK) == 0;
    probe.kubernetes_secret = ::access("/var/run/secrets/kubernetes.io", F_OK) == 0;
    probe.lxc_dev = ::access("/dev/.lxc", F_OK) == 0 || ::access("/dev/lxd", F_OK) == 0;
    probe.wsl_run = ::access("/run/WSL", F_OK) == 0;
    if (const char* env = std::getenv("KUBERNETES_SERVICE_HOST"); env && *env)
        probe.kubernetes_env = true;

    std::string text;
    std::string error;
    if (ReadTextFile("/proc/1/environ", 256 * 1024, &text, &error) &&
        text.find("container=") != std::string::npos) {
        probe.proc1_container_env = true;
    }
    if (ReadTextFile("/proc/1/cgroup", 256 * 1024, &text, &error)) probe.cgroup = text;
    if (ReadTextFile("/proc/sys/kernel/osrelease", 4096, &text, &error)) {
        const std::string release = LowerCopy(text);
        if (release.find("microsoft") != std::string::npos ||
            release.find("wsl") != std::string::npos) {
            probe.wsl_osrelease = true;
        }
    }
    return ContainerProbeHits(probe);
#endif
}

RouteInfo QueryRoute(const std::string& ip) {
    RouteInfo info;
#ifdef _WIN32
    SOCKADDR_INET dest{};
    if (inet_pton(AF_INET, ip.c_str(), &dest.Ipv4.sin_addr) == 1) {
        dest.si_family = AF_INET;
    } else if (inet_pton(AF_INET6, ip.c_str(), &dest.Ipv6.sin6_addr) == 1) {
        dest.si_family = AF_INET6;
    } else {
        return info;
    }
    MIB_IPFORWARD_ROW2 row{};
    SOCKADDR_INET best{};
    if (::GetBestRoute2(nullptr, 0, nullptr, &dest, 0, &row, &best) != NO_ERROR) return info;
    info.found = true;
    info.prefix_len = row.DestinationPrefix.PrefixLength;
    info.on_link = NextHopUnspecified(row.NextHop);

    ULONG size = 16 * 1024;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                        GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_PREFIX;
    std::vector<unsigned char> buffer;
    IP_ADAPTER_ADDRESSES* addresses = nullptr;
    for (int attempt = 0; attempt < 3; ++attempt) {
        buffer.resize(size);
        addresses = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
        const ULONG rc = ::GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, addresses, &size);
        if (rc == NO_ERROR) break;
        if (rc != ERROR_BUFFER_OVERFLOW) {
            addresses = nullptr;
            break;
        }
        addresses = nullptr;
    }
    if (addresses) {
        for (IP_ADAPTER_ADDRESSES* adapter = addresses; adapter; adapter = adapter->Next) {
            if (adapter->IfIndex != row.InterfaceIndex) continue;
            info.interface_name = "windows-if-" + std::to_string(row.InterfaceIndex);
            info.vpn_interface =
                adapter->IfType == IF_TYPE_TUNNEL || adapter->IfType == IF_TYPE_PPP ||
                (adapter->Description && VpnDescription(adapter->Description)) ||
                (adapter->FriendlyName && VpnDescription(adapter->FriendlyName));
            std::vector<InterfaceAddress> local_addrs;
            for (IP_ADAPTER_UNICAST_ADDRESS* unicast = adapter->FirstUnicastAddress; unicast;
                 unicast = unicast->Next) {
                if (!unicast->Address.lpSockaddr) continue;
                InterfaceAddress entry;
                if (unicast->Address.lpSockaddr->sa_family == AF_INET) {
                    const auto* sin =
                        reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
                    entry.family = AF_INET;
                    std::memcpy(entry.addr.data(), &sin->sin_addr, 4);
                    local_addrs.push_back(entry);
                } else if (unicast->Address.lpSockaddr->sa_family == AF_INET6) {
                    const auto* sin6 =
                        reinterpret_cast<const sockaddr_in6*>(unicast->Address.lpSockaddr);
                    entry.family = AF_INET6;
                    std::memcpy(entry.addr.data(), &sin6->sin6_addr, 16);
                    local_addrs.push_back(entry);
                }
            }
            info.local_interface =
                AddressesTrustPrefix(local_addrs, dest.si_family, ip, info.prefix_len,
                                     info.vpn_interface);
            break;
        }
    }
    return info;
#elif defined(__linux__)
    std::array<std::uint8_t, 16> dest{};
    int family = 0;
    unsigned bits = 0;
    if (inet_pton(AF_INET, ip.c_str(), dest.data()) == 1) {
        family = AF_INET;
        bits = 32;
    } else if (inet_pton(AF_INET6, ip.c_str(), dest.data()) == 1) {
        family = AF_INET6;
        bits = 128;
    } else {
        return info;
    }
    const int fd = ::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0) return info;
    timeval timeout{};
    timeout.tv_usec = 150'000;
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    struct Request {
        nlmsghdr nlh;
        rtmsg rtm;
        char attributes[64];
    } request{};
    request.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(rtmsg));
    request.nlh.nlmsg_type = RTM_GETROUTE;
    request.nlh.nlmsg_flags = NLM_F_REQUEST;
    request.nlh.nlmsg_seq = 1;
    request.rtm.rtm_family = static_cast<unsigned char>(family);
    request.rtm.rtm_dst_len = static_cast<unsigned char>(bits);
    request.rtm.rtm_table = RT_TABLE_UNSPEC;
    request.rtm.rtm_protocol = RTPROT_UNSPEC;
    request.rtm.rtm_scope = RT_SCOPE_UNIVERSE;
    request.rtm.rtm_type = RTN_UNICAST;
    const size_t attr_len = family == AF_INET ? 4 : 16;
    const size_t needed = NLMSG_ALIGN(request.nlh.nlmsg_len) + RTA_ALIGN(RTA_LENGTH(attr_len));
    if (needed > sizeof(request)) {
        ::close(fd);
        return info;
    }
    auto* rta = reinterpret_cast<rtattr*>(reinterpret_cast<char*>(&request) +
                                          NLMSG_ALIGN(request.nlh.nlmsg_len));
    rta->rta_type = RTA_DST;
    rta->rta_len = static_cast<unsigned short>(RTA_LENGTH(attr_len));
    std::memcpy(RTA_DATA(rta), dest.data(), attr_len);
    request.nlh.nlmsg_len = static_cast<unsigned int>(needed);

    sockaddr_nl kernel{};
    kernel.nl_family = AF_NETLINK;
    if (::sendto(fd, &request, request.nlh.nlmsg_len, 0,
                 reinterpret_cast<sockaddr*>(&kernel), sizeof(kernel)) < 0) {
        ::close(fd);
        return info;
    }
    std::array<char, 4096> response{};
    const ssize_t received = ::recv(fd, response.data(), response.size(), 0);
    ::close(fd);
    if (received <= 0) return info;
    int remaining_bytes = static_cast<int>(received);
    for (nlmsghdr* nlh = reinterpret_cast<nlmsghdr*>(response.data());
         NLMSG_OK(nlh, static_cast<unsigned int>(remaining_bytes));
         nlh = NLMSG_NEXT(nlh, remaining_bytes)) {
        if (nlh->nlmsg_type == NLMSG_ERROR) return RouteInfo{};
        if (nlh->nlmsg_type != RTM_NEWROUTE) continue;
        const auto* rtm = static_cast<const rtmsg*>(NLMSG_DATA(nlh));
        if (rtm->rtm_type != RTN_UNICAST) return RouteInfo{};
        info.found = true;
        info.prefix_len = rtm->rtm_dst_len;
        bool gateway = false;
        bool multipath = false;
        unsigned oif = 0;
        int remaining = RTM_PAYLOAD(nlh);
        for (rtattr* attr = RTM_RTA(rtm); RTA_OK(attr, remaining);
             attr = RTA_NEXT(attr, remaining)) {
            if (attr->rta_type == RTA_GATEWAY) gateway = true;
            if (attr->rta_type == RTA_OIF && RTA_PAYLOAD(attr) >= sizeof(unsigned)) {
                std::memcpy(&oif, RTA_DATA(attr), sizeof(unsigned));
            }
            if (attr->rta_type == RTA_MULTIPATH) multipath = true;
        }
        // An ECMP/multipath answer cannot be attributed to one interface; fail closed.
        if (multipath || oif == 0) return RouteInfo{};
        info.on_link = !gateway;
        char name[IF_NAMESIZE]{};
        if (::if_indextoname(oif, name)) {
            info.interface_name = name;
            info.vpn_interface = VpnInterfaceName(info.interface_name);
        }
        // A destination probe echoes its requested host length, so derive the real prefix from
        // the table the lookup used. The longest-prefix match keeps a tailnet /32 local even when
        // an exit node also installs a /0; a full-tunnel/default route yields prefix 0 and is
        // internet. A dump failure fails closed for VPN/on-link routes.
        if (info.on_link || info.vpn_interface) {
            unsigned matched_prefix = 0;
            bool matched_on_link = false;
            // Table 0 = all tables; the longest specific match (tailnet /32) wins over an
            // exit-node /0 regardless of which policy table supplied it.
            if (RouteTableLookup(0, family, dest.data(), &matched_prefix, &matched_on_link)) {
                info.prefix_len = matched_prefix;
                info.on_link = matched_on_link;
            } else {
                info.prefix_len = 0;
            }
        }
        // Re-evaluate trust against the *matched* prefix: the destination-probe length is the
        // host length, not the route's subnet. Only an address inside that subnet counts.
        info.local_interface =
            info.vpn_interface ||
            (info.on_link &&
             AddressesTrustPrefix(InterfaceAddresses(info.interface_name), family, ip,
                                  info.prefix_len, false));
        return info;
    }
    return info;
#elif defined(__APPLE__)
    std::array<std::uint8_t, 16> dest{};
    int family = 0;
    bool v4 = false;
    if (inet_pton(AF_INET, ip.c_str(), dest.data()) == 1) {
        family = AF_INET;
        v4 = true;
    } else if (inet_pton(AF_INET6, ip.c_str(), dest.data()) == 1) {
        family = AF_INET6;
    } else {
        return info;
    }
    const int fd = ::socket(PF_ROUTE, SOCK_RAW, 0);
    if (fd < 0) return info;
    timeval timeout{};
    timeout.tv_usec = 150'000;
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    struct Request {
        rt_msghdr hdr;
        sockaddr_storage dst;
    } request{};
    request.hdr.rtm_msglen =
        sizeof(rt_msghdr) + (v4 ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
    request.hdr.rtm_version = RTM_VERSION;
    request.hdr.rtm_type = RTM_GET;
    request.hdr.rtm_flags = RTF_UP;
    request.hdr.rtm_addrs = RTA_DST;
    request.hdr.rtm_seq = 1;
    if (v4) {
        auto* sin = reinterpret_cast<sockaddr_in*>(&request.dst);
        sin->sin_len = sizeof(sockaddr_in);
        sin->sin_family = AF_INET;
        std::memcpy(&sin->sin_addr, dest.data(), 4);
    } else {
        auto* sin6 = reinterpret_cast<sockaddr_in6*>(&request.dst);
        sin6->sin6_len = sizeof(sockaddr_in6);
        sin6->sin6_family = AF_INET6;
        std::memcpy(&sin6->sin6_addr, dest.data(), 16);
    }
    if (::write(fd, &request, request.hdr.rtm_msglen) < 0) {
        ::close(fd);
        return info;
    }
    std::array<char, 2048> response{};
    const ssize_t received = ::read(fd, response.data(), response.size());
    ::close(fd);
    if (received < static_cast<ssize_t>(sizeof(rt_msghdr))) return info;
    const auto* rtm = reinterpret_cast<const rt_msghdr*>(response.data());
    if (rtm->rtm_errno != 0) return info;
    info.found = true;
    // Darwin's RTM_GET reply does not carry the matched prefix length. Treat a zero destination
    // as the default route (never local); otherwise this is a specific/host route.
    bool default_route = false;
    bool gateway = false;
    unsigned netmask_prefix = v4 ? 32 : 128;
    int addr_off = static_cast<int>(sizeof(rt_msghdr));
    for (int bit = 0; bit < RTAX_MAX; ++bit) {
        if (!(rtm->rtm_addrs & (1 << bit))) continue;
        const auto* sa = reinterpret_cast<const sockaddr*>(response.data() + addr_off);
        const int sa_len = sa->sa_len;
        if (sa_len <= 0) break;
        if (bit == RTAX_DST) {
            if (sa->sa_family == AF_INET) {
                default_route = reinterpret_cast<const sockaddr_in*>(sa)->sin_addr.s_addr == 0;
            } else if (sa->sa_family == AF_INET6) {
                static const in6_addr zero{};
                default_route = std::memcmp(&reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr,
                                            &zero, sizeof(zero)) == 0;
            }
        } else if (bit == RTAX_GATEWAY) {
            gateway = true;
        } else if (bit == RTAX_NETMASK && !default_route) {
            unsigned bits = 0;
            if (sa->sa_family == AF_INET) {
                const auto* mask = reinterpret_cast<const sockaddr_in*>(sa);
                const auto* b = reinterpret_cast<const std::uint8_t*>(&mask->sin_addr);
                for (size_t i = 0; i < 4; ++i) {
                    for (int j = 7; j >= 0; --j) {
                        if (b[i] & (1u << j)) ++bits;
                    }
                }
            } else if (sa->sa_family == AF_INET6) {
                const auto* mask = reinterpret_cast<const sockaddr_in6*>(sa);
                const auto* b = reinterpret_cast<const std::uint8_t*>(&mask->sin6_addr);
                for (size_t i = 0; i < 16; ++i) {
                    for (int j = 7; j >= 0; --j) {
                        if (b[i] & (1u << j)) ++bits;
                    }
                }
            }
            netmask_prefix = bits;
        }
        addr_off += RT_ROUNDUP(sa_len);
        if (addr_off >= received) break;
    }
    info.prefix_len = default_route ? 0 : netmask_prefix;
    info.on_link = !gateway;
    char name[IF_NAMESIZE]{};
    if (::if_indextoname(rtm->rtm_index, name)) {
        info.interface_name = name;
        info.vpn_interface = VpnInterfaceName(info.interface_name);
        info.local_interface =
            info.vpn_interface ||
            (info.on_link &&
             AddressesTrustPrefix(InterfaceAddresses(info.interface_name), family, ip,
                                  info.prefix_len, false));
    }
    return info;
#else
    (void)ip;
    return info;
#endif
}

std::vector<InterfaceBroadcast> Interfaces() {
    std::vector<InterfaceBroadcast> out;
#ifdef _WIN32
    ULONG size = 16 * 1024;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                        GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_PREFIX;
    std::vector<unsigned char> buffer;
    IP_ADAPTER_ADDRESSES* addresses = nullptr;
    for (int attempt = 0; attempt < 3; ++attempt) {
        buffer.resize(size);
        addresses = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
        const ULONG rc = ::GetAdaptersAddresses(AF_INET, flags, nullptr, addresses, &size);
        if (rc == NO_ERROR) break;
        if (rc != ERROR_BUFFER_OVERFLOW) return out;
        addresses = nullptr;
    }
    if (!addresses) return out;
    for (IP_ADAPTER_ADDRESSES* adapter = addresses; adapter; adapter = adapter->Next) {
        if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        if (adapter->OperStatus != IfOperStatusUp) continue;
        for (IP_ADAPTER_UNICAST_ADDRESS* unicast = adapter->FirstUnicastAddress; unicast;
             unicast = unicast->Next) {
            if (!unicast->Address.lpSockaddr ||
                unicast->Address.lpSockaddr->sa_family != AF_INET)
                continue;
            const auto* addr = reinterpret_cast<const sockaddr_in*>(unicast->Address.lpSockaddr);
            if (addr->sin_addr.s_addr == 0) continue;
            const unsigned prefix = unicast->OnLinkPrefixLength;
            const uint32_t mask = prefix == 0
                                      ? 0u
                                      : (prefix >= 32 ? 0xFFFFFFFFu
                                                     : (0xFFFFFFFFu << (32 - prefix)));
            const uint32_t host = ntohl(addr->sin_addr.s_addr);
            InterfaceBroadcast entry;
            entry.ip = IPv4ToString(addr->sin_addr);
            entry.prefix = (prefix == 0 || prefix > 32) ? 32 : prefix;
            entry.name = "windows-if-" + std::to_string(adapter->IfIndex);
            entry.vpn = adapter->IfType == IF_TYPE_TUNNEL || adapter->IfType == IF_TYPE_PPP ||
                        (adapter->Description && VpnDescription(adapter->Description)) ||
                        (adapter->FriendlyName && VpnDescription(adapter->FriendlyName));
            entry.broadcast.s_addr = htonl((host & mask) | ~mask);
            const bool duplicate =
                std::any_of(out.begin(), out.end(),
                            [&](const InterfaceBroadcast& existing) { return existing.ip == entry.ip; });
            if (!duplicate) out.push_back(std::move(entry));
        }
    }
#else
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
        const auto* addr = reinterpret_cast<const sockaddr_in*>(i->ifa_addr);
        if (addr->sin_addr.s_addr == 0) continue;
        InterfaceBroadcast entry;
        entry.ip = IPv4ToString(addr->sin_addr);
        entry.name = i->ifa_name ? i->ifa_name : "";
        entry.vpn = VpnInterfaceName(entry.name);
        if (i->ifa_netmask) {
            const auto* mask = reinterpret_cast<const sockaddr_in*>(i->ifa_netmask);
            const uint32_t bits = ntohl(mask->sin_addr.s_addr);
            unsigned prefix = 0;
            for (uint32_t m = bits; m; m <<= 1) ++prefix;
            // A non-contiguous mask is unusual; keeping prefix at 32 makes the subnet match
            // conservative (exact address only) rather than treating unrelated hosts as local.
            entry.prefix = (bits == 0 || (bits | (bits - 1)) != 0xFFFFFFFFu) ? 32 : prefix;
        }
        if (i->ifa_broadaddr && (i->ifa_flags & IFF_BROADCAST)) {
            entry.broadcast = reinterpret_cast<const sockaddr_in*>(i->ifa_broadaddr)->sin_addr;
        } else if (i->ifa_netmask) {
            const auto* mask = reinterpret_cast<const sockaddr_in*>(i->ifa_netmask);
            entry.broadcast.s_addr = addr->sin_addr.s_addr | ~mask->sin_addr.s_addr;
        } else {
            entry.broadcast.s_addr = INADDR_BROADCAST;
        }
        out.push_back(std::move(entry));
    }
    freeifaddrs(list);
#endif
    return out;
}

std::string LocalAddressFor(const sockaddr_in& peer) {
    const Socket probe = CreateUdp();
    if (IsValid(probe)) {
        sockaddr_in target = peer;
        if (::connect(probe, reinterpret_cast<const sockaddr*>(&target), sizeof(target)) == 0) {
            sockaddr_in me{};
            NativeSockLen length = sizeof(me);
            if (::getsockname(probe, reinterpret_cast<sockaddr*>(&me), &length) == 0) {
                const std::string ip = IPv4ToString(me.sin_addr);
                Close(probe);
                if (!ip.empty()) return ip;
            }
        }
        Close(probe);
    }
    const std::vector<InterfaceBroadcast> interfaces = Interfaces();
    if (!interfaces.empty()) return interfaces.front().ip;
    return {};
}

bool ReadTextFile(const std::string& path, size_t max, std::string* out, std::string* error) {
    if (!out) return false;
    out->clear();
#ifdef _WIN32
    const std::filesystem::path native = PathFromUtf8(path);
    HANDLE file = ::CreateFileW(native.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error) *error = LastSystemErrorText();
        return false;
    }
    std::vector<char> buffer(max ? max : 1);
    DWORD read = 0;
    const DWORD wanted = static_cast<DWORD>(std::min<size_t>(buffer.size(), 0xFFFFFFFFu));
    const BOOL ok = ::ReadFile(file, buffer.data(), wanted, &read, nullptr);
    ::CloseHandle(file);
    if (!ok) {
        if (error) *error = LastSystemErrorText();
        return false;
    }
    out->assign(buffer.data(), static_cast<size_t>(read));
    return true;
#else
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    const int file = ::open(path.c_str(), flags);
    if (file < 0) {
        if (error) *error = LastSystemErrorText();
        return false;
    }
    std::vector<char> buffer(max ? max : 1);
    const ssize_t read = ::read(file, buffer.data(), buffer.size());
    ::close(file);
    if (read < 0) {
        if (error) *error = LastSystemErrorText();
        return false;
    }
    out->assign(buffer.data(), static_cast<size_t>(read));
    return true;
#endif
}

bool AtomicWriteFile0600(const std::string& path, const std::string& body, std::string* error) {
#ifdef _WIN32
    const std::filesystem::path target = PathFromUtf8(path);
    std::filesystem::path parent = target.parent_path();
    if (parent.empty()) parent = L".";

    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!MakeOwnerOnlySecurityDescriptor(&descriptor)) {
        if (error) *error = "cannot build the owner-only status file DACL";
        return false;
    }
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = descriptor;
    attributes.bInheritHandle = FALSE;

    std::filesystem::path temporary;
    HANDLE file = INVALID_HANDLE_VALUE;
    std::string create_error;
    for (int attempt = 0; attempt < 16 && file == INVALID_HANDLE_VALUE; ++attempt) {
        unsigned char random[16]{};
        if (!::RtlGenRandom(random, sizeof(random))) {
            create_error = "RtlGenRandom failed";
            break;
        }
        static constexpr wchar_t kHex[] = L"0123456789abcdef";
        std::wstring name = L"gvnet-";
        for (unsigned char byte : random) {
            name.push_back(kHex[byte >> 4]);
            name.push_back(kHex[byte & 0x0f]);
        }
        name += L".tmp";
        temporary = parent / name;
        // CREATE_NEW with the protected DACL applied at creation: no default
        // inherited ACL and no separate ACL write on an open handle.
        file = ::CreateFileW(temporary.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &attributes,
                             CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) break;
        const DWORD code = ::GetLastError();
        if (code != ERROR_FILE_EXISTS && code != ERROR_ALREADY_EXISTS) {
            create_error = SystemErrorText(code);
            break;
        }
    }
    if (file == INVALID_HANDLE_VALUE) {
        ::LocalFree(descriptor);
        if (error)
            *error = create_error.empty() ? "cannot create a unique temp status file" : create_error;
        return false;
    }
    if (!VolumeHasPersistentAcls(file)) {
        ::CloseHandle(file);
        ::DeleteFileW(temporary.c_str());
        ::LocalFree(descriptor);
        if (error)
            *error = "the status file's volume does not support persistent ACLs; keep it on an "
                     "NTFS volume or under %LOCALAPPDATA%";
        return false;
    }

    std::string chmod_error;
    if (!WineVerifyHandlePath(file, temporary, false, &chmod_error) ||
        !WineSetHandleMode(file, 0600, &chmod_error)) {
        ::CloseHandle(file);
        ::DeleteFileW(temporary.c_str());
        ::LocalFree(descriptor);
        if (error) *error = chmod_error;
        return false;
    }

    // The temp already has the protected owner-only DACL. Any failure below
    // removes it; a cleanup failure is reported rather than hidden.
    const auto discard = [&](const std::string& message) {
        if (!::DeleteFileW(temporary.c_str())) {
            const std::string cleanup = LastSystemErrorText();
            if (error) *error = message + "; temp cleanup failed: " + cleanup;
        } else if (error) {
            *error = message;
        }
        ::LocalFree(descriptor);
        return false;
    };

    size_t done = 0;
    bool ok = true;
    std::string write_error;
    while (done < body.size()) {
        DWORD written = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(body.size() - done, 0xFFFFFFFFu));
        if (!::WriteFile(file, body.data() + done, chunk, &written, nullptr) || written == 0) {
            write_error = LastSystemErrorText();
            ok = false;
            break;
        }
        done += written;
    }
    if (ok && !::FlushFileBuffers(file)) {
        write_error = LastSystemErrorText();
        ok = false;
    }
    if (!::CloseHandle(file) && ok) {
        write_error = LastSystemErrorText();
        ok = false;
    }
    if (!ok) return discard("cannot write the status file: " + write_error);

    // Verify the exact file that will be published. This is the security gate:
    // the body is never published from an unverified or default-ACL file.
    if (!IsOwnerOnlyDacl(temporary.c_str())) {
        return discard("temp status file DACL is not owner-only");
    }

    // MoveFileEx is the only publish operation. It carries the verified temp
    // DACL and is atomic on one volume. If the target is open/locked without
    // delete sharing it fails and the old contents stay in place; there is no
    // ReplaceFile repair path that could expose the new body under an old ACL.
    if (!::MoveFileExW(temporary.c_str(), target.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return discard("cannot publish the status file atomically: " + LastSystemErrorText());
    }

    // MoveFileEx should carry the DACL. Verify the published file; if a filter
    // driver altered it, remove it and report, never silently repair by path.
    if (!IsOwnerOnlyDacl(target.c_str())) {
        const std::string message = "published status file DACL is not owner-only";
        if (!::DeleteFileW(target.c_str())) {
            if (error) *error = message + "; removal failed: " + LastSystemErrorText();
            ::LocalFree(descriptor);
            return false;
        }
        ::LocalFree(descriptor);
        if (error) *error = message;
        return false;
    }
    ::LocalFree(descriptor);
    return true;
#else
    std::string pattern = path + ".tmp.XXXXXX";
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    const int file = ::mkstemp(name.data());
    if (file < 0) {
        if (error) *error = LastSystemErrorText();
        return false;
    }
    if (::fchmod(file, 0600) != 0) {
        if (error) *error = "cannot set mode 0600 on " + path + ": " + LastSystemErrorText();
        ::close(file);
        ::unlink(name.data());
        return false;
    }
    struct stat status_stat {};
    if (::fstat(file, &status_stat) != 0 || (status_stat.st_mode & 0777) != 0600) {
        if (error) *error = "the filesystem did not keep mode 0600 on " + path;
        ::close(file);
        ::unlink(name.data());
        return false;
    }
    size_t done = 0;
    while (done < body.size()) {
        const ssize_t written = ::write(file, body.data() + done, body.size() - done);
        if (written <= 0) {
            const std::string text = LastSystemErrorText();
            ::close(file);
            ::unlink(name.data());
            if (error) *error = text;
            return false;
        }
        done += static_cast<size_t>(written);
    }
    (void)::fsync(file);
    if (::close(file) != 0) {
        const std::string text = LastSystemErrorText();
        ::unlink(name.data());
        if (error) *error = text;
        return false;
    }
    if (::rename(name.data(), path.c_str()) != 0) {
        const std::string text = LastSystemErrorText();
        ::unlink(name.data());
        if (error) *error = text;
        return false;
    }
    return true;
#endif
}

void RemoveFile(const std::string& path) {
#ifdef _WIN32
    const std::filesystem::path native = PathFromUtf8(path);
    ::DeleteFileW(native.c_str());
#else
    ::unlink(path.c_str());
#endif
}

bool InstallTerminationHandler(void (*handler)()) {
    if (!handler) return false;
    g_termination_handler.store(handler, std::memory_order_relaxed);
#ifdef _WIN32
    if (!::SetConsoleCtrlHandler(ConsoleHandler, TRUE)) {
        g_termination_handler.store(nullptr, std::memory_order_relaxed);
        return false;
    }
    g_handler_installed.store(true, std::memory_order_relaxed);
    return true;
#else
    struct sigaction action {};
    action.sa_handler = PosixSignalHandler;
    sigemptyset(&action.sa_mask);
    if (::sigaction(SIGTERM, &action, &g_old_sigterm) != 0) {
        g_termination_handler.store(nullptr, std::memory_order_relaxed);
        return false;
    }
    if (::sigaction(SIGINT, &action, &g_old_sigint) != 0) {
        (void)::sigaction(SIGTERM, &g_old_sigterm, nullptr);
        g_termination_handler.store(nullptr, std::memory_order_relaxed);
        return false;
    }
    g_handler_installed = 1;
    return true;
#endif
}

bool UninstallTerminationHandler() {
#ifdef _WIN32
    if (g_handler_installed.load(std::memory_order_relaxed)) {
        if (!::SetConsoleCtrlHandler(ConsoleHandler, FALSE)) return false;
        g_handler_installed.store(false, std::memory_order_relaxed);
    }
    g_termination_handler.store(nullptr, std::memory_order_relaxed);
    return true;
#else
    bool ok = true;
    if (g_handler_installed) {
        if (::sigaction(SIGTERM, &g_old_sigterm, nullptr) != 0) ok = false;
        if (::sigaction(SIGINT, &g_old_sigint, nullptr) != 0) ok = false;
        if (ok) g_handler_installed = 0;
    }
    if (ok) g_termination_handler.store(nullptr, std::memory_order_relaxed);
    return ok;
#endif
}

std::vector<std::string> CommandLineUtf8() {
#ifdef _WIN32
    int count = 0;
    LPWSTR* wide = ::CommandLineToArgvW(::GetCommandLineW(), &count);
    if (!wide || count <= 0) {
        if (wide) ::LocalFree(wide);
        return {};
    }
    std::vector<std::string> out;
    out.reserve(static_cast<size_t>(count));
    bool ok = true;
    for (int i = 0; i < count && ok; ++i) {
        const int bytes = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1,
                                                nullptr, 0, nullptr, nullptr);
        if (bytes <= 0) {
            ok = false;
            break;
        }
        std::vector<char> buffer(static_cast<size_t>(bytes));
        if (!::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1, buffer.data(),
                                   bytes, nullptr, nullptr)) {
            ok = false;
            break;
        }
        out.emplace_back(buffer.data(), static_cast<size_t>(bytes - 1));
    }
    ::LocalFree(wide);
    return ok ? out : std::vector<std::string>{};
#else
    return {};
#endif
}

} // namespace gvnet::platform
