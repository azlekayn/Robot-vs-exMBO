// SPDX-License-Identifier: GPL-2.0-or-later
// Opt-in online diagnostics writer (Phase 0/1). See sanctuary_net_diag.h for the record
// format and the off-path contract. This file lives in libexmbogpu, which is already
// linked by both the C runtime (title/user dir) and the online module (timeline + peers).

#define EXMBO_DIAG_BUILD_WRITER 1
#include "sanctuary_net_diag.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <climits>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <sys/stat.h>
#include "owner_only_win.h"
#else
#include <dlfcn.h>
#include <fcntl.h>
#ifdef __linux__
#include <sys/random.h>
#endif
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using u8 = unsigned char;
using u16 = unsigned short;
using u32 = unsigned int;
using u64 = unsigned long long;
using s32 = int;

// ---- SHA-256 (build hashes / peer aliases; no OpenSSL dependency in the GPU library) --------

struct Sha256 {
    u32 state[8]{};
    u64 bitlen = 0;
    u8 data[64]{};
    size_t datalen = 0;
};

inline u32 Rotr(u32 x, u32 n) {
    return (x >> n) | (x << (32 - n));
}

void ShaInit(Sha256* c) {
    c->state[0] = 0x6a09e667u;
    c->state[1] = 0xbb67ae85u;
    c->state[2] = 0x3c6ef372u;
    c->state[3] = 0xa54ff53au;
    c->state[4] = 0x510e527fu;
    c->state[5] = 0x9b05688cu;
    c->state[6] = 0x1f83d9abu;
    c->state[7] = 0x5be0cd19u;
    c->bitlen = 0;
    c->datalen = 0;
}

void ShaTransform(Sha256* c, const u8* d) {
    static const u32 k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
        0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
        0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
        0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
        0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
        0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
    u32 w[64];
    for (u32 i = 0; i < 16; ++i) {
        w[i] = (u32(d[i * 4]) << 24) | (u32(d[i * 4 + 1]) << 16) | (u32(d[i * 4 + 2]) << 8) |
               u32(d[i * 4 + 3]);
    }
    for (u32 i = 16; i < 64; ++i) {
        const u32 s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const u32 s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    u32 a = c->state[0], b = c->state[1], cc = c->state[2], d0 = c->state[3];
    u32 e = c->state[4], f = c->state[5], g = c->state[6], h = c->state[7];
    for (u32 i = 0; i < 64; ++i) {
        const u32 s1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
        const u32 ch = (e & f) ^ (~e & g);
        const u32 t1 = h + s1 + ch + k[i] + w[i];
        const u32 s0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
        const u32 maj = (a & b) ^ (a & cc) ^ (b & cc);
        const u32 t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d0 + t1;
        d0 = cc;
        cc = b;
        b = a;
        a = t1 + t2;
    }
    c->state[0] += a;
    c->state[1] += b;
    c->state[2] += cc;
    c->state[3] += d0;
    c->state[4] += e;
    c->state[5] += f;
    c->state[6] += g;
    c->state[7] += h;
}

void ShaUpdate(Sha256* c, const void* data, size_t len) {
    const auto* p = static_cast<const u8*>(data);
    c->bitlen += u64(len) * 8;
    while (len != 0) {
        const size_t take = std::min(len, sizeof(c->data) - c->datalen);
        std::memcpy(c->data + c->datalen, p, take);
        c->datalen += take;
        p += take;
        len -= take;
        if (c->datalen == sizeof(c->data)) {
            ShaTransform(c, c->data);
            c->datalen = 0;
        }
    }
}

void ShaFinal(Sha256* c, u8 out[32]) {
    const u64 bits = c->bitlen;
    const u8 pad = 0x80;
    ShaUpdate(c, &pad, 1);
    const u8 zero = 0;
    while (c->datalen != 56) {
        ShaUpdate(c, &zero, 1);
    }
    u8 len[8];
    for (int i = 0; i < 8; ++i) {
        len[7 - i] = u8(bits >> (i * 8));
    }
    ShaUpdate(c, len, 8);
    for (int i = 0; i < 8; ++i) {
        out[i * 4] = u8(c->state[i] >> 24);
        out[i * 4 + 1] = u8(c->state[i] >> 16);
        out[i * 4 + 2] = u8(c->state[i] >> 8);
        out[i * 4 + 3] = u8(c->state[i]);
    }
}

std::string Hex(const u8* data, size_t len) {
    static const char digits[] = "0123456789abcdef";
    std::string s(len * 2, '0');
    for (size_t i = 0; i < len; ++i) {
        s[i * 2] = digits[data[i] >> 4];
        s[i * 2 + 1] = digits[data[i] & 15];
    }
    return s;
}

// ---- OS CSPRNG and file/path helpers ---------------------------------------------------------

bool OsRandom(void* buffer, size_t length) {
#ifdef _WIN32
    return BCryptGenRandom(nullptr, static_cast<PUCHAR>(buffer), static_cast<ULONG>(length),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
    size_t offset = 0;
#ifdef __linux__
    while (offset < length) {
        const ssize_t n = getrandom(static_cast<char*>(buffer) + offset, length - offset, 0);
        if (n > 0) {
            offset += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
#endif
    if (offset < length) {
        // getrandom is Linux-only; /dev/urandom is the portable fallback. If it fails we
        // refuse to start diagnostics rather than use a predictable salt.
        FILE* f = std::fopen("/dev/urandom", "rb");
        if (!f) {
            return false;
        }
        const size_t n = std::fread(static_cast<char*>(buffer) + offset, 1, length - offset, f);
        std::fclose(f);
        if (n != length - offset) {
            return false;
        }
    }
    return true;
#endif
}

// A CSPRNG returning a constant value (including all zeroes) is degenerate, not random.
bool IsDegenerate(const void* buffer, size_t length) {
    const auto* bytes = static_cast<const u8*>(buffer);
    if (length == 0) {
        return true;
    }
    for (size_t i = 1; i < length; ++i) {
        if (bytes[i] != bytes[0]) {
            return false;
        }
    }
    return true;
}

#ifdef _WIN32
std::wstring Utf8ToWide(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (n <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), n);
    if (!out.empty() && out.back() == L'\0') {
        out.pop_back();
    }
    return out;
}

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, out.data(), n, nullptr, nullptr);
    if (!out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return out;
}
#endif

FILE* OpenReadFile(const std::string& path) {
#ifdef _WIN32
    const std::wstring wide = Utf8ToWide(path);
    return wide.empty() ? nullptr : _wfopen(wide.c_str(), L"rb");
#else
    return std::fopen(path.c_str(), "rb");
#endif
}

// How the session directory/file is protected: "owner" (the DACL/POSIX mode was verified
// owner-only) or "volume" (a volume that stores no per-file ACLs, e.g. exFAT/FAT32: the
// guarantee is the volume's default access, named in the session record and on the console).
// Empty while diagnostics are off.
const char* g_protection = "";
char g_refusal[64] = "";

// A refusal line must never print a success token. The Windows helper reports fixed refusal
// tokens; this maps a caller bug (an unset/"ok"/"owner"/"volume" reason on a failure) to a
// refusal token so the console can never read "refused (ok)" or "refused (owner)"
// (R3/R2 Med 2026-12-15).
const char* RefusalToken(const char* reason) {
    if (!reason || !*reason) return "refused";
    if (std::strcmp(reason, "owner") == 0 || std::strcmp(reason, "volume") == 0 ||
        std::strcmp(reason, "ok") == 0)
        return "create-failed";
    return reason;
}

FILE* OpenExclusiveFile(const std::string& path) {
#ifdef _WIN32
    const std::wstring wide = Utf8ToWide(path);
    if (wide.empty()) {
        return nullptr;
    }
    // The diagnostics leaf (only) may take the named reduced mode on a no-ACL volume; save
    // data keeps the strict OpenExclusiveFile.
    SanctuaryOwnerOnly::AclResult acl;
    FILE* file = SanctuaryOwnerOnly::OpenExclusiveFileProtected(wide, true, nullptr, &acl);
    if (file) {
        g_protection = acl.mode == SanctuaryOwnerOnly::AclMode::VolumeDefault ? "volume" : "owner";
    } else if (!g_refusal[0]) {
        std::snprintf(g_refusal, sizeof(g_refusal), "%s", RefusalToken(acl.reason));
    }
    return file;
#else
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        return nullptr;
    }
    FILE* f = fdopen(fd, "wb");
    if (!f) {
        close(fd);
        return nullptr;
    }
    g_protection = "owner";
    return f;
#endif
}

std::string Sha256OfFile(const std::string& path) {
    FILE* f = OpenReadFile(path);
    if (!f) {
        return {};
    }
    Sha256 c;
    ShaInit(&c);
    std::vector<u8> buf(1 << 16);
    size_t n;
    while ((n = std::fread(buf.data(), 1, buf.size(), f)) != 0) {
        ShaUpdate(&c, buf.data(), n);
    }
    const bool failed = std::ferror(f) != 0;
    std::fclose(f);
    if (failed) {
        return {};
    }
    u8 digest[32];
    ShaFinal(&c, digest);
    return Hex(digest, sizeof(digest));
}

// ---- small helpers ---------------------------------------------------------------------------

u64 NowNs() {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count());
}

std::string WallIso() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto secs = time_point_cast<seconds>(now);
    const auto ms = duration_cast<milliseconds>(now - secs).count();
    const std::time_t t = system_clock::to_time_t(secs);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[64];
    const int n = std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                                tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                                tm.tm_min, tm.tm_sec, int(ms));
    return n > 0 && n < int(sizeof(buf)) ? std::string(buf, size_t(n)) : std::string();
}

std::string UtcStamp() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    const int n = std::snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d%02d%02d",
                                tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                                tm.tm_min, tm.tm_sec);
    return n > 0 && n < int(sizeof(buf)) ? std::string(buf, size_t(n)) : std::string("session");
}

// Keep a bounded tail of sessions: the newest kRetainedSessions files, and no more than
// kRetainedBytes in total. Pruning runs only at start, before the new file exists; a session
// that is already recording is never deleted. Best effort: a locked/read-only file is skipped.
constexpr size_t kRetainedSessions = 8;
constexpr std::uintmax_t kRetainedBytes = 50ull * 1024ull * 1024ull;
// One session stops growing here. Before the line that would cross the cap, the writer emits a
// single "capped" record and drops the rest; session_end is still written. The startup prune
// above remains the directory-level backstop for a long series of short sessions.
constexpr std::uintmax_t kSessionBytes = 20ull * 1024ull * 1024ull;

// Remove the oldest net-diag sessions until the directory keeps fewer than
// kRetainedSessions files and at most kRetainedBytes. Called before the new session file is
// created, so the cleanup can always leave room for the run that just started.
void PruneOldSessions(const std::string& dir) {
    std::error_code ec;
    std::vector<std::filesystem::directory_entry> files;
    std::filesystem::directory_iterator it(dir, ec);
    const std::filesystem::directory_iterator end;
    while (!ec && it != end) {
        const auto& entry = *it;
        std::error_code type_ec;
        if (entry.is_regular_file(type_ec) && !type_ec &&
            entry.path().extension() == ".jsonl") {
            files.push_back(entry);
        }
        it.increment(ec);
    }
    if (ec) {
        return; // unreadable directory: leave it alone, the writer will report its own error
    }
    std::sort(files.begin(), files.end(), [](const auto& left, const auto& right) {
        return left.path().filename() < right.path().filename();
    });
    std::uintmax_t total = 0;
    for (const auto& entry : files) {
        std::error_code size_ec;
        const auto size = entry.file_size(size_ec);
        if (!size_ec) {
            total += size;
        }
    }
    size_t first = 0;
    while (first < files.size() &&
           (files.size() - first >= kRetainedSessions || total > kRetainedBytes)) {
        std::error_code size_ec;
        const auto size = files[first].file_size(size_ec);
        if (!size_ec && total >= size) {
            total -= size;
        } else {
            total = 0;
        }
        std::error_code remove_ec;
        std::filesystem::remove(files[first].path(), remove_ec);
        ++first;
    }
}

std::string JsonEscape(const char* text) {
    std::string out;
    if (!text) {
        return out;
    }
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p; ++p) {
        const unsigned char c = *p;
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\b':
            out += "\\b";
            break;
        case '\f':
            out += "\\f";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20) {
                char esc[8];
                const int n = std::snprintf(esc, sizeof(esc), "\\u%04x", unsigned(c));
                if (n > 0 && n < int(sizeof(esc))) {
                    out.append(esc, size_t(n));
                }
            } else {
                out.push_back(char(c));
            }
        }
    }
    return out;
}

std::string FmtDouble(double value, int precision) {
    char buf[64];
    const int n = std::snprintf(buf, sizeof(buf), "%.*f", precision, value);
    return n > 0 && n < int(sizeof(buf)) ? std::string(buf, size_t(n)) : std::string("0");
}

std::string DirName(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    if (slash == std::string::npos) {
        return ".";
    }
    if (slash == 0) {
        return path.substr(0, 1);
    }
    return path.substr(0, slash);
}

std::string BaseName(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string SelfPath() {
#ifdef _WIN32
    std::wstring buffer(512, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buffer.data(), DWORD(buffer.size()));
        if (n == 0) {
            return {};
        }
        if (n < buffer.size() - 1) {
            buffer.resize(n);
            return WideToUtf8(buffer);
        }
        if (buffer.size() >= 32768) {
            return {};
        }
        buffer.resize(buffer.size() * 2);
    }
#else
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) {
        return {};
    }
    buf[n] = '\0';
    return buf;
#endif
}

bool MakeDirs(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    // Only the diagnostics leaf (user/net-diag) is forced owner-only. Ancestors, including
    // an existing user directory, are never chmod'd; create_directories creates missing
    // ancestors with the process umask and leaves them as they are.
#ifdef _WIN32
    const std::wstring wide = Utf8ToWide(path);
    if (wide.empty()) {
        return false;
    }
    // A volume without per-file ACLs (exFAT/FAT32, e.g. a stick or the Voltex D: drive) is
    // accepted for diagnostics with the volume-level guarantee; the session record and the
    // console line name it. Save data still refuses there.
    SanctuaryOwnerOnly::AclResult acl;
    bool moved_aside = false;
    if (!SanctuaryOwnerOnly::EnsureDirectoryReplacing(wide, true, nullptr, &acl, &moved_aside)) {
        std::snprintf(g_refusal, sizeof(g_refusal), "%s", RefusalToken(acl.reason));
        return false;
    }
    if (moved_aside) {
        std::fprintf(stderr, "Net diag: the net-diag folder was not private to this user (a "
                             "restored or copied folder); kept as net-diag-old (or -old-N), new one made\n");
    }
    g_protection = acl.mode == SanctuaryOwnerOnly::AclMode::VolumeDefault ? "volume" : "owner";
    return true;
#else
    std::error_code ec;
    const std::filesystem::path fs_path(path);
    std::filesystem::create_directories(fs_path, ec);
    if (ec) {
        std::snprintf(g_refusal, sizeof(g_refusal), "create-failed");
        return false;
    }
    std::error_code check;
    if (!std::filesystem::is_directory(fs_path, check) || check) {
        std::snprintf(g_refusal, sizeof(g_refusal), "not-directory");
        return false;
    }
    std::error_code link_check;
    if (std::filesystem::is_symlink(fs_path, link_check) || link_check) {
        std::snprintf(g_refusal, sizeof(g_refusal), "symlink");
        return false;
    }
    std::error_code perm;
    std::filesystem::permissions(fs_path, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace, perm);
    if (perm) {
        std::snprintf(g_refusal, sizeof(g_refusal), "chmod-failed");
        return false;
    }
    return true;
#endif
}

int ProcessId() {
#ifdef _WIN32
    return _getpid();
#else
    return int(getpid());
#endif
}

const char* PlatformName() {
#if defined(_WIN32)
    return "windows";
#elif defined(__linux__)
    return "linux";
#elif defined(__APPLE__)
    return "macos";
#else
    return "unknown";
#endif
}

const char* ArchName() {
#if defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "aarch64";
#elif defined(__i386__) || defined(_M_IX86)
    return "x86";
#else
    return "unknown";
#endif
}

// Windows: after the extended-length "\\?\" prefix a '/' is a literal character, not a
// separator, so a path under a share (\\?\UNC\host\share\...) must be joined natively.
std::string JoinPath(const std::string& base_in, const std::string& name) {
    if (base_in.empty()) {
        return name;
    }
    std::string base = base_in;
#ifdef _WIN32
    // An extended-length "\\?\" path takes only '\': rewrite any '/' the caller already put in.
    if (base.size() >= 2 && base[0] == '\\' && base[1] == '\\') {
        for (char& c : base) {
            if (c == '/') {
                c = '\\';
            }
        }
    }
#endif
    // A trailing separator would double on the join.
    while (base.size() > 1 && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    const char last = base.back();
    if (last == '/' || last == '\\') {
        return base + name;
    }
#ifdef _WIN32
    return base + "\\" + name;
#else
    return base + "/" + name;
#endif
}

std::string DefaultUserDir() {
    if (const char* user = std::getenv("EXMBO_USER_DIR"); user && *user) {
        return user;
    }
    if (const char* data = std::getenv("EXMBO_DATA_DIR"); data && *data) {
        return JoinPath(data, "user");
    }
    return "user";
}

// ---- writer state ----------------------------------------------------------------------------

struct PeerSampleRecord {
    u32 addr = 0;
    u16 port = 0;
    u64 tx_pkts = 0, tx_bytes = 0, rx_pkts = 0, rx_bytes = 0, gaps = 0;
    double jitter_ms = 0.0;
    s32 rtt_us = -1;
    u32 window_ms = 0;
};

struct QueuedRecord {
    enum class Kind { Line, Peer, Module } kind = Kind::Line;
    std::string line;   // formatted event line for Kind::Line
    std::string head;   // RecordHead() captured at enqueue for Peer/Module
    std::string path;   // Kind::Module only; hashed by the writer, never written
    std::string role;   // Kind::Module only
    PeerSampleRecord peer;
    size_t bytes = 0;
};

// Phase 2 input records use their own bounded, lock-free ring so the game thread never takes
// g_queue_mutex and never allocates. One writer (the existing diagnostics thread) drains it.
// This is a Vyukov bounded MPMC queue: producers publish a cell with a release store, the
// single consumer marks it free for the next lap.
struct InputRecord {
    // BattleStart/BattleEnd are control kinds. They do not travel through this ring; a
    // separate bounded mailbox (below) keeps them from being dropped on overflow. Frames
    // carry a battle generation so a frame left in the ring across a close is dropped.
    enum class Kind { Frame, Hook, BattleStart, BattleEnd } kind = Kind::Frame;
    u64 ts_ns = 0;
    uint8_t end_reason = 0; /* 0 timeout, 1 session_end, 2 teardown */
    u64 gen = 0; /* battle generation: frames from a closed battle are dropped */
    SanctuaryNetDiagInputFrame frame{};
    SanctuaryNetDiagInputHookEvent hook{};
};

// Battle boundaries use a separate control mailbox, not the input ring. Controls are rare
// (at most a few per battle), must never be dropped on ring overflow, and must keep End
// before the next Start. Posting is from the peer/network thread or the writer's idle close;
// the writer applies them before it drains input frames.
struct BattleControl {
    InputRecord::Kind kind = InputRecord::Kind::BattleStart;
    u64 ts_ns = 0;
    uint8_t reason = 0;
    u64 gen = 0;
};
constexpr size_t kControlQueueMax = 32;
std::mutex g_control_mutex;
std::mutex g_control_queue_mutex;
std::deque<BattleControl> g_control_queue;
std::atomic<bool> g_control_pending{false};
std::atomic<u64> g_control_dropped{0};
// Test-only writer stall seam. It is always present so the writer wait predicate and
// WriteBatch can reference it without #ifdef; only the RD_TESTING setter can arm it.
std::atomic<u64> g_test_writer_stall_ms{0};
std::atomic<bool> g_test_writer_stall_entered{false};

constexpr size_t kInputRingSize = 1024;
struct InputCell {
    std::atomic<u64> seq{0};
    InputRecord record;
};
InputCell g_input_ring[kInputRingSize];
std::atomic<u64> g_input_enqueue_pos{0};
std::atomic<u64> g_input_dequeue_pos{0};
std::atomic<bool> g_input_pending{false};
std::atomic<u64> g_input_queued{0};
std::atomic<u64> g_input_written{0};
std::atomic<u64> g_input_dropped{0};
std::atomic<u64> g_input_last_send_ns{0};
std::atomic<u64> g_input_last_recv_ns{0};
std::atomic<u64> g_input_tx_packets{0};
std::atomic<u64> g_input_rx_packets{0};

// Live hook-path counters. Every hooked entry increments these even when the record gate
// drops the call, so a live log says whether the vtable slot ran, which player/player-count
// the object reported, and whether the frame reached the writer.
std::atomic<u64> g_hook_execute_calls{0};
std::atomic<u64> g_hook_update_calls{0};
std::atomic<u64> g_hook_slot_a_calls{0};
std::atomic<u64> g_hook_slot_b_calls{0};
std::atomic<u64> g_hook_inactive{0};
std::atomic<u64> g_hook_below2{0};
std::atomic<u64> g_hook_enqueued{0};
std::atomic<u64> g_hook_enqueue_failed{0};
std::atomic<u64> g_hook_players_hist[10]{}; /* 0=unknown, 1=0 players, ... 9=8+ */
std::atomic<u64> g_hook_player_arg[9]{};    /* 0..7, 8=unknown */

// Number of peers currently marked established by matching2 signaling. High-rate samples may
// open or refresh a battle only while this count is positive. The count, not a raw endpoint
// key, is deliberate: p2p_established carries the SIGNALED endpoint while peer samples use the
// OBSERVED transport endpoint, which can differ by the NAT-mapped port. The room creator's
// self-check is not established, so it cannot open a pre-member lobby battle.
std::atomic<int32_t> g_established_count{0};

// Input recording has three layers, all writer-side:
//   1. a per-second aggregate counts every frame (D min/avg/max, leg p50/p99/max, stalls,
//      drops, trigger/capture counters);
//   2. a flight recorder keeps the last kFlightFrames frames in a fixed ring; a trigger
//      writes those plus the next kCaptureNextFrames, rate-limited and session-capped;
//   3. 2..3 random 10-second baseline windows per battle write full per-frame detail.
// Only the writer thread touches this state. The game thread only enqueues a frame.
constexpr size_t kFlightFrames = 120;
constexpr size_t kCaptureNextFrames = 60;
constexpr u64 kCaptureCooldownNs = 10ull * 1000ull * 1000ull * 1000ull;
constexpr size_t kDefaultCaptureCap = 24;
constexpr size_t kDefaultCaptureHourCap = 12;
constexpr u64 kCaptureHourNs = 3600ull * 1000ull * 1000ull * 1000ull;
constexpr u64 kBaselineSnippetNs = 1ull * 1000ull * 1000ull * 1000ull;
constexpr u64 kBaselineGapMinNs = 40ull * 1000ull * 1000ull * 1000ull;
constexpr u64 kBaselineGapMaxNs = 60ull * 1000ull * 1000ull * 1000ull;
constexpr int32_t kDefaultStallFrames = 2;

constexpr size_t kInputAggPlayers = 9; // players 0..7 plus the unknown-player slot
struct InputAggPlayer {
    bool present = false;
    int32_t impl = -1;
    std::vector<int32_t> d_frames;
    std::vector<int32_t> pad_us;
    std::vector<int32_t> gen_us;
    std::vector<int32_t> send_age_us;
    std::vector<int32_t> recv_age_us;
    std::vector<int32_t> consume_us;
    uint64_t stalls = 0;
    int32_t longest_stall = -1;
    // Consumed-serial liveness, independent of D (D needs a generated serial). A repeated
    // serial inside the window is a stall even when serial_gen is unavailable.
    bool have_con = false;
    int32_t last_con = -1;
    uint64_t serial_stalls = 0;
    size_t con_run = 0;
    int32_t longest_serial_stall = -1;
};
struct InputAggState {
    bool active = false;
    u64 window_start_ns = 0;
    u64 last_ts_ns = 0;
    uint64_t samples = 0;
    uint64_t ring_drops_base = 0;
    uint64_t cap_drops_base = 0;
    uint64_t late_base = 0;
    uint64_t control_drops_base = 0;
    uint64_t triggers = 0;
    uint64_t captures = 0;
    uint64_t suppressed = 0;
    uint64_t detail_frames = 0;
    InputAggPlayer players[kInputAggPlayers];
};
InputAggState g_input_agg;

struct FlightState {
    SanctuaryNetDiagInputFrame frames[kFlightFrames] = {};
    size_t head = 0;
    size_t count = 0;
    u64 capture_remaining = 0;
    u64 last_capture_ns = 0;
    size_t captures = 0;
    size_t suppressed = 0;
    size_t triggers = 0;
    size_t capture_cap = kDefaultCaptureCap;
    size_t capture_hour_cap = kDefaultCaptureHourCap;
    u64 capture_hour_start_ns = 0;
    size_t captures_hour = 0;
    int32_t stall_frames = kDefaultStallFrames;
    // D is calibrated after the first 5 s. A frame is a D stall only above the settled
    // median + 1; the absolute D value is not a stall (constant D=4 is normal).
    int32_t d_baseline = -1;
    bool d_baseline_started = false;
    u64 d_baseline_start_ns = 0;
    uint32_t d_baseline_hist[256] = {};
    uint64_t d_baseline_samples = 0;
    int32_t d_over_run[kInputAggPlayers] = {};
    bool d_over_fired[kInputAggPlayers] = {};
    bool recv_gap_fired[kInputAggPlayers] = {};
    u64 baseline_next_start_ns = 0;
    bool baseline_active = false;
    u64 baseline_end_ns = 0;
    bool battle_seen = false;
    bool baseline_startup_active = false;
    size_t baseline_snippets = 0;
    u64 baseline_startup_ns = 5ull * 1000ull * 1000ull * 1000ull;
    u64 baseline_gap_min_ns = kBaselineGapMinNs;
    u64 baseline_gap_max_ns = kBaselineGapMaxNs;
    u64 baseline_snippet_ns = kBaselineSnippetNs;
    bool baseline_enabled = true;
    bool end_captured = false;
    // The serial-stall flush is an in-band capture, not a battle end. It must not consume
    // the real end flush: when the serial recovers, the later timeout/session_end writes the
    // official input/battle_end with the post-stall ring.
    size_t stall_captures = 0;
    bool stall_captured = false;
    size_t stall_player = kInputAggPlayers; // player whose serial armed the capture
    // Per-player consumed-serial liveness. A repeated serial is the stall signal; the two
    // GetKeyBlockSlot implementations can duplicate one call, which the hook dedups before
    // enqueueing, so every surviving frame here is a distinct call.
    int32_t last_con[kInputAggPlayers] = {};
    bool have_con[kInputAggPlayers] = {};
    size_t con_stall_frames[kInputAggPlayers] = {};
    size_t end_stall_frames = 240;
    size_t end_captures = 0;
    u64 last_ts_ns = 0;
    u64 rng = 1;
};
FlightState g_flight;
u64 g_input_last_detail_ts = 0;
std::atomic<u64> g_input_cap_dropped{0};
std::atomic<u64> g_input_detail_total{0};

struct SessionMeta {
    u64 start_ns = 0;
    std::string start_wall;
    std::string self_path;
    std::string gpu_path;
    std::string net_path;
    std::string title;
    std::string serial;
    std::string mode;
};

constexpr size_t kMaxModulePathBytes = 4096;

std::mutex g_start_mutex;
std::mutex g_queue_mutex;
std::mutex g_frame_mutex;
std::condition_variable g_queue_cv;

std::atomic<bool> g_started{false};
std::atomic<bool> g_enabled{false};
std::atomic<bool> g_accepting{false};
std::atomic<bool> g_stop{false};

FILE* g_file = nullptr; // written only by the writer or shutdown after the writer is joined
std::atomic<u64> g_seq{0};
u8 g_salt[16]{}; // generated from the OS CSPRNG, never written
std::string g_session_id;
SessionMeta g_session_meta;
u64 g_frames_total = 0;
std::vector<float> g_frames;
std::chrono::steady_clock::time_point g_last_frame_emit{};
std::thread g_thread;

std::deque<QueuedRecord> g_queue;
size_t g_queue_bytes = 0;
size_t g_queue_limit_lines = 4096;
size_t g_queue_limit_bytes = 4u << 20;

std::atomic<u64> g_alias_hashes{0};
std::atomic<u64> g_lines_queued{0};
std::atomic<u64> g_lines_dropped{0};
std::atomic<u64> g_overflow_dropped{0};
std::atomic<u64> g_late_rejected{0};
std::atomic<u64> g_records_written{0};
std::atomic<u64> g_lines_written{0};
std::atomic<u64> g_flush_calls{0};
std::atomic<u64> g_write_failures{0};
std::atomic<u64> g_cap_dropped{0};
std::atomic<u64> g_max_queue_depth{0};
std::atomic<bool> g_finalized{false};
// True once the writer's one-time session record (module hashing) is on disk and the
// writer loop can drain input. Test-only visibility; the shipped path never waits on it.
std::atomic<bool> g_session_record_done{false};
std::uintmax_t g_session_bytes = 0;
bool g_session_capped = false;
// Rows accepted by stdio but not yet fflush()ed. WriteDirect runs only on the writer thread
// (and, after the join, on the shutdown thread), so a plain counter is enough. It is what makes
// a written row visible without waiting for the 1 Hz tick, the ~4 KiB stdio overflow or exit:
// a crash used to lose rows that had been "written" up to a second earlier.
u64 g_unflushed_lines = 0;

// Battle boundaries are keyed to the real match peer: a peer sample at game traffic rates,
// not the 1 pps signaling/keep-alive peers. The first high-rate sample opens the block and a
// gap in high-rate samples ends it. Fields stay approx/basis so the analyzer never mistakes
// them for a game-tick hook. No timer thread and no new lock.
constexpr u64 kBattleIdleNs = 5ull * 1000ull * 1000ull * 1000ull;
constexpr u64 kMatchMinPps = 10;
std::atomic<u64> g_last_match_sample_ns{0};
u64 g_last_hook_emit_ns = 0; // writer-only
std::atomic<u64> g_match_min_pps{kMatchMinPps};
std::atomic<u64> g_battle_idle_ns{kBattleIdleNs};
std::atomic<bool> g_battle_active{false};
std::atomic<u64> g_battle_gen{0};
// Linear consumed battle frame of the newest input record. The split/route rows use it to place a
// network episode on the battle timeline; -1 outside a battle, so a stale frame is never printed.
std::atomic<std::int64_t> g_battle_frame{-1};
// Local pad index of the newest input record (-1 until one is recorded). Diagnostics only.
std::atomic<int> g_local_seat{-1};

void InitInputRing() {
    for (size_t i = 0; i < kInputRingSize; ++i) {
        g_input_ring[i].seq.store(u64(i), std::memory_order_relaxed);
    }
    g_input_enqueue_pos.store(0, std::memory_order_relaxed);
    g_input_dequeue_pos.store(0, std::memory_order_relaxed);
    g_input_pending.store(false, std::memory_order_relaxed);
    g_input_queued.store(0, std::memory_order_relaxed);
    g_input_written.store(0, std::memory_order_relaxed);
    g_input_dropped.store(0, std::memory_order_relaxed);
    g_input_last_send_ns.store(0, std::memory_order_relaxed);
    g_input_last_recv_ns.store(0, std::memory_order_relaxed);
    g_input_tx_packets.store(0, std::memory_order_relaxed);
    g_input_rx_packets.store(0, std::memory_order_relaxed);
    g_input_agg = InputAggState{};
    g_flight = FlightState{};
    g_input_last_detail_ts = 0;
    {
        std::lock_guard lock(g_control_queue_mutex);
        g_control_queue.clear();
    }
    g_control_pending.store(false, std::memory_order_relaxed);
    g_control_dropped.store(0, std::memory_order_relaxed);
    g_test_writer_stall_ms.store(0, std::memory_order_relaxed);
    g_test_writer_stall_entered.store(false, std::memory_order_relaxed);
    g_battle_gen.store(0, std::memory_order_relaxed);
    g_battle_frame.store(-1, std::memory_order_relaxed);
    g_last_match_sample_ns.store(0, std::memory_order_relaxed);
    g_last_hook_emit_ns = 0;
    g_hook_execute_calls.store(0, std::memory_order_relaxed);
    g_hook_update_calls.store(0, std::memory_order_relaxed);
    g_hook_slot_a_calls.store(0, std::memory_order_relaxed);
    g_hook_slot_b_calls.store(0, std::memory_order_relaxed);
    g_hook_inactive.store(0, std::memory_order_relaxed);
    g_hook_below2.store(0, std::memory_order_relaxed);
    g_hook_enqueued.store(0, std::memory_order_relaxed);
    g_hook_enqueue_failed.store(0, std::memory_order_relaxed);
    for (auto& c : g_hook_players_hist) c.store(0, std::memory_order_relaxed);
    for (auto& c : g_hook_player_arg) c.store(0, std::memory_order_relaxed);
    g_established_count.store(0, std::memory_order_relaxed);
    g_input_cap_dropped.store(0, std::memory_order_relaxed);
    g_input_detail_total.store(0, std::memory_order_relaxed);
}

bool EnqueueInputRecord(const InputRecord& record) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        return false;
    }
    if (!g_accepting.load(std::memory_order_acquire)) {
        g_late_rejected.fetch_add(1, std::memory_order_relaxed);
        g_lines_dropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    u64 pos = g_input_enqueue_pos.load(std::memory_order_relaxed);
    for (;;) {
        InputCell& cell = g_input_ring[size_t(pos % kInputRingSize)];
        const u64 seq = cell.seq.load(std::memory_order_acquire);
        const intptr_t diff = intptr_t(seq) - intptr_t(pos);
        if (diff == 0) {
            if (g_input_enqueue_pos.compare_exchange_weak(pos, pos + 1,
                                                          std::memory_order_relaxed)) {
                cell.record = record;
                cell.seq.store(pos + 1, std::memory_order_release);
                g_input_queued.fetch_add(1, std::memory_order_relaxed);
                g_input_pending.store(true, std::memory_order_release);
                g_queue_cv.notify_all();
                return true;
            }
        } else if (diff < 0) {
            g_input_dropped.fetch_add(1, std::memory_order_relaxed);
            g_overflow_dropped.fetch_add(1, std::memory_order_relaxed);
            g_lines_dropped.fetch_add(1, std::memory_order_relaxed);
            return false;
        } else {
            pos = g_input_enqueue_pos.load(std::memory_order_relaxed);
        }
    }
}

bool DequeueInputRecord(InputRecord* out) {
    u64 pos = g_input_dequeue_pos.load(std::memory_order_relaxed);
    for (;;) {
        InputCell& cell = g_input_ring[size_t(pos % kInputRingSize)];
        const u64 seq = cell.seq.load(std::memory_order_acquire);
        const intptr_t diff = intptr_t(seq) - intptr_t(pos + 1);
        if (diff == 0) {
            if (g_input_dequeue_pos.compare_exchange_weak(pos, pos + 1,
                                                          std::memory_order_relaxed)) {
                *out = cell.record;
                cell.seq.store(pos + kInputRingSize, std::memory_order_release);
                return true;
            }
        } else if (diff < 0) {
            return false;
        } else {
            pos = g_input_dequeue_pos.load(std::memory_order_relaxed);
        }
    }
}

// Non-blocking: this runs on the P2P receive thread (and in the writer's idle close). A full
// mailbox drops the control and counts it. Begin/End leave g_battle_active unchanged when
// the post fails, so the next peer sample or idle tick retries the missing transition; an
// End is therefore never replaced by the next Start. The caller never waits under
// g_control_mutex, and no game/network thread ever waits on a condition variable here.
bool PostBattleControl(InputRecord::Kind kind, u64 ts_ns, uint8_t reason, u64 gen) {
    {
        std::lock_guard lock(g_control_queue_mutex);
        if (g_control_queue.size() >= kControlQueueMax) {
            g_control_dropped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        g_control_queue.push_back(BattleControl{kind, ts_ns, reason, gen});
        g_control_pending.store(true, std::memory_order_release);
    }
    g_queue_cv.notify_all();
    return true;
}

// The open/close state and the mailbox order share one small lock. That serialises the
// writer's idle close against a peer sample's open: an End posted for the old battle always
// precedes the Start posted for the next one, and two peer threads cannot both open it.
bool BeginBattleTransition(u64 now_ns) {
    std::lock_guard lock(g_control_mutex);
    if (g_battle_active.load(std::memory_order_relaxed)) {
        return false;
    }
    const u64 gen = g_battle_gen.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!PostBattleControl(InputRecord::Kind::BattleStart, now_ns, 0, gen)) {
        return false;
    }
    g_battle_active.store(true, std::memory_order_relaxed);
    return true;
}

// The writer's idle close re-reads the last peer sample under the same lock the peer uses
// for open/close. Without this, a peer sample could close and reopen a battle between the
// writer's idle check and its End post, and the stale End would close the new battle.
bool EndIdleBattleTransition() {
    std::lock_guard lock(g_control_mutex);
    if (!g_battle_active.load(std::memory_order_relaxed)) {
        return false;
    }
    const u64 last = g_last_match_sample_ns.load(std::memory_order_relaxed);
    if (last == 0) {
        return false;
    }
    const u64 now = NowNs();
    const u64 idle = g_battle_idle_ns.load(std::memory_order_relaxed);
    if (now < last || now - last <= idle) {
        return false;
    }
    const u64 gen = g_battle_gen.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!PostBattleControl(InputRecord::Kind::BattleEnd, now, 0, gen)) {
        return false;
    }
    g_battle_active.store(false, std::memory_order_relaxed);
    g_battle_frame.store(-1, std::memory_order_relaxed);
    return true;
}

// p2p_teardown that leaves no established peer is an authoritative battle end. Close it
// immediately so the ring and the end capture are written while the process is still alive;
// an abrupt Steam/OS exit can pre-empt the 5 s idle close entirely.
bool EndTeardownBattleTransition(u64 now_ns) {
    std::lock_guard lock(g_control_mutex);
    if (!g_battle_active.load(std::memory_order_relaxed)) {
        return false;
    }
    const u64 gen = g_battle_gen.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!PostBattleControl(InputRecord::Kind::BattleEnd, now_ns, 2, gen)) {
        return false;
    }
    g_battle_active.store(false, std::memory_order_relaxed);
    g_battle_frame.store(-1, std::memory_order_relaxed);
    return true;
}

size_t ParseLimit(const char* name, size_t fallback, size_t maximum) {
    const char* env = std::getenv(name);
    if (!env || !*env) {
        return fallback;
    }
    char* end = nullptr;
    const unsigned long long value = std::strtoull(env, &end, 10);
    if (end == env || *end != '\0' || value == 0) {
        return fallback;
    }
    return size_t(std::min<unsigned long long>(value, maximum));
}

u64 ParseU64AllowZero(const char* name, u64 fallback, u64 maximum) {
    const char* env = std::getenv(name);
    if (!env || !*env) {
        return fallback;
    }
    char* end = nullptr;
    const unsigned long long value = std::strtoull(env, &end, 0);
    if (end == env || *end != '\0') {
        return fallback;
    }
    return u64(std::min<unsigned long long>(value, maximum));
}

u64 ParseMillisEnv(const char* name, u64 fallback_ms, u64 maximum_ms) {
    return ParseU64AllowZero(name, fallback_ms, maximum_ms) * 1000000ull;
}

u64 FlightSeed() {
    const char* env = std::getenv("EXMBO_NET_DIAG_INPUT_SEED");
    if (env && *env) {
        char* end = nullptr;
        const unsigned long long value = std::strtoull(env, &end, 0);
        if (end != env && *end == '\0' && value != 0) {
            return u64(value);
        }
    }
    // FNV-1a over the random session id, mixed with the start time.
    u64 hash = 0xcbf29ce484222325ull;
    for (char c : g_session_id) {
        hash ^= static_cast<unsigned char>(c);
        hash *= 0x100000001b3ull;
    }
    return hash ^ g_session_meta.start_ns;
}

std::string RecordHead(const char* type);
std::string RecordHeadAt(const char* type, u64 ts_ns);

bool WriteDirect(const std::string& line, bool final_line = false) {
    if (!g_file) {
        return false;
    }
    if (!final_line) {
        if (g_session_capped) {
            g_cap_dropped.fetch_add(1, std::memory_order_relaxed);
            g_lines_dropped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (g_session_bytes + line.size() > kSessionBytes) {
            g_session_capped = true;
            std::string capped = RecordHead("capped");
            capped += ",\"bytes\":" + std::to_string(g_session_bytes) +
                      ",\"limit\":" + std::to_string(kSessionBytes) +
                      ",\"reason\":\"session_byte_cap\"}\n";
            if (std::fwrite(capped.data(), 1, capped.size(), g_file) == capped.size()) {
                g_session_bytes += capped.size();
                g_lines_written.fetch_add(1, std::memory_order_relaxed);
                g_records_written.fetch_add(1, std::memory_order_relaxed);
                ++g_unflushed_lines;
            } else {
                g_write_failures.fetch_add(1, std::memory_order_relaxed);
            }
            g_cap_dropped.fetch_add(1, std::memory_order_relaxed);
            g_lines_dropped.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    if (std::fwrite(line.data(), 1, line.size(), g_file) == line.size()) {
        g_session_bytes += line.size();
        g_lines_written.fetch_add(1, std::memory_order_relaxed);
        ++g_unflushed_lines;
        return true;
    }
    g_write_failures.fetch_add(1, std::memory_order_relaxed);
    g_lines_dropped.fetch_add(1, std::memory_order_relaxed);
    return false;
}

void FlushDirect() {
    if (!g_file) {
        return;
    }
    if (std::fflush(g_file) == 0) {
        g_unflushed_lines = 0;
        g_flush_calls.fetch_add(1, std::memory_order_relaxed);
    }
}

std::string AliasImpl(const char* kind, u64 value);
std::string RecordHead(const char* type);

std::string FormatPeerSample(const QueuedRecord& record) {
    const PeerSampleRecord& sample = record.peer;
    // The writer may still be draining queued peer samples while shutting down, after the
    // enabled flag is cleared. Formatting must not depend on that flag.
    const std::string alias = AliasImpl("peer", (u64(sample.addr) << 16) | sample.port);
    const u32 window_ms = sample.window_ms == 0 ? 1 : sample.window_ms;
    const double tx_pps = double(sample.tx_pkts) * 1000.0 / double(window_ms);
    const double rx_pps = double(sample.rx_pkts) * 1000.0 / double(window_ms);
    std::string line = record.head;
    line += ",\"peer\":\"" + alias + "\",\"window_ms\":" + std::to_string(window_ms) +
            ",\"tx_pkts\":" + std::to_string(sample.tx_pkts) +
            ",\"tx_bytes\":" + std::to_string(sample.tx_bytes) +
            ",\"rx_pkts\":" + std::to_string(sample.rx_pkts) +
            ",\"rx_bytes\":" + std::to_string(sample.rx_bytes) +
            ",\"tx_pps\":" + FmtDouble(tx_pps, 2) +
            ",\"rx_pps\":" + FmtDouble(rx_pps, 2) +
            ",\"jitter_ms\":" + FmtDouble(sample.jitter_ms, 3) +
            ",\"gaps\":" + std::to_string(sample.gaps) + ",\"rtt_us\":";
    if (sample.rtt_us < 0) {
        line += "null";
    } else {
        line += std::to_string(sample.rtt_us);
    }
    line += "}\n";
    return line;
}

std::string FormatModuleEvent(const QueuedRecord& record) {
    // The writer hashes the module path. The path itself is never written: only the
    // basename and SHA-256 are recorded, and only after the writer thread has read it.
    const std::string hash = Sha256OfFile(record.path);
    const std::string base = BaseName(record.path);
    std::string fields = "\"role\":\"" + JsonEscape(record.role.c_str()) +
                         "\",\"file\":\"" + JsonEscape(base.c_str()) +
                         "\",\"sha256\":\"" + hash + "\"";
    return record.head + ",\"cat\":\"build\",\"name\":\"module\"," +
           fields + "}\n";
}

const char* InputHookName(int hook) {
    switch (hook) {
    case SANCTUARY_NET_DIAG_HOOK_INSTALL:
        return "install";
    case SANCTUARY_NET_DIAG_HOOK_EXECUTE:
        return "execute";
    case SANCTUARY_NET_DIAG_HOOK_UPDATE:
        return "update";
    case SANCTUARY_NET_DIAG_HOOK_SLOT_A:
        return "slot_a";
    case SANCTUARY_NET_DIAG_HOOK_SLOT_B:
        return "slot_b";
    case SANCTUARY_NET_DIAG_HOOK_TITLE:
        return "title";
    case SANCTUARY_NET_DIAG_HOOK_LAYOUT:
        return "layout";
    default:
        return "unknown";
    }
}

const char* InputReasonName(int reason) {
    switch (reason) {
    case SANCTUARY_NET_DIAG_REASON_TITLE:
        return "title";
    case SANCTUARY_NET_DIAG_REASON_BYTES:
        return "bytes";
    case SANCTUARY_NET_DIAG_REASON_VTABLE:
        return "vtable";
    case SANCTUARY_NET_DIAG_REASON_LAYOUT:
        return "layout";
    default:
        return "none";
    }
}

std::string HexOffset(u64 value) {
    char buf[32];
    const int n = std::snprintf(buf, sizeof(buf), "0x%llx", (unsigned long long)value);
    return n > 0 && n < int(sizeof(buf)) ? std::string(buf, size_t(n)) : std::string("0x0");
}

std::string FormatInputFrame(const SanctuaryNetDiagInputFrame& f, u64 last_ts_ns) {
    // Compact fixed-order array: no field names and a delta timestamp whenever the row is
    // within one second of the previous detail row. The array order is part of the shipped
    // format (see sanctuary_net_diag.h and docs/net-diagnostics.md). Negative values mean
    // "unknown", matching the old JSON nulls. `frame_source` was a constant, so it is gone.
    std::string line = "{\"schema\":";
    line += std::to_string(EXMBO_NET_DIAG_SCHEMA);
    line += ",\"type\":\"event\",";
    if (last_ts_ns != 0 && f.ts_ns >= last_ts_ns &&
        f.ts_ns - last_ts_ns <= 1000000000ull) {
        line += "\"dt\":" + std::to_string(f.ts_ns - last_ts_ns);
    } else {
        line += "\"ts_ns\":" + std::to_string(f.ts_ns);
    }
    line += ",\"seq\":";
    line += std::to_string(g_seq.fetch_add(1, std::memory_order_relaxed) + 1);
    line += ",\"cat\":\"input\",\"name\":\"frame\",\"a\":[";
    /* status keeps -1 (unknown, no receive hook); only 0/1 are meaningful samples. */
    const int64_t status = f.status < 0 ? -1 : (f.status == 0 ? 0 : 1);
    const int64_t values[] = {
        f.player,      f.impl,       f.d_frames,    int64_t(f.tick),
        f.serial_gen,  f.serial_recv, f.serial_con, f.players,
        f.pad_us,      f.gen_us,     f.send_age_us, f.recv_age_us,
        f.consume_us,  f.recv_delta, f.recv_stall, status,
        f.slot_mask,   f.state_hash,
    };
    bool first = true;
    for (int64_t value : values) {
        if (!first) {
            line.push_back(',');
        }
        first = false;
        line += value < 0 ? "-1" : std::to_string(value);
    }
    line += "]}\n";
    return line;
}

std::string FormatInputHook(const SanctuaryNetDiagInputHookEvent& e) {
    std::string line = RecordHeadAt("event", e.ts_ns);
    line += ",\"cat\":\"input\",\"name\":\"";
    line += e.ok ? "hook" : "hook_unavailable";
    line += "\",\"hook\":\"";
    line += InputHookName(e.hook);
    line += "\",\"status\":\"";
    line += e.ok ? "ok" : "unavailable";
    line += "\"";
    if (!e.ok) {
        line += ",\"reason\":\"";
        line += InputReasonName(e.reason);
        line += "\",\"expected\":\"";
        line += HexOffset(e.expected);
        line += "\",\"actual\":\"";
        line += HexOffset(e.actual);
        line += "\"";
    }
    if (e.entry != 0) {
        line += ",\"entry\":\"";
        line += HexOffset(e.entry);
        line += "\"";
    }
    if (e.vtable != 0) {
        line += ",\"vtable\":\"";
        line += HexOffset(e.vtable);
        line += "\"";
    }
    if (e.ok) {
        line += ",\"hooks\":" + std::to_string(e.hooks);
    }
    line += "}\n";
    return line;
}

int32_t InputPercentile(std::vector<int32_t>& values, double q) {
    if (values.empty()) {
        return -1;
    }
    std::sort(values.begin(), values.end());
    size_t index = q <= 0.0 ? 0 : size_t(std::ceil(q * double(values.size()))) - 1;
    if (index >= values.size()) {
        index = values.size() - 1;
    }
    return values[index];
}

u64 FlightRandomRange(u64 lo, u64 hi) {
    if (hi <= lo) {
        return lo;
    }
    u64 x = g_flight.rng;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    g_flight.rng = x;
    return lo + (x % (hi - lo + 1));
}

void FlightPush(const SanctuaryNetDiagInputFrame& frame) {
    g_flight.frames[g_flight.head] = frame;
    g_flight.head = (g_flight.head + 1) % kFlightFrames;
    if (g_flight.count < kFlightFrames) {
        ++g_flight.count;
    }
    g_flight.last_ts_ns = frame.ts_ns;
}

bool WriteInputDetail(const SanctuaryNetDiagInputFrame& frame, bool count_second) {
    const std::string line = FormatInputFrame(frame, g_input_last_detail_ts);
    if (!WriteDirect(line)) {
        if (g_session_capped) {
            g_input_cap_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        return false;
    }
    g_records_written.fetch_add(1, std::memory_order_relaxed);
    g_input_written.fetch_add(1, std::memory_order_relaxed);
    g_input_detail_total.fetch_add(1, std::memory_order_relaxed);
    g_input_last_detail_ts = frame.ts_ns;
    if (count_second) {
        ++g_input_agg.detail_frames;
    }
    return true;
}

void StartInputAggregate(u64 ts_ns) {
    g_input_agg = InputAggState{};
    g_input_agg.active = true;
    g_input_agg.window_start_ns = ts_ns;
    g_input_agg.last_ts_ns = ts_ns;
    g_input_agg.ring_drops_base = g_input_dropped.load(std::memory_order_relaxed);
    g_input_agg.cap_drops_base = g_input_cap_dropped.load(std::memory_order_relaxed);
    g_input_agg.late_base = g_late_rejected.load(std::memory_order_relaxed);
    g_input_agg.control_drops_base = g_control_dropped.load(std::memory_order_relaxed);
}

constexpr u64 kDBaselineNs = 5ull * 1000ull * 1000ull * 1000ull;
constexpr size_t kSerialTriggerFrames = 3;

void FlightUpdateDBaseline(u64 ts_ns, int32_t d) {
    if (g_flight.d_baseline >= 0 || d < 0 || d > 255) {
        return;
    }
    if (!g_flight.d_baseline_started) {
        g_flight.d_baseline_started = true;
        g_flight.d_baseline_start_ns = ts_ns;
    }
    if (ts_ns < g_flight.d_baseline_start_ns ||
        ts_ns - g_flight.d_baseline_start_ns < kDBaselineNs) {
        ++g_flight.d_baseline_hist[d];
        ++g_flight.d_baseline_samples;
        return;
    }
    if (g_flight.d_baseline_samples == 0) {
        return;
    }
    const uint64_t target = (g_flight.d_baseline_samples + 1) / 2;
    uint64_t cumulative = 0;
    for (size_t value = 0; value < 256; ++value) {
        cumulative += g_flight.d_baseline_hist[value];
        if (cumulative >= target) {
            g_flight.d_baseline = int32_t(value);
            break;
        }
    }
}

void AddInputAggregateFrame(const SanctuaryNetDiagInputFrame& frame) {
    if (frame.ts_ns > g_input_agg.last_ts_ns) {
        g_input_agg.last_ts_ns = frame.ts_ns;
    }
    ++g_input_agg.samples;
    const size_t index = (frame.player >= 0 && frame.player < 8) ? size_t(frame.player) : 8;
    InputAggPlayer& p = g_input_agg.players[index];
    p.present = true;
    p.impl = frame.impl;
    auto add = [](std::vector<int32_t>& values, int32_t value) {
        if (value >= 0) {
            values.push_back(value);
        }
    };
    add(p.d_frames, frame.d_frames);
    add(p.pad_us, frame.pad_us);
    add(p.gen_us, frame.gen_us);
    add(p.send_age_us, frame.send_age_us);
    add(p.recv_age_us, frame.recv_age_us);
    add(p.consume_us, frame.consume_us);
    FlightUpdateDBaseline(frame.ts_ns, frame.d_frames);
    if (g_flight.d_baseline >= 0 &&
        frame.d_frames > g_flight.d_baseline + 1) {
        ++p.stalls;
        if (frame.d_frames > p.longest_stall) {
            p.longest_stall = frame.d_frames;
        }
    }
    if (frame.serial_con >= 0) {
        if (p.have_con && frame.serial_con == p.last_con) {
            ++p.con_run;
            ++p.serial_stalls;
            if (int32_t(p.con_run) > p.longest_serial_stall) {
                p.longest_serial_stall = int32_t(p.con_run);
            }
        } else {
            p.con_run = 0;
        }
        p.last_con = frame.serial_con;
        p.have_con = true;
    }
}

std::string FormatInputBaseline(size_t index, u64 start_ns, u64 duration_ns, bool startup) {
    std::string line = RecordHeadAt("event", start_ns);
    line += ",\"cat\":\"input\",\"name\":\"baseline\",\"startup\":";
    line += startup ? "true" : "false";
    line += ",\"window\":" + std::to_string(index);
    line += ",\"duration_ms\":" + std::to_string(duration_ns / 1000000ull);
    line += "}\n";
    return line;
}

void FlightScheduleNextBaseline(u64 now) {
    if (!g_flight.baseline_enabled) {
        g_flight.baseline_next_start_ns = 0;
        return;
    }
    const u64 lo = std::min(g_flight.baseline_gap_min_ns, g_flight.baseline_gap_max_ns);
    const u64 hi = std::max(g_flight.baseline_gap_min_ns, g_flight.baseline_gap_max_ns);
    g_flight.baseline_next_start_ns = now + FlightRandomRange(lo, hi);
}

void FlightFlushEnd(u64 now, const char* reason) {
    if (g_flight.end_captured || g_flight.count == 0) {
        return;
    }
    g_flight.end_captured = true;
    ++g_flight.end_captures;
    const size_t start = (g_flight.head + kFlightFrames - g_flight.count) % kFlightFrames;
    const u64 first = g_flight.frames[start].ts_ns;
    const u64 last = g_flight.last_ts_ns >= first ? g_flight.last_ts_ns : first;
    const u64 span = last - first;
    std::string line = RecordHeadAt("event", now);
    line += ",\"cat\":\"input\",\"name\":\"battle_end\",\"reason\":\"";
    line += reason;
    line += "\",\"frames\":" + std::to_string(g_flight.count);
    line += ",\"window_ms\":" + std::to_string((span + 500000ull) / 1000000ull);
    line += "}\n";
    if (!WriteDirect(line)) {
        if (g_session_capped) {
            g_input_cap_dropped.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        g_records_written.fetch_add(1, std::memory_order_relaxed);
        g_input_written.fetch_add(1, std::memory_order_relaxed);
    }
    for (size_t i = 0; i < g_flight.count; ++i) {
        const SanctuaryNetDiagInputFrame& past =
            g_flight.frames[(start + i) % kFlightFrames];
        (void)WriteInputDetail(past, past.ts_ns >= g_input_agg.window_start_ns);
    }
}

// A transient serial stall is an in-band capture: it writes the current ring as an
// `input/stall` marker plus detail, clears the ring, and leaves the battle open. The real
// end (`timeout`/`session_end`) therefore always writes `input/battle_end` with the frames
// recorded after recovery. This is what the v2 code did with end_captured=false on a new
// serial; the marker makes the two events distinguishable instead of writing two ends.
void FlightFlushStall(u64 now) {
    if (g_flight.count == 0) {
        return;
    }
    ++g_flight.stall_captures;
    const size_t start = (g_flight.head + kFlightFrames - g_flight.count) % kFlightFrames;
    const u64 first = g_flight.frames[start].ts_ns;
    const u64 last = g_flight.last_ts_ns >= first ? g_flight.last_ts_ns : first;
    const u64 span = last - first;
    std::string line = RecordHeadAt("event", now);
    line += ",\"cat\":\"input\",\"name\":\"stall\",\"reason\":\"serial_stall\"";
    line += ",\"frames\":" + std::to_string(g_flight.count);
    line += ",\"window_ms\":" + std::to_string((span + 500000ull) / 1000000ull);
    line += "}\n";
    if (!WriteDirect(line)) {
        if (g_session_capped) {
            g_input_cap_dropped.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        g_records_written.fetch_add(1, std::memory_order_relaxed);
        g_input_written.fetch_add(1, std::memory_order_relaxed);
    }
    for (size_t i = 0; i < g_flight.count; ++i) {
        const SanctuaryNetDiagInputFrame& past =
            g_flight.frames[(start + i) % kFlightFrames];
        (void)WriteInputDetail(past, past.ts_ns >= g_input_agg.window_start_ns);
    }
    // The stall has been captured. Keep the battle and its startup/baseline window open,
    // but start a fresh ring so the official end flush contains only post-recovery frames.
    g_flight.head = 0;
    g_flight.count = 0;
    g_flight.capture_remaining = 0;
}

void FlightBeginBattle(u64 now) {
    g_flight.battle_seen = true;
    g_input_last_detail_ts = 0; // anchor the next detail row with an absolute ts_ns
    g_flight.end_captured = false;
    g_flight.stall_captures = 0;
    g_flight.stall_captured = false;
    g_flight.stall_player = kInputAggPlayers;
    g_flight.d_baseline = -1;
    g_flight.d_baseline_started = false;
    g_flight.d_baseline_start_ns = 0;
    memset(g_flight.d_baseline_hist, 0, sizeof(g_flight.d_baseline_hist));
    g_flight.d_baseline_samples = 0;
    memset(g_flight.d_over_run, 0, sizeof(g_flight.d_over_run));
    memset(g_flight.d_over_fired, 0, sizeof(g_flight.d_over_fired));
    memset(g_flight.recv_gap_fired, 0, sizeof(g_flight.recv_gap_fired));
    g_flight.head = 0;
    g_flight.count = 0;
    g_flight.capture_remaining = 0;
    g_flight.baseline_next_start_ns = 0;
    g_flight.baseline_active = false;
    g_flight.baseline_startup_active = false;
    g_flight.last_ts_ns = now;
    for (size_t i = 0; i < kInputAggPlayers; ++i) {
        g_flight.have_con[i] = false;
        g_flight.last_con[i] = -1;
        g_flight.con_stall_frames[i] = 0;
    }
    if (g_flight.baseline_enabled) {
        // The first 5 s of every battle are always full detail: peers sync and D settles.
        g_flight.baseline_startup_active = true;
        g_flight.baseline_active = true;
        g_flight.baseline_end_ns = now + g_flight.baseline_startup_ns;
        const std::string line = FormatInputBaseline(
            g_flight.baseline_snippets, now, g_flight.baseline_startup_ns, true);
        if (!WriteDirect(line)) {
            if (g_session_capped) {
                g_input_cap_dropped.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            g_records_written.fetch_add(1, std::memory_order_relaxed);
            g_input_written.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void FlightEndBattle(u64 now, uint8_t reason) {
    if (!g_flight.battle_seen) {
        return;
    }
    if (!g_flight.end_captured && g_flight.count > 0) {
        const char* name = reason == 1 ? "session_end"
                            : reason == 2 ? "teardown"
                                          : "timeout";
        FlightFlushEnd(now, name);
    }
    g_flight.battle_seen = false;
    g_flight.end_captured = false;
    g_flight.baseline_active = false;
    g_flight.baseline_startup_active = false;
    g_flight.baseline_next_start_ns = 0;
    g_flight.capture_remaining = 0;
}

void FlightCheckEnd(const SanctuaryNetDiagInputFrame& frame) {
    if (!g_flight.battle_seen) {
        return;
    }
    const size_t index = (frame.player >= 0 && frame.player < 8)
                             ? size_t(frame.player)
                             : size_t(kInputAggPlayers - 1);
    // The consumed serial is the remote/local input liveness signal. serial_gen advances at
    // the local generator even while the consumed side is stuck, so it cannot be the stall
    // clock. Fall back to serial_gen only when serial_con is unavailable.
    const int32_t serial = frame.serial_con >= 0 ? frame.serial_con : frame.serial_gen;
    if (serial < 0) {
        return;
    }
    if (!g_flight.have_con[index]) {
        g_flight.have_con[index] = true;
        g_flight.last_con[index] = serial;
        g_flight.con_stall_frames[index] = 0;
        return;
    }
    if (serial == g_flight.last_con[index]) {
        ++g_flight.con_stall_frames[index];
        // One in-band capture per stall episode. Two players usually freeze together; a
        // second capture would duplicate the same ring and confuse the end-flush invariant.
        if (g_flight.con_stall_frames[index] >= g_flight.end_stall_frames &&
            !g_flight.stall_captured) {
            FlightFlushStall(frame.ts_ns);
            g_flight.stall_captured = true;
            g_flight.stall_player = index;
        }
    } else {
        g_flight.last_con[index] = serial;
        g_flight.con_stall_frames[index] = 0;
        // Recovery re-arms the capture and restores the end flush: the next real end writes
        // input/battle_end. Only the player that armed the capture can clear it, so a
        // still-stalled peer does not flip the flag back and forth.
        if (g_flight.stall_captured && g_flight.stall_player == index) {
            g_flight.stall_captured = false;
            g_flight.stall_player = kInputAggPlayers;
        }
    }
}

void FlightEndAtShutdown() {
    if (g_flight.battle_seen) {
        FlightEndBattle(g_flight.last_ts_ns != 0 ? g_flight.last_ts_ns : NowNs(), 1);
    }
}

void FlightUpdateBaseline(u64 now) {
    if (!g_flight.battle_seen) {
        return;
    }
    if (g_flight.baseline_active) {
        if (now >= g_flight.baseline_end_ns) {
            g_flight.baseline_active = false;
            if (g_flight.baseline_startup_active) {
                g_flight.baseline_startup_active = false;
            } else {
                ++g_flight.baseline_snippets;
            }
            FlightScheduleNextBaseline(now);
        }
        return;
    }
    if (g_flight.baseline_next_start_ns != 0 && now >= g_flight.baseline_next_start_ns) {
        g_flight.baseline_active = true;
        g_flight.baseline_end_ns = now + g_flight.baseline_snippet_ns;
        g_flight.baseline_next_start_ns = 0;
        const std::string line = FormatInputBaseline(
            g_flight.baseline_snippets, now, g_flight.baseline_snippet_ns, false);
        if (!WriteDirect(line)) {
            if (g_session_capped) {
                g_input_cap_dropped.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            g_records_written.fetch_add(1, std::memory_order_relaxed);
            g_input_written.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void FlushInputAggregate();

u64 g_applied_battle_gen = 0;

void EmitHookCalls(u64 now) {
    if (!g_file) {
        return;
    }
    // The saturation probe deliberately rejects every queued record. Do not add a direct
    // diagnostic record to a session that never accepted any row; real sessions always have
    // at least the session/hook/p2p rows and get the counter event.
    if (g_lines_queued.load(std::memory_order_relaxed) == 0 &&
        g_input_queued.load(std::memory_order_relaxed) == 0) {
        return;
    }
    std::string line = RecordHeadAt("event", now);
    line += ",\"cat\":\"input\",\"name\":\"hook_calls\"";
    line += ",\"execute\":" + std::to_string(g_hook_execute_calls.load(std::memory_order_relaxed));
    line += ",\"update\":" + std::to_string(g_hook_update_calls.load(std::memory_order_relaxed));
    line += ",\"slot_a\":" + std::to_string(g_hook_slot_a_calls.load(std::memory_order_relaxed));
    line += ",\"slot_b\":" + std::to_string(g_hook_slot_b_calls.load(std::memory_order_relaxed));
    line += ",\"inactive\":" + std::to_string(g_hook_inactive.load(std::memory_order_relaxed));
    line += ",\"below2\":" + std::to_string(g_hook_below2.load(std::memory_order_relaxed));
    line += ",\"enqueued\":" + std::to_string(g_hook_enqueued.load(std::memory_order_relaxed));
    line += ",\"enqueue_failed\":" +
            std::to_string(g_hook_enqueue_failed.load(std::memory_order_relaxed));
    line += ",\"written\":" + std::to_string(g_input_written.load(std::memory_order_relaxed));
    line += ",\"dropped\":" + std::to_string(g_input_dropped.load(std::memory_order_relaxed));
    line += ",\"players\":[";
    for (size_t i = 0; i < 10; ++i) {
        if (i != 0) line.push_back(',');
        line += std::to_string(g_hook_players_hist[i].load(std::memory_order_relaxed));
    }
    line += "],\"player_arg\":[";
    for (size_t i = 0; i < 9; ++i) {
        if (i != 0) line.push_back(',');
        line += std::to_string(g_hook_player_arg[i].load(std::memory_order_relaxed));
    }
    line += "],\"battle\":";
    line += g_battle_active.load(std::memory_order_relaxed) ? "1" : "0";
    line += "}\n";
    if (WriteDirect(line)) {
        g_records_written.fetch_add(1, std::memory_order_relaxed);
        g_input_written.fetch_add(1, std::memory_order_relaxed);
    } else if (g_session_capped) {
        g_input_cap_dropped.fetch_add(1, std::memory_order_relaxed);
    }
}

void DrainInputRecords();

void DrainControlQueue() {
    for (;;) {
        BattleControl control;
        {
            std::lock_guard lock(g_control_queue_mutex);
            if (g_control_queue.empty()) {
                g_control_pending.store(false, std::memory_order_release);
                return;
            }
            control = g_control_queue.front();
            g_control_queue.pop_front();
        }
        // Generation tags are monotonic and published in the same order as the mailbox.
        // Frames tagged with a closed generation are dropped by DrainInputRecords, so a
        // frame that was still in the input ring when the battle closed cannot leak into the
        // next battle.
        g_applied_battle_gen = control.gen;
        if (control.kind == InputRecord::Kind::BattleStart) {
            FlushInputAggregate();
            FlightBeginBattle(control.ts_ns);
            // Frames can already sit in the ring when the writer was busy (startup module
            // hashing, a disk stall). Apply them to this generation before the next control.
            DrainInputRecords();
        } else if (control.kind == InputRecord::Kind::BattleEnd) {
            // An End must not overtake frames that were recorded during the battle. When the
            // writer drains Start and End in one pass (shutdown after a delayed start), the
            // old order flushed an empty ring and then dropped every queued frame by
            // generation. Drain the closing generation first.
            DrainInputRecords();
            FlightEndBattle(control.ts_ns, control.reason);
            FlushInputAggregate();
            const u64 now = NowNs();
            EmitHookCalls(now);
            g_last_hook_emit_ns = now;
        }
    }
}

bool FlightEvaluateTrigger(const SanctuaryNetDiagInputFrame& frame) {
    bool trigger = false;
    const int32_t d = frame.d_frames;
    const size_t index = (frame.player >= 0 && frame.player < 8)
                             ? size_t(frame.player)
                             : size_t(kInputAggPlayers - 1);
    // A constant D is normal. Only a per-player run above the settled baseline + 1 is a D
    // stall; 2P frames interleave, so a global run would let a healthy peer reset the count.
    int32_t& d_run = g_flight.d_over_run[index];
    bool& d_fired = g_flight.d_over_fired[index];
    if (d >= 0 && g_flight.d_baseline >= 0) {
        if (d > g_flight.d_baseline + 1) {
            if (d_run < INT_MAX) {
                ++d_run;
            }
            if (d_run >= g_flight.stall_frames && !d_fired) {
                trigger = true;
                d_fired = true;
            }
        } else {
            d_run = 0;
            d_fired = false;
        }
    } else {
        d_run = 0;
        d_fired = false;
    }

    // A real consumed-serial repeat is a liveness signal, independent of D.
    if (frame.serial_con >= 0 &&
        g_flight.con_stall_frames[index] == kSerialTriggerFrames) {
        trigger = true;
    }

    // A receive gap over 50 ms is a real incident; fire once per player per gap. A single
    // global flag would be re-armed by a healthy interleaved peer during one player's gap.
    bool& gap_fired = g_flight.recv_gap_fired[index];
    if (frame.recv_age_us > 50000) {
        if (!gap_fired) {
            trigger = true;
            gap_fired = true;
        }
    } else if (frame.recv_age_us >= 0) {
        gap_fired = false;
    }

    return trigger;
}

void FlightRequestCapture(u64 now) {
    ++g_input_agg.triggers;
    // Rolling one-hour window, measured on the input frame clock. It is independent of the
    // per-session cap: a long evening can use the session budget while a single bad hour
    // cannot spend it all on captures.
    if (g_flight.capture_hour_start_ns == 0) {
        g_flight.capture_hour_start_ns = now;
    } else if (now >= g_flight.capture_hour_start_ns &&
               now - g_flight.capture_hour_start_ns >= kCaptureHourNs) {
        g_flight.capture_hour_start_ns = now;
        g_flight.captures_hour = 0;
    }
    if (g_flight.captures >= g_flight.capture_cap ||
        g_flight.captures_hour >= g_flight.capture_hour_cap ||
        (g_flight.last_capture_ns != 0 &&
         now - g_flight.last_capture_ns < kCaptureCooldownNs)) {
        ++g_flight.suppressed;
        ++g_input_agg.suppressed;
        return;
    }
    ++g_flight.captures;
    ++g_flight.captures_hour;
    ++g_input_agg.captures;
    g_flight.last_capture_ns = now;
    // Mark the exact trigger time. The frame rows that follow start with the ring, but the
    // marker is the unambiguous capture instant for the analyzer and the rate-limit test.
    {
        std::string marker = RecordHeadAt("event", now);
        marker += ",\"cat\":\"input\",\"name\":\"capture\",\"frames\":";
        marker += std::to_string(g_flight.count);
        marker += "}\n";
        if (WriteDirect(marker)) {
            g_records_written.fetch_add(1, std::memory_order_relaxed);
            g_input_written.fetch_add(1, std::memory_order_relaxed);
        } else if (g_session_capped) {
            g_input_cap_dropped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const size_t start = (g_flight.head + kFlightFrames - g_flight.count) % kFlightFrames;
    for (size_t i = 0; i < g_flight.count; ++i) {
        const SanctuaryNetDiagInputFrame& past =
            g_flight.frames[(start + i) % kFlightFrames];
        (void)WriteInputDetail(past, past.ts_ns >= g_input_agg.window_start_ns);
    }
    g_flight.capture_remaining = kCaptureNextFrames;
}

std::string FormatInputAggregate() {
    std::string line = RecordHeadAt("event", g_input_agg.window_start_ns);
    const u64 span = g_input_agg.last_ts_ns >= g_input_agg.window_start_ns
                         ? g_input_agg.last_ts_ns - g_input_agg.window_start_ns
                         : 0;
    const u64 ring_drops =
        g_input_dropped.load(std::memory_order_relaxed) - g_input_agg.ring_drops_base;
    const u64 cap_drops =
        g_input_cap_dropped.load(std::memory_order_relaxed) - g_input_agg.cap_drops_base;
    const u64 late = g_late_rejected.load(std::memory_order_relaxed) - g_input_agg.late_base;
    const u64 control_drops =
        g_control_dropped.load(std::memory_order_relaxed) - g_input_agg.control_drops_base;
    line += ",\"cat\":\"input\",\"name\":\"aggregate\"";
    line += ",\"w\":" + std::to_string((span + 500000ull) / 1000000ull);
    line += ",\"n\":" + std::to_string(g_input_agg.samples);
    line += ",\"tg\":" + std::to_string(g_input_agg.triggers);
    line += ",\"cp\":" + std::to_string(g_input_agg.captures);
    line += ",\"sp\":" + std::to_string(g_input_agg.suppressed);
    line += ",\"dt\":" + std::to_string(g_input_agg.detail_frames);
    line += ",\"rd\":" + std::to_string(ring_drops);
    line += ",\"cd\":" + std::to_string(cap_drops);
    line += ",\"lt\":" + std::to_string(late);
    line += ",\"cxd\":" + std::to_string(control_drops);
    line += ",\"db\":" + std::to_string(g_flight.d_baseline);
    // One fixed-order array per present player. Documented in the header; negative means
    // unknown/empty. This is the same data as the old object form, without field names.
    line += ",\"p\":[";
    bool first = true;
    for (size_t i = 0; i < kInputAggPlayers; ++i) {
        InputAggPlayer& p = g_input_agg.players[i];
        if (!p.present) {
            continue;
        }
        if (!first) {
            line.push_back(',');
        }
        first = false;
        const size_t n = p.d_frames.size();
        int64_t sum = 0;
        for (int32_t v : p.d_frames) sum += v;
        line.push_back('[');
        line += i == 8 ? "-1" : std::to_string(i);
        line += "," + std::to_string(p.impl);
        line += "," + std::to_string(n);
        if (n == 0) {
            line += ",-1,-1,-1";
        } else {
            line += "," + std::to_string(p.d_frames.front());
            line += "," + FmtDouble(double(sum) / double(n), 2);
            line += "," + std::to_string(p.d_frames.back());
        }
        line += "," + std::to_string(p.stalls);
        line += ",";
        line += p.longest_stall < 0 ? "-1" : std::to_string(p.longest_stall);
        std::vector<int32_t>* legs[] = {
            &p.pad_us, &p.gen_us, &p.send_age_us, &p.recv_age_us, &p.consume_us,
        };
        for (std::vector<int32_t>* values : legs) {
            const int32_t p50 = InputPercentile(*values, 0.50);
            const int32_t p99 = InputPercentile(*values, 0.99);
            const int32_t max = values->empty() ? -1 : values->back();
            line += ",";
            line += p50 < 0 ? "-1" : std::to_string(p50);
            line += ",";
            line += p99 < 0 ? "-1" : std::to_string(p99);
            line += ",";
            line += max < 0 ? "-1" : std::to_string(max);
        }
        line += "," + std::to_string(p.serial_stalls);
        line += ",";
        line += p.longest_serial_stall < 0 ? "-1" : std::to_string(p.longest_serial_stall);
        line.push_back(']');
    }
    line += "]}\n";
    return line;
}

void FlushInputAggregate() {
    if (!g_input_agg.active) {
        return;
    }
    if (g_input_agg.samples > 0) {
        for (size_t i = 0; i < kInputAggPlayers; ++i) {
            std::vector<int32_t>& d = g_input_agg.players[i].d_frames;
            std::sort(d.begin(), d.end());
        }
        const std::string line = FormatInputAggregate();
        if (!WriteDirect(line) && g_session_capped) {
            g_input_cap_dropped.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_records_written.fetch_add(1, std::memory_order_relaxed);
            g_input_written.fetch_add(1, std::memory_order_relaxed);
        }
    }
    g_input_agg = InputAggState{};
}

#ifdef RD_TESTING
// Test-only: frames accepted but not yet consumed. The shipped writer never calls this.
extern "C" uint64_t sanctuary_net_diag_input_backlog_for_test(void) {
    const u64 enq = g_input_enqueue_pos.load(std::memory_order_acquire);
    const u64 deq = g_input_dequeue_pos.load(std::memory_order_acquire);
    return enq >= deq ? enq - deq : 0;
}

// Test-only writer stall: WriteBatch sleeps in 2 ms slices so shutdown can interrupt it.
extern "C" void sanctuary_net_diag_test_stall_writer(uint64_t ms) {
    g_test_writer_stall_entered.store(false, std::memory_order_relaxed);
    g_test_writer_stall_ms.store(ms, std::memory_order_release);
    g_queue_cv.notify_all();
}

extern "C" int sanctuary_net_diag_test_writer_stall_entered(void) {
    return g_test_writer_stall_entered.load(std::memory_order_acquire) ? 1 : 0;
}

// Test-only: true once the writer's one-time session record (module hashing) is written and
// the writer loop can drain input. Lets a test start its timeline after the startup work
// instead of racing it with a fixed sleep.
extern "C" int sanctuary_net_diag_test_writer_ready(void) {
    return g_session_record_done.load(std::memory_order_acquire) ? 1 : 0;
}

extern "C" void sanctuary_net_diag_test_fill_controls(int count) {
    for (int i = 0; i < count; ++i) {
        (void)PostBattleControl(InputRecord::Kind::Frame, NowNs(), 0, 0);
    }
}
#endif

void DrainInputRecords() {
    InputRecord record;
    for (;;) {
        while (DequeueInputRecord(&record)) {
            if (record.kind == InputRecord::Kind::BattleStart) {
                FlushInputAggregate();
                FlightBeginBattle(record.ts_ns);
                continue;
            }
            if (record.kind == InputRecord::Kind::BattleEnd) {
                FlightEndBattle(record.ts_ns, record.end_reason);
                FlushInputAggregate();
                continue;
            }
            if (record.kind == InputRecord::Kind::Hook) {
                const std::string line = FormatInputHook(record.hook);
                if (WriteDirect(line)) {
                    g_records_written.fetch_add(1, std::memory_order_relaxed);
                    g_input_written.fetch_add(1, std::memory_order_relaxed);
                }
                continue;
            }
            if (record.gen != g_applied_battle_gen) {
                continue; // frame from a battle that closed before this drain
            }
            const SanctuaryNetDiagInputFrame& frame = record.frame;
            if (g_input_agg.active && frame.ts_ns >= g_input_agg.window_start_ns &&
                frame.ts_ns - g_input_agg.window_start_ns >= 1000000000ull) {
                FlushInputAggregate();
            }
            if (!g_input_agg.active) {
                StartInputAggregate(frame.ts_ns);
            }
            AddInputAggregateFrame(frame);
            FlightCheckEnd(frame);
            FlightUpdateBaseline(frame.ts_ns);
            const bool trigger = FlightEvaluateTrigger(frame);
            FlightPush(frame);
            bool wrote_current = false;
            if (trigger) {
                FlightRequestCapture(frame.ts_ns);
                wrote_current = true; // the ring flush includes this frame
            }
            if (!wrote_current && g_flight.capture_remaining > 0) {
                (void)WriteInputDetail(frame, true);
                --g_flight.capture_remaining;
                wrote_current = true;
            }
            if (!wrote_current && g_flight.baseline_active) {
                (void)WriteInputDetail(frame, true);
            }
        }
        g_input_pending.store(false, std::memory_order_release);
        if (g_input_enqueue_pos.load(std::memory_order_acquire) ==
            g_input_dequeue_pos.load(std::memory_order_acquire)) {
            break;
        }
        g_input_pending.store(true, std::memory_order_release);
    }
}

void WriteBatch(std::deque<QueuedRecord>& batch) {
#ifdef RD_TESTING
    // Deterministic writer-stall simulation. The slices keep g_stop responsive, so the
    // shutdown test proves prompt join rather than waiting out the full stall.
    const u64 stall_ms = g_test_writer_stall_ms.exchange(0, std::memory_order_acq_rel);
    if (stall_ms != 0) {
        g_test_writer_stall_entered.store(true, std::memory_order_release);
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(stall_ms);
        while (!g_stop.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
#endif
    for (const QueuedRecord& record : batch) {
        std::string line;
        if (record.kind == QueuedRecord::Kind::Peer) {
            line = FormatPeerSample(record);
        } else if (record.kind == QueuedRecord::Kind::Module) {
            line = FormatModuleEvent(record);
        } else {
            line = record.line;
        }
        if (WriteDirect(line)) {
            g_records_written.fetch_add(1, std::memory_order_relaxed);
        }
    }
    batch.clear();
}

bool EnqueueRecordLocked(QueuedRecord record) {
    // Shutdown clears g_accepting under g_queue_mutex before it stops the writer. A producer
    // that passed the cheap enabled check but arrives here after that point is rejected and
    // counted, so the final session_end accounting has no silent late loss.
    if (!g_accepting.load(std::memory_order_acquire)) {
        g_late_rejected.fetch_add(1, std::memory_order_relaxed);
        g_lines_dropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (g_queue.size() >= g_queue_limit_lines ||
        g_queue_bytes + record.bytes > g_queue_limit_bytes) {
        g_overflow_dropped.fetch_add(1, std::memory_order_relaxed);
        g_lines_dropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g_queue_bytes += record.bytes;
    g_queue.emplace_back(std::move(record));
    const u64 depth = u64(g_queue.size());
    u64 previous = g_max_queue_depth.load(std::memory_order_relaxed);
    while (depth > previous &&
           !g_max_queue_depth.compare_exchange_weak(previous, depth,
                                                    std::memory_order_relaxed)) {
    }
    g_lines_queued.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// Count a producer that arrives after the enabled flag is cleared but before the final
// session_end is written. Calls after shutdown is finalized remain no-ops (the existing
// post-shutdown regression expects no accounting change).
bool RecordDisabledRejection() {
    if (!g_started.load(std::memory_order_acquire) ||
        g_finalized.load(std::memory_order_acquire)) {
        return false;
    }
    g_late_rejected.fetch_add(1, std::memory_order_relaxed);
    g_lines_dropped.fetch_add(1, std::memory_order_relaxed);
    return false;
}

bool EnqueueLine(std::string line) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        return RecordDisabledRejection();
    }
    QueuedRecord record;
    record.kind = QueuedRecord::Kind::Line;
    record.bytes = line.size();
    record.line = std::move(line);
    bool queued;
    {
        std::lock_guard lock(g_queue_mutex);
        queued = EnqueueRecordLocked(std::move(record));
    }
    if (queued) {
        g_queue_cv.notify_one();
    }
    return queued;
}

bool EnqueuePeerSample(PeerSampleRecord sample) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        return RecordDisabledRejection();
    }
    QueuedRecord record;
    record.kind = QueuedRecord::Kind::Peer;
    record.head = RecordHead("p2p_peer");
    record.peer = sample;
    record.bytes = record.head.size() + 512; // fixed upper bound for the formatted peer record
    bool queued;
    {
        std::lock_guard lock(g_queue_mutex);
        queued = EnqueueRecordLocked(std::move(record));
    }
    if (queued) {
        g_queue_cv.notify_one();
    }
    return queued;
}

bool EnqueueModule(std::string role, std::string path) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        return RecordDisabledRejection();
    }
    if (path.empty()) {
        return false;
    }
    if (path.size() > kMaxModulePathBytes) {
        g_overflow_dropped.fetch_add(1, std::memory_order_relaxed);
        g_lines_dropped.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    QueuedRecord record;
    record.kind = QueuedRecord::Kind::Module;
    record.head = RecordHead("event");
    record.role = std::move(role);
    record.path = std::move(path);
    record.bytes = record.head.size() + record.path.size() + record.role.size() + 96;
    bool queued;
    {
        std::lock_guard lock(g_queue_mutex);
        queued = EnqueueRecordLocked(std::move(record));
    }
    if (queued) {
        g_queue_cv.notify_one();
    }
    return queued;
}

std::string AliasImpl(const char* kind, u64 value) {
    g_alias_hashes.fetch_add(1, std::memory_order_relaxed);
    Sha256 c;
    ShaInit(&c);
    ShaUpdate(&c, g_salt, sizeof(g_salt));
    static const char separator = '|';
    ShaUpdate(&c, &separator, 1);
    const size_t kind_length = kind ? std::min<size_t>(std::strlen(kind), 64) : 0;
    if (kind_length != 0) {
        ShaUpdate(&c, kind, kind_length);
    }
    ShaUpdate(&c, &separator, 1);
    u8 raw[8];
    for (size_t i = 0; i < sizeof(raw); ++i) {
        raw[i] = u8(value >> (i * 8));
    }
    ShaUpdate(&c, raw, sizeof(raw));
    u8 digest[32];
    ShaFinal(&c, digest);
    return Hex(digest, 8);
}

std::string Alias(const char* kind, u64 value) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        return {};
    }
    return AliasImpl(kind, value);
}

std::string RecordHeadAt(const char* type, u64 ts_ns) {
    return "{\"schema\":" + std::to_string(EXMBO_NET_DIAG_SCHEMA) + ",\"type\":\"" +
           (type ? type : "?") + "\",\"ts_ns\":" + std::to_string(ts_ns) +
           ",\"seq\":" + std::to_string(g_seq.fetch_add(1, std::memory_order_relaxed) + 1);
}

std::string RecordHead(const char* type) { return RecordHeadAt(type, NowNs()); }

void WriteSessionRecord() {
    if (!g_file) {
        return;
    }
    // Build hashing runs on the writer thread, after start has returned. The session record
    // is therefore the first line, but its hashes do not delay the game/network startup
    // thread. hash_ms is the measured cost of the one-time build read.
    const auto hash_begin = std::chrono::steady_clock::now();
    const std::string probe_hash =
        g_session_meta.self_path.empty() ? std::string() : Sha256OfFile(g_session_meta.self_path);
    const std::string gpu_hash =
        g_session_meta.gpu_path.empty() ? std::string() : Sha256OfFile(g_session_meta.gpu_path);
    const std::string net_hash =
        g_session_meta.net_path.empty() ? std::string() : Sha256OfFile(g_session_meta.net_path);
    const double hash_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - hash_begin)
                               .count();

    std::string line = "{\"schema\":";
    line += std::to_string(EXMBO_NET_DIAG_SCHEMA);
    line += ",\"type\":\"session\",\"ts_wall\":\"" + g_session_meta.start_wall +
            "\",\"ts_ns\":" + std::to_string(g_session_meta.start_ns) +
            ",\"session\":\"" + g_session_id +
            "\",\"pid\":" + std::to_string(ProcessId()) + ",\"platform\":\"" +
            PlatformName() + "\",\"arch\":\"" + ArchName() + "\",\"acl\":\"" +
            (g_protection[0] ? g_protection : "owner") + "\",\"title\":\"" +
            JsonEscape(g_session_meta.title.c_str()) + "\",\"serial\":\"" +
            JsonEscape(g_session_meta.serial.c_str()) + "\",\"mode\":\"" +
            JsonEscape(g_session_meta.mode.c_str()) + "\",\"online\":" +
            (g_session_meta.mode == "online" ? "true" : "false") +
            ",\"lan\":" + (g_session_meta.mode == "lan" ? "true" : "false") +
            ",\"build\":{\"probe_sha256\":\"" + probe_hash +
            "\",\"gpu_sha256\":\"" + gpu_hash + "\",\"net_sha256\":\"" + net_hash +
            "\",\"hash_ms\":" + FmtDouble(hash_ms, 1) + "}}\n";
    if (WriteDirect(line)) {
        FlushDirect();
    }
}

void EmitFrameWindow() {
    std::vector<float> frames;
    {
        std::lock_guard lock(g_frame_mutex);
        frames.swap(g_frames);
    }
    g_frames_total += frames.size();

    const auto now = std::chrono::steady_clock::now();
    if (frames.empty()) {
        g_last_frame_emit = now;
        return;
    }
    u32 window_ms = 1000;
    if (g_last_frame_emit.time_since_epoch().count() != 0) {
        const auto delta = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - g_last_frame_emit);
        if (delta.count() > 0) {
            window_ms = u32(std::min<long long>(delta.count(), 60000));
        }
    }
    g_last_frame_emit = now;

    double stall_ms = EXMBO_NET_DIAG_STALL_MS_DEFAULT;
    if (const char* env = std::getenv("EXMBO_NET_DIAG_STALL_MS");
        env && *env && std::atof(env) > 0.0) {
        stall_ms = std::atof(env);
    }

    std::vector<float> sorted = frames;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0.0;
    u64 stalls = 0;
    for (const float ms : frames) {
        sum += ms;
        if (ms > stall_ms) {
            ++stalls;
        }
    }
    const double min_ms = sorted.empty() ? 0.0 : sorted.front();
    const double max_ms = sorted.empty() ? 0.0 : sorted.back();
    const double avg_ms = sorted.empty() ? 0.0 : sum / double(sorted.size());
    double p99_ms = 0.0;
    if (!sorted.empty()) {
        size_t idx = size_t(std::ceil(0.99 * double(sorted.size())));
        idx = idx == 0 ? 0 : idx - 1;
        p99_ms = sorted[std::min(idx, sorted.size() - 1)];
    }

    std::string line = RecordHead("frame");
    line += ",\"window_ms\":" + std::to_string(window_ms) +
            ",\"frames\":" + std::to_string(frames.size()) +
            ",\"fps\":" + FmtDouble(avg_ms > 0.0 ? 1000.0 / avg_ms : 0.0, 2) +
            ",\"min_ms\":" + FmtDouble(min_ms, 2) +
            ",\"avg_ms\":" + FmtDouble(avg_ms, 2) +
            ",\"max_ms\":" + FmtDouble(max_ms, 2) +
            ",\"p99_ms\":" + FmtDouble(p99_ms, 2) +
            ",\"stalls\":" + std::to_string(stalls) +
            ",\"stall_ms\":" + FmtDouble(stall_ms, 1) + ",\"samples_ms\":[";
    for (size_t i = 0; i < frames.size(); ++i) {
        if (i != 0) {
            line.push_back(',');
        }
        line += FmtDouble(double(frames[i]), 2);
    }
    line += "]}\n";
    if (WriteDirect(line)) {
        g_records_written.fetch_add(1, std::memory_order_relaxed);
    }
}

void MaybeCloseIdleBattle() {
    // The peer samples can simply stop at battle end. Close the battle from the writer's
    // 100 ms loop so a menu does not keep recording until the next sample. The idle check
    // and the End post happen under the control lock, so a peer that just reopened a battle
    // cannot be closed by a stale idle decision.
    if (!EndIdleBattleTransition()) {
        return;
    }
    sanctuary_net_diag_event(
        "battle", "end",
        "\"reason\":\"idle\",\"basis\":\"match_peer\",\"approx\":true");
}

void WriterMain() {
    WriteSessionRecord();
    g_session_record_done.store(true, std::memory_order_release);
    auto last_frame = std::chrono::steady_clock::now();
    std::unique_lock lock(g_queue_mutex);
    for (;;) {
        g_queue_cv.wait_for(lock, std::chrono::milliseconds(100), [] {
            return g_stop.load(std::memory_order_acquire) || !g_queue.empty() ||
                   g_input_pending.load(std::memory_order_acquire) ||
                   g_control_pending.load(std::memory_order_acquire) ||
                   g_test_writer_stall_ms.load(std::memory_order_acquire) != 0;
        });
        if (g_stop.load(std::memory_order_acquire)) {
            break;
        }
        std::deque<QueuedRecord> batch;
        batch.swap(g_queue);
        g_queue_bytes = 0;
        lock.unlock();
        WriteBatch(batch);
        // Drain first so controls posted while the writer was busy are freed before the
        // idle check; the idle close itself is non-blocking and is applied immediately by
        // the second drain, before any input frame is processed.
        DrainControlQueue();
        MaybeCloseIdleBattle();
        DrainControlQueue();
        DrainInputRecords();
        {
            const u64 now_ns = NowNs();
            if (g_last_hook_emit_ns == 0 ||
                now_ns - g_last_hook_emit_ns >= 60ull * 1000ull * 1000ull * 1000ull) {
                EmitHookCalls(now_ns);
                g_last_hook_emit_ns = now_ns;
            }
        }
        const auto now = std::chrono::steady_clock::now();
        const bool frame_due = now - last_frame >= std::chrono::seconds(1);
        if (frame_due) {
            EmitFrameWindow();
            last_frame = now;
        }
        // A row is only durable once stdio is flushed, so flush after any iteration that
        // actually wrote one: WriteBatch, the control/idle/input drains, the hook tick and the
        // frame window all go through WriteDirect. The writer thread is the only flusher, and
        // the iteration count is what bounds the flush rate (one write(2) per loop that wrote),
        // so no second timer is needed.
        if (g_unflushed_lines != 0) {
            FlushDirect();
        }
        lock.lock();
    }
    std::deque<QueuedRecord> batch;
    batch.swap(g_queue);
    g_queue_bytes = 0;
    lock.unlock();
    WriteBatch(batch);
    DrainControlQueue();
    DrainInputRecords();
    FlightEndAtShutdown();
    FlushInputAggregate();
    EmitHookCalls(NowNs());
    EmitFrameWindow();
    FlushDirect();
}

void ShutdownThunk() {
    sanctuary_net_diag_shutdown();
}

} // namespace

extern "C" int sanctuary_net_diag_start(const char* user_dir, const char* title,
                                          const char* serial, const char* mode) {
    std::lock_guard start_lock(g_start_mutex);
    if (g_started.load(std::memory_order_acquire)) {
        return g_enabled.load(std::memory_order_acquire) ? 1 : 0;
    }
    g_started.store(true, std::memory_order_release);
    g_finalized.store(false, std::memory_order_release);
    g_session_record_done.store(false, std::memory_order_release);

    const char* optin = std::getenv("EXMBO_NET_DIAGNOSTICS");
    if (!optin || std::strcmp(optin, "1") != 0) {
        return 0;
    }

    // Independent OS-CSPRNG values: the salt is secret and never written; the session id
    // is a separate random value used only for correlating files.
    u8 salt[16]{};
    u8 session_bytes[16]{};
    if (!OsRandom(salt, sizeof(salt)) || !OsRandom(session_bytes, sizeof(session_bytes)) ||
        IsDegenerate(salt, sizeof(salt)) || IsDegenerate(session_bytes, sizeof(session_bytes)) ||
        std::memcmp(salt, session_bytes, sizeof(salt)) == 0) {
        std::fprintf(stderr, "Net diag: OS CSPRNG unavailable or degenerate; diagnostics off\n");
        std::memset(salt, 0, sizeof(salt));
        return 0;
    }
    std::memcpy(g_salt, salt, sizeof(g_salt));
    std::memset(salt, 0, sizeof(salt));
    g_session_id = Hex(session_bytes, sizeof(session_bytes));

    g_queue_limit_lines =
        ParseLimit("EXMBO_NET_DIAG_QUEUE_LINES", 4096, 1u << 20);
    g_queue_limit_bytes =
        ParseLimit("EXMBO_NET_DIAG_QUEUE_BYTES", 4u << 20, 64u << 20);

    const std::string dir = user_dir && *user_dir ? user_dir : DefaultUserDir();
    const std::string diag_dir = JoinPath(dir, "net-diag");
    g_protection = "";
    g_refusal[0] = '\0';
    if (!MakeDirs(diag_dir)) {
        std::fprintf(stderr,
                     "Net diag: session directory refused (%s); diagnostics off "
                     "(the run folder must be on NTFS, or on exFAT/FAT32 for the reduced, "
                     "named protection)\n",
                     RefusalToken(g_refusal));
        return 0;
    }
    PruneOldSessions(diag_dir);
    g_session_bytes = 0;
    g_session_capped = false;
    g_cap_dropped.store(0, std::memory_order_relaxed);
    g_last_match_sample_ns.store(0, std::memory_order_relaxed);
    g_match_min_pps.store(kMatchMinPps, std::memory_order_relaxed);
    g_battle_idle_ns.store(kBattleIdleNs, std::memory_order_relaxed);
    g_battle_active.store(false, std::memory_order_relaxed);
    g_battle_frame.store(-1, std::memory_order_relaxed);
    g_local_seat.store(-1, std::memory_order_relaxed);
    InitInputRing();

    const std::string base = JoinPath(diag_dir, UtcStamp());
    std::string path = base + ".jsonl";
    g_file = OpenExclusiveFile(path);
    for (int attempt = 1; !g_file && attempt <= 20; ++attempt) {
        path = base + "-" + std::to_string(ProcessId());
        if (attempt > 1) {
            path += "-" + std::to_string(attempt);
        }
        path += ".jsonl";
        g_file = OpenExclusiveFile(path);
    }
    if (!g_file) {
        std::fprintf(stderr,
                     "Net diag: session file refused (%s); diagnostics off "
                     "(the run folder must be on NTFS, or on exFAT/FAT32 for the reduced, "
                     "named protection)\n",
                     RefusalToken(g_refusal));
        return 0;
    }

    const std::string self = SelfPath();
    std::string gpu_path;
#ifdef _WIN32
    // On Windows the GPU library is static, so the writer is part of the probe executable.
    gpu_path = self;
#else
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&sanctuary_net_diag_start), &info) && info.dli_fname) {
        gpu_path = info.dli_fname;
    }
#endif
    if (gpu_path.empty() && !self.empty()) {
#ifdef _WIN32
        gpu_path = self;
#else
        gpu_path = DirName(self) + "/gpu/libexmbogpu.so";
#endif
    }
#ifdef _WIN32
    const std::string net_path =
        self.empty() ? std::string() : DirName(self) + "/gpu/exmbonet.dll";
#else
    const std::string net_path =
        self.empty() ? std::string() : DirName(self) + "/gpu/libexmbonet.so";
#endif
    g_session_meta.start_ns = NowNs();
    g_match_min_pps.store(ParseLimit("EXMBO_NET_DIAG_MATCH_MIN_PPS", kMatchMinPps, 10000),
                          std::memory_order_relaxed);
    g_battle_idle_ns.store(ParseMillisEnv("EXMBO_NET_DIAG_BATTLE_IDLE_MS", 5000, 3600000),
                           std::memory_order_relaxed);
    g_flight.rng = FlightSeed();
    g_flight.capture_cap = size_t(ParseU64AllowZero("EXMBO_NET_DIAG_INPUT_CAPTURE_CAP",
                                                    kDefaultCaptureCap, 1000));
    g_flight.capture_hour_cap =
        size_t(ParseU64AllowZero("EXMBO_NET_DIAG_INPUT_CAPTURE_HOUR_CAP",
                                 kDefaultCaptureHourCap, 1000));
    g_flight.stall_frames =
        int32_t(ParseU64AllowZero("EXMBO_NET_DIAG_INPUT_STALL_FRAMES",
                                  uint64_t(kDefaultStallFrames), 255));
    g_flight.end_stall_frames =
        size_t(ParseU64AllowZero("EXMBO_NET_DIAG_INPUT_END_STALL_FRAMES", 240, 100000));
    const char* baseline_env = std::getenv("EXMBO_NET_DIAG_INPUT_BASELINE");
    g_flight.baseline_enabled = !(baseline_env && std::strcmp(baseline_env, "0") == 0);
    g_flight.baseline_startup_ns =
        ParseMillisEnv("EXMBO_NET_DIAG_INPUT_BASELINE_START_MS", 5000, 60000);
    g_flight.baseline_snippet_ns =
        ParseMillisEnv("EXMBO_NET_DIAG_INPUT_BASELINE_SNIPPET_MS", 1000, 60000);
    g_flight.baseline_gap_min_ns =
        ParseMillisEnv("EXMBO_NET_DIAG_INPUT_BASELINE_GAP_MIN_MS", 40000, 600000);
    g_flight.baseline_gap_max_ns =
        ParseMillisEnv("EXMBO_NET_DIAG_INPUT_BASELINE_GAP_MAX_MS", 60000, 600000);
    if (g_flight.baseline_gap_max_ns < g_flight.baseline_gap_min_ns) {
        std::swap(g_flight.baseline_gap_min_ns, g_flight.baseline_gap_max_ns);
    }
    g_session_meta.start_wall = WallIso();
    g_session_meta.self_path = self;
    g_session_meta.gpu_path = gpu_path;
    g_session_meta.net_path = net_path;
    g_session_meta.title = title ? title : "";
    g_session_meta.serial = serial ? serial : "";
    g_session_meta.mode = mode && *mode ? mode : "unknown";

    // No build hashing happens here: the writer computes the session build hashes and writes
    // the first record. Start only creates/opens the file and starts the writer.
    g_seq.store(0, std::memory_order_relaxed);
    g_frames_total = 0;
    g_last_frame_emit = {};
    g_accepting.store(true, std::memory_order_release);
    g_enabled.store(true, std::memory_order_release);
    g_stop.store(false, std::memory_order_release);
    g_thread = std::thread(WriterMain);
    std::atexit(ShutdownThunk);
#ifdef RD_TESTING
    // Test builds only: do not let a test timeline race the one-time session record (module
    // hashing) that runs on the writer thread. The shipped writer stays non-blocking so the
    // game/network startup thread is never delayed.
    const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!g_session_record_done.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < ready_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
#endif
    return 1;
}

extern "C" int sanctuary_net_diag_enabled(void) {
    return g_enabled.load(std::memory_order_relaxed) ? 1 : 0;
}

#ifdef RD_TESTING
/* Test-only: the refusal-token mapping the console line uses. */
extern "C" const char* sanctuary_net_diag_test_refusal_token(const char* reason) {
    return RefusalToken(reason);
}
#endif

/* "owner" (the DACL/POSIX mode was verified owner-only), "volume" (the volume stores no
 * per-file ACLs, e.g. exFAT/FAT32: reduced protection, named in the session record) or ""
 * while diagnostics are off. Never a path, a SID or a volume serial. */
extern "C" const char* sanctuary_net_diag_protection(void) {
    return g_enabled.load(std::memory_order_relaxed) ? g_protection : "";
}

extern "C" const char* sanctuary_net_diag_alias(const char* kind, uint64_t value) {
    static thread_local char buf[17];
    if (!g_enabled.load(std::memory_order_relaxed)) {
        return "";
    }
    const std::string alias = Alias(kind, value);
    const size_t length = std::min<size_t>(alias.size(), sizeof(buf) - 1);
    std::memcpy(buf, alias.data(), length);
    buf[length] = '\0';
    return buf;
}

extern "C" void sanctuary_net_diag_event(const char* category, const char* name,
                                           const char* fields_json) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        (void)RecordDisabledRejection();
        return;
    }
    std::string line = RecordHead("event");
    line += ",\"cat\":\"" + JsonEscape(category ? category : "") + "\",\"name\":\"" +
            JsonEscape(name ? name : "") + "\"";
    if (fields_json && *fields_json) {
        line += ',';
        line += fields_json;
    }
    line += "}\n";
    EnqueueLine(std::move(line));
}

static void AddEstablishedPeer() {
    g_established_count.fetch_add(1, std::memory_order_relaxed);
}

static bool RemoveEstablishedPeer() {
    // Clamp at zero: a duplicate p2p_teardown (timeout + room_dead) must not underflow and
    // make a later high-rate sample think a peer is established. Return true only for the
    // transition 1 -> 0, so the battle end is posted once per session.
    int32_t cur = g_established_count.load(std::memory_order_relaxed);
    while (cur > 0) {
        if (g_established_count.compare_exchange_weak(cur, cur - 1,
                                                       std::memory_order_relaxed)) {
            return cur == 1;
        }
    }
    return false;
}

extern "C" void sanctuary_net_diag_peer_event(const char* category, const char* name,
                                                uint32_t addr_nbo, uint16_t port_nbo,
                                                const char* fields_json) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        (void)RecordDisabledRejection();
        return;
    }
    if (category && name && std::strcmp(category, "signaling") == 0) {
        if (std::strcmp(name, "p2p_established") == 0) {
            AddEstablishedPeer();
        } else if (std::strcmp(name, "p2p_teardown") == 0) {
            if (RemoveEstablishedPeer() && EndTeardownBattleTransition(NowNs())) {
                sanctuary_net_diag_event(
                    "battle", "end",
                    "\"reason\":\"teardown\",\"basis\":\"p2p_teardown\",\"approx\":true");
            }
        }
    }
    const std::string alias = Alias("peer", (u64(addr_nbo) << 16) | port_nbo);
    std::string line = RecordHead("event");
    line += ",\"cat\":\"" + JsonEscape(category ? category : "") + "\",\"name\":\"" +
            JsonEscape(name ? name : "") + "\",\"peer\":\"" + alias + "\"";
    if (fields_json && *fields_json) {
        line += ',';
        line += fields_json;
    }
    line += "}\n";
    EnqueueLine(std::move(line));
}

extern "C" void sanctuary_net_diag_peer_sample(uint32_t addr_nbo, uint16_t port_nbo,
                                                 uint64_t tx_pkts, uint64_t tx_bytes,
                                                 uint64_t rx_pkts, uint64_t rx_bytes,
                                                 double jitter_ms, uint64_t gaps, int32_t rtt_us,
                                                 uint32_t window_ms) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        (void)RecordDisabledRejection();
        return;
    }
    // Battle boundaries are keyed to the real match peer: only a peer sample moving at game
    // traffic rates (default 10 pps) opens a block. The 1-5 pps signaling/keep-alive peers
    // still get p2p_peer records but cannot consume a startup window or keep a menu battle
    // alive. The writer's idle close uses the same high-rate timestamp, not any peer sample.
    const u64 now_ns = NowNs();
    const u64 pkts = tx_pkts + rx_pkts;
    const u64 pps = window_ms ? (pkts * 1000ull) / window_ms : 0;
    const bool match_traffic = pps >= g_match_min_pps.load(std::memory_order_relaxed) &&
                               g_established_count.load(std::memory_order_relaxed) > 0;
    if (match_traffic) {
        g_last_match_sample_ns.store(now_ns, std::memory_order_relaxed);
        if (!g_battle_active.load(std::memory_order_relaxed) &&
            BeginBattleTransition(now_ns)) {
            const std::string fields =
                "\"basis\":\"match_peer\",\"pps\":" + std::to_string(pps) +
                ",\"approx\":true";
            sanctuary_net_diag_event("battle", "start", fields.c_str());
        }
    }
    // Alias hashing and JSON formatting happen on the writer thread, not the P2P receive
    // thread. This call only copies small counters into the bounded queue.
    PeerSampleRecord sample;
    sample.addr = addr_nbo;
    sample.port = port_nbo;
    sample.tx_pkts = tx_pkts;
    sample.tx_bytes = tx_bytes;
    sample.rx_pkts = rx_pkts;
    sample.rx_bytes = rx_bytes;
    sample.jitter_ms = jitter_ms;
    sample.gaps = gaps;
    sample.rtt_us = rtt_us;
    sample.window_ms = window_ms;
    EnqueuePeerSample(sample);
}

extern "C" void sanctuary_net_diag_frame(double frame_ms) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        (void)RecordDisabledRejection();
        return;
    }
    if (!(frame_ms > 0.0)) {
        return;
    }
    std::lock_guard lock(g_frame_mutex);
    if (g_frames.size() < 200000) {
        g_frames.push_back(float(frame_ms));
    }
}

extern "C" void sanctuary_net_diag_note_module(const char* role, const char* path) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        (void)RecordDisabledRejection();
        return;
    }
    if (!path || !*path) {
        return;
    }
    // The caller enqueues only a bounded path job. The writer reads and hashes the file and
    // records only the basename + hash; the path is never written.
    EnqueueModule(role && *role ? role : "module", path);
}

extern "C" void sanctuary_net_diag_note_hook_call(int hook, int players, int player_arg) {
    switch (hook) {
        case 0: g_hook_execute_calls.fetch_add(1, std::memory_order_relaxed); break;
        case 1: g_hook_update_calls.fetch_add(1, std::memory_order_relaxed); break;
        case 2: g_hook_slot_a_calls.fetch_add(1, std::memory_order_relaxed); break;
        case 3: g_hook_slot_b_calls.fetch_add(1, std::memory_order_relaxed); break;
        default: break;
    }
    const int pb = players < 0 ? 0 : (players > 8 ? 9 : players + 1);
    g_hook_players_hist[pb].fetch_add(1, std::memory_order_relaxed);
    const int ab = (player_arg >= 0 && player_arg < 8) ? player_arg : 8;
    g_hook_player_arg[ab].fetch_add(1, std::memory_order_relaxed);
}

extern "C" void sanctuary_net_diag_note_hook_gate(int gate) {
    if (gate == 1) {
        g_hook_inactive.fetch_add(1, std::memory_order_relaxed);
    } else if (gate == 2) {
        g_hook_below2.fetch_add(1, std::memory_order_relaxed);
    }
}

extern "C" void sanctuary_net_diag_input_frame(const SanctuaryNetDiagInputFrame* frame) {
    if (!frame || !g_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    if (frame->player >= 0) {
        g_local_seat.store(frame->player, std::memory_order_relaxed);
    }
    if (frame->serial_gen >= 0 && frame->d_frames >= 0) {
        // The same label the desync check compares on: the full consumed serial, not the 8-bit
        // cursor (which repeats every 256 frames).
        g_battle_frame.store(frame->serial_gen - frame->d_frames, std::memory_order_relaxed);
    }
    InputRecord record;
    record.kind = InputRecord::Kind::Frame;
    record.gen = g_battle_gen.load(std::memory_order_acquire);
    record.frame = *frame;
    if (EnqueueInputRecord(record)) {
        g_hook_enqueued.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_hook_enqueue_failed.fetch_add(1, std::memory_order_relaxed);
    }
}

extern "C" void sanctuary_net_diag_input_hook(const SanctuaryNetDiagInputHookEvent* event) {
    if (!event || !g_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    InputRecord record;
    record.kind = InputRecord::Kind::Hook;
    record.hook = *event;
    (void)EnqueueInputRecord(record);
}

extern "C" void sanctuary_net_diag_input_net_send(uint32_t bytes) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    g_input_last_send_ns.store(NowNs(), std::memory_order_relaxed);
    g_input_tx_packets.fetch_add(1, std::memory_order_relaxed);
    (void)bytes;
}

extern "C" void sanctuary_net_diag_input_net_recv(uint32_t bytes) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    g_input_last_recv_ns.store(NowNs(), std::memory_order_relaxed);
    g_input_rx_packets.fetch_add(1, std::memory_order_relaxed);
    (void)bytes;
}

extern "C" int sanctuary_net_diag_input_ages(uint64_t* send_ns, uint64_t* recv_ns,
                                               uint64_t* tx_packets, uint64_t* rx_packets) {
    const bool enabled = g_enabled.load(std::memory_order_relaxed);
    const u64 send = g_input_last_send_ns.load(std::memory_order_relaxed);
    const u64 recv = g_input_last_recv_ns.load(std::memory_order_relaxed);
    if (send_ns) {
        *send_ns = send;
    }
    if (recv_ns) {
        *recv_ns = recv;
    }
    if (tx_packets) {
        *tx_packets = g_input_tx_packets.load(std::memory_order_relaxed);
    }
    if (rx_packets) {
        *rx_packets = g_input_rx_packets.load(std::memory_order_relaxed);
    }
    return enabled && (send != 0 || recv != 0) ? 1 : 0;
}

extern "C" int64_t sanctuary_net_diag_battle_frame(void) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        return -1;
    }
    return g_battle_frame.load(std::memory_order_relaxed);
}

extern "C" int sanctuary_net_diag_local_seat(void) {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        return -1;
    }
    return g_local_seat.load(std::memory_order_relaxed);
}

extern "C" int sanctuary_net_diag_battle_active(void) {
    return g_enabled.load(std::memory_order_relaxed) &&
                   g_battle_active.load(std::memory_order_relaxed)
               ? 1
               : 0;
}

extern "C" void sanctuary_net_diag_stats(SanctuaryNetDiagStats* out) {
    if (!out) {
        return;
    }
    std::memset(out, 0, sizeof(*out));
    out->enabled = g_enabled.load(std::memory_order_relaxed) ? 1 : 0;
    out->alias_hashes = g_alias_hashes.load(std::memory_order_relaxed);
    out->lines_queued = g_lines_queued.load(std::memory_order_relaxed);
    out->lines_dropped = g_lines_dropped.load(std::memory_order_relaxed);
    out->overflow_dropped = g_overflow_dropped.load(std::memory_order_relaxed);
    out->late_rejected = g_late_rejected.load(std::memory_order_relaxed);
    out->records_written = g_records_written.load(std::memory_order_relaxed);
    out->lines_written = g_lines_written.load(std::memory_order_relaxed);
    out->flush_calls = g_flush_calls.load(std::memory_order_relaxed);
    out->write_failures = g_write_failures.load(std::memory_order_relaxed);
    out->max_queue_depth = g_max_queue_depth.load(std::memory_order_relaxed);
    out->input_queued = g_input_queued.load(std::memory_order_relaxed);
    out->input_written = g_input_written.load(std::memory_order_relaxed);
    out->input_dropped = g_input_dropped.load(std::memory_order_relaxed);
    out->input_cap_dropped = g_input_cap_dropped.load(std::memory_order_relaxed);
    out->input_detail_frames = g_input_detail_total.load(std::memory_order_relaxed);
    out->input_captures = g_flight.captures;
    out->input_suppressed = g_flight.suppressed;
    out->input_end_captures = g_flight.end_captures;
    out->input_control_dropped = g_control_dropped.load(std::memory_order_relaxed);
    out->queue_limit_lines = g_queue_limit_lines;
    out->queue_limit_bytes = g_queue_limit_bytes;
    std::lock_guard lock(g_queue_mutex);
    out->queue_depth = g_queue.size();
}

extern "C" void sanctuary_net_diag_shutdown(void) {
    std::lock_guard start_lock(g_start_mutex);
    if (!g_started.load(std::memory_order_acquire)) {
        return;
    }
    // Close the approximate battle block while records are still accepted, so the final
    // session_end accounting includes it. Keep g_battle_active set until the writer has
    // drained: pending input frames were produced during that battle, and the final drain
    // must still run the serial-stall check (otherwise a stalled battle loses its end flush).
    if (g_battle_active.load(std::memory_order_relaxed)) {
        sanctuary_net_diag_event(
            "battle", "end",
            "\"reason\":\"session_end\",\"basis\":\"match_peer\",\"approx\":true");
    }
    g_enabled.store(false, std::memory_order_release);
    {
        // Close admission under the queue lock. Any producer that already passed the cheap
        // enabled test and reaches EnqueueRecordLocked after this point is rejected and
        // counted as late_rejected, so no accepted record is silently lost after the final
        // drain and every rejected one is reflected in session_end.
        std::lock_guard queue_lock(g_queue_mutex);
        g_accepting.store(false, std::memory_order_release);
    }
    g_stop.store(true, std::memory_order_release);
    g_queue_cv.notify_all();
    if (g_thread.joinable()) {
        g_thread.join();
    }
    // The writer drained every accepted frame with the battle still visible; now close it.
    g_battle_active.store(false, std::memory_order_relaxed);
    g_battle_frame.store(-1, std::memory_order_relaxed);
    if (g_file) {
        // The writer has joined, so these counters are final. records_written excludes the
        // session and session_end; lines_written includes session and excludes session_end.
        // session_end itself is not included in either count (final_record_included=false).
        const u64 records = g_records_written.load(std::memory_order_relaxed);
        const u64 lines = g_lines_written.load(std::memory_order_relaxed);
        const u64 dropped = g_lines_dropped.load(std::memory_order_relaxed);
        const u64 overflow = g_overflow_dropped.load(std::memory_order_relaxed);
        const u64 late = g_late_rejected.load(std::memory_order_relaxed);
        const u64 capped = g_cap_dropped.load(std::memory_order_relaxed);
        const u64 high = g_max_queue_depth.load(std::memory_order_relaxed);
        const u64 flushes = g_flush_calls.load(std::memory_order_relaxed);
        const u64 input_queued = g_input_queued.load(std::memory_order_relaxed);
        const u64 input_written = g_input_written.load(std::memory_order_relaxed);
        const u64 input_dropped = g_input_dropped.load(std::memory_order_relaxed);
        const u64 input_cap_dropped = g_input_cap_dropped.load(std::memory_order_relaxed);
        const u64 input_detail = g_input_detail_total.load(std::memory_order_relaxed);
        std::string line = RecordHead("session_end");
        line += ",\"records_written\":" + std::to_string(records) +
                ",\"lines_written\":" + std::to_string(lines) +
                ",\"lines_dropped\":" + std::to_string(dropped) +
                ",\"queue_overflow_dropped\":" + std::to_string(overflow) +
                ",\"late_rejected\":" + std::to_string(late) +
                ",\"cap_dropped\":" + std::to_string(capped) +
                ",\"input_queued\":" + std::to_string(input_queued) +
                ",\"input_written\":" + std::to_string(input_written) +
                ",\"input_dropped\":" + std::to_string(input_dropped) +
                ",\"input_cap_dropped\":" + std::to_string(input_cap_dropped) +
                ",\"input_detail_frames\":" + std::to_string(input_detail) +
                ",\"input_captures\":" + std::to_string(g_flight.captures) +
                ",\"input_triggers_suppressed\":" + std::to_string(g_flight.suppressed) +
                ",\"input_end_captures\":" + std::to_string(g_flight.end_captures) +
                ",\"input_baseline_snippets\":" + std::to_string(g_flight.baseline_snippets) +
                ",\"control_dropped\":" +
                std::to_string(g_control_dropped.load(std::memory_order_relaxed)) +
                ",\"queue_high_water\":" + std::to_string(high) +
                ",\"queue_limit_lines\":" + std::to_string(g_queue_limit_lines) +
                ",\"queue_limit_bytes\":" + std::to_string(g_queue_limit_bytes) +
                ",\"flush_calls\":" + std::to_string(flushes) +
                ",\"write_failures\":" + std::to_string(g_write_failures.load(std::memory_order_relaxed)) +
                ",\"frames_total\":" + std::to_string(g_frames_total) +
                ",\"final_record_included\":false" +
                ",\"counts\":\"records_written excludes session/session_end; "
                "lines_written includes session and excludes session_end\"}\n";
        // The accounting line is small and must appear even after the session cap.
        WriteDirect(line, true);
        FlushDirect();
        std::fclose(g_file);
        g_file = nullptr;
    }
    g_finalized.store(true, std::memory_order_release);
}
