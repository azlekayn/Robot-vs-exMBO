// Windows owner-only file helpers shared by the diag writer and the TUS local store.
// The DACL is applied at CREATE time (SECURITY_ATTRIBUTES on CreateFileW/CreateDirectoryW) and
// verified on the open handle; a reparse point/junction is rejected. The owner and ACE are the
// token *user*, not the token's default owner, and either SID is accepted when verifying (an
// elevated administrator token's default owner is often BUILTIN\Administrators). Wine's
// synthetic two-ACE DACL is accepted only under Wine; native stays protected-one-ACE. Linux keeps
// its 0600/0700 path and does not include this file.
//
// A volume that stores no per-file ACLs (exFAT/FAT32/FAT, e.g. a stick or the Voltex D: drive)
// cannot keep the owner-only DACL at all. Save data keeps refusing there. The diagnostics writer
// may accept it with the reduced, volume-level guarantee: the caller passes
// allow_volume_default=true, gets AclMode::VolumeDefault and must name it in its record and on
// its status line. Any other volume without persistent ACLs (a share, an unknown filesystem)
// and any ACL-capable volume whose DACL is not owner-only are refused with a short reason.
#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <fcntl.h>
#include <io.h>
#include <string.h>
#include <sys/stat.h>
#include <wchar.h>

#include <atomic>
#include <string>
#include <vector>
#include <filesystem>

namespace SanctuaryOwnerOnly {

inline bool CurrentTokenSid(TOKEN_INFORMATION_CLASS cls, std::vector<unsigned char>* storage,
                           PSID* sid) {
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

inline bool CurrentUserSid(std::vector<unsigned char>* storage, PSID* sid) {
    return CurrentTokenSid(TokenUser, storage, sid);
}

inline bool CurrentOwnerSid(std::vector<unsigned char>* storage, PSID* sid) {
    return CurrentTokenSid(TokenOwner, storage, sid);
}

inline bool IsAdministratorsSid(PSID sid) {
    PSID admin = nullptr;
    if (!sid || !::ConvertStringSidToSidW(L"S-1-5-32-544", &admin)) return false;
    const bool equal = ::EqualSid(sid, admin) != 0;
    ::LocalFree(admin);
    return equal;
}

inline bool IsThisUser(PSID sid) {
    if (!sid) return false;
    std::vector<unsigned char> user_storage, owner_storage;
    PSID user = nullptr, owner = nullptr;
    if (!CurrentUserSid(&user_storage, &user) || !CurrentOwnerSid(&owner_storage, &owner))
        return false;
    return ::EqualSid(sid, user) != 0 ||
           (IsAdministratorsSid(owner) && ::EqualSid(sid, owner) != 0);
}

inline bool RunningUnderWine() {
    static const bool wine = [] {
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        return ntdll != nullptr && ::GetProcAddress(ntdll, "wine_get_version") != nullptr;
    }();
    return wine;
}

inline bool IsSystemSid(PSID sid) {
    PSID system = nullptr;
    if (!sid || !::ConvertStringSidToSidW(L"S-1-5-18", &system)) return false;
    const bool equal = ::EqualSid(sid, system) != 0;
    ::LocalFree(system);
    return equal;
}

// How a file or directory is protected. OwnerOnly is the rule for save data; VolumeDefault is
// the reduced guarantee the diagnostics writer may accept on a volume that cannot store an ACL.
enum class AclMode { OwnerOnly, VolumeDefault };

// The filesystems that keep no per-file ACLs. Only these may take the reduced mode: any other
// volume that reports no persistent ACLs (a share, an unknown filesystem) is refused.
inline bool IsNoAclFilesystem(const wchar_t* filesystem) {
    if (!filesystem) return false;
    return _wcsicmp(filesystem, L"exFAT") == 0 || _wcsicmp(filesystem, L"FAT32") == 0 ||
           _wcsicmp(filesystem, L"FAT") == 0 || _wcsicmp(filesystem, L"FAT16") == 0 ||
           _wcsicmp(filesystem, L"FAT12") == 0;
}

// The outcome of one check. reason is a short fixed token for the caller's status/refusal
// line (never a path, a SID or a volume serial).
struct AclResult {
    AclMode mode = AclMode::OwnerOnly;
    const char* reason = "ok";
    wchar_t filesystem[32]{};
};

/* Wine's CRT _wchmod only toggles the DOS read-only bit. Use the Unix descriptor behind the
 * exact handle and the Linux/Proton fchmod/statx syscalls: synchronous, verified on the same
 * inode. Native Windows never reaches this path; a non-Linux Wine host fails closed. */
inline bool WineHostIsLinux() {
    static const bool linux = [] {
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
inline long long UnixSyscall2(long long number, long long a, long long b) {
    long long result;
    __asm__ volatile("syscall"
                     : "=a"(result)
                     : "a"(number), "D"(a), "S"(b)
                     : "rcx", "r11", "memory");
    return result;
}
inline long long UnixSyscall5(long long number, long long a, long long b, long long c, long long d,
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
inline long long UnixSyscall2(long long, long long, long long) { return -38; }
inline long long UnixSyscall5(long long, long long, long long, long long, long long, long long) {
    return -38;
}
#endif

inline bool WineHandleToFd(HANDLE handle, int* fd) {
    if (sizeof(void*) != 8) return false;
    using HandleToFd = long(CDECL*)(HANDLE, unsigned int, int*, unsigned int*);
    HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    const auto convert =
        ntdll ? reinterpret_cast<HandleToFd>(::GetProcAddress(ntdll, "wine_server_handle_to_fd"))
              : nullptr;
    if (!convert) return false;
    unsigned int options = 0;
    return convert(handle, 0, fd, &options) == 0 && *fd >= 0;
}

struct WineStat {
    unsigned long long inode = 0;
    unsigned int dev_major = 0;
    unsigned int dev_minor = 0;
    unsigned int mode = 0;
};

inline bool WineStatxFd(int fd, WineStat* out) {
    unsigned char buffer[256]{};
    const char empty[] = "";
    const long long rc = UnixSyscall5(332, fd, reinterpret_cast<long long>(empty), 0x1000, 0x103,
                                      reinterpret_cast<long long>(buffer));
    if (rc < 0) return false;
    out->mode = static_cast<unsigned int>(buffer[28] | (buffer[29] << 8));
    std::memcpy(&out->inode, buffer + 32, sizeof(out->inode));
    std::memcpy(&out->dev_major, buffer + 136, sizeof(out->dev_major));
    std::memcpy(&out->dev_minor, buffer + 140, sizeof(out->dev_minor));
    return true;
}

inline bool WineStatxPath(const char* path, WineStat* out) {
    unsigned char buffer[256]{};
    const long long rc = UnixSyscall5(332, -100, reinterpret_cast<long long>(path), 0x100, 0x103,
                                      reinterpret_cast<long long>(buffer));
    if (rc < 0) return false;
    out->mode = static_cast<unsigned int>(buffer[28] | (buffer[29] << 8));
    std::memcpy(&out->inode, buffer + 32, sizeof(out->inode));
    std::memcpy(&out->dev_major, buffer + 136, sizeof(out->dev_major));
    std::memcpy(&out->dev_minor, buffer + 140, sizeof(out->dev_minor));
    return true;
}

inline bool WineGetUnixPath(const std::wstring& path, std::string* unix_path) {
    using UnixName = char*(CDECL*)(const wchar_t*);
    HMODULE kernel32 = ::GetModuleHandleW(L"kernel32.dll");
    const auto get_name = kernel32 ? reinterpret_cast<UnixName>(
                                         ::GetProcAddress(kernel32, "wine_get_unix_file_name"))
                                   : nullptr;
    if (!get_name) return false;
    std::wstring native = path;
    if (native.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        native = L"\\\\" + native.substr(8);
    } else if (native.rfind(L"\\\\?\\", 0) == 0) {
        native = native.substr(4);
    }
    char* raw = get_name(native.c_str());
    if (!raw) return false;
    *unix_path = raw;
    ::HeapFree(::GetProcessHeap(), 0, raw);
    return true;
}

inline void WineFdClose(int fd);

/* Wine follows an ordinary Unix symlink despite FILE_FLAG_OPEN_REPARSE_POINT. lstat the
 * converted path with AT_SYMLINK_NOFOLLOW, reject a link, and require st_dev/st_ino to match
 * the already-open handle. */
inline bool WineVerifyHandlePath(HANDLE handle, const std::wstring& path, bool directory) {
    if (!RunningUnderWine()) return true;
    if (!WineHostIsLinux()) return false;
    std::string unix;
    if (!WineGetUnixPath(path, &unix)) return false;
    WineStat path_stat{};
    if (!WineStatxPath(unix.c_str(), &path_stat)) return false;
    if ((path_stat.mode & 0170000u) == 0120000u) return false;
    int fd = -1;
    if (!WineHandleToFd(handle, &fd)) return false;
    WineStat fd_stat{};
    const bool stat_ok = WineStatxFd(fd, &fd_stat);
    WineFdClose(fd);
    if (!stat_ok) return false;
    if (fd_stat.inode != path_stat.inode || fd_stat.dev_major != path_stat.dev_major ||
        fd_stat.dev_minor != path_stat.dev_minor)
        return false;
    return (fd_stat.mode & 0170000u) == (directory ? 0040000u : 0100000u);
}

inline bool WineFdChmod(int fd, unsigned int mode) {
    return UnixSyscall2(91, fd, mode) >= 0;
}

inline void WineFdClose(int fd) { (void)UnixSyscall2(3, fd, 0); }

inline bool WineSetHandleMode(HANDLE handle, unsigned int mode) {
    if (!RunningUnderWine()) return true;
    if (!WineHostIsLinux()) return false;
    int fd = -1;
    if (!WineHandleToFd(handle, &fd)) return false;
    bool ok = WineFdChmod(fd, mode);
    if (ok) {
        WineStat after{};
        ok = WineStatxFd(fd, &after) && (after.mode & 0777u) == mode;
    }
    WineFdClose(fd);
    return ok;
}

inline bool WineCheckHandleMode(HANDLE handle, unsigned int mode) {
    if (!RunningUnderWine()) return true;
    if (!WineHostIsLinux()) return false;
    int fd = -1;
    if (!WineHandleToFd(handle, &fd)) return false;
    bool ok = false;
    WineStat current{};
    if (WineStatxFd(fd, &current)) {
        const unsigned int bits = current.mode & 0777u;
        if (bits == mode) {
            ok = true;
        } else if ((bits & 0022u) != 0 || (bits & 0007u) != 0) {
            ok = false;
        } else if (bits == (mode | 0040u) || bits == (mode | 0050u) ||
                   (mode == 0600u && bits == 0750u)) {
            ok = WineFdChmod(fd, mode);
            if (ok) {
                WineStat after{};
                ok = WineStatxFd(fd, &after) && (after.mode & 0777u) == mode;
            }
        }
    }
    WineFdClose(fd);
    return ok;
}

inline bool WineSetDirectoryMode(const std::wstring& path, unsigned int mode) {
    if (!RunningUnderWine()) return true;
    HANDLE handle = ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                  nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool real = ::GetFileInformationByHandle(handle, &info) &&
                      (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
    bool ok = real && WineVerifyHandlePath(handle, path, true);
    if (ok) {
        int fd = -1;
        ok = WineHandleToFd(handle, &fd);
        WineStat current{};
        if (ok) {
            ok = WineStatxFd(fd, &current);
            WineFdClose(fd);
        }
        if (ok && (current.mode & 0022u) != 0) ok = false;
        if (ok && (current.mode & 0777u) != mode) ok = WineSetHandleMode(handle, mode);
    }
    ::CloseHandle(handle);
    return ok;
}

inline bool MakeSecurityDescriptor(PSECURITY_DESCRIPTOR* descriptor) {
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

inline bool SafeSid(const unsigned char* begin, const unsigned char* end, const void* sid_ptr,
                    PSID* sid_out) {
    if (!begin || !end || !sid_ptr || !sid_out || begin >= end) return false;
    const auto* p = static_cast<const unsigned char*>(sid_ptr);
    if (p < begin || p >= end) return false;
    if (static_cast<size_t>(end - p) < 8) return false;
    const auto* sid = reinterpret_cast<const SID*>(p);
    const size_t length = 8 + 4ull * sid->SubAuthorityCount;
    if (length > static_cast<size_t>(end - p)) return false;
    SID* mutable_sid = const_cast<SID*>(sid);
    if (!::IsValidSid(mutable_sid)) return false;
    if (static_cast<size_t>(::GetLengthSid(mutable_sid)) != length) return false;
    *sid_out = mutable_sid;
    return true;
}

inline bool IsOwnerOnlyDescriptor(const void* descriptor, size_t length) {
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
    if (!protected_dacl && !wine) return false;
    PSID owner = nullptr;
    BOOL owner_defaulted = FALSE;
    if (!::GetSecurityDescriptorOwner(sd, &owner, &owner_defaulted) || !owner) return false;
    PSID owner_sid = nullptr;
    if (!SafeSid(base, end, owner, &owner_sid)) return false;
    if (!IsThisUser(owner_sid)) return false;
    BOOL present = FALSE;
    PACL dacl = nullptr;
    BOOL dacl_defaulted = FALSE;
    if (!::GetSecurityDescriptorDacl(sd, &present, &dacl, &dacl_defaulted) || !present || !dacl)
        return false;
    const auto* dacl_bytes = reinterpret_cast<const unsigned char*>(dacl);
    if (dacl_bytes < base || dacl_bytes >= end) return false;
    if (static_cast<size_t>(end - dacl_bytes) < sizeof(ACL)) return false;
    if (dacl->AclSize < sizeof(ACL) ||
        static_cast<size_t>(dacl->AclSize) > static_cast<size_t>(end - dacl_bytes))
        return false;
    if (!::IsValidAcl(dacl)) return false;
    ACL_SIZE_INFORMATION info{};
    if (!::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) return false;
    if (info.AclBytesInUse < sizeof(ACL) || info.AclBytesInUse > dacl->AclSize) return false;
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
        if (static_cast<size_t>(header->AceSize) > static_cast<size_t>(acl_end - ace_bytes))
            return false;
        const size_t prefix = FIELD_OFFSET(ACCESS_ALLOWED_ACE, SidStart);
        if (header->AceSize < prefix + 8) return false;
        const auto* allowed = reinterpret_cast<const ACCESS_ALLOWED_ACE*>(ace_bytes);
        if ((allowed->Mask & FILE_ALL_ACCESS) != FILE_ALL_ACCESS) return false;
        PSID ace_sid = nullptr;
        if (!SafeSid(ace_bytes, ace_bytes + header->AceSize, &allowed->SidStart, &ace_sid))
            return false;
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

// The ACL half of the check: owner-only descriptor on a volume that keeps ACLs, or (with
// allow_volume_default) a known no-ACL filesystem. Kind, reparse and Wine path checks stay with
// the caller, which already does them. false = refused, with result->reason naming the cause.
inline bool CheckHandleAcl(HANDLE file, bool allow_volume_default, AclResult* result) {
    AclResult local;
    AclResult* out = result ? result : &local;
    *out = AclResult{};
    if (::GetFileType(file) != FILE_TYPE_DISK) {
        out->reason = "not-disk";
        return false;
    }
    DWORD flags = 0;
    if (!::GetVolumeInformationByHandleW(file, nullptr, 0, nullptr, nullptr, &flags,
                                          out->filesystem, 32)) {
        out->reason = "volume-unknown";
        return false;
    }
    if ((flags & FILE_PERSISTENT_ACLS) == 0) {
        // The DACL set at create is not stored: the protection is whatever the volume gives
        // every user. Save data refuses this always; the diagnostics writer may accept it.
        if (!allow_volume_default) {
            out->reason = "no-persistent-acls";
            return false;
        }
        if (!IsNoAclFilesystem(out->filesystem)) {
            out->reason = "unsupported-filesystem";
            return false;
        }
        out->mode = AclMode::VolumeDefault;
        out->reason = "volume";
        return true;
    }
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PSID owner = nullptr;
    PACL dacl = nullptr;
    const DWORD rc = ::GetSecurityInfo(file, SE_FILE_OBJECT,
                                       OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                       &owner, nullptr, &dacl, nullptr, &descriptor);
    if (rc != ERROR_SUCCESS || !descriptor) {
        if (descriptor) ::LocalFree(descriptor);
        out->reason = "acl-unreadable";
        return false;
    }
    const bool ok =
        IsOwnerOnlyDescriptor(descriptor, ::GetSecurityDescriptorLength(descriptor));
    ::LocalFree(descriptor);
    if (!ok) {
        out->reason = "not-owner-only";
        return false;
    }
    out->mode = AclMode::OwnerOnly;
    out->reason = "owner";
    return true;
}

inline bool IsOwnerOnlyHandleMode(HANDLE file, unsigned int mode) {
    AclResult result;
    return CheckHandleAcl(file, false, &result) && result.mode == AclMode::OwnerOnly &&
           WineCheckHandleMode(file, mode);
}

inline bool IsOwnerOnlyHandle(HANDLE file) { return IsOwnerOnlyHandleMode(file, 0600); }

inline bool IsRegularNonReparse(HANDLE file) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(file, &info)) return false;
    return (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0;
}

inline bool HandleKindMatches(HANDLE file, bool directory) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(file, &info)) return false;
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return false;
    if (directory) return (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return IsRegularNonReparse(file);
}

// The kind + Wine + ACL check for one open handle; result describes the protection on success
// and the refusal cause on failure. `mode` is the POSIX mode checked under Wine only.
inline bool CheckHandleProtection(HANDLE file, const std::wstring& path, bool directory,
                                  unsigned int mode, bool allow_volume_default,
                                  AclResult* result) {
    AclResult local;
    AclResult* out = result ? result : &local;
    *out = AclResult{};
    if (!HandleKindMatches(file, directory)) {
        out->reason = "not-regular";
        return false;
    }
    if (!WineVerifyHandlePath(file, path, directory) ||
        !WineCheckHandleMode(file, mode)) {
        out->reason = "wine-check";
        return false;
    }
    return CheckHandleAcl(file, allow_volume_default, out);
}

inline bool VerifyPath(const std::wstring& path, bool directory) {
    HANDLE file = ::CreateFileW(path.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    AclResult result;
    const bool ok =
        CheckHandleProtection(file, path, directory, directory ? 0700 : 0600, false, &result);
    ::CloseHandle(file);
    return ok;
}

// Creates the leaf (and missing ancestors) with the owner-only descriptor at create time.
// allow_volume_default: accept a known no-ACL volume and report it in mode/reason.
inline bool EnsureDirectoryProtected(const std::wstring& path, bool allow_volume_default,
                                     AclMode* mode, AclResult* result) {
    AclResult local;
    AclResult* out = result ? result : &local;
    *out = AclResult{};
    // A caller that prints the reason must never see a success token after a failure: every
    // early return below sets its own token, and this is the fallback (R3/R2 Med 2026-12-15).
    out->reason = "create-failed";
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    if (ec) return false;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!MakeSecurityDescriptor(&descriptor)) {
        out->reason = "acl-descriptor";
        return false;
    }
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = descriptor;
    attributes.bInheritHandle = FALSE;
    const BOOL created = ::CreateDirectoryW(path.c_str(), &attributes);
    ::LocalFree(descriptor);
    if (!created && ::GetLastError() != ERROR_ALREADY_EXISTS) return false;
    if (!WineSetDirectoryMode(path, 0700)) {
        out->reason = "wine-check";
        return false;
    }
    HANDLE file = ::CreateFileW(path.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        out->reason = "open-failed";
        return false;
    }
    const bool ok = CheckHandleProtection(file, path, true, 0700, allow_volume_default, out);
    ::CloseHandle(file);
    if (ok && mode) *mode = out->mode;
    return ok;
}

// EnsureDirectoryProtected, for a leaf that may have been restored or copied by the player: such a
// folder carries its parent's inherited ACL and would be refused at every start. It is renamed to
// "<leaf>-old" (then -old-2 ... -old-99), with its files untouched, and a fresh protected leaf is
// created. A rename instead of a new DACL: a player who is not elevated may delete the folder but
// not change the ACL of one an administrator owns, and the old files keep their own access.
// Only the "not-owner-only" refusal is handled; a link, a file or an unsuitable volume still
// refuses. Not for save data, whose folder must never move. *moved_aside: a rename happened.
inline bool EnsureDirectoryReplacing(const std::wstring& path, bool allow_volume_default,
                                     AclMode* mode, AclResult* result, bool* moved_aside) {
    AclResult local;
    AclResult* out = result ? result : &local;
    if (moved_aside) *moved_aside = false;
    if (EnsureDirectoryProtected(path, allow_volume_default, mode, out)) return true;
    if (::strcmp(out->reason, "not-owner-only") != 0) return false;
    const std::wstring base = path + L"-old";
    std::wstring target = base;
    bool moved = false;
    for (int n = 2; n <= 100; ++n) {
        // Without MOVEFILE_REPLACE_EXISTING an existing name fails; a link is not followed.
        if (::MoveFileExW(path.c_str(), target.c_str(), 0)) {
            moved = true;
            break;
        }
        const DWORD error = ::GetLastError();
        if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS &&
            ::GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES)
            break; // the rename itself is refused, not the name
        target = base + L"-" + std::to_wstring(n);
    }
    if (!moved) return false; // out still says not-owner-only
    if (!EnsureDirectoryProtected(path, allow_volume_default, mode, out)) {
        // No new leaf, or one that does not hold its ACL either: put the old one back, or the next
        // start would leave one more "-old" behind. The move replaces nothing.
        (void)::RemoveDirectoryW(path.c_str());
        (void)::MoveFileExW(target.c_str(), path.c_str(), 0);
        return false;
    }
    if (moved_aside) *moved_aside = true;
    return true;
}

inline bool EnsureDirectory(const std::wstring& path) {
    return EnsureDirectoryProtected(path, false, nullptr, nullptr);
}

// allow_volume_default: see EnsureDirectoryProtected. On refusal the file is removed again, so
// no record can land on a volume the caller did not accept.
inline FILE* OpenExclusiveFileProtected(const std::wstring& path, bool allow_volume_default,
                                        AclMode* mode, AclResult* result) {
    AclResult local;
    AclResult* out = result ? result : &local;
    *out = AclResult{};
    out->reason = "create-failed"; // as above: a failure is never reported as a success token
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!MakeSecurityDescriptor(&descriptor)) {
        out->reason = "acl-descriptor";
        return nullptr;
    }
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = descriptor;
    attributes.bInheritHandle = FALSE;
    HANDLE file = ::CreateFileW(
        path.c_str(), GENERIC_WRITE | READ_CONTROL | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &attributes, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    ::LocalFree(descriptor);
    if (file == INVALID_HANDLE_VALUE) return nullptr;
    // Kind and Wine checks before any chmod, as the strict path always did.
    if (!HandleKindMatches(file, false)) {
        out->reason = "not-regular";
        ::CloseHandle(file);
        ::DeleteFileW(path.c_str());
        return nullptr;
    }
    if (!WineVerifyHandlePath(file, path, false) || !WineSetHandleMode(file, 0600)) {
        out->reason = "wine-check";
        ::CloseHandle(file);
        ::DeleteFileW(path.c_str());
        return nullptr;
    }
    if (!CheckHandleProtection(file, path, false, 0600, allow_volume_default, out)) {
        ::CloseHandle(file);
        ::DeleteFileW(path.c_str());
        return nullptr;
    }
    if (mode) *mode = out->mode;
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(file), _O_WRONLY | _O_BINARY);
    if (fd < 0) {
        // The ACL check passed, so a failure here is a create/open failure, not "owner".
        out->reason = "open-failed";
        ::CloseHandle(file);
        ::DeleteFileW(path.c_str());
        return nullptr;
    }
    FILE* out_file = _fdopen(fd, "wb");
    if (!out_file) {
        out->reason = "open-failed";
        _close(fd);
        ::DeleteFileW(path.c_str());
    }
    return out_file;
}

inline FILE* OpenExclusiveFile(const std::wstring& path) {
    return OpenExclusiveFileProtected(path, false, nullptr, nullptr);
}

inline bool WriteFileAtomic(const std::wstring& path, const void* data, size_t size) {
    // DACL-at-create for the temporary file, then an atomic replace. The destination may not
    // exist yet; CREATE_NEW also refuses a pre-created symlink/junction at the temp name.
    static std::atomic<unsigned long> counter{0};
    const std::wstring temp = path + L".tmp-" + std::to_wstring(::GetCurrentProcessId()) + L"-" +
                              std::to_wstring(counter.fetch_add(1));
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!MakeSecurityDescriptor(&descriptor)) return false;
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.lpSecurityDescriptor = descriptor;
    attributes.bInheritHandle = FALSE;
    HANDLE file = ::CreateFileW(
        temp.c_str(), GENERIC_WRITE | READ_CONTROL | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &attributes, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    ::LocalFree(descriptor);
    if (file == INVALID_HANDLE_VALUE) return false;

    bool ok = IsRegularNonReparse(file) && WineVerifyHandlePath(file, temp, false) &&
              WineSetHandleMode(file, 0600) && IsOwnerOnlyHandle(file);
    if (ok && size) {
        DWORD written = 0;
        ok = ::WriteFile(file, data, static_cast<DWORD>(size), &written, nullptr) != 0 &&
             written == size;
    }
    if (ok) ok = ::FlushFileBuffers(file) != 0;
    ::CloseHandle(file);
    if (!ok) {
        ::DeleteFileW(temp.c_str());
        return false;
    }
    if (!::MoveFileExW(temp.c_str(), path.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ::DeleteFileW(temp.c_str());
        return false;
    }
    return VerifyPath(path, false);
}

} // namespace SanctuaryOwnerOnly
#endif
