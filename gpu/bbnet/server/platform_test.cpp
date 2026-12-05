/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Focused tests for the gvnet-server platform adapter. These run on Linux and
 * on a native/cross-built Windows executable; they use loopback and an
 * ephemeral port only. */
#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#endif

#include "platform.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

int failures = 0;

void Check(bool condition, const char* message) {
    if (condition) return;
    std::printf("FAIL: %s\n", message);
    ++failures;
}

bool Loopback(sockaddr_in* out) {
    out->sin_family = AF_INET;
    out->sin_port = 0;
    return gvnet::platform::ParseIPv4("127.0.0.1", &out->sin_addr);
}

void TestAddresses() {
    in_addr addr{};
    Check(gvnet::platform::ParseIPv4("127.0.0.1", &addr), "parse 127.0.0.1");
    Check(gvnet::platform::IsLoopbackAddress("127.0.0.1"), "loopback 127.0.0.1");
    Check(gvnet::platform::IsLoopbackAddress("localhost"), "loopback localhost");
    Check(!gvnet::platform::IsLoopbackAddress("192.0.2.1"), "not loopback 192.0.2.1");
    Check(gvnet::platform::IPv4ToString(addr) == "127.0.0.1", "format 127.0.0.1");
    Check(!gvnet::platform::Hostname().empty(), "hostname is not empty");
    Check(!gvnet::platform::ErrorText(0).empty(), "error text is not empty");
    // Interface enumeration may legitimately be empty in a container; only
    // require that every reported entry has a usable address.
    for (const auto& entry : gvnet::platform::Interfaces()) {
        Check(!entry.ip.empty(), "interface address is not empty");
        Check(gvnet::platform::IsLoopbackAddress(entry.ip) == false,
              "interface list excludes loopback");
    }
#ifdef _WIN32
    Check(sizeof(gvnet::platform::Socket) == sizeof(uintptr_t),
          "Win64 SOCKET is pointer-sized");
    const auto high = static_cast<gvnet::platform::Socket>(uintptr_t{1} << 40);
    Check(high != gvnet::platform::kInvalidSocket, "high SOCKET value is not INVALID_SOCKET");
#endif
}

void TestTcp() {
    std::string error;
    sockaddr_in address{};
    Check(Loopback(&address), "build loopback TCP address");

    const auto listener = gvnet::platform::CreateTcp();
    Check(gvnet::platform::IsValid(listener), "create TCP listener");
    Check(gvnet::platform::SetReuseAddress(listener, &error), "reuse TCP listener");
    Check(gvnet::platform::Bind(listener, address, &error), "bind TCP listener");
    Check(gvnet::platform::Listen(listener, 4, &error), "listen TCP");

    sockaddr_in bound{};
    Check(gvnet::platform::LocalAddress(listener, &bound, &error), "get TCP local address");
    Check(bound.sin_port != 0, "TCP local port assigned");

    const auto client = gvnet::platform::CreateTcp();
    Check(gvnet::platform::IsValid(client), "create TCP client");
    Check(gvnet::platform::Connect(client, bound, &error), "connect TCP client");

    sockaddr_in peer{};
    const auto accepted = gvnet::platform::Accept(listener, &peer, &error);
    Check(gvnet::platform::IsValid(accepted), "accept TCP client");
    Check(gvnet::platform::SetNonBlocking(accepted, &error), "non-blocking accepted TCP");
    Check(gvnet::platform::SetNoDelay(accepted, &error), "TCP_NODELAY accepted TCP");

    const char message[] = "ping";
    Check(gvnet::platform::Send(client, message, sizeof(message) - 1) == 4, "send TCP");

    std::vector<gvnet::platform::PollItem> polled = {
        {.fd = accepted, .want_read = true, .want_write = false},
    };
    int code = 0;
    Check(gvnet::platform::Poll(polled, 1000, &code, &error), "poll accepted TCP");
    Check(polled[0].readable, "accepted TCP is readable");

    char received[8] = {};
    Check(gvnet::platform::Recv(accepted, received, sizeof(received)) == 4, "recv TCP");
    Check(std::memcmp(received, "ping", 4) == 0, "TCP payload");
    Check(gvnet::platform::Send(accepted, "pong", 4) == 4, "send back TCP");

    std::vector<gvnet::platform::PollItem> client_polled = {
        {.fd = client, .want_read = true, .want_write = false},
    };
    Check(gvnet::platform::Poll(client_polled, 1000, &code, &error), "poll client TCP");
    Check(client_polled[0].readable, "client TCP is readable");
    char reply[8] = {};
    Check(gvnet::platform::Recv(client, reply, sizeof(reply)) == 4, "recv back TCP");
    Check(std::memcmp(reply, "pong", 4) == 0, "TCP reply payload");

    gvnet::platform::Close(accepted);
    gvnet::platform::Close(client);
    gvnet::platform::Close(listener);
}

void TestUdp() {
    std::string error;
    sockaddr_in any{};
    Check(Loopback(&any), "build loopback UDP address");

    const auto receiver = gvnet::platform::CreateUdp();
    const auto sender = gvnet::platform::CreateUdp();
    Check(gvnet::platform::IsValid(receiver) && gvnet::platform::IsValid(sender),
          "create UDP sockets");
    Check(gvnet::platform::Bind(receiver, any, &error), "bind UDP receiver");
    Check(gvnet::platform::SetNonBlocking(receiver, &error), "non-blocking UDP receiver");

    sockaddr_in receiver_address{};
    Check(gvnet::platform::LocalAddress(receiver, &receiver_address, &error),
          "get UDP receiver address");
    Check(receiver_address.sin_port != 0, "UDP receiver port assigned");

    Check(gvnet::platform::SendTo(sender, "x", 1, receiver_address) == 1, "send UDP");
    std::vector<gvnet::platform::PollItem> polled = {
        {.fd = receiver, .want_read = true, .want_write = false},
    };
    int code = 0;
    Check(gvnet::platform::Poll(polled, 1000, &code, &error), "poll UDP");
    Check(polled[0].readable, "UDP receiver is readable");

    char byte = 0;
    sockaddr_in from{};
    Check(gvnet::platform::RecvFrom(receiver, &byte, 1, &from) == 1, "recv UDP");
    Check(byte == 'x', "UDP payload");
    Check(gvnet::platform::RecvFrom(receiver, &byte, 1, &from) < 0, "empty UDP would block");
    Check(gvnet::platform::WouldBlock(gvnet::platform::GetSocketError()),
          "UDP would-block classification");

    gvnet::platform::Close(receiver);
    gvnet::platform::Close(sender);
}

void TestAtomicFile() {
    std::string error;
    const std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("gvnet-platform-test-" + std::to_string(reinterpret_cast<uintptr_t>(&failures)) + ".json");
    const std::string body = "{\"ok\":true}\n";
    Check(gvnet::platform::AtomicWriteFile0600(path.string(), body, &error),
          "atomic status file write");

    std::string read;
    Check(gvnet::platform::ReadTextFile(path.string(), 4096, &read, &error),
          "status file read");
    Check(read == body, "status file contents");

#ifndef _WIN32
    struct stat info {};
    Check(::stat(path.c_str(), &info) == 0, "stat status file");
    Check((info.st_mode & 0777) == 0600, "status file mode 0600");

    const std::filesystem::path secret =
        std::filesystem::temp_directory_path() /
        ("gvnet-secret-reader-" + std::to_string(::getpid()));
    const int fd = ::open(secret.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    Check(fd >= 0, "create a 0644 secret file");
    if (fd >= 0) {
        Check(::write(fd, "ABCDEFGHIJKLMNOP\n", 17) == 17, "write the secret file");
        ::close(fd);
        std::string value, read_error;
        Check(!gvnet::platform::ReadRoomCodesFile(secret.string(), &value, &read_error),
              "a 0644 password/room-code file is refused");
        Check(read_error.find("chmod 600") != std::string::npos,
              "the 0644 error names the chmod 600 fix");
        (void)::chmod(secret.c_str(), 0600);
        Check(gvnet::platform::ReadRoomCodesFile(secret.string(), &value, &read_error) &&
                  value == "ABCDEFGHIJKLMNOP\n",
              "the same file is accepted at 0600");
    }
    ::unlink(secret.c_str());
#endif

    gvnet::platform::RemoveFile(path.string());
    Check(!std::filesystem::exists(path), "status file removed");
}

void TestStopFlag() {
    gvnet::platform::StopFlag flag;
    Check(!flag.IsSet(), "stop flag starts clear");
    flag.Set();
    Check(flag.IsSet(), "stop flag sets");
}

void NoopStopHandler() {}

void TestTerminationHandler() {
    const bool installed = gvnet::platform::InstallTerminationHandler(NoopStopHandler);
#ifdef _WIN32
    if (installed) {
        Check(gvnet::platform::UninstallTerminationHandler(),
              "uninstall console stop handler");
        std::printf("ok: console stop handler installed and removed\n");
    } else {
        std::printf("SKIP: console stop handler is unavailable in this session\n");
    }
#else
    Check(installed, "install POSIX stop handler");
    Check(gvnet::platform::UninstallTerminationHandler(), "uninstall POSIX stop handler");
#endif
}

#ifdef _WIN32
bool TestTokenSid(TOKEN_INFORMATION_CLASS cls, std::vector<unsigned char>* storage, PSID* sid) {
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

bool TestCurrentUserSid(std::vector<unsigned char>* storage, PSID* sid) {
    return TestTokenSid(TokenUser, storage, sid);
}

bool TestCurrentOwnerSid(std::vector<unsigned char>* storage, PSID* sid) {
    return TestTokenSid(TokenOwner, storage, sid);
}

bool TestOwnerOnlyAcl(const std::filesystem::path& path, std::string* why) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PSID owner = nullptr;
    PACL dacl = nullptr;
    const DWORD rc = ::GetNamedSecurityInfoW(
        const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &dacl,
        nullptr, &descriptor);
    if (rc != ERROR_SUCCESS || descriptor == nullptr) {
        if (descriptor) ::LocalFree(descriptor);
        if (why) *why = "GetNamedSecurityInfo " + std::to_string(rc);
        return false;
    }
    const DWORD length = ::GetSecurityDescriptorLength(descriptor);
    const bool ok = length >= sizeof(SECURITY_DESCRIPTOR) &&
                    gvnet::platform::IsOwnerOnlySecurityDescriptor(descriptor, length);
    if (!ok && why) *why = "the bounded owner-only verifier rejected the file DACL";
    ::LocalFree(descriptor);
    return ok;
}

bool BuildOwnerOnlyDescriptorFor(PSID owner, PSECURITY_DESCRIPTOR* out) {
    LPWSTR text = nullptr;
    if (!owner || !::ConvertSidToStringSidW(owner, &text)) return false;
    const std::wstring sid(text);
    ::LocalFree(text);
    const std::wstring sddl = L"O:" + sid + L"D:PAI(A;;FA;;;" + sid + L")";
    return ::ConvertStringSecurityDescriptorToSecurityDescriptorW(
               sddl.c_str(), SDDL_REVISION_1, out, nullptr) != 0;
}

bool BuildOwnerOnlyDescriptor(PSECURITY_DESCRIPTOR* out) {
    std::vector<unsigned char> storage;
    PSID user = nullptr;
    return TestCurrentUserSid(&storage, &user) && BuildOwnerOnlyDescriptorFor(user, out);
}

/* Append an inherited-looking BUILTIN\Users read ACE to a file's DACL. The
 * resulting DACL is unprotected and has two allow ACEs, which the owner-only
 * verifier must reject. */
bool AddInheritedUsersReadAce(const std::filesystem::path& path, std::string* why) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    PSID owner = nullptr;
    PACL dacl = nullptr;
    DWORD rc = ::GetNamedSecurityInfoW(const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
                                       DACL_SECURITY_INFORMATION, &owner, nullptr, &dacl,
                                       nullptr, &descriptor);
    if (rc != ERROR_SUCCESS || !descriptor || !dacl) {
        if (descriptor) ::LocalFree(descriptor);
        if (why) *why = "GetNamedSecurityInfo " + std::to_string(rc);
        return false;
    }
    ACL_SIZE_INFORMATION info{};
    bool ok = ::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation) != 0;
    std::vector<unsigned char> storage(4096);
    PACL built = reinterpret_cast<PACL>(storage.data());
    if (ok) ok = ::InitializeAcl(built, static_cast<DWORD>(storage.size()), ACL_REVISION) != 0;
    for (DWORD i = 0; ok && i < info.AceCount; ++i) {
        LPVOID ace = nullptr;
        if (!::GetAce(dacl, i, &ace)) {
            ok = false;
            break;
        }
        const auto* header = static_cast<const ACE_HEADER*>(ace);
        ok = ::AddAce(built, ACL_REVISION, MAXDWORD, ace, header->AceSize) != 0;
    }
    PSID users = nullptr;
    if (ok) ok = ::ConvertStringSidToSidW(L"S-1-5-32-545", &users) != 0; // BUILTIN\Users
    if (ok) {
        ok = ::AddAccessAllowedAceEx(built, ACL_REVISION, INHERITED_ACE, FILE_GENERIC_READ,
                                     users) != 0;
    }
    if (users) ::LocalFree(users);
    if (ok) {
        rc = ::SetNamedSecurityInfoW(const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
                                     DACL_SECURITY_INFORMATION, nullptr, nullptr, built, nullptr);
        ok = rc == ERROR_SUCCESS;
    }
    if (!ok && why) *why = "could not add the inherited Users ACE (" + std::to_string(rc) + ")";
    ::LocalFree(descriptor);
    return ok;
}

void TestWindowsSecretFiles() {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("gvnet-secret-test-" + std::to_string(::GetCurrentProcessId()));
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
    std::filesystem::create_directories(dir);
    const std::string body = "ABCD-EFGH-JKLM-NPQR\n";
    std::string error;
    std::string read;
    std::string why;

    const std::filesystem::path path = dir / "room-code";
    std::string message = "Windows room-code file created with owner-only DACL";
    const bool created = gvnet::platform::WriteNewSecretFile(path.string(), body, &error);
    if (!created) message += ": " + error;
    Check(created, message.c_str());
    if (created) {
        Check(gvnet::platform::ReadRoomCodesFile(path.string(), &read, &error) &&
                  read == body,
              "an owner-only room-code file is accepted");
        why.clear();
        const bool acl = TestOwnerOnlyAcl(path, &why);
        message = "Windows room-code file ACL is owner-only";
        if (!acl) message += ": " + why;
        Check(acl, message.c_str());
        Check(!gvnet::platform::WriteNewSecretFile(path.string(), "x", &error),
              "CREATE_NEW refuses to overwrite an existing room-code file");
    }

    const std::filesystem::path inherited = dir / "inherited-code";
    Check(gvnet::platform::WriteNewSecretFile(inherited.string(), body, &error),
          "seed the inherited-ACL room-code file");
    why.clear();
    if (AddInheritedUsersReadAce(inherited, &why)) {
        Check(!gvnet::platform::ReadRoomCodesFile(inherited.string(), &read, &error),
              "a room-code file with an inherited Users read ACE is refused");
    } else {
        std::printf("SKIP: could not add an inherited Users ACE: %s\n", why.c_str());
    }

    const std::filesystem::path target = dir / "target-code";
    const std::filesystem::path link = dir / "link-code";
    Check(gvnet::platform::WriteNewSecretFile(target.string(), body, &error),
          "seed the reparse-point target");
#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif
    if (::CreateSymbolicLinkW(link.c_str(), target.c_str(),
                              SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
        Check(!gvnet::platform::ReadRoomCodesFile(link.string(), &read, &error),
              "a reparse-point room-code file is refused");
        ::DeleteFileW(link.c_str());
    } else {
        std::printf("SKIP: cannot create a symlink without privilege (%lu)\n",
                    ::GetLastError());
    }

    // A foreign owner normally needs SeRestorePrivilege. If this token can create one, the
    // owner check must reject it; otherwise the case is skipped with a note.
    PSECURITY_DESCRIPTOR foreign_sd = nullptr;
    if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"O:BU D:PAI(A;;FA;;;BU)", SDDL_REVISION_1, &foreign_sd, nullptr)) {
        SECURITY_ATTRIBUTES attributes{};
        attributes.nLength = sizeof(attributes);
        attributes.lpSecurityDescriptor = foreign_sd;
        const std::filesystem::path foreign = dir / "foreign-code";
        HANDLE file = ::CreateFileW(foreign.c_str(), GENERIC_WRITE, 0, &attributes, CREATE_NEW,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            (void)::WriteFile(file, body.data(), static_cast<DWORD>(body.size()), &written,
                              nullptr);
            ::CloseHandle(file);
            Check(!gvnet::platform::ReadRoomCodesFile(foreign.string(), &read, &error),
                  "a room-code file owned by another SID is refused");
        } else {
            std::printf("SKIP: cannot create a foreign-owned file without admin (%lu)\n",
                        ::GetLastError());
        }
        ::LocalFree(foreign_sd);
    } else {
        std::printf("SKIP: cannot build a foreign-owner descriptor\n");
    }

    std::filesystem::remove_all(dir, ignored);
}

void ExpectRejected(std::vector<unsigned char> data, size_t length, const char* what) {
    if (gvnet::platform::IsOwnerOnlySecurityDescriptor(data.data(), length)) {
        std::printf("FAIL: bounded verifier accepted %s\n", what);
        ++failures;
    }
}

/* Craft self-relative descriptors by patching a known-good one. Each case must
 * be rejected without reading past the supplied length: a truncated buffer, an
 * oversized ACL/ACE, a bogus SID count, a non-full-control mask, a foreign SID,
 * an inherited/denied ACE and an unprotected DACL. */
void TestCraftedAclVerifier() {
    Check(!gvnet::platform::IsOwnerOnlySecurityDescriptor(nullptr, 0),
          "bounded verifier rejects a null descriptor");

    PSECURITY_DESCRIPTOR valid = nullptr;
    Check(BuildOwnerOnlyDescriptor(&valid), "build a valid owner-only descriptor");
    if (!valid) return;
    const DWORD length = ::GetSecurityDescriptorLength(valid);
    Check(gvnet::platform::IsOwnerOnlySecurityDescriptor(valid, length),
          "bounded verifier accepts a valid owner-only descriptor");

    // The file owner and its single ACE may each be TokenUser or TokenOwner; an elevated token's
    // default owner (often BUILTIN\Administrators) must not make its own file look foreign.
    for (const bool use_user : {true, false}) {
        std::vector<unsigned char> storage;
        PSID sid = nullptr;
        const bool have = use_user ? TestCurrentUserSid(&storage, &sid)
                                   : TestCurrentOwnerSid(&storage, &sid);
        Check(have, use_user ? "read the token user SID" : "read the token owner SID");
        bool is_admin = false;
        PSID admin = nullptr;
        if (have && !use_user && ::ConvertStringSidToSidW(L"S-1-5-32-544", &admin)) {
            is_admin = ::EqualSid(sid, admin) != 0;
            ::LocalFree(admin);
        }
        bool is_user = use_user;
        if (have && !use_user) {
            std::vector<unsigned char> user_storage;
            PSID user = nullptr;
            if (TestCurrentUserSid(&user_storage, &user)) is_user = ::EqualSid(sid, user) != 0;
        }
        PSECURITY_DESCRIPTOR both = nullptr;
        if (have && BuildOwnerOnlyDescriptorFor(sid, &both)) {
            const bool accepted = gvnet::platform::IsOwnerOnlySecurityDescriptor(
                both, ::GetSecurityDescriptorLength(both));
            // A normal user's TokenOwner is the same SID as TokenUser, so accept that too.
            Check(accepted == (is_user || is_admin),
                  use_user ? "verifier accepts a user-owned user ACE"
                           : is_user ? "verifier accepts a normal user-owned default-owner ACE"
                           : is_admin ? "verifier accepts an administrators-owned ACE"
                                      : "verifier rejects an unrelated default owner");
            ::LocalFree(both);
        } else {
            Check(false, "build a descriptor for the token SID");
        }
    }

    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL dacl = nullptr;
    LPVOID ace = nullptr;
    ACL_SIZE_INFORMATION info{};
    const bool shape = ::GetSecurityDescriptorDacl(valid, &present, &dacl, &defaulted) &&
                       present && dacl && ::GetAce(dacl, 0, &ace) &&
                       ::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation);
    Check(shape, "valid descriptor has a bounded DACL and ACE");
    if (shape) {
        const auto* base = static_cast<const unsigned char*>(valid);
        const size_t dacl_offset = static_cast<size_t>(
            reinterpret_cast<const unsigned char*>(dacl) - base);
        const size_t ace_offset = static_cast<size_t>(
            reinterpret_cast<const unsigned char*>(ace) - base);
        std::vector<unsigned char> bytes(base, base + length);

        ExpectRejected(bytes, sizeof(SECURITY_DESCRIPTOR) - 1, "a truncated header");
        ExpectRejected(bytes, dacl_offset + sizeof(ACL) - 1, "a truncated ACL");
        ExpectRejected(bytes, dacl_offset + info.AclBytesInUse - 1, "a truncated ACE");

        {
            auto mutated = bytes;
            reinterpret_cast<ACL*>(mutated.data() + dacl_offset)->AclSize = 0xffff;
            ExpectRejected(std::move(mutated), length, "an oversized ACL");
        }
        {
            auto mutated = bytes;
            reinterpret_cast<ACE_HEADER*>(mutated.data() + ace_offset)->AceSize = 0xffff;
            ExpectRejected(std::move(mutated), length, "an oversized ACE");
        }
        {
            auto mutated = bytes;
            reinterpret_cast<SID*>(mutated.data() + ace_offset +
                                    FIELD_OFFSET(ACCESS_ALLOWED_ACE, SidStart))
                ->SubAuthorityCount = 0xff;
            ExpectRejected(std::move(mutated), length, "a SID count past the ACE");
        }
        {
            auto mutated = bytes;
            auto* allowed = reinterpret_cast<ACCESS_ALLOWED_ACE*>(mutated.data() + ace_offset);
            allowed->Mask = FILE_GENERIC_READ;
            ExpectRejected(std::move(mutated), length, "a non-full-control owner mask");
        }
        {
            auto mutated = bytes;
            auto* allowed = reinterpret_cast<ACCESS_ALLOWED_ACE*>(mutated.data() + ace_offset);
            static const unsigned char everyone[12] = {1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0};
            std::memcpy(&allowed->SidStart, everyone, sizeof(everyone));
            ExpectRejected(std::move(mutated), length, "a broad foreign ACE SID");
        }
        {
            auto mutated = bytes;
            reinterpret_cast<ACE_HEADER*>(mutated.data() + ace_offset)->AceType =
                ACCESS_DENIED_ACE_TYPE;
            ExpectRejected(std::move(mutated), length, "a denied (non-allow) ACE");
        }
        {
            auto mutated = bytes;
            reinterpret_cast<ACE_HEADER*>(mutated.data() + ace_offset)->AceFlags |=
                INHERITED_ACE;
            ExpectRejected(std::move(mutated), length, "an inherited ACE");
        }
        {
            auto mutated = bytes;
            reinterpret_cast<SECURITY_DESCRIPTOR*>(mutated.data())->Control &=
                ~static_cast<SECURITY_DESCRIPTOR_CONTROL>(SE_DACL_PROTECTED);
            ExpectRejected(std::move(mutated), length, "an unprotected DACL");
        }
        {
            auto mutated = bytes;
            reinterpret_cast<SECURITY_DESCRIPTOR*>(mutated.data())->Control &=
                ~static_cast<SECURITY_DESCRIPTOR_CONTROL>(SE_SELF_RELATIVE);
            ExpectRejected(std::move(mutated), length, "a non-self-relative descriptor");
        }
    }
    ::LocalFree(valid);

    PSECURITY_DESCRIPTOR foreign = nullptr;
    if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"O:S-1-1-0D:PAI(A;;FA;;;S-1-1-0)", SDDL_REVISION_1, &foreign, nullptr) &&
        foreign) {
        Check(!gvnet::platform::IsOwnerOnlySecurityDescriptor(
                  foreign, ::GetSecurityDescriptorLength(foreign)),
              "bounded verifier rejects a foreign owner");
        ::LocalFree(foreign);
    } else {
        Check(false, "build a foreign-owner descriptor");
    }
}

void TestWindowsAcl() {
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("gvnet-acl-test-" + std::to_string(::GetCurrentProcessId()));
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
    std::filesystem::create_directories(dir);
    const std::filesystem::path path = dir / "status.json";
    std::string error;
    std::string why;

    TestCraftedAclVerifier();

    const bool created =
        gvnet::platform::AtomicWriteFile0600(path.string(), "{\"a\":1}\n", &error);
    std::string message = "Windows status file written with owner-only ACL";
    if (!created) message += ": " + error;
    Check(created, message.c_str());
    if (created) {
        why.clear();
        const bool acl = TestOwnerOnlyAcl(path, &why);
        message = "Windows status file ACL is owner-only";
        if (!acl) message += ": " + why;
        Check(acl, message.c_str());

        const bool replaced =
            gvnet::platform::AtomicWriteFile0600(path.string(), "{\"a\":2}\n", &error);
        message = "Windows status file replaced over an existing file";
        if (!replaced) message += ": " + error;
        Check(replaced, message.c_str());
        if (replaced) {
            why.clear();
            const bool acl2 = TestOwnerOnlyAcl(path, &why);
            message = "replaced Windows status file ACL is owner-only";
            if (!acl2) message += ": " + why;
            Check(acl2, message.c_str());
            std::string read;
            Check(gvnet::platform::ReadTextFile(path.string(), 128, &read, &error) &&
                      read == "{\"a\":2}\n",
                  "replaced Windows status file contents");
        }
    }

    // A target opened without delete sharing makes MoveFileEx fail. The old
    // body and its ACL must remain, and the verified temp must be removed (or
    // its cleanup failure reported), never published under the old ACL.
    const std::filesystem::path held_path = dir / "held.json";
    const std::string old_body = "{\"old\":1}\n";
    Check(gvnet::platform::AtomicWriteFile0600(held_path.string(), old_body, &error),
          "seed the open-target status file");
    HANDLE held = ::CreateFileW(held_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(held != INVALID_HANDLE_VALUE, "open the status file without delete sharing");
    if (held != INVALID_HANDLE_VALUE) {
        std::string publish_error;
        const bool published = gvnet::platform::AtomicWriteFile0600(
            held_path.string(), "{\"new\":2}\n", &publish_error);
        Check(!published, "publishing over an open status file fails closed");
        Check(publish_error.find("cleanup failed") == std::string::npos,
              "open-target failure cleans up its secure temp file");
        ::CloseHandle(held);
        std::string read;
        Check(gvnet::platform::ReadTextFile(held_path.string(), 128, &read, &error) &&
                  read == old_body,
              "open-target failure preserves the old status body");
        why.clear();
        const bool acl = TestOwnerOnlyAcl(held_path, &why);
        message = "open-target failure preserves the owner-only ACL";
        if (!acl) message += ": " + why;
        Check(acl, message.c_str());
    }

    // A failing publish must not leave a temp file behind.
    const std::filesystem::path as_directory = dir / "not-a-file";
    std::filesystem::create_directories(as_directory);
    std::string failed;
    Check(!gvnet::platform::AtomicWriteFile0600(as_directory.string(), "x", &failed),
          "Windows status file write to a directory fails");
    bool temp_left = false;
    for (const auto& entry : std::filesystem::directory_iterator(dir))
        if (entry.path().filename().wstring().starts_with(L"gvnet-")) temp_left = true;
    Check(!temp_left, "failed Windows status file write leaves no temp file");

    std::filesystem::remove_all(dir, ignored);
}
#endif

} // namespace

int main() {
    std::string error;
    if (!gvnet::platform::Startup(&error)) {
        std::printf("FAIL: startup: %s\n", error.c_str());
        return 1;
    }
    TestAddresses();
    TestTcp();
    TestUdp();
    TestAtomicFile();
    TestStopFlag();
    TestTerminationHandler();
#ifdef _WIN32
    TestWindowsAcl();
    TestWindowsSecretFiles();
#endif
    gvnet::platform::Cleanup();
    if (failures) {
        std::printf("%d platform check(s) failed\n", failures);
        return 1;
    }
    std::printf("OK: platform wrapper tests\n");
    return 0;
}
