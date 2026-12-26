// Windows only, for a real NTFS volume: a net-diag folder with inherited permissions (restored or
// copied by the player) is set aside with its files, and a private one takes its place.
// Usage: owner-only-win-test.exe <new empty folder>. Wine's ACLs are synthetic: it is skipped there.
#include "../gpu/shim/owner_only_win.h"

#include <cstdio>

using namespace SanctuaryOwnerOnly;

static int check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "ok" : "FAILED", what);
    return ok ? 0 : 1;
}
static bool exists(const std::wstring& path) {
    return ::GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}
static bool restored_folder(const std::wstring& leaf) {
    if (!::CreateDirectoryW(leaf.c_str(), nullptr)) return false; // inherits the parent's ACL
    HANDLE file = ::CreateFileW((leaf + L"\\old.jsonl").c_str(), GENERIC_WRITE, 0, nullptr,
                                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    ::CloseHandle(file);
    return true;
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    if (RunningUnderWine()) {
        std::puts("SKIP: Wine");
        return 0;
    }
    const std::wstring leaf = std::wstring(argv[1]) + L"\\net-diag";
    int bad = 0;
    bool moved = false;
    AclResult acl;
    bad += check(restored_folder(leaf), "a folder with inherited permissions");
    bad += check(!EnsureDirectoryProtected(leaf, true, nullptr, &acl) &&
                     !::strcmp(acl.reason, "not-owner-only"),
                 "the plain check refuses it (rc13)");
    bad += check(EnsureDirectoryReplacing(leaf, true, nullptr, &acl, &moved) && moved, "replaced");
    bad += check(exists(leaf + L"-old\\old.jsonl"), "the old file is kept in net-diag-old");
    bad += check(!exists(leaf + L"\\old.jsonl"), "the new folder is empty");
    bad += check(EnsureDirectoryProtected(leaf, false, nullptr, &acl), "the new folder is private");
    bad += check(EnsureDirectoryReplacing(leaf, true, nullptr, &acl, &moved) && !moved,
                 "a private folder is left alone");
    bad += check(::RemoveDirectoryW(leaf.c_str()) && restored_folder(leaf) &&
                     EnsureDirectoryReplacing(leaf, true, nullptr, &acl, &moved) && moved &&
                     exists(leaf + L"-old-2\\old.jsonl"),
                 "a second one becomes net-diag-old-2");
    std::puts(bad ? "owner-only-win-test: FAILED" : "owner-only-win-test: ok");
    return bad != 0;
}
