// SPDX-License-Identifier: GPL-2.0-or-later
// Focused checks for the opt-in diagnostics writer. Used by build.sh --test and the
// Phase 0/1 evidence run in .agent-work/online; not part of the shipped game paths.
#include "runtime_desync_check.h"
#include "runtime_rollback_diag.h"
#include "p2p_split_log.h"
#include "sanctuary_net_diag.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/mman.h>
#include <unistd.h>
#else
#include <windows.h>
#endif

#ifdef _WIN32
// The product links runtime_net_online.c; this standalone fixture does not, and the smart-delay
// reference is non-weak on Windows (PE weak symbols are unreliable). The class is inactive here.
extern "C" int runtime_net_online_suggested_frames(void) { return 0; }
#endif

extern "C" int runtime_rollback_diag_install(unsigned char* image, size_t size,
                                              const char* serial);
extern "C" int runtime_rollback_diag_install_site(unsigned char* image, size_t size,
                                                   unsigned char* stub, size_t stub_size);
extern "C" void runtime_rollback_diag_shutdown(void);
#ifdef RD_TESTING
extern "C" {
uint64_t sanctuary_net_diag_input_backlog_for_test(void);
void runtime_rollback_diag_test_sha256(const void* data, size_t size, uint8_t out[32]);
void runtime_rollback_diag_test_add_title(
    const char* serial, const char* label, uint64_t image_size,
    const uint8_t execute_hash[32], const uint8_t update_hash[32],
    const uint8_t slot_hash[32], const uint8_t execute_body_hash[32],
    const uint8_t update_body_hash[32], const uint8_t tick_ref_hash[32]);
void runtime_rollback_diag_test_set_mapped(int (*fn)(uintptr_t, uint64_t));
int64_t runtime_rollback_diag_test_state_hash(const void* flow, size_t flow_size,
                                              const void* app, size_t app_size);
void runtime_rollback_diag_test_set_state_every(uint32_t every);
uint32_t runtime_rollback_diag_test_read_chunk(void);
void runtime_rollback_diag_test_set_reader(int64_t (*fn)(uintptr_t, void*, uint64_t));
#ifndef _WIN32
void runtime_rollback_diag_test_set_page_protection(int (*fn)(uintptr_t));
int runtime_rollback_diag_test_writable(uintptr_t address, uint64_t size);
#endif
}
#endif

namespace {

void SetEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

int Fail(const char* message) {
    std::fprintf(stderr, "net-diag-test: %s\n", message);
    return 1;
}

void DumpStats(const SanctuaryNetDiagStats& stats) {
    std::printf(
        "stats enabled=%d alias_hashes=%llu queued=%llu dropped=%llu overflow=%llu "
        "late=%llu records=%llu written=%llu flushes=%llu write_failures=%llu "
        "max_queue=%llu queue=%llu limits=%llu/%llu input=%llu/%llu/%llu\n",
        stats.enabled, (unsigned long long)stats.alias_hashes,
        (unsigned long long)stats.lines_queued, (unsigned long long)stats.lines_dropped,
        (unsigned long long)stats.overflow_dropped, (unsigned long long)stats.late_rejected,
        (unsigned long long)stats.records_written,
        (unsigned long long)stats.lines_written, (unsigned long long)stats.flush_calls,
        (unsigned long long)stats.write_failures,
        (unsigned long long)stats.max_queue_depth, (unsigned long long)stats.queue_depth,
        (unsigned long long)stats.queue_limit_lines,
        (unsigned long long)stats.queue_limit_bytes,
        (unsigned long long)stats.input_queued,
        (unsigned long long)stats.input_written,
        (unsigned long long)stats.input_dropped);
}

void EstablishPeer(uint32_t addr = 0x0100007f, uint16_t port = 0x8f89) {
    sanctuary_net_diag_peer_event("signaling", "p2p_established", addr, port,
                                  "\"state\":\"active\"");
}

// A net-diag leaf that is a symlink must be refused by name and write nothing (the reduced
// "volume" mode is only for a no-ACL volume; a link could point anywhere). On Windows the same
// mode covers the no-ACL-volume refusal, whose reason token is checked by the docs/review, not
// by this POSIX run.
int RefusedDir() {
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (sanctuary_net_diag_start(dir, "NetDiagRefused", "TEST00000", "online")) {
        return Fail("diagnostics started into a refused net-diag leaf");
    }
    if (sanctuary_net_diag_enabled()) {
        return Fail("the writer reports enabled after a refusal");
    }
    if (sanctuary_net_diag_protection()[0]) {
        return Fail("a protection mode was reported after a refusal");
    }
    std::printf("refused-dir-ok\n");
    return 0;
}

// The console refusal line must never print a success token (R3/R2 Med 2026-12-15): the
// mapping turns an unset/"ok"/"owner"/"volume" reason into a refusal token and leaves real
// refusal tokens alone.
int RefusalTokens() {
    struct Case {
        const char* in;
        const char* want;
    };
    const Case cases[] = {
        {nullptr, "refused"},
        {"", "refused"},
        {"ok", "create-failed"},
        {"owner", "create-failed"},
        {"volume", "create-failed"},
        {"not-owner-only", "not-owner-only"},
        {"unsupported-filesystem", "unsupported-filesystem"},
        {"no-persistent-acls", "no-persistent-acls"},
        {"symlink", "symlink"},
        {"open-failed", "open-failed"},
    };
    for (const Case& c : cases) {
        const char* got = sanctuary_net_diag_test_refusal_token(c.in);
        if (!got || std::strcmp(got, c.want) != 0) {
            std::fprintf(stderr, "refusal-token: %s -> %s (want %s)\n",
                         c.in ? c.in : "(null)", got ? got : "(null)", c.want);
            return Fail("the refusal-token mapping is wrong");
        }
    }
    std::printf("refusal-token-ok\n");
    return 0;
}

int OffCheck() {
    // The process must not have started a session. These calls must do no alias, format,
    // queue or write work.
    (void)sanctuary_net_diag_alias("ctx", 1);
    sanctuary_net_diag_event("timeline", "signin", "\"ok\":true");
    sanctuary_net_diag_peer_event("signaling", "p2p_established", 0x0100007f, 0x8f89,
                                  "\"state\":\"active\"");
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000,
                                   1000);
    sanctuary_net_diag_frame(16.0);
    sanctuary_net_diag_note_module("net", "/nonexistent/libexmbonet.so");

    SanctuaryNetDiagStats stats{};
    sanctuary_net_diag_stats(&stats);
    DumpStats(stats);
    if (stats.enabled != 0 || stats.alias_hashes != 0 || stats.lines_queued != 0 ||
        stats.lines_dropped != 0 || stats.overflow_dropped != 0 || stats.late_rejected != 0 ||
        stats.records_written != 0 || stats.lines_written != 0 || stats.flush_calls != 0 ||
        stats.write_failures != 0 || stats.max_queue_depth != 0 || stats.queue_depth != 0) {
        return Fail("off path did diagnostics work");
    }
    std::printf("off-check-ok\n");
    return 0;
}

int Saturate() {
    // A tiny byte bound makes every enqueue overflow. The producer must drop and count,
    // never block or write, and the file must still end with valid JSONL.
    SetEnv("EXMBO_NET_DIAG_QUEUE_LINES", "1");
    SetEnv("EXMBO_NET_DIAG_QUEUE_BYTES", "1");
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagSaturation", "CUSA00000", "offline")) {
        return Fail("diagnostics did not start");
    }
    for (int i = 0; i < 5000; ++i) {
        sanctuary_net_diag_event("timeline", "saturate", "\"ok\":true");
    }
    SanctuaryNetDiagStats stats{};
    sanctuary_net_diag_stats(&stats);
    DumpStats(stats);
    const bool dropped = stats.lines_dropped > 0;
    sanctuary_net_diag_shutdown();
    if (!dropped) {
        return Fail("bounded queue did not report a drop");
    }
    std::printf("saturation-ok\n");
    return 0;
}

int CapProbe() {
    // The reviewer's 62 MB probe: 30 x 2 MB records must stop at the 20 MB session cap, leave
    // one "capped" record, and still write session_end. The queue is widened so the probe
    // measures the file cap, not queue overflow.
    SetEnv("EXMBO_NET_DIAG_QUEUE_LINES", "4096");
    SetEnv("EXMBO_NET_DIAG_QUEUE_BYTES", "67108864");
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagCap", "CUSA00000", "offline")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    std::string payload = "\"blob\":\"";
    payload.append(2 * 1024 * 1024, 'x');
    payload += "\"";
    for (int i = 0; i < 30; ++i) {
        sanctuary_net_diag_event("probe", "big", payload.c_str());
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    sanctuary_net_diag_shutdown();

    constexpr std::uintmax_t kCap = 20ull * 1024ull * 1024ull;
    std::uintmax_t max_size = 0;
    bool capped = false;
    bool ended = false;
    std::filesystem::path diag = std::filesystem::path(dir) / "net-diag";
    for (const auto& entry : std::filesystem::directory_iterator(diag)) {
        if (entry.path().extension() != ".jsonl") {
            continue;
        }
        const auto size = entry.file_size();
        if (size <= max_size) {
            continue;
        }
        max_size = size;
        std::ifstream in(entry.path(), std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        capped = text.find("\"type\":\"capped\"") != std::string::npos &&
                 text.find("\"reason\":\"session_byte_cap\"") != std::string::npos;
        ended = text.find("\"type\":\"session_end\"") != std::string::npos;
    }
    std::printf("cap-ok session_file_bytes=%ju limit=%ju capped=%d ended=%d\n",
                (std::uintmax_t)max_size, kCap, capped ? 1 : 0, ended ? 1 : 0);
    if (max_size > kCap + 1024 * 1024) {
        return Fail("a single session exceeded the 20 MB cap");
    }
    if (!capped) {
        return Fail("the capped record is missing");
    }
    if (!ended) {
        return Fail("session_end is missing after the cap");
    }
    return 0;
}

int RunSession(const char* argv0) {
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagSelfTest", "CUSA00000", "offline")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    sanctuary_net_diag_event("timeline", "signin", "\"ok\":true");
    // The writer must hash this path and record only its basename + hash.
    sanctuary_net_diag_note_module("net", argv0 && *argv0 ? argv0 : "net-diag-test");
    const std::string context = sanctuary_net_diag_alias("ctx", 1);
    sanctuary_net_diag_event("matching", "context_started",
                             ("\"context\":\"" + context + "\",\"ok\":true").c_str());
    sanctuary_net_diag_peer_event("signaling", "p2p_established", 0x0100007f, 0x8f89,
                                  "\"state\":\"active\"");
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    for (int i = 0; i < 150; ++i) {
        sanctuary_net_diag_frame(16.0 + double(i % 5));
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    SanctuaryNetDiagStats before_shutdown{};
    sanctuary_net_diag_stats(&before_shutdown);
    sanctuary_net_diag_shutdown();
    // Calls after shutdown must be safe no-ops: they may not enqueue, write or change the
    // data/accounting counters. Shutdown itself adds the approximate battle/end (one data
    // record), possibly the pending once-per-second frame window, and the final session_end
    // line/flush; lines_written grows by the data records plus one.
    sanctuary_net_diag_event("timeline", "late_after_shutdown", "\"ok\":true");
    sanctuary_net_diag_note_module("net", argv0 && *argv0 ? argv0 : "net-diag-test");
    SanctuaryNetDiagStats stats{};
    sanctuary_net_diag_stats(&stats);
    DumpStats(stats);
    const uint64_t added_records =
        stats.records_written - before_shutdown.records_written;
    const uint64_t added_lines = stats.lines_written - before_shutdown.lines_written;
    // Shutdown writes battle/end; if the writer's once-per-second frame window was not yet
    // flushed when the snapshot was taken, that record lands during shutdown too. The final
    // session_end adds one line but no data record.
    if ((added_records != 1 && added_records != 2) ||
        stats.lines_dropped != before_shutdown.lines_dropped ||
        stats.overflow_dropped != before_shutdown.overflow_dropped ||
        stats.late_rejected != before_shutdown.late_rejected ||
        stats.write_failures != before_shutdown.write_failures ||
        added_lines != added_records + 1) {
        return Fail("post-shutdown producer changed accounting or wrote a record");
    }
    return 0;
}

#ifdef _WIN32
// The product links runtime_net_online.c; this standalone fixture does not, and the smart-delay
// reference is non-weak on Windows (PE weak symbols are unreliable). The class is inactive here.
extern "C" int runtime_net_online_suggested_frames(void) { return 0; }
#endif

extern "C" int runtime_rollback_diag_install(unsigned char* image, size_t size,
                                              const char* serial);

std::string NewestJsonl(const char* dir) {
    const std::filesystem::path diag = std::filesystem::path(dir) / "net-diag";
    std::filesystem::path newest;
    for (const auto& entry : std::filesystem::directory_iterator(diag)) {
        if (entry.path().extension() != ".jsonl") {
            continue;
        }
        if (newest.empty() || entry.path().filename() > newest.filename()) {
            newest = entry.path();
        }
    }
    if (newest.empty()) {
        return {};
    }
    std::ifstream in(newest, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

int InputRecords() {
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagInput", "CUSA18758", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    // Open a battle so the 5 s startup window writes the frame rows this encoding test checks.
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    SanctuaryNetDiagInputFrame frame{};
    frame.ts_ns = 123456789;
    frame.tick = 9001;
    frame.serial_gen = 120;
    frame.serial_recv = 119;
    frame.serial_con = 118;
    frame.d_frames = 2;
    frame.players = 2;
    frame.impl = 1;
    frame.player = 0;
    frame.pad_us = 1200;
    frame.gen_us = 8;
    frame.send_age_us = 4100;
    frame.recv_age_us = 900;
    frame.consume_us = 3;
    frame.recv_delta = 1;
    frame.slot_mask = 3;
    frame.state_hash = 0x10203040;
    sanctuary_net_diag_input_frame(&frame);

    // The battle-start window keeps full detail on, so both frames are written.
    frame.ts_ns = 123456790;
    frame.tick = 9002;
    frame.serial_gen = 121;
    frame.serial_con = 119;
    frame.d_frames = 3;
    sanctuary_net_diag_input_frame(&frame);

    SanctuaryNetDiagInputHookEvent unavailable{};
    unavailable.ts_ns = 42;
    unavailable.entry = 0x381b40;
    unavailable.vtable = 0x122de18;
    unavailable.expected = 0x381b40;
    unavailable.actual = 0x381b41;
    unavailable.hook = SANCTUARY_NET_DIAG_HOOK_UPDATE;
    unavailable.reason = SANCTUARY_NET_DIAG_REASON_VTABLE;
    unavailable.ok = 0;
    sanctuary_net_diag_input_hook(&unavailable);

    SanctuaryNetDiagInputHookEvent installed{};
    installed.ts_ns = 43;
    installed.hook = SANCTUARY_NET_DIAG_HOOK_INSTALL;
    installed.ok = 1;
    installed.hooks = 4;
    sanctuary_net_diag_input_hook(&installed);

    sanctuary_net_diag_input_net_send(64);
    sanctuary_net_diag_input_net_recv(80);
    uint64_t send_ns = 0, recv_ns = 0, tx = 0, rx = 0;
    if (!sanctuary_net_diag_input_ages(&send_ns, &recv_ns, &tx, &rx) || send_ns == 0 ||
        recv_ns == 0 || tx != 1 || rx != 1) {
        return Fail("game-vport input ages did not record one send and one receive");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    sanctuary_net_diag_shutdown();

    const std::string text = NewestJsonl(dir);
    const char* required[] = {
        "\"cat\":\"input\",\"name\":\"frame\"",
        "\"a\":[0,1,2,9001,120,119,118,2,1200,8,4100,900,3,1,0,0,3,270544960]",
        "\"dt\":1",
        "\"hook_unavailable\"",
        "\"reason\":\"vtable\"",
        "\"expected\":\"0x381b40\"",
        "\"actual\":\"0x381b41\"",
        "\"name\":\"hook\",\"hook\":\"install\"",
    };
    for (const char* needle : required) {
        if (text.find(needle) == std::string::npos) {
            std::fprintf(stderr, "input-records: missing %s\n", needle);
            return Fail("input record encoding is incomplete");
        }
    }
    if (text.find("button") != std::string::npos ||
        text.find("payload") != std::string::npos ||
        text.find("0x7f") != std::string::npos) {
        return Fail("input record leaked payload-like data");
    }
    std::printf("input-records-ok\n");
    return 0;
}

int RollbackRefuse() {
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagRollback", "CUSA18758", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    constexpr size_t kFakeSize = 0x271c5bc;
    unsigned char* fake = static_cast<unsigned char*>(std::calloc(kFakeSize, 1));
    if (!fake) {
        return Fail("cannot allocate the fake image");
    }
    const int installed = runtime_rollback_diag_install(fake, kFakeSize, "CUSA18758");
    std::free(fake);
    if (installed != 0) {
        return Fail("signature refusal installed a hook");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    sanctuary_net_diag_shutdown();
    const std::string text = NewestJsonl(dir);
    if (text.find("\"hook_unavailable\"") == std::string::npos ||
        text.find("\"hook\":\"execute\"") == std::string::npos ||
        text.find("\"reason\":\"bytes\"") == std::string::npos) {
        return Fail("signature refusal did not write one hook_unavailable record");
    }
    std::printf("rollback-refuse-ok\n");
    return 0;
}

#ifdef RD_TESTING
namespace {

constexpr size_t kFakeImageSize = 0x271c5bc;
// The real out/boot-linked.bin header size on the desktop: the eboot extent plus the three
// linked modules. Keep the tail synthetic; the test adds no game bytes.
constexpr size_t kLinkedLayoutSize = 0x2aa5150;
constexpr size_t kExecOff = 0x381ed0;
constexpr size_t kUpdOff = 0x381b40;
constexpr size_t kSlotAOff = 0x381a20;
constexpr size_t kSlotBOff = 0x381e30;
constexpr size_t kExecLen = 0x150;
constexpr size_t kUpdLen = 0x200;
constexpr size_t kTickRefOff = 0x19e1c1;
constexpr size_t kTickRefLen = 0x20;
constexpr size_t kVtExec = 0x122df88;
constexpr size_t kVtUpd = 0x122de18;
constexpr size_t kVtA = 0x122dd60;
constexpr size_t kVtB = 0x122df38;

struct FakeImage {
    unsigned char* data = nullptr;
    size_t mapped = 0;
};

uint64_t LoadQ(const unsigned char* p) {
    uint64_t value = 0;
    std::memcpy(&value, p, sizeof(value));
    return value;
}

void StoreQ(unsigned char* p, uint64_t value) {
    std::memcpy(p, &value, sizeof(value));
}

void FillPattern(unsigned char* p, size_t offset, size_t length, unsigned seed) {
    for (size_t i = 0; i < length; ++i) {
        p[offset + i] = static_cast<unsigned char>((i * seed + 0x31u) & 0xffu);
    }
}

#ifndef _WIN32
int PageProtection(const void* address) {
    std::ifstream maps("/proc/self/maps");
    std::string line;
    const uintptr_t target = uintptr_t(address);
    while (std::getline(maps, line)) {
        uintptr_t lo = 0, hi = 0;
        char perms[5] = {0};
        if (std::sscanf(line.c_str(), "%lx-%lx %4s", &lo, &hi, perms) != 3) {
            continue;
        }
        if (target < lo || target >= hi) {
            continue;
        }
        int prot = 0;
        if (perms[0] == 'r') prot |= PROT_READ;
        if (perms[1] == 'w') prot |= PROT_WRITE;
        if (perms[2] == 'x') prot |= PROT_EXEC;
        return prot;
    }
    return -1;
}
#endif

size_t FakePageSize() {
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return info.dwPageSize ? size_t(info.dwPageSize) : 4096;
#else
    const long page = sysconf(_SC_PAGESIZE);
    return page > 0 ? size_t(page) : 4096;
#endif
}

FakeImage MakeFakeImageSized(size_t image_size) {
    FakeImage image;
    const size_t page = FakePageSize();
    const size_t image_pages = (image_size + page - 1) & ~(page - 1);
#ifdef _WIN32
    image.mapped = image_pages + page;   // trailing page: direct-call stub
    image.data = static_cast<unsigned char*>(
        VirtualAlloc(nullptr, image.mapped, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
#else
    image.mapped = image_pages + page;   // trailing page: direct-call stub
    // Executable so the hook's call-through to the synthetic original slot works.
    image.data = static_cast<unsigned char*>(mmap(nullptr, image.mapped,
                                                  PROT_READ | PROT_WRITE | PROT_EXEC,
                                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (image.data == MAP_FAILED) {
        image.data = nullptr;
        image.mapped = 0;
    }
#endif
    if (!image.data) {
        return image;
    }
    std::memset(image.data, 0, image.mapped);
    FillPattern(image.data, kExecOff, kExecLen, 7);
    FillPattern(image.data, kUpdOff, kUpdLen, 11);
    FillPattern(image.data, kTickRefOff, kTickRefLen, 5);
    std::memset(image.data + kSlotAOff, 0x90, 32);
    std::memset(image.data + kSlotBOff, 0x90, 32);
    image.data[kSlotAOff] = 0xc3; // ret: the hook may call the original
    image.data[kSlotBOff] = 0xc3;
    StoreQ(image.data + kVtExec, uint64_t(uintptr_t(image.data + kExecOff)));
    StoreQ(image.data + kVtUpd, uint64_t(uintptr_t(image.data + kUpdOff)));
    StoreQ(image.data + kVtA, uint64_t(uintptr_t(image.data + kSlotAOff)));
    StoreQ(image.data + kVtB, uint64_t(uintptr_t(image.data + kSlotBOff)));
    return image;
}

FakeImage MakeFakeImage() { return MakeFakeImageSized(kFakeImageSize); }

/* The executable page after the image, the same reservation probe.c makes. */
unsigned char* FakeStub(const FakeImage& image, size_t image_size) {
    const size_t page = FakePageSize();
    return image.data ? image.data + ((image_size + page - 1) & ~(page - 1)) : nullptr;
}

/* Execute/Update ret/inc stubs plus the real receive adapter's direct call at 0x3804af. */
FakeImage MakeFakeImageForSite() {
    FakeImage image = MakeFakeImage();
    if (!image.data) {
        return image;
    }
    std::memset(image.data + kExecOff, 0x90, 0x20);
    image.data[kExecOff] = 0xc3;
    const unsigned char update_stub[] = {0x48, 0x8b, 0x47, 0x10, 0x83, 0x80,
                                         0x24, 0x40, 0x00, 0x00, 0x01, 0xc3};
    std::memcpy(image.data + kUpdOff, update_stub, sizeof(update_stub));
    constexpr size_t kSite = 0x3804af;
    image.data[kSite] = 0xe8;
    const int32_t rel = int32_t(int64_t(kUpdOff) - int64_t(kSite + 5));
    std::memcpy(image.data + kSite + 1, &rel, sizeof(rel));
    return image;
}

#ifdef RD_TESTING
uintptr_t g_test_flow = 0, g_test_app = 0;
int TestStateMapped(uintptr_t address, uint64_t size) {
    return (address >= g_test_flow && address + size <= g_test_flow + 0x13400) ||
           (address >= g_test_app && address + size <= g_test_app + 0x40000);
}
size_t g_test_read_max = 0;
int64_t TestReadRecord(uintptr_t address, void* dst, uint64_t size) {
    if (size > g_test_read_max) g_test_read_max = size;
    std::memcpy(dst, reinterpret_cast<const void*>(address), size);
    return int64_t(size);
}
int64_t TestReadFail(uintptr_t, void*, uint64_t) { return -1; }
#ifndef _WIN32
int TestNoPageProtection(uintptr_t) { return -1; }
#endif
#endif

void FreeFakeImage(FakeImage& image) {
    if (!image.data) {
        return;
    }
#ifdef _WIN32
    VirtualFree(image.data, 0, MEM_RELEASE);
#else
    munmap(image.data, image.mapped);
#endif
    image.data = nullptr;
    image.mapped = 0;
}

void RegisterFakeTitle(unsigned char* image) {
    uint8_t execute[32], update[32], slot[32], execute_body[32], update_body[32], tick_ref[32];
    runtime_rollback_diag_test_sha256(image + kExecOff, 64, execute);
    runtime_rollback_diag_test_sha256(image + kUpdOff, 64, update);
    runtime_rollback_diag_test_sha256(image + kSlotAOff, 32, slot);
    runtime_rollback_diag_test_sha256(image + kExecOff, kExecLen, execute_body);
    runtime_rollback_diag_test_sha256(image + kUpdOff, kUpdLen, update_body);
    runtime_rollback_diag_test_sha256(image + kTickRefOff, kTickRefLen, tick_ref);
    runtime_rollback_diag_test_add_title("TEST18683", "TEST 01.15", kFakeImageSize, execute,
                                         update, slot, execute_body, update_body, tick_ref);
}

int StartForRollback(const char* name) {
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, name, "TEST18683", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    return 0;
}

int RollbackTitleRefuse() {
    if (const int rc = StartForRollback("NetDiagTitleRefuse")) {
        return rc;
    }
    FakeImage image = MakeFakeImage();
    if (!image.data) {
        return Fail("cannot allocate the fake image");
    }
    const int installed = runtime_rollback_diag_install(image.data, kFakeImageSize, "UNKNOWN00");
    FreeFakeImage(image);
    if (installed != 0) {
        return Fail("unknown title installed a hook");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    sanctuary_net_diag_shutdown();
    const std::string text = NewestJsonl(std::getenv("EXMBO_USER_DIR"));
    if (text.find("\"hook_unavailable\"") == std::string::npos ||
        text.find("\"hook\":\"title\"") == std::string::npos ||
        text.find("\"reason\":\"title\"") == std::string::npos) {
        return Fail("title refusal did not write one hook_unavailable/title record");
    }
    std::printf("rollback-title-refuse-ok\n");
    return 0;
}

int RollbackVtableRefuse() {
    if (const int rc = StartForRollback("NetDiagVtableRefuse")) {
        return rc;
    }
    FakeImage image = MakeFakeImage();
    if (!image.data) {
        return Fail("cannot allocate the fake image");
    }
    RegisterFakeTitle(image.data);
    StoreQ(image.data + kVtUpd, uint64_t(uintptr_t(image.data + kUpdOff + 1)));
    const int installed = runtime_rollback_diag_install(image.data, kFakeImageSize, "TEST18683");
    FreeFakeImage(image);
    if (installed != 0) {
        return Fail("vtable mismatch installed a hook");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    sanctuary_net_diag_shutdown();
    const std::string text = NewestJsonl(std::getenv("EXMBO_USER_DIR"));
    if (text.find("\"hook_unavailable\"") == std::string::npos ||
        text.find("\"hook\":\"update\"") == std::string::npos ||
        text.find("\"reason\":\"vtable\"") == std::string::npos) {
        return Fail("vtable refusal did not write one hook_unavailable/vtable record");
    }
    std::printf("rollback-vtable-refuse-ok\n");
    return 0;
}

int RollbackPositive() {
    if (const int rc = StartForRollback("NetDiagPositive")) {
        return rc;
    }
    FakeImage image = MakeFakeImage();
    if (!image.data) {
        return Fail("cannot allocate the fake image");
    }
    RegisterFakeTitle(image.data);
    const uint64_t original[4] = {LoadQ(image.data + kVtExec), LoadQ(image.data + kVtUpd),
                                  LoadQ(image.data + kVtA), LoadQ(image.data + kVtB)};
    const int installed = runtime_rollback_diag_install(image.data, kFakeImageSize, "TEST18683");
    int changed = 0;
    const size_t sites[4] = {kVtExec, kVtUpd, kVtA, kVtB};
    for (int i = 0; i < 4; ++i) {
        if (LoadQ(image.data + sites[i]) != original[i]) {
            ++changed;
        }
    }
    int restored = 0;
    int page_restored = 1;
    if (installed) {
#ifndef _WIN32
        // Force the vtable page to r-- before shutdown: the restore path must temporarily add
        // write, put the qwords back, and leave the page r-- again.
        const size_t page = size_t(sysconf(_SC_PAGESIZE));
        void* vt_page = reinterpret_cast<void*>(uintptr_t(image.data + kVtA) &
                                                ~uintptr_t(page - 1));
        const bool r_only_set = mprotect(vt_page, page, PROT_READ) == 0;
        page_restored = r_only_set ? 0 : 1;
#else
        const bool r_only_set = true;
        void* vt_page = nullptr;
#endif
        using SlotFn = void* (*)(void*, uint32_t);
        SlotFn slot = reinterpret_cast<SlotFn>(LoadQ(image.data + kVtA));
        (void)slot(nullptr, 0); // self == NULL: no record, but the call-through must not crash
        runtime_rollback_diag_shutdown();
        sanctuary_net_diag_shutdown();
        for (int i = 0; i < 4; ++i) {
            if (LoadQ(image.data + sites[i]) == original[i]) {
                ++restored;
            }
        }
#ifndef _WIN32
        if (r_only_set) {
            page_restored = PageProtection(vt_page) == PROT_READ;
        }
#endif
    }
    FreeFakeImage(image);
    std::printf("rollback-positive installed=%d changed=%d restored=%d r_only=%d\n", installed,
                changed, restored, page_restored);
    if (installed != 1 || changed != 4 || restored != 4) {
        return Fail("positive install/restore failed");
    }
    if (!page_restored) {
        return Fail("the vtable page protection was not restored to r--");
    }
    std::printf("rollback-positive-ok\n");
    return 0;
}

int BootLinkedLayout() {
    if (const int rc = StartForRollback("NetDiagBootLinked")) {
        return rc;
    }
    FakeImage image = MakeFakeImageSized(kLinkedLayoutSize);
    if (!image.data) {
        return Fail("cannot allocate the linked-layout image");
    }
    RegisterFakeTitle(image.data);
    // The prepared eboot extent itself is still the minimum: a short image must refuse before
    // any byte check, exactly like a truncated or unrelated layout.
    if (runtime_rollback_diag_install(image.data, kFakeImageSize - 1, "TEST18683") != 0) {
        FreeFakeImage(image);
        return Fail("a short linked extent installed hooks");
    }
    const uint64_t original[4] = {LoadQ(image.data + kVtExec), LoadQ(image.data + kVtUpd),
                                  LoadQ(image.data + kVtA), LoadQ(image.data + kVtB)};
    const int installed = runtime_rollback_diag_install(image.data, kLinkedLayoutSize,
                                                        "TEST18683");
    int changed = 0;
    const size_t sites[4] = {kVtExec, kVtUpd, kVtA, kVtB};
    for (int i = 0; i < 4; ++i) {
        if (LoadQ(image.data + sites[i]) != original[i]) {
            ++changed;
        }
    }
    int restored = 0;
    if (installed) {
        runtime_rollback_diag_shutdown();
        for (int i = 0; i < 4; ++i) {
            if (LoadQ(image.data + sites[i]) == original[i]) {
                ++restored;
            }
        }
    }
    sanctuary_net_diag_shutdown();
    FreeFakeImage(image);
    std::printf("boot-linked-layout short=0 installed=%d changed=%d restored=%d\n", installed,
                changed, restored);
    if (installed != 1 || changed != 4 || restored != 4) {
        return Fail("the linked container extent did not install/restore");
    }
    std::printf("boot-linked-layout-ok\n");
    return 0;
}

int RollbackTwoPlayers() {
    if (const int rc = StartForRollback("NetDiagTwoPlayers")) {
        return rc;
    }
    FakeImage image = MakeFakeImage();
    if (!image.data) {
        return Fail("cannot allocate the fake image");
    }
    RegisterFakeTitle(image.data);
    if (runtime_rollback_diag_install(image.data, kFakeImageSize, "TEST18683") != 1) {
        FreeFakeImage(image);
        return Fail("the synthetic title did not install");
    }
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    using SlotFn = void* (*)(void*, uint32_t);
    SlotFn slot_a = reinterpret_cast<SlotFn>(LoadQ(image.data + kVtA));
    SlotFn slot_b = reinterpret_cast<SlotFn>(LoadQ(image.data + kVtB));

    std::vector<unsigned char> self(0x100, 0xa5);
    std::vector<unsigned char> input(0x4100, 0xa5);
    std::vector<unsigned char> cursor(8, 0xa5);
    cursor[0] = 118;
    StoreQ(self.data() + 0x08, uint64_t(uintptr_t(input.data())));
    StoreQ(input.data() + 0x08, uint64_t(uintptr_t(cursor.data())));
    // A distinctive 8-byte input block that must never reach the JSONL.
    StoreQ(input.data() + 0x100, 0xdeadbeefcafef00dull);
    StoreQ(input.data() + 0x4028, uint64_t(uintptr_t(input.data() + 0x100)));
    StoreQ(input.data() + 0x4030, uint64_t(uintptr_t(input.data() + 0x108))); // two players
    (void)slot_a(self.data(), 0);
    (void)slot_b(self.data(), 1);

    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sanctuary_net_diag_shutdown();
    FreeFakeImage(image);
    const std::string text = NewestJsonl(std::getenv("EXMBO_USER_DIR"));
    const bool aggregate = text.find("\"name\":\"aggregate\"") != std::string::npos;
    const bool player0 = aggregate && text.find("\"p\":[[0,") != std::string::npos;
    const bool player1 = aggregate && text.find(",[1,") != std::string::npos;
    if (!player0 || !player1) {
        return Fail("two local players with the same serial did not reach the aggregate");
    }
    if (text.find("deadbeef") != std::string::npos ||
        text.find("cafef00d") != std::string::npos ||
        text.find("a5a5a5a5") != std::string::npos) {
        return Fail("the sentinel input block leaked into the JSONL");
    }
    std::printf("rollback-2p-ok\n");
    return 0;
}

int HookMenuGate() {
    if (const int rc = StartForRollback("NetDiagMenuGate")) {
        return rc;
    }
    FakeImage image = MakeFakeImage();
    if (!image.data) {
        return Fail("cannot allocate the fake image");
    }
    RegisterFakeTitle(image.data);
    if (runtime_rollback_diag_install(image.data, kFakeImageSize, "TEST18683") != 1) {
        FreeFakeImage(image);
        return Fail("the synthetic title did not install");
    }
    // No peer sample: this is a menu, so the battle flag is off. The slot is still called,
    // but the record gate must drop it. hook_calls proves the hook itself ran.
    using SlotFn = void* (*)(void*, uint32_t);
    auto slot = reinterpret_cast<SlotFn>(LoadQ(image.data + kVtA));
    std::vector<unsigned char> self(0x100, 0xa5);
    std::vector<unsigned char> input(0x4100, 0xa5);
    std::vector<unsigned char> cursor(8, 0);
    cursor[0] = 7;
    StoreQ(self.data() + 0x08, uintptr_t(input.data()));
    StoreQ(input.data() + 0x08, uintptr_t(cursor.data()));
    StoreQ(input.data() + 0x4028, uintptr_t(input.data() + 0x100));
    StoreQ(input.data() + 0x4030, uintptr_t(input.data() + 0x104));
    for (int i = 0; i < 20; ++i) {
        (void)slot(self.data(), 0);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sanctuary_net_diag_shutdown();
    FreeFakeImage(image);
    const std::string text = NewestJsonl(std::getenv("EXMBO_USER_DIR"));
    if (text.find("\"name\":\"frame\"") != std::string::npos ||
        text.find("\"name\":\"aggregate\"") != std::string::npos) {
        return Fail("a pre-match menu object was recorded");
    }
    const size_t c = text.rfind("\"name\":\"hook_calls\"");
    long long inactive = 0;
    if (c == std::string::npos ||
        std::sscanf(text.c_str() + c, "\"name\":\"hook_calls\",\"execute\":%*d,\"update\":%*d,\"slot_a\":%*d,\"slot_b\":%*d,\"inactive\":%lld",
                    &inactive) != 1 ||
        inactive < 20) {
        return Fail("the pre-match slot calls were not counted as inactive");
    }
    std::printf("hook-menu-gate-ok inactive=%lld\n", inactive);
    return 0;
}

int HookSingleLocal() {
    if (const int rc = StartForRollback("NetDiagSingleLocal")) {
        return rc;
    }
    FakeImage image = MakeFakeImage();
    if (!image.data) {
        return Fail("cannot allocate the fake image");
    }
    RegisterFakeTitle(image.data);
    if (runtime_rollback_diag_install(image.data, kFakeImageSize, "TEST18683") != 1) {
        FreeFakeImage(image);
        return Fail("the synthetic title did not install");
    }
    // High-rate match peer: this is what opens a battle.
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    using SlotFn = void* (*)(void*, uint32_t);
    auto slot = reinterpret_cast<SlotFn>(LoadQ(image.data + kVtA));
    std::vector<unsigned char> self(0x100, 0xa5);
    std::vector<unsigned char> input(0x4100, 0xa5);
    std::vector<unsigned char> cursor(8, 0);
    cursor[0] = 7;
    StoreQ(self.data() + 0x08, uintptr_t(input.data()));
    StoreQ(input.data() + 0x08, uintptr_t(cursor.data()));
    // One local player is normal on each machine. The old players>=2 gate dropped this;
    // a real match must record it.
    StoreQ(input.data() + 0x4028, uintptr_t(input.data() + 0x100));
    StoreQ(input.data() + 0x4030, uintptr_t(input.data() + 0x104));
    for (int i = 0; i < 40; ++i) {
        (void)slot(self.data(), 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sanctuary_net_diag_shutdown();
    FreeFakeImage(image);
    const std::string text = NewestJsonl(std::getenv("EXMBO_USER_DIR"));
    if (text.find("\"name\":\"frame\"") == std::string::npos ||
        text.find("\"name\":\"aggregate\"") == std::string::npos) {
        return Fail("a one-local-player match object was not recorded");
    }
    const size_t c = text.rfind("\"name\":\"hook_calls\"");
    long long below2 = 0;
    if (c == std::string::npos ||
        std::sscanf(text.c_str() + c, "\"name\":\"hook_calls\",\"execute\":%*d,\"update\":%*d,\"slot_a\":%*d,\"slot_b\":%*d,\"inactive\":%*d,\"below2\":%lld",
                    &below2) != 1 ||
        below2 == 0) {
        return Fail("the one-local-player calls were not counted below2");
    }
    std::printf("hook-single-local-ok below2=%lld\n", below2);
    return 0;
}

// A written row must be readable without waiting for the writer's 1 Hz frame tick, the ~4 KiB
// stdio overflow or shutdown: the pre-fix writer cleared its batch before the flush test and
// held rows in the FILE buffer, losing up to a second on a crash. 400 ms is well under the tick,
// so a buffering writer cannot pass this, while the poll keeps a slow container from racing.
int WriterFlushVisible() {
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagFlush", "TEST00000", "offline")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    const auto begin = std::chrono::steady_clock::now();
    sanctuary_net_diag_event("timeline", "signin", "\"ok\":true");
    sanctuary_net_diag_event("timeline", "matching_ready", "\"ok\":true");
    const auto deadline = begin + std::chrono::milliseconds(400);
    std::string text;
    bool seen = false;
    while (std::chrono::steady_clock::now() < deadline) {
        text = NewestJsonl(dir);
        if (text.find("\"name\":\"signin\"") != std::string::npos &&
            text.find("\"name\":\"matching_ready\"") != std::string::npos) {
            seen = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const double visible_ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - begin)
                                  .count();
    sanctuary_net_diag_shutdown();
    if (!seen) {
        return Fail("a written row was not visible before the 1 Hz tick or shutdown");
    }
    std::printf("writer-flush-visible-ok visible_ms=%.1f\n", visible_ms);
    return 0;
}

int BattlePeerRate() {
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagPeerRate", "TEST00000", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    // Keep-alive peer: 1 pkt/s must not open a battle or consume the startup window.
    for (int i = 0; i < 5; ++i) {
        sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 1, 100, 1, 100, 1.0, 0, 1000,
                                       1000);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // Match peer: an established opponent at 60 pps opens it.
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 0, 0, 1.5, 1, 4000, 1000);
    const uint64_t base =
        uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    for (int i = 0; i < 10; ++i) {
        SanctuaryNetDiagInputFrame frame{};
        frame.ts_ns = base + uint64_t(i) * 1000000ull;
        frame.serial_con = 7;
        frame.serial_gen = 8;
        frame.players = 1;
        frame.player = 0;
        frame.d_frames = 1;
        frame.pad_us = 1000;
        frame.gen_us = 10;
        frame.consume_us = 5;
        sanctuary_net_diag_input_frame(&frame);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sanctuary_net_diag_shutdown();
    const std::string text = NewestJsonl(dir);
    size_t starts = 0;
    for (size_t pos = 0; (pos = text.find("\"cat\":\"battle\",\"name\":\"start\"", pos)) !=
                          std::string::npos; ++pos) {
        ++starts;
    }
    if (starts != 1 ||
        text.find("\"basis\":\"match_peer\",\"pps\":60") == std::string::npos) {
        return Fail("the keep-alive peer opened or confused the match battle");
    }
    if (text.find("\"name\":\"baseline\",\"startup\":true") == std::string::npos ||
        text.find("\"name\":\"battle_end\"") == std::string::npos ||
        text.find("\"name\":\"hook_calls\"") == std::string::npos) {
        return Fail("the match battle did not get its startup/end/hook_calls records");
    }
    std::printf("battle-peer-rate-ok starts=1 pps=60\n");
    return 0;
}

int BattleEstablishedPeer() {
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagEstablished", "TEST00000", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    constexpr uint32_t kSelf = 0x0200007f;
    constexpr uint32_t kOpponent = 0x0300007f;
    constexpr uint16_t kPort = 0x8f89;
    auto sample = [](uint32_t addr, uint64_t tx, uint64_t rx) {
        sanctuary_net_diag_peer_sample(addr, kPort, tx, 6000, rx, 5900, 1.5, 1, 4000, 1000);
    };
    // The room creator's 60 pps self-check is not an established peer.
    for (int i = 0; i < 12; ++i) {
        sample(kSelf, 60, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    std::string text = NewestJsonl(dir);
    if (text.find("\"cat\":\"battle\",\"name\":\"start\"") != std::string::npos) {
        return Fail("the self-check alone opened a battle");
    }

    // The established opponent opens exactly one battle.
    EstablishPeer(kOpponent, kPort);
    sample(kOpponent, 60, 0);
    const uint64_t base =
        uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    for (int i = 0; i < 10; ++i) {
        SanctuaryNetDiagInputFrame frame{};
        frame.ts_ns = base + uint64_t(i) * 1000000ull;
        frame.serial_con = 7;
        frame.serial_gen = 8;
        frame.players = 1;
        frame.player = 0;
        frame.d_frames = 1;
        frame.pad_us = 1000;
        frame.gen_us = 10;
        frame.consume_us = 5;
        sanctuary_net_diag_input_frame(&frame);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    text = NewestJsonl(dir);
    if (text.find("\"cat\":\"battle\",\"name\":\"start\"") == std::string::npos) {
        return Fail("the established opponent did not open a battle");
    }

    // The opponent stops. The in-process self-check continues but produces no peer samples,
    // so no high-rate sample refreshes the battle and the 5 s idle close must fire.
    std::this_thread::sleep_for(std::chrono::milliseconds(6000));
    // Teardown removes the established peer: a later high-rate sample must not start a new
    // battle.
    sanctuary_net_diag_peer_event("signaling", "p2p_teardown", kOpponent, kPort,
                                  "\"state\":\"inactive\"");
    sample(kOpponent, 60, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sanctuary_net_diag_shutdown();
    text = NewestJsonl(dir);
    size_t starts = 0;
    for (size_t pos = 0; (pos = text.find("\"cat\":\"battle\",\"name\":\"start\"", pos)) !=
                          std::string::npos; ++pos) {
        ++starts;
    }
    if (starts != 1) {
        return Fail("the self-check or a torn-down peer changed the battle count");
    }
    if (text.find("\"cat\":\"battle\",\"name\":\"end\",\"reason\":\"idle\"") ==
        std::string::npos) {
        return Fail("the battle did not idle-close after the opponent stopped");
    }
    if (text.find("\"name\":\"battle_end\",\"reason\":\"timeout\"") ==
        std::string::npos) {
        return Fail("the input end flush did not use the timeout reason");
    }
    std::printf("battle-established-peer-ok starts=1 timeout=1\n");
    return 0;
}

int BattleObservedEndpoint() {
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagObserved", "TEST00000", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    constexpr uint32_t kPeer = 0x0200007f;
    constexpr uint16_t kSignaledPort = 3658;
    constexpr uint16_t kObservedPort = 11237; // carrier NAT maps the port
    // The signaling handshake names the advertised endpoint; the transport samples use the
    // observed source port. The established count must bridge the two.
    EstablishPeer(kPeer, kSignaledPort);
    sanctuary_net_diag_peer_sample(kPeer, kObservedPort, 60, 6000, 0, 0, 1.5, 1, 4000, 1000);
    const uint64_t base =
        uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    for (int i = 0; i < 10; ++i) {
        SanctuaryNetDiagInputFrame frame{};
        frame.ts_ns = base + uint64_t(i) * 1000000ull;
        frame.serial_con = 7;
        frame.serial_gen = 8;
        frame.players = 1;
        frame.player = 0;
        frame.d_frames = 1;
        frame.pad_us = 1000;
        frame.gen_us = 10;
        frame.consume_us = 5;
        sanctuary_net_diag_input_frame(&frame);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sanctuary_net_diag_shutdown();
    const std::string text = NewestJsonl(dir);
    if (text.find("\"cat\":\"battle\",\"name\":\"start\"") == std::string::npos) {
        return Fail("an observed-port sample did not open a battle");
    }
    std::printf("battle-observed-endpoint-ok signaled=%u observed=%u\n",
                unsigned(kSignaledPort), unsigned(kObservedPort));
    return 0;
}

int HookSerialStall() {
    if (const int rc = StartForRollback("NetDiagHookStall")) {
        return rc;
    }
    FakeImage image = MakeFakeImage();
    if (!image.data) {
        return Fail("cannot allocate the fake image");
    }
    RegisterFakeTitle(image.data);
    if (runtime_rollback_diag_install(image.data, kFakeImageSize, "TEST18683") != 1) {
        FreeFakeImage(image);
        return Fail("the synthetic title did not install");
    }
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    using SlotFn = void* (*)(void*, uint32_t);
    auto slot = reinterpret_cast<SlotFn>(LoadQ(image.data + kVtA));

    std::vector<unsigned char> self(0x100, 0xa5);
    std::vector<unsigned char> input(0x4100, 0xa5);
    std::vector<unsigned char> cursor(8, 0);
    cursor[0] = 7; // constant consumed serial: the serial-stall signal
    StoreQ(self.data() + 0x08, uintptr_t(input.data()));
    StoreQ(input.data() + 0x08, uintptr_t(cursor.data()));
    StoreQ(input.data() + 0x4028, uintptr_t(input.data() + 0x100));
    StoreQ(input.data() + 0x4030, uintptr_t(input.data() + 0x108)); // two players

    // 2 ms apart: distinct hook calls, so the same-frame dedup cannot hide the repeats.
    for (int i = 0; i < 400; ++i) {
        (void)slot(self.data(), 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sanctuary_net_diag_shutdown();
    FreeFakeImage(image);

    const std::string text = NewestJsonl(std::getenv("EXMBO_USER_DIR"));
    if (text.find("\"reason\":\"serial_stall\"") == std::string::npos) {
        return Fail("the hooked constant serial did not produce a serial_stall end");
    }
    size_t frames = 0;
    for (size_t pos = 0; (pos = text.find("\"name\":\"frame\"", pos)) != std::string::npos; ++pos) {
        ++frames;
    }
    if (frames < 240) {
        return Fail("the hooked constant serial did not reach the writer");
    }
    // Aggregate player 0 array: [player, impl, n, ..., serial_stalls at 23, longest at 24].
    const size_t ppos = text.find("\"p\":[[0,");
    long long v[25] = {0};
    if (ppos == std::string::npos ||
        std::sscanf(text.c_str() + ppos,
                    "\"p\":[[%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld]",
                    &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9],
                    &v[10], &v[11], &v[12], &v[13], &v[14], &v[15], &v[16], &v[17], &v[18],
                    &v[19], &v[20], &v[21], &v[22], &v[23], &v[24]) != 25) {
        return Fail("the serial-stall aggregate is missing");
    }
    if (v[23] < 240 || v[24] < 240) {
        return Fail("the serial-stall aggregate did not count the repeats");
    }
    std::printf("hook-serial-stall-ok frames=%zu serial_stalls=%lld longest=%lld\n", frames,
                v[23], v[24]);
    return 0;
}

int HookDedupTick() {
    if (const int rc = StartForRollback("NetDiagHookTick")) {
        return rc;
    }
    FakeImage image = MakeFakeImage();
    if (!image.data) {
        return Fail("cannot allocate the fake image");
    }
    // A non-zero constant engine tick: the dedup key is (player, serial, tick), so repeats
    // of the same serial on the same tick are the same-frame duplicate and are dropped.
    StoreQ(image.data + 0x24a9b08, 777); // RD_TICK
    RegisterFakeTitle(image.data);
    if (runtime_rollback_diag_install(image.data, kFakeImageSize, "TEST18683") != 1) {
        FreeFakeImage(image);
        return Fail("the synthetic title did not install");
    }
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    using SlotFn = void* (*)(void*, uint32_t);
    auto slot = reinterpret_cast<SlotFn>(LoadQ(image.data + kVtA));
    std::vector<unsigned char> self(0x100, 0xa5);
    std::vector<unsigned char> input(0x4100, 0xa5);
    std::vector<unsigned char> cursor(8, 0);
    cursor[0] = 7;
    StoreQ(self.data() + 0x08, uintptr_t(input.data()));
    StoreQ(input.data() + 0x08, uintptr_t(cursor.data()));
    StoreQ(input.data() + 0x4028, uintptr_t(input.data() + 0x100));
    StoreQ(input.data() + 0x4030, uintptr_t(input.data() + 0x108));
    for (int i = 0; i < 200; ++i) {
        (void)slot(self.data(), 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sanctuary_net_diag_shutdown();
    FreeFakeImage(image);
    const std::string text = NewestJsonl(std::getenv("EXMBO_USER_DIR"));
    // The end flush repeats the one ring frame as detail, so read the aggregate sample count
    // rather than counting input/frame rows.
    const size_t agg = text.find("\"name\":\"aggregate\"");
    long long samples = 0;
    if (agg == std::string::npos ||
        std::sscanf(text.c_str() + agg, "\"name\":\"aggregate\",\"w\":%*d,\"n\":%lld",
                    &samples) != 1 ||
        samples != 1) {
        return Fail("a constant non-zero tick did not dedup same-serial calls");
    }
    if (text.find("\"name\":\"stall\"") != std::string::npos ||
        text.find("\"reason\":\"serial_stall\"") != std::string::npos) {
        return Fail("a deduped constant tick produced a serial stall");
    }
    std::printf("hook-dedup-tick-ok frames=1\n");
    return 0;
}

int HookExecuteUpdate() {
    if (const int rc = StartForRollback("NetDiagHookExecUpd")) {
        return rc;
    }
    FakeImage image = MakeFakeImage();
    if (!image.data) {
        return Fail("cannot allocate the fake image");
    }
    // Execute: ret. Update: rax=[rdi+0x10]; add dword [rax+0x4024],1; ret.
    std::memset(image.data + kExecOff, 0x90, 0x20);
    image.data[kExecOff] = 0xc3;
    const unsigned char update_stub[] = {0x48, 0x8b, 0x47, 0x10, 0x83, 0x80,
                                         0x24, 0x40, 0x00, 0x00, 0x01, 0xc3};
    std::memcpy(image.data + kUpdOff, update_stub, sizeof(update_stub));
    RegisterFakeTitle(image.data);
    if (runtime_rollback_diag_install(image.data, kFakeImageSize, "TEST18683") != 1) {
        FreeFakeImage(image);
        return Fail("the synthetic title did not install");
    }
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);

    std::vector<unsigned char> self(0x4100, 0);
    std::vector<unsigned char> self_a(0x4100, 0);
    std::vector<unsigned char> self_b(0x4100, 0);
    std::vector<unsigned char> input(0x4100, 0);
    std::vector<unsigned char> slot_input(0x4100, 0);
    std::vector<unsigned char> cursor(8, 0);
    const uint32_t generated_serial = 123;
    const uint32_t received_serial = 40;
    std::memcpy(input.data(), &generated_serial, sizeof(generated_serial));
    std::memcpy(input.data() + 0x4024, &received_serial, sizeof(received_serial));
    cursor[0] = 100;
    const uintptr_t players = uintptr_t(input.data() + 0x100);
    StoreQ(input.data() + 0x4028, players);
    StoreQ(input.data() + 0x4030, players + 8);
    StoreQ(slot_input.data() + 0x4028, players);
    StoreQ(slot_input.data() + 0x4030, players + 8);
    StoreQ(self.data() + 0x08, uintptr_t(slot_input.data()));
    StoreQ(slot_input.data() + 0x08, uintptr_t(cursor.data()));
    StoreQ(self.data() + 0x10, uintptr_t(input.data()));
    StoreQ(self.data() + 0x4028, players);
    StoreQ(self.data() + 0x4030, players + 8);

    using ExecFn = void (*)(void*);
    using UpdFn = void (*)(void*, void*, void*);
    using SlotFn = void* (*)(void*, uint32_t);
    auto exec = reinterpret_cast<ExecFn>(LoadQ(image.data + kVtExec));
    auto upd = reinterpret_cast<UpdFn>(LoadQ(image.data + kVtUpd));
    auto slot = reinterpret_cast<SlotFn>(LoadQ(image.data + kVtA));
    exec(self.data());
    upd(self.data(), nullptr, nullptr);
    (void)slot(self.data(), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sanctuary_net_diag_shutdown();
    FreeFakeImage(image);

    const std::string text = NewestJsonl(std::getenv("EXMBO_USER_DIR"));
    const size_t name = text.find("\"name\":\"frame\"");
    const size_t arr = name == std::string::npos ? std::string::npos : text.find("\"a\":[", name);
    long long v[18] = {0};
    if (arr == std::string::npos ||
        std::sscanf(text.c_str() + arr,
                    "\"a\":[%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld]",
                    &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9],
                    &v[10], &v[11], &v[12], &v[13], &v[14], &v[15], &v[16], &v[17]) != 18) {
        return Fail("the Execute/Update hooks produced no parseable frame");
    }
    if (v[4] != 123 || v[5] != 41 || v[6] != 100 || v[7] != 2 || v[13] != 1) {
        return Fail("Execute/Update hook values did not reach the frame");
    }
    if (v[2] != 23 || v[9] < 0) {
        return Fail("Execute/Update D or generate cost is wrong");
    }
    std::printf("hook-execute-update-ok gen=%lld recv_delta=%lld d=%lld gen_us=%lld\n",
                v[4], v[13], v[2], v[9]);
    return 0;
}

/* FINDINGS #7 root cause: the receive adapter calls Update directly at 0x3804af, so the
 * 0x122de18 vtable hook never runs (s18-s27 hook_calls: update=0).  Without the receive leg
 * the row must say "unknown", not 1/1 (partial/stall): status -1, recv_stall -1, serial_recv
 * and consume_us -1.  The per-slot mask still works from the consume hook. */
int HookUnknownRecv() {
    if (const int rc = StartForRollback("NetDiagUnknownRecv")) {
        return rc;
    }
    FakeImage image = MakeFakeImageForSite();
    if (!image.data) {
        return Fail("cannot allocate the fake image");
    }
    RegisterFakeTitle(image.data);
    if (runtime_rollback_diag_install(image.data, kFakeImageSize, "TEST18683") != 1) {
        FreeFakeImage(image);
        return Fail("the synthetic title did not install");
    }
    // Deliberately no install_site: the direct receive call is not redirected.
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);

    std::vector<unsigned char> self(0x4100, 0);
    std::vector<unsigned char> self_a(0x4100, 0);
    std::vector<unsigned char> self_b(0x4100, 0);
    std::vector<unsigned char> input(0x4100, 0);
    std::vector<unsigned char> slot_input(0x4100, 0);
    std::vector<unsigned char> cursor(8, 0);
    const uint32_t generated_serial = 123;
    std::memcpy(input.data(), &generated_serial, sizeof(generated_serial));
    cursor[0] = 100;
    const uintptr_t players = uintptr_t(input.data() + 0x100);
    StoreQ(input.data() + 0x4028, players);
    StoreQ(input.data() + 0x4030, players + 8);
    StoreQ(slot_input.data() + 0x4028, players);
    StoreQ(slot_input.data() + 0x4030, players + 8);
    StoreQ(self.data() + 0x08, uintptr_t(slot_input.data()));
    StoreQ(slot_input.data() + 0x08, uintptr_t(cursor.data()));
    StoreQ(self.data() + 0x10, uintptr_t(input.data()));
    StoreQ(self.data() + 0x4028, players);
    StoreQ(self.data() + 0x4030, players + 8);
    // Player slot 1 was never filled for serial 100: the 8-byte ring block is all 0xff.
    std::memset(slot_input.data() + 0x800 + 0x1c + 100 * 8, 0xff, 8);
    StoreQ(image.data + 0x24a9b08, 1);

    using ExecFn = void (*)(void*);
    using SlotFn = void* (*)(void*, uint32_t);
    auto exec = reinterpret_cast<ExecFn>(LoadQ(image.data + kVtExec));
    auto slot = reinterpret_cast<SlotFn>(LoadQ(image.data + kVtA));
    exec(self.data());
    (void)slot(self.data(), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sanctuary_net_diag_shutdown();
    runtime_rollback_diag_shutdown();
    FreeFakeImage(image);

    const std::string text = NewestJsonl(std::getenv("EXMBO_USER_DIR"));
    const size_t name = text.find("\"name\":\"frame\"");
    const size_t arr = name == std::string::npos ? std::string::npos : text.find("\"a\":[", name);
    long long v[18] = {0};
    if (arr == std::string::npos ||
        std::sscanf(text.c_str() + arr,
                    "\"a\":[%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld]",
                    &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9],
                    &v[10], &v[11], &v[12], &v[13], &v[14], &v[15], &v[16], &v[17]) != 18) {
        return Fail("the no-receive frame was not parseable");
    }
    if (v[4] != 123 || v[5] != -1 || v[12] != -1 || v[13] != -1 || v[14] != -1 ||
        v[15] != -1 || v[16] != 2 || v[17] != -1) {
        return Fail("a missing receive hook was reported as partial/stall instead of unknown");
    }
    std::printf("hook-unknown-recv-ok gen=%lld recv=%lld stall=%lld status=%lld mask=%lld\n",
                v[4], v[5], v[14], v[15], v[16]);
    return 0;
}

/* The direct call site is redirected to the stub; Update then sets have_recv, so the row has
 * serial_recv/consume_us/recv_delta, status 0 and recv_stall 0.  The sampled state hash matches
 * the oracle's pointer-normalised light hash and changes when the battle object changes. */
int HookRecvSite() {
    if (const int rc = StartForRollback("NetDiagRecvSite")) {
        return rc;
    }
    FakeImage image = MakeFakeImageForSite();
    if (!image.data) {
        return Fail("cannot allocate the fake image");
    }
    RegisterFakeTitle(image.data);
    if (runtime_rollback_diag_install(image.data, kFakeImageSize, "TEST18683") != 1) {
        FreeFakeImage(image);
        return Fail("the synthetic title did not install");
    }
    runtime_rollback_diag_test_set_state_every(1);
    unsigned char* stub = FakeStub(image, kFakeImageSize);
    if (!stub ||
        runtime_rollback_diag_install_site(image.data, kFakeImageSize, stub, FakePageSize()) != 1) {
        FreeFakeImage(image);
        return Fail("the direct receive call site did not install");
    }
    int32_t rel = 0;
    std::memcpy(&rel, image.data + 0x3804af + 1, sizeof(rel));
    if (image.data + 0x3804af + 5 + rel != stub || stub[0] != 0x48 || stub[1] != 0xb8) {
        FreeFakeImage(image);
        return Fail("the receive call site does not point at the stub");
    }

    std::vector<unsigned char> flow(0x13400, 0);
    std::vector<unsigned char> app(0x40000, 0);
    for (size_t i = 0; i < flow.size(); ++i) flow[i] = static_cast<unsigned char>(i * 13u + 7u);
    for (size_t i = 0; i < app.size(); ++i) app[i] = static_cast<unsigned char>(i * 29u + 3u);
    g_test_flow = uintptr_t(flow.data());
    g_test_app = uintptr_t(app.data());
    runtime_rollback_diag_test_set_mapped(TestStateMapped);
    StoreQ(image.data + 0x1e4d1f8, g_test_flow);
    StoreQ(flow.data() + 0x132b0, g_test_app);
    const int64_t expect = runtime_rollback_diag_test_state_hash(
        flow.data(), flow.size(), app.data(), app.size());
    if (expect < 0) {
        FreeFakeImage(image);
        return Fail("the test state hash failed");
    }

    // R3: the chunk must fit runtime_host_read_some's <=4096 pipe fallback, and a recording
    // reader must see multiple chunks of at most 4096 bytes for these objects.
    if (runtime_rollback_diag_test_read_chunk() > 4096) {
        FreeFakeImage(image);
        return Fail("the state hash chunk can skip the fault-safe pipe fallback");
    }
    g_test_read_max = 0;
    runtime_rollback_diag_test_set_reader(TestReadRecord);
    const int64_t recorded = runtime_rollback_diag_test_state_hash(
        flow.data(), flow.size(), app.data(), app.size());
    runtime_rollback_diag_test_set_reader(nullptr);
    if (recorded != expect || g_test_read_max == 0 || g_test_read_max > 4096) {
        FreeFakeImage(image);
        return Fail("the state hash did not read in <=4096-byte chunks");
    }

    // Cross-peer comparability: the same state at a different guest layout must hash the same,
    // or tonight's Linux<->Windows state_hash comparison is noise.  Guest-range pointer words
    // are normalised to zero; that is what the game's objects hold.
    StoreQ(flow.data() + 0x132b0, 0x2000ec0000ull + 0x1000);
    const int64_t peer_a = runtime_rollback_diag_test_state_hash(
        flow.data(), flow.size(), app.data(), app.size());
    StoreQ(flow.data() + 0x132b0, 0x2000ec0000ull + 0x9000);
    const int64_t peer_b = runtime_rollback_diag_test_state_hash(
        flow.data(), flow.size(), app.data(), app.size());
    StoreQ(flow.data() + 0x132b0, g_test_app);
    if (peer_a < 0 || peer_a != peer_b) {
        FreeFakeImage(image);
        return Fail("the state hash changes with a guest pointer's layout");
    }

    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    sanctuary_net_diag_input_net_recv(80);

    std::vector<unsigned char> self(0x4100, 0);
    std::vector<unsigned char> self_a(0x4100, 0);
    std::vector<unsigned char> self_b(0x4100, 0);
    std::vector<unsigned char> input(0x4100, 0);
    std::vector<unsigned char> slot_input(0x4100, 0);
    std::vector<unsigned char> cursor(8, 0);
    uint32_t generated_serial = 123;
    const uint32_t received_serial = 40;
    std::memcpy(input.data(), &generated_serial, sizeof(generated_serial));
    std::memcpy(input.data() + 0x4024, &received_serial, sizeof(received_serial));
    cursor[0] = 100;
    const uintptr_t players = uintptr_t(input.data() + 0x100);
    StoreQ(input.data() + 0x4028, players);
    StoreQ(input.data() + 0x4030, players + 8);
    StoreQ(slot_input.data() + 0x4028, players);
    StoreQ(slot_input.data() + 0x4030, players + 8);
    StoreQ(self.data() + 0x08, uintptr_t(slot_input.data()));
    StoreQ(slot_input.data() + 0x08, uintptr_t(cursor.data()));
    StoreQ(self.data() + 0x10, uintptr_t(input.data()));
    StoreQ(self.data() + 0x4028, players);
    StoreQ(self.data() + 0x4030, players + 8);
    std::memset(slot_input.data() + 0x800 + 0x1c + 100 * 8, 0xff, 8);
    StoreQ(image.data + 0x24a9b08, 1);

    using ExecFn = void (*)(void*);
    using UpdFn = void (*)(void*, void*, void*);
    using SlotFn = void* (*)(void*, uint32_t);
    auto exec = reinterpret_cast<ExecFn>(LoadQ(image.data + kVtExec));
    auto slot = reinterpret_cast<SlotFn>(LoadQ(image.data + kVtA));
    auto upd = reinterpret_cast<UpdFn>(stub);
    exec(self.data());
    upd(self.data(), nullptr, nullptr);
    (void)slot(self.data(), 0);

    // Second sample: a different serial and one changed app byte must change the hash.
    app[0x1000] ^= 0xff;
    const int64_t changed = runtime_rollback_diag_test_state_hash(
        flow.data(), flow.size(), app.data(), app.size());
    if (changed == expect) {
        FreeFakeImage(image);
        return Fail("the state hash ignored a changed battle object");
    }
    generated_serial = 124;
    std::memcpy(input.data(), &generated_serial, sizeof(generated_serial));
    cursor[0] = 101;
    StoreQ(image.data + 0x24a9b08, 2);
    exec(self.data());
    (void)slot(self.data(), 0);

    // N4: a failed fault-safe read makes the sample unknown, not a partially hashed state.
    runtime_rollback_diag_test_set_reader(TestReadFail);
    generated_serial = 125;
    std::memcpy(input.data(), &generated_serial, sizeof(generated_serial));
    cursor[0] = 102;
    StoreQ(image.data + 0x24a9b08, 3);
    exec(self.data());
    (void)slot(self.data(), 0);
    runtime_rollback_diag_test_set_reader(nullptr);

    // N1: shutdown must leave the live text call site alone (no PROT_EXEC-dropping write).
    int32_t site_before = 0;
    std::memcpy(&site_before, image.data + 0x3804af + 1, sizeof(site_before));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sanctuary_net_diag_shutdown();
    runtime_rollback_diag_shutdown();
    int32_t site_after = 0;
    std::memcpy(&site_after, image.data + 0x3804af + 1, sizeof(site_after));
    if (site_after != site_before) {
        FreeFakeImage(image);
        return Fail("shutdown restored the live text call site");
    }
    FreeFakeImage(image);

    const std::string text = NewestJsonl(std::getenv("EXMBO_USER_DIR"));
    long long rows[4][18] = {};
    int nrows = 0;
    size_t pos = 0;
    while (nrows < 4) {
        const size_t nm = text.find("\"name\":\"frame\"", pos);
        if (nm == std::string::npos) {
            break;
        }
        const size_t ar = text.find("\"a\":[", nm);
        if (ar == std::string::npos ||
            std::sscanf(text.c_str() + ar,
                        "\"a\":[%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld]",
                        &rows[nrows][0], &rows[nrows][1], &rows[nrows][2], &rows[nrows][3],
                        &rows[nrows][4], &rows[nrows][5], &rows[nrows][6], &rows[nrows][7],
                        &rows[nrows][8], &rows[nrows][9], &rows[nrows][10], &rows[nrows][11],
                        &rows[nrows][12], &rows[nrows][13], &rows[nrows][14], &rows[nrows][15],
                        &rows[nrows][16], &rows[nrows][17]) != 18) {
            break;
        }
        ++nrows;
        pos = ar + 5;
    }
    if (nrows < 3) {
        return Fail("the receive-site frames were not parseable");
    }
    const long long* v = rows[0];
    const long long* w = rows[1];
    const long long* x = rows[2];
    if (v[4] != 123 || v[5] != 41 || v[6] != 100 || v[12] < 0 || v[13] != 1 || v[14] != 0 ||
        v[15] != 0 || v[16] != 2 || v[17] != expect) {
        return Fail("the direct receive site did not produce a complete frame");
    }
    if (w[4] != 124 || w[17] != changed || w[17] == expect) {
        return Fail("the second state-hash sample did not follow the object change");
    }
    if (x[4] != 125 || x[15] != 0 || x[17] != -1) {
        return Fail("a failed fault-safe read did not make the state hash unknown");
    }
    std::printf("hook-recv-site-ok recv=%lld consume_us=%lld delta=%lld hash=%lld\n", v[5],
                v[12], v[13], v[17]);
    return 0;
}

/* N2/N3: a wrong call target and an unavailable /proc/self/maps both leave the site untouched
 * and the hook off; after the lookup recovers the same image installs. */
int HookRecvSiteFail() {
    if (const int rc = StartForRollback("NetDiagRecvSiteFail")) {
        return rc;
    }
    FakeImage image = MakeFakeImageForSite();
    if (!image.data) {
        return Fail("cannot allocate the fake image");
    }
    RegisterFakeTitle(image.data);
    if (runtime_rollback_diag_install(image.data, kFakeImageSize, "TEST18683") != 1) {
        FreeFakeImage(image);
        return Fail("the synthetic title did not install");
    }
    unsigned char* stub = FakeStub(image, kFakeImageSize);
    constexpr size_t kSite = 0x3804af;
    const int32_t good = int32_t(int64_t(kUpdOff) - int64_t(kSite + 5));
    int32_t bad = int32_t(int64_t(kExecOff) - int64_t(kSite + 5));
    std::memcpy(image.data + kSite + 1, &bad, sizeof(bad));
    if (runtime_rollback_diag_install_site(image.data, kFakeImageSize, stub, FakePageSize()) != 0) {
        FreeFakeImage(image);
        return Fail("a wrong call target installed the site hook");
    }
    int32_t after = 0;
    std::memcpy(&after, image.data + kSite + 1, sizeof(after));
    if (after != bad) {
        FreeFakeImage(image);
        return Fail("the refused install modified the call site");
    }
#ifndef _WIN32
    std::memcpy(image.data + kSite + 1, &good, sizeof(good));
    runtime_rollback_diag_test_set_page_protection(TestNoPageProtection);
    if (runtime_rollback_diag_install_site(image.data, kFakeImageSize, stub, FakePageSize()) != 0) {
        FreeFakeImage(image);
        return Fail("the site installed without a protection lookup");
    }
    std::memcpy(&after, image.data + kSite + 1, sizeof(after));
    if (after != good) {
        FreeFakeImage(image);
        return Fail("the failed protection lookup modified the call site");
    }
    runtime_rollback_diag_test_set_page_protection(nullptr);
    if (runtime_rollback_diag_install_site(image.data, kFakeImageSize, stub, FakePageSize()) != 1) {
        FreeFakeImage(image);
        return Fail("the site hook did not install after the lookup recovered");
    }
#endif
    runtime_rollback_diag_shutdown();
    FreeFakeImage(image);
    std::printf("hook-recv-site-fail-ok\n");
    return 0;
}

int InputRingStress() {
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagRing", "TEST00000", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    constexpr int kThreads = 8;
    constexpr int kPerThread = 20000;
    const uint64_t base = uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([t, base] {
            for (int i = 0; i < kPerThread; ++i) {
                SanctuaryNetDiagInputFrame frame{};
                frame.ts_ns = base + (uint64_t(t) * kPerThread + uint64_t(i)) * 1000000ull;
                frame.serial_gen = 1;
                frame.serial_recv = 1;
                frame.serial_con = 0;
                frame.d_frames = 1;
                frame.players = 2;
                frame.impl = 0;
                frame.player = t % 2;
                frame.pad_us = 100;
                frame.gen_us = 1;
                frame.send_age_us = 1;
                frame.recv_age_us = 1;
                frame.consume_us = 1;
                frame.recv_delta = 1;
                frame.recv_stall = 0;
                sanctuary_net_diag_input_frame(&frame);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    SanctuaryNetDiagStats stats{};
    sanctuary_net_diag_stats(&stats);
    sanctuary_net_diag_shutdown();
    const std::string text = NewestJsonl(dir);
    const uint64_t attempts = uint64_t(kThreads) * uint64_t(kPerThread);
    std::printf("ring-stress attempts=%llu queued=%llu dropped=%llu written=%llu\n",
                (unsigned long long)attempts, (unsigned long long)stats.input_queued,
                (unsigned long long)stats.input_dropped,
                (unsigned long long)stats.input_written);
    if (stats.input_queued + stats.input_dropped != attempts) {
        return Fail("input ring accounting does not add up");
    }
    if (stats.input_dropped == 0) {
        return Fail("the input ring never reported a drop under a burst");
    }
    if (text.find("\"type\":\"session_end\"") == std::string::npos ||
        text.find("\"input_dropped\":") == std::string::npos) {
        return Fail("ring stress file is missing session_end input counters");
    }
    std::printf("input-ring-stress-ok\n");
    return 0;
}

int WriterStall() {
    SetEnv("EXMBO_NET_DIAG_BATTLE_IDLE_MS", "1");
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagWriterStall", "TEST00000", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    // Arm a 20 s writer stall, then wake the writer with a normal record. The stall runs in
    // WriteBatch before the control drain, which is exactly the old deadlock window.
    sanctuary_net_diag_test_stall_writer(20000);
    sanctuary_net_diag_event("test", "stall", "\"armed\":true");
    const auto wait_start = std::chrono::steady_clock::now();
    while (!sanctuary_net_diag_test_writer_stall_entered() &&
           std::chrono::steady_clock::now() - wait_start < std::chrono::seconds(2)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!sanctuary_net_diag_test_writer_stall_entered()) {
        return Fail("the test writer stall was not entered");
    }

    // Fill the 32-entry control mailbox while the writer is asleep, then make the peer path
    // attempt a transition on every sample. A blocking post would wedge this thread here.
    sanctuary_net_diag_test_fill_controls(64);
    uint64_t max_call_us = 0;
    for (int i = 0; i < 60; ++i) {
        const auto begin = std::chrono::steady_clock::now();
        sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000,
                                       1000);
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - begin);
        if (uint64_t(elapsed.count()) > max_call_us) {
            max_call_us = uint64_t(elapsed.count());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    SanctuaryNetDiagStats stats{};
    sanctuary_net_diag_stats(&stats);
    if (stats.input_control_dropped == 0) {
        return Fail("a full mailbox did not report a dropped control");
    }
    if (max_call_us >= 1000) {
        return Fail("peer_sample exceeded 1 ms while the mailbox was full");
    }

    const auto shutdown_begin = std::chrono::steady_clock::now();
    sanctuary_net_diag_shutdown();
    const auto shutdown_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - shutdown_begin)
                                 .count();
    if (shutdown_ms >= 2000) {
        return Fail("shutdown did not interrupt the 20 s writer stall promptly");
    }
    const std::string text = NewestJsonl(dir);
    const size_t pos = text.find("\"control_dropped\":");
    long long dropped = 0;
    if (pos == std::string::npos ||
        std::sscanf(text.c_str() + pos, "\"control_dropped\":%lld", &dropped) != 1 ||
        dropped <= 0) {
        return Fail("session_end did not report control_dropped");
    }
    std::printf("writer-stall-ok max_us=%llu dropped=%lld shutdown_ms=%lld\n",
                (unsigned long long)max_call_us, dropped, (long long)shutdown_ms);
    return 0;
}

int InputFlight() {
    const char* laggy_env = std::getenv("EXMBO_TEST_LAGGY");
    const bool laggy = laggy_env && std::strcmp(laggy_env, "1") == 0;
    SetEnv("EXMBO_NET_DIAG_INPUT_BASELINE", laggy ? "0" : "1");
    SetEnv("EXMBO_NET_DIAG_INPUT_BASELINE_START_MS", "5000");
    SetEnv("EXMBO_NET_DIAG_INPUT_BASELINE_SNIPPET_MS", "1000");
    SetEnv("EXMBO_NET_DIAG_INPUT_BASELINE_GAP_MIN_MS", "3000");
    SetEnv("EXMBO_NET_DIAG_INPUT_BASELINE_GAP_MAX_MS", "5000");
    SetEnv("EXMBO_NET_DIAG_INPUT_CAPTURE_CAP", laggy ? "3" : "24");
    SetEnv("EXMBO_NET_DIAG_INPUT_STALL_FRAMES", "2");
    const char* seed = std::getenv("EXMBO_TEST_SEED");
    if (seed && *seed) {
        SetEnv("EXMBO_NET_DIAG_INPUT_SEED", seed);
    }
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagFlight", "TEST00000", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    // One peer sample opens the approximate battle block used by the baseline scheduler.
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);

    constexpr int kSeconds = 30;
    constexpr int kFps = 60;
    const uint64_t base =
        uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    uint64_t first_ts = 0;
    for (int i = 0; i < kSeconds * kFps; ++i) {
        SanctuaryNetDiagInputFrame frame{};
        frame.ts_ns = base + uint64_t(double(i) * 1e9 / double(kFps));
        if (i == 0) {
            first_ts = frame.ts_ns;
        }
        frame.tick = uint64_t(i);
        frame.serial_gen = 100 + i;
        frame.serial_recv = 99 + i;
        frame.serial_con = 98 + i;
        frame.players = 2;
        frame.impl = 0;
        frame.player = i % 2;
        frame.recv_delta = 1;
        if (laggy) {
            frame.d_frames = (i / 120) % 4;
            frame.pad_us = (i % 120 == 0) ? 50000 : 1000;
            frame.gen_us = 10;
            frame.consume_us = 5;
            frame.send_age_us = 4000;
            frame.recv_age_us = (i % 90 == 0) ? 40000 : 900;
            frame.recv_stall = frame.d_frames > 2 ? 1 : 0;
        } else {
            frame.d_frames = 1;
            frame.pad_us = 1000;
            frame.gen_us = 10;
            frame.consume_us = 5;
            frame.send_age_us = 4000;
            frame.recv_age_us = 900;
            frame.recv_stall = 0;
        }
        sanctuary_net_diag_input_frame(&frame);
        if (i % 30 == 29) {
            // Never let the test producer outrun the writer: a ring overflow would drop
            // frames and make the capture cadence (and the aggregate windows) meaningless.
            // Half the ring is the low-water mark; the wait keeps the run deterministic.
            for (int spin = 0; spin < 2000; ++spin) {
                if (sanctuary_net_diag_input_backlog_for_test() < 512) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    sanctuary_net_diag_shutdown();
    SanctuaryNetDiagStats stats{};
    sanctuary_net_diag_stats(&stats);
    const std::string text = NewestJsonl(dir);

    auto lines_with = [&](const char* needle) {
        std::vector<std::string> lines;
        size_t pos = 0;
        while ((pos = text.find(needle, pos)) != std::string::npos) {
            size_t begin = text.rfind('\n', pos);
            begin = begin == std::string::npos ? 0 : begin + 1;
            size_t end = text.find('\n', pos);
            lines.push_back(text.substr(begin, end == std::string::npos ? end : end - begin));
            pos = end == std::string::npos ? text.size() : end;
        }
        return lines;
    };
    auto field_i64 = [](const std::string& line, const char* name, int64_t fallback) {
        const std::string key = std::string("\"") + name + "\":";
        size_t pos = line.find(key);
        if (pos == std::string::npos) {
            return fallback;
        }
        pos += key.size();
        char* end = nullptr;
        const long long value = std::strtoll(line.c_str() + pos, &end, 10);
        return end == line.c_str() + pos ? fallback : int64_t(value);
    };

    const std::vector<std::string> baseline = lines_with("\"name\":\"baseline\"");
    const std::vector<std::string> aggregates = lines_with("\"name\":\"aggregate\"");
    const std::vector<std::string> details = lines_with("\"name\":\"frame\"");
    const std::vector<std::string> capture_events = lines_with("\"name\":\"capture\"");
    size_t startup_windows = 0;
    size_t snippets = 0;
    std::string startup_ms;
    std::string snippet_ms;
    for (const std::string& line : baseline) {
        const bool startup = line.find("\"startup\":true") != std::string::npos;
        const int64_t ts = field_i64(line, "ts_ns", 0);
        const int64_t rel_ms = (ts - int64_t(first_ts)) / 1000000;
        if (startup) {
            ++startup_windows;
            if (!startup_ms.empty()) startup_ms += ",";
            startup_ms += std::to_string(rel_ms);
        } else {
            ++snippets;
            if (!snippet_ms.empty()) snippet_ms += ",";
            snippet_ms += std::to_string(rel_ms);
        }
    }
    uint64_t aggregate_captures = 0;
    uint64_t aggregate_suppressed = 0;
    uint64_t aggregate_samples = 0;
    for (const std::string& line : aggregates) {
        const int64_t captures = field_i64(line, "cp", 0);
        aggregate_captures += uint64_t(captures > 0 ? captures : 0);
        const int64_t suppressed = field_i64(line, "sp", 0);
        aggregate_suppressed += uint64_t(suppressed > 0 ? suppressed : 0);
        const int64_t samples = field_i64(line, "n", 0);
        aggregate_samples += uint64_t(samples > 0 ? samples : 0);
    }
    // The capture marker carries the exact trigger timestamp, so the cooldown check does not
    // depend on aggregate window boundaries.
    std::vector<int64_t> capture_times;
    for (const std::string& line : capture_events) {
        capture_times.push_back(field_i64(line, "ts_ns", 0));
    }
    std::printf("input-flight-ok laggy=%d baseline=%zu startup=%zu snippets=%zu frames=%zu "
                "aggregates=%zu samples=%llu captures=%llu suppressed=%llu detail=%llu\n",
                laggy ? 1 : 0, baseline.size(), startup_windows, snippets, details.size(),
                aggregates.size(), (unsigned long long)aggregate_samples,
                (unsigned long long)aggregate_captures,
                (unsigned long long)aggregate_suppressed,
                (unsigned long long)stats.input_detail_frames);
    std::printf("baseline-starts=%s\n", snippet_ms.c_str());
    std::printf("baseline-startup=%s\n", startup_ms.c_str());

    if (details.empty() || aggregates.empty()) {
        return Fail("the flight recorder wrote no detail or no aggregate records");
    }
    if (aggregate_samples < uint64_t(kSeconds * kFps) / 2) {
        return Fail("the per-second aggregates did not count every frame");
    }
    if (stats.input_dropped != 0) {
        return Fail("the test producer overflowed the input ring");
    }
    if (!laggy) {
        if (startup_windows != 1) {
            return Fail("the first battle window is not exactly one 5-second full-detail block");
        }
        if (snippets < 3 || snippets > 15) {
            return Fail("the scattered baseline snippet count is outside the expected range");
        }
        if (aggregate_captures != 0 || aggregate_suppressed != 0) {
            return Fail("a calm stream triggered the flight recorder");
        }
        if (details.size() < 300 + snippets * 50) {
            return Fail("the startup or snippet detail is incomplete");
        }
    } else {
        if (aggregate_captures == 0 || aggregate_suppressed == 0) {
            return Fail("the laggy stream did not trigger and suppress captures");
        }
        if (aggregate_captures > 3) {
            return Fail("the per-session capture cap was exceeded");
        }
        if (capture_times.size() != aggregate_captures) {
            return Fail("the capture markers do not match the aggregate capture count");
        }
        for (size_t i = 1; i < capture_times.size(); ++i) {
            if (capture_times[i] - capture_times[i - 1] < 10LL * 1000000000LL) {
                return Fail("two captures started inside the 10-second cooldown");
            }
        }
    }
    return 0;
}

int InputTriggerCalibration() {
    SetEnv("EXMBO_NET_DIAG_INPUT_BASELINE", "0");
    SetEnv("EXMBO_NET_DIAG_INPUT_STALL_FRAMES", "2");
    SetEnv("EXMBO_NET_DIAG_INPUT_CAPTURE_CAP", "8");
    SetEnv("EXMBO_NET_DIAG_INPUT_CAPTURE_HOUR_CAP", "8");
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagTriggerCalibration", "TEST00000", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);

    constexpr int kFps = 60;
    const uint64_t base =
        uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    int64_t index = 0;
    int64_t serial = 5000;
    auto feed = [&](int frames, int32_t d, int32_t recv_age_us, bool repeat,
                    int32_t d_other = -1, int32_t recv_age_other = -1) {
        for (int i = 0; i < frames; ++i, ++index) {
            SanctuaryNetDiagInputFrame frame{};
            frame.ts_ns = base + uint64_t(index) * 1000000000ull / uint64_t(kFps);
            frame.tick = uint64_t(index);
            if (!repeat) {
                ++serial;
            }
            const int32_t player = int32_t(index % 2);
            frame.serial_gen = serial + d;
            frame.serial_recv = serial - 1 + d;
            frame.serial_con = serial;
            frame.d_frames = d_other >= 0 && player == 1 ? d_other : d;
            frame.players = 2;
            frame.impl = 0;
            frame.player = player;
            frame.pad_us = 1000;
            frame.gen_us = 10;
            frame.consume_us = 5;
            frame.send_age_us = 4000;
            frame.recv_age_us = recv_age_other >= 0 && player == 1 ? recv_age_other
                                                                  : recv_age_us;
            frame.recv_delta = 1;
            frame.recv_stall = 0;
            sanctuary_net_diag_input_frame(&frame);
            if ((index % 30) == 29) {
                for (int spin = 0; spin < 2000; ++spin) {
                    if (sanctuary_net_diag_input_backlog_for_test() < 512) {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        }
    };
    auto captures = [&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        SanctuaryNetDiagStats stats{};
        sanctuary_net_diag_stats(&stats);
        return stats.input_captures;
    };
    auto count_triggers = [&](const std::string& text) {
        long long total = 0;
        const std::string key = "\"tg\":";
        for (size_t pos = 0; (pos = text.find(key, pos)) != std::string::npos; ++pos) {
            total += std::strtoll(text.c_str() + pos + key.size(), nullptr, 10);
        }
        return total;
    };

    // 60 s of the live value D=4 is normal. The old absolute threshold counted every frame.
    feed(60 * kFps, 4, 900, false);
    if (captures() != 0) {
        return Fail("constant D=4 triggered a capture");
    }
    if (count_triggers(NewestJsonl(dir)) != 0) {
        return Fail("constant D=4 triggered the recorder");
    }

    // A D spike above the settled baseline + 1 held for the default 2 frames is one capture.
    // Only player 0 spikes, so the per-player run is what the detector must hold.
    feed(4, 8, 900, false, 4);
    if (captures() != 1) {
        return Fail("a D=8 run did not produce exactly one capture");
    }

    // Wait out the 10 s cooldown, then one contiguous 200 ms receive gap on player 0 is one
    // capture. Player 1 stays healthy on the interleaved frames, so the arm must be per player.
    feed(12 * kFps, 4, 900, false);
    feed(1, 4, 60000, false, -1, 900);
    feed(1, 4, 120000, false, -1, 900);
    feed(1, 4, 200000, false, -1, 900);
    if (captures() != 2) {
        return Fail("a 200 ms receive gap did not produce exactly one capture");
    }

    // Wait out the cooldown again, then a repeated consumed serial is a liveness trigger.
    feed(12 * kFps, 4, 900, false);
    // Two players alternate frames, so six repeat frames give player 0 three repeats while
    // player 1 has only two; exactly one capture is requested.
    feed(6, 4, 900, true);
    if (captures() != 3) {
        return Fail("a repeated consumed serial did not produce exactly one capture");
    }

    feed(16 * kFps, 4, 900, false);
    sanctuary_net_diag_shutdown();
    SanctuaryNetDiagStats stats{};
    sanctuary_net_diag_stats(&stats);
    const std::string text = NewestJsonl(dir);
    if (stats.input_captures != 3 || stats.input_suppressed != 0) {
        return Fail("the three calibrated incidents did not map to three captures");
    }
    if (text.find("\"name\":\"stall\"") != std::string::npos) {
        return Fail("a short serial repeat wrote a serial_stall flush");
    }
    if (text.find("\"db\":4") == std::string::npos) {
        return Fail("the aggregate did not publish the settled D baseline");
    }
    // Player 0's two D=8 frames are stalls; constant D=4 contributes none. Scan every aggregate
    // window, not just the first.
    long long best_stalls = 0;
    size_t ppos = 0;
    while ((ppos = text.find("\"p\":[[0,", ppos)) != std::string::npos) {
        long long player = 0, impl = 0, n = 0, d_min = 0, d_max = 0, stalls = 0;
        // d_avg is a float, so skip it with %*f before the integer stall counter.
        if (std::sscanf(text.c_str() + ppos,
                        "\"p\":[[%lld,%lld,%lld,%lld,%*f,%lld,%lld]",
                        &player, &impl, &n, &d_min, &d_max, &stalls) == 6 &&
            stalls > best_stalls) {
            best_stalls = stalls;
        }
        ppos += 8;
    }
    if (best_stalls < 2) {
        return Fail("the aggregate did not count the calibrated D stalls");
    }
    std::printf("input-trigger-calibration-ok captures=%llu stalls=%lld base=4\n",
                (unsigned long long)stats.input_captures, best_stalls);
    return 0;
}

int InputRecvGap4P() {
    SetEnv("EXMBO_NET_DIAG_INPUT_BASELINE", "0");
    SetEnv("EXMBO_NET_DIAG_INPUT_STALL_FRAMES", "2");
    SetEnv("EXMBO_NET_DIAG_INPUT_CAPTURE_CAP", "8");
    SetEnv("EXMBO_NET_DIAG_INPUT_CAPTURE_HOUR_CAP", "8");
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagRecvGap4P", "TEST00000", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);

    constexpr int kFps = 60;
    constexpr int kPlayers = 4;
    const uint64_t base =
        uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    int64_t tick = 0;
    int64_t serial[kPlayers] = {5000, 6000, 7000, 8000};
    auto feed = [&](int ticks, int gap_player, int32_t gap_us) {
        for (int t = 0; t < ticks; ++t, ++tick) {
            for (int p = 0; p < kPlayers; ++p) {
                SanctuaryNetDiagInputFrame frame{};
                frame.ts_ns = base + uint64_t(tick) * 1000000000ull / uint64_t(kFps);
                frame.tick = uint64_t(tick * kPlayers + p);
                ++serial[p];
                frame.serial_gen = serial[p] + 4;
                frame.serial_recv = serial[p] + 3;
                frame.serial_con = serial[p];
                frame.d_frames = 4;
                frame.players = kPlayers;
                frame.impl = 0;
                frame.player = p;
                frame.pad_us = 1000;
                frame.gen_us = 10;
                frame.consume_us = 5;
                frame.send_age_us = 4000;
                frame.recv_age_us = (gap_player >= 0 && p == gap_player) ? gap_us : 900;
                frame.recv_delta = 1;
                frame.recv_stall = 0;
                sanctuary_net_diag_input_frame(&frame);
            }
            if ((tick % 30) == 29) {
                for (int spin = 0; spin < 2000; ++spin) {
                    if (sanctuary_net_diag_input_backlog_for_test() < 512) {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        }
    };
    auto captures = [&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        SanctuaryNetDiagStats stats{};
        sanctuary_net_diag_stats(&stats);
        return stats.input_captures;
    };
    auto count_triggers = [&](const std::string& text) {
        long long total = 0;
        const std::string key = "\"tg\":";
        for (size_t pos = 0; (pos = text.find(key, pos)) != std::string::npos; ++pos) {
            total += std::strtoll(text.c_str() + pos + key.size(), nullptr, 10);
        }
        return total;
    };

    // Settle D=4 for all four players. No player is in a gap yet.
    feed(60 * kFps, -1, 0);
    if (captures() != 0 || count_triggers(NewestJsonl(dir)) != 0) {
        return Fail("the calm 4-player stream triggered the recorder");
    }

    // Player 0 is in a 200 ms gap while players 1-3 keep arriving. The healthy interleaved
    // frames must not re-arm player 0's gap flag: exactly one trigger for this gap.
    feed(12, 0, 200000);
    if (captures() != 1) {
        return Fail("the first 4-player receive gap did not produce exactly one capture");
    }

    // Outlast the 10 s capture cooldown, then a separate gap on the same player is one more.
    feed(12 * kFps, -1, 0);
    feed(12, 0, 200000);
    if (captures() != 2) {
        return Fail("the second 4-player receive gap did not produce exactly one capture");
    }
    feed(1 * kFps, -1, 0);

    sanctuary_net_diag_shutdown();
    SanctuaryNetDiagStats stats{};
    sanctuary_net_diag_stats(&stats);
    const std::string text = NewestJsonl(dir);
    if (stats.input_captures != 2 || stats.input_suppressed != 0) {
        return Fail("the 4-player gaps did not map to exactly two captures");
    }
    const long long triggers = count_triggers(text);
    if (triggers != 2) {
        return Fail("the 4-player gaps did not produce exactly two triggers");
    }
    if (text.find("\"name\":\"stall\"") != std::string::npos) {
        return Fail("the 4-player gap wrote a serial_stall flush");
    }
    std::printf("input-recv-gap-4p-ok captures=2 triggers=%lld\n", triggers);
    return 0;
}

int BattleTeardownEnd() {
    SetEnv("EXMBO_NET_DIAG_INPUT_BASELINE", "0");
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagTeardownEnd", "TEST00000", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    // The writer hashes the session modules before its first drain. That is one-time startup
    // work; wait for it instead of racing it with a fixed sleep (a large libexmbonet.so makes
    // the hash take seconds on a slow CPU). A real battle starts after boot, so this matches
    // the shipped timeline.
    {
        const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!sanctuary_net_diag_test_writer_ready() &&
               std::chrono::steady_clock::now() < ready_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!sanctuary_net_diag_test_writer_ready()) {
            return Fail("the writer did not finish its startup session record");
        }
    }
    constexpr uint32_t kPeer = 0x0100007f;
    constexpr uint16_t kPort = 0x8f89;
    EstablishPeer(kPeer, kPort);
    sanctuary_net_diag_peer_sample(kPeer, kPort, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    const uint64_t base =
        uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    for (int i = 0; i < 90; ++i) {
        SanctuaryNetDiagInputFrame frame{};
        frame.ts_ns = base + uint64_t(i) * 1000000000ull / 60ull;
        frame.tick = uint64_t(i);
        frame.serial_gen = 101 + i;
        frame.serial_recv = 100 + i;
        frame.serial_con = 99 + i;
        frame.d_frames = 1;
        frame.players = 2;
        frame.player = i % 2;
        frame.pad_us = 1000;
        frame.gen_us = 10;
        frame.consume_us = 5;
        frame.send_age_us = 4000;
        frame.recv_age_us = 900;
        sanctuary_net_diag_input_frame(&frame);
    }
    // Let the writer consume the frames into the flight ring before detaching. This is the
    // actual predicate the old fixed sleep approximated.
    {
        const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (sanctuary_net_diag_input_backlog_for_test() != 0 &&
               std::chrono::steady_clock::now() < drain_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (sanctuary_net_diag_input_backlog_for_test() != 0) {
            return Fail("the writer did not drain the input frames");
        }
    }
    // The last established peer detaches. This must close the battle immediately, long before
    // the 5 s idle timer (and before an abrupt process exit can pre-empt any flush).
    sanctuary_net_diag_peer_event("signaling", "p2p_teardown", kPeer, kPort,
                                  "\"state\":\"inactive\"");
    // Wait for the teardown flush itself, not for shutdown: poll the real counter with a
    // deadline well below the 5 s idle close. The old fixed 400 ms sleep only raced the
    // writer and could pass even when the capture was only written during shutdown.
    {
        const auto flush_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        SanctuaryNetDiagStats mid{};
        do {
            sanctuary_net_diag_stats(&mid);
            if (mid.input_end_captures == 1) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (std::chrono::steady_clock::now() < flush_deadline);
        if (mid.input_end_captures != 1) {
            return Fail("p2p_teardown did not flush the end capture before shutdown");
        }
    }
    // With no established peer left, a later high-rate sample must not reopen the battle.
    sanctuary_net_diag_peer_sample(kPeer, kPort, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    sanctuary_net_diag_shutdown();
    SanctuaryNetDiagStats stats{};
    sanctuary_net_diag_stats(&stats);
    const std::string text = NewestJsonl(dir);
    auto count = [&](const char* needle) {
        size_t n = 0;
        for (size_t pos = 0; (pos = text.find(needle, pos)) != std::string::npos; ++pos) {
            ++n;
        }
        return n;
    };
    if (count("\"cat\":\"battle\",\"name\":\"start\"") != 1) {
        return Fail("teardown opened or left more than one battle");
    }
    if (text.find("\"cat\":\"battle\",\"name\":\"end\",\"reason\":\"teardown\"") ==
        std::string::npos) {
        return Fail("p2p_teardown did not end the battle with the teardown reason");
    }
    if (text.find("\"name\":\"battle_end\",\"reason\":\"teardown\"") == std::string::npos) {
        return Fail("p2p_teardown did not flush the end capture with the teardown reason");
    }
    if (text.find("\"name\":\"battle_end\",\"reason\":\"timeout\"") != std::string::npos) {
        return Fail("teardown waited for the idle timeout");
    }
    if (stats.input_end_captures != 1) {
        return Fail("teardown did not produce exactly one end capture");
    }
    std::printf("battle-teardown-end-ok end_captures=%llu\n",
                (unsigned long long)stats.input_end_captures);
    return 0;
}

// Deterministic ordering regression: keep the writer asleep across an entire battle. Start and
// End are then in the control mailbox together when the writer wakes. The old drain applied
// both before touching the input ring, so the teardown flush saw an empty ring, wrote no
// capture, and the queued frames were dropped by generation. This used to depend on a slow
// module hash delaying the writer; the stall makes it independent of disk and CPU speed.
int BattleTeardownDelayedWriter() {
    SetEnv("EXMBO_NET_DIAG_INPUT_BASELINE", "0");
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagTeardownDelayed", "TEST00000", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    {
        const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!sanctuary_net_diag_test_writer_ready() &&
               std::chrono::steady_clock::now() < ready_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!sanctuary_net_diag_test_writer_ready()) {
            return Fail("the writer did not finish its startup session record");
        }
    }
    // Hold the writer inside WriteBatch while the whole battle starts, records frames and
    // ends. A normal event wakes it so the stall is actually entered.
    sanctuary_net_diag_test_stall_writer(1200);
    sanctuary_net_diag_event("test", "stall", "\"armed\":true");
    {
        const auto enter_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!sanctuary_net_diag_test_writer_stall_entered() &&
               std::chrono::steady_clock::now() < enter_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!sanctuary_net_diag_test_writer_stall_entered()) {
            return Fail("the test writer stall was not entered");
        }
    }
    constexpr uint32_t kPeer = 0x0100007f;
    constexpr uint16_t kPort = 0x8f89;
    EstablishPeer(kPeer, kPort);
    sanctuary_net_diag_peer_sample(kPeer, kPort, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    constexpr int kFrames = 45;
    const uint64_t base =
        uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    for (int i = 0; i < kFrames; ++i) {
        SanctuaryNetDiagInputFrame frame{};
        frame.ts_ns = base + uint64_t(i) * 1000000000ull / 60ull;
        frame.tick = uint64_t(i);
        frame.serial_gen = 101 + i;
        frame.serial_recv = 100 + i;
        frame.serial_con = 99 + i;
        frame.d_frames = 1;
        frame.players = 2;
        frame.player = i % 2;
        frame.pad_us = 1000;
        frame.gen_us = 10;
        frame.consume_us = 5;
        frame.send_age_us = 4000;
        frame.recv_age_us = 900;
        sanctuary_net_diag_input_frame(&frame);
    }
    sanctuary_net_diag_peer_event("signaling", "p2p_teardown", kPeer, kPort,
                                  "\"state\":\"inactive\"");
    // The 1.2 s stall ends here; the writer must drain the closing generation before the End.
    {
        const auto flush_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        SanctuaryNetDiagStats mid{};
        do {
            sanctuary_net_diag_stats(&mid);
            if (mid.input_end_captures == 1) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (std::chrono::steady_clock::now() < flush_deadline);
        if (mid.input_end_captures != 1) {
            return Fail("the delayed teardown did not flush an end capture");
        }
    }
    sanctuary_net_diag_shutdown();
    SanctuaryNetDiagStats stats{};
    sanctuary_net_diag_stats(&stats);
    if (stats.input_end_captures != 1) {
        return Fail("the delayed teardown did not leave exactly one end capture");
    }
    if (stats.input_detail_frames < uint64_t(kFrames)) {
        return Fail("the delayed teardown dropped the queued frames");
    }
    const std::string text = NewestJsonl(dir);
    const std::string needle = "\"name\":\"battle_end\",\"reason\":\"teardown\"";
    const size_t pos = text.find(needle);
    if (pos == std::string::npos) {
        return Fail("the delayed teardown flushed no teardown capture");
    }
    long long frames = -1;
    const size_t fpos = text.find("\"frames\":", pos);
    if (fpos != std::string::npos) {
        (void)std::sscanf(text.c_str() + fpos, "\"frames\":%lld", &frames);
    }
    if (frames < kFrames) {
        return Fail("the delayed teardown capture did not include the queued frames");
    }
    if (text.find("\"name\":\"battle_end\",\"reason\":\"timeout\"") != std::string::npos) {
        return Fail("the delayed teardown waited for the idle timeout");
    }
    std::printf("battle-teardown-delayed-writer-ok end_captures=%llu frames=%lld detail=%llu\n",
                (unsigned long long)stats.input_end_captures, frames,
                (unsigned long long)stats.input_detail_frames);
    return 0;
}

int TwoBattles() {
    SetEnv("EXMBO_NET_DIAG_INPUT_BASELINE", "1");
    SetEnv("EXMBO_NET_DIAG_BATTLE_IDLE_MS", "100");
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagTwoBattles", "TEST00000", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    const uint64_t base =
        uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    auto send_battle = [&](int first, int count) {
        for (int i = 0; i < count; ++i) {
            SanctuaryNetDiagInputFrame frame{};
            frame.ts_ns = base + uint64_t(first + i) * 1000000000ull / 60ull;
            frame.tick = uint64_t(first + i);
            frame.serial_gen = 100 + first + i;
            frame.serial_recv = 99 + first + i;
            frame.serial_con = 98 + first + i;
            frame.players = 2;
            frame.player = i % 2;
            frame.d_frames = 1;
            frame.pad_us = 1000;
            frame.gen_us = 10;
            frame.consume_us = 5;
            frame.send_age_us = 4000;
            frame.recv_age_us = 900;
            sanctuary_net_diag_input_frame(&frame);
        }
    };
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    send_battle(0, 120);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    // >100 ms idle: close battle 1 with the timeout control and open battle 2.
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    send_battle(120, 120);
    // Below the 100 ms idle threshold: the second battle is still open, so shutdown must
    // close it with session_end rather than the idle timeout.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    sanctuary_net_diag_shutdown();
    const std::string text = NewestJsonl(dir);
    auto count = [&](const char* needle) {
        size_t n = 0;
        for (size_t pos = 0; (pos = text.find(needle, pos)) != std::string::npos; ++pos) {
            ++n;
        }
        return n;
    };
    if (count("\"name\":\"baseline\",\"startup\":true") != 2) {
        return Fail("two battles did not produce two startup windows");
    }
    if (count("\"name\":\"battle_end\"") != 2) {
        return Fail("two battles did not produce two end flushes");
    }
    if (text.find("\"name\":\"battle_end\",\"reason\":\"timeout\"") == std::string::npos) {
        return Fail("the first battle did not close with the timeout reason");
    }
    if (text.find("\"name\":\"battle_end\",\"reason\":\"session_end\"") == std::string::npos) {
        return Fail("the second battle did not close with session_end");
    }
    std::printf("input-two-battles-ok startup=2 end=2 timeout=1 session_end=1\n");
    return 0;
}

int InputCaptureHourCap() {
    SetEnv("EXMBO_NET_DIAG_INPUT_BASELINE", "0");
    SetEnv("EXMBO_NET_DIAG_INPUT_CAPTURE_CAP", "100");
    SetEnv("EXMBO_NET_DIAG_INPUT_CAPTURE_HOUR_CAP", "1");
    SetEnv("EXMBO_NET_DIAG_INPUT_STALL_FRAMES", "2");
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagHourCap", "TEST00000", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    const uint64_t base =
        uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    // 16 s of frames, D stepping every 2 s. The settled baseline is 1, so the first D=3 block
    // triggers at 6 s; the next block at 14 s is 8 s later, inside the 10 s cooldown and outside
    // the one-per-hour budget. Both the cooldown and the hour cap must suppress it.
    for (int i = 0; i < 60 * 16; ++i) {
        SanctuaryNetDiagInputFrame frame{};
        frame.ts_ns = base + uint64_t(double(i) * 1e9 / 60.0);
        frame.tick = uint64_t(i);
        frame.serial_gen = 100 + i;
        frame.serial_recv = 99 + i;
        frame.serial_con = 98 + i;
        frame.players = 2;
        frame.impl = 0;
        frame.player = i % 2;
        frame.d_frames = (i / 120) % 4;
        frame.pad_us = 1000;
        frame.gen_us = 10;
        frame.consume_us = 5;
        frame.send_age_us = 4000;
        frame.recv_age_us = 900;
        sanctuary_net_diag_input_frame(&frame);
        if (i % 30 == 29) {
            for (int spin = 0; spin < 2000; ++spin) {
                if (sanctuary_net_diag_input_backlog_for_test() < 512) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sanctuary_net_diag_shutdown();
    SanctuaryNetDiagStats stats{};
    sanctuary_net_diag_stats(&stats);
    if (stats.input_captures != 1) {
        return Fail("the one-per-hour capture budget did not stop the second capture");
    }
    if (stats.input_suppressed == 0) {
        return Fail("the hourly-capped trigger was not counted as suppressed");
    }
    const std::string text = NewestJsonl(dir);
    size_t markers = 0;
    for (size_t pos = 0; (pos = text.find("\"name\":\"capture\"", pos)) != std::string::npos;
         ++pos) {
        ++markers;
    }
    if (markers != stats.input_captures) {
        return Fail("the capture marker count does not match the capture counter");
    }
    std::printf("input-capture-hour-cap-ok captures=%llu suppressed=%llu\n",
                (unsigned long long)stats.input_captures,
                (unsigned long long)stats.input_suppressed);
    return 0;
}

int InputBattleEnd() {
    SetEnv("EXMBO_NET_DIAG_INPUT_BASELINE", "0");
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagBattleEnd", "TEST00000", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    const uint64_t base =
        uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    // 600 calls = 300 per player, so each player's consumed serial has 300 consecutive
    // repeats (the stall detector is per player; the default threshold is 240).
    for (int i = 0; i < 600; ++i) {
        SanctuaryNetDiagInputFrame frame{};
        frame.ts_ns = base + uint64_t(i) * 1000000000ull / 60ull;
        frame.serial_gen = 7; // never advances: the serial-stall end signal
        frame.serial_recv = 7;
        frame.serial_con = 6;
        frame.d_frames = 1;
        frame.players = 2;
        frame.player = i % 2;
        frame.pad_us = 1000;
        frame.gen_us = 10;
        frame.consume_us = 5;
        frame.send_age_us = 4000;
        frame.recv_age_us = 900;
        frame.recv_delta = 1;
        sanctuary_net_diag_input_frame(&frame);
        if (i % 30 == 29) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    // The end flush may still happen in the shutdown drain if the writer had not caught up,
    // so read the counters after shutdown.
    sanctuary_net_diag_shutdown();
    SanctuaryNetDiagStats stats{};
    sanctuary_net_diag_stats(&stats);
    const std::string text = NewestJsonl(dir);
    // A serial stall is an in-band input/stall capture, not the battle end. Only the real
    // shutdown end may write input/battle_end, and it must not carry the serial_stall reason.
    if (text.find("\"name\":\"stall\",\"reason\":\"serial_stall\"") == std::string::npos) {
        return Fail("serial-stall capture was not written as input/stall");
    }
    if (text.find("\"name\":\"battle_end\",\"reason\":\"serial_stall\"") !=
        std::string::npos) {
        return Fail("a transient serial stall wrote a battle_end");
    }
    if (text.find("\"name\":\"battle_end\",\"reason\":\"session_end\"") ==
        std::string::npos) {
        return Fail("the real end after a stall did not write input/battle_end");
    }
    if (stats.input_end_captures != 1) {
        return Fail("the real end after a stall was not the only end capture");
    }
    std::printf("input-battle-end-ok stall=1 end_captures=1\n");
    return 0;
}

int InputStallRecovery() {
    SetEnv("EXMBO_NET_DIAG_INPUT_BASELINE", "0");
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagStallRecovery", "TEST00000", "online")) {
        return Fail("diagnostics did not start (is EXMBO_NET_DIAGNOSTICS=1 set?)");
    }
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);
    const uint64_t base =
        uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
    // 300 stalled frames, then 180 recovered frames. Player 0 only, so the 300 repeats are
    // consecutive for one player (the detector is per player; default threshold 240).
    for (int i = 0; i < 480; ++i) {
        SanctuaryNetDiagInputFrame frame{};
        frame.ts_ns = base + uint64_t(i) * 1000000000ull / 60ull;
        frame.serial_gen = 7;
        frame.serial_recv = 7;
        frame.serial_con = i < 300 ? 6 : 6 + (i - 300) + 1;
        frame.d_frames = 1;
        frame.players = 2;
        frame.player = 0;
        frame.pad_us = 1000;
        frame.gen_us = 10;
        frame.consume_us = 5;
        frame.send_age_us = 4000;
        frame.recv_age_us = 900;
        frame.recv_delta = 1;
        sanctuary_net_diag_input_frame(&frame);
        if (i % 30 == 29) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sanctuary_net_diag_shutdown();
    const std::string text = NewestJsonl(dir);
    auto count = [&](const char* needle) {
        size_t n = 0;
        for (size_t pos = 0; (pos = text.find(needle, pos)) != std::string::npos; ++pos) {
            ++n;
        }
        return n;
    };
    if (count("\"name\":\"stall\"") != 1) {
        return Fail("recovery did not produce exactly one input/stall capture");
    }
    if (count("\"name\":\"battle_end\"") != 1) {
        return Fail("recovery did not produce exactly one input/battle_end");
    }
    if (text.find("\"name\":\"battle_end\",\"reason\":\"session_end\"") ==
        std::string::npos) {
        return Fail("the recovered battle did not end with session_end");
    }
    if (text.find("\"name\":\"battle_end\",\"reason\":\"serial_stall\"") !=
        std::string::npos) {
        return Fail("the recovered battle still ended with serial_stall");
    }
    const size_t stall_pos = text.find("\"name\":\"stall\"");
    const size_t end_pos = text.find("\"name\":\"battle_end\"");
    if (stall_pos == std::string::npos || end_pos == std::string::npos || stall_pos > end_pos) {
        return Fail("input/stall must precede the real input/battle_end");
    }
    const size_t frames_pos = text.find("\"name\":\"battle_end\",\"reason\":\"session_end\",\"frames\":");
    long long end_frames = 0;
    if (frames_pos == std::string::npos ||
        std::sscanf(text.c_str() + frames_pos,
                    "\"name\":\"battle_end\",\"reason\":\"session_end\",\"frames\":%lld",
                    &end_frames) != 1 ||
        end_frames < 100) {
        return Fail("the real end flush did not contain the recovered ring");
    }
    std::printf("input-stall-recovery-ok stall=1 battle_end=1 frames=%lld\n", end_frames);
    return 0;
}

} // namespace
#endif // RD_TESTING

int Bench() {
    volatile int sink = 0;
    constexpr int iterations = 50000000;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < iterations; ++i) {
        sink += sanctuary_net_diag_enabled();
    }
    const auto end = std::chrono::steady_clock::now();
    const double ns = std::chrono::duration<double, std::nano>(end - start).count() / iterations;
    std::printf("enabled() calls=%d sink=%d ns_per_call=%.3f\n", iterations, int(sink), ns);
    return 0;
}

} // namespace

#ifdef RD_TESTING
// The smart-delay store checks page write permission before the one aligned store. Exercise the
// parser on a real writable page, a read-only page and an unmapped address.
static int GuestWritableMapped(uintptr_t address, uint64_t size) {
    (void)size;
    return address >= 0x1000; // the fixture's low page stands in for "unmapped"
}

static int GuestWritable() {
    static unsigned char buffer[64] = {};
    runtime_rollback_diag_test_set_mapped(GuestWritableMapped);
    if (runtime_rollback_diag_test_writable((uintptr_t)buffer, sizeof(buffer)) != 1) {
        return 1;
    }
#ifndef _WIN32
    const long page = sysconf(_SC_PAGESIZE);
    void* ro = mmap(nullptr, static_cast<size_t>(page), PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS,
                    -1, 0);
    if (ro == MAP_FAILED) {
        return 2;
    }
    const int writable = runtime_rollback_diag_test_writable((uintptr_t)ro, 8);
    munmap(ro, static_cast<size_t>(page));
    if (writable != 0) {
        return 3;
    }
#endif
    if (runtime_rollback_diag_test_writable(0x10, 4) != 0) {
        return 4;
    }
    std::printf("guest-writable-ok\n");
    return 0;
}
#endif
/* R3 N1: the recorded real call pattern. Both instances of the 133719-n2 run report
 * execute: N, update: 0, slot_a: N, slot_b: N, so the desync check must sample from the
 * objects the slot hooks see; requiring the Update self made it inert. This drives Execute and
 * both slot hooks for 600 consumed frames, never calls Update, and asserts the sample and
 * state_hash cadences. */
int DesyncHooks() {
    if (const int rc = StartForRollback("DesyncHooks")) {
        return rc;
    }
    FakeImage image = MakeFakeImage();
    if (!image.data) {
        return Fail("cannot allocate the fake image");
    }
    std::memset(image.data + kExecOff, 0x90, 0x20);
    image.data[kExecOff] = 0xc3; // ret
    RegisterFakeTitle(image.data);
    if (runtime_rollback_diag_install(image.data, kFakeImageSize, "TEST18683") != 1) {
        FreeFakeImage(image);
        return Fail("the synthetic title did not install");
    }
    runtime_desync_test_set_force_digest(1);
    runtime_rollback_diag_test_set_state_every(60);
    EstablishPeer();
    sanctuary_net_diag_peer_sample(0x0100007f, 0x8f89, 60, 6000, 59, 5900, 1.5, 1, 4000, 1000);

    std::vector<unsigned char> self(0x4100, 0);
    std::vector<unsigned char> self_a(0x4100, 0);
    std::vector<unsigned char> self_b(0x4100, 0);
    std::vector<unsigned char> input(0x4100, 0);
    // The two GetKeyBlockSlot input objects: +0x08 is the consumed-cursor pointer, +0x10 the
    // generated-serial pointer (the two fields the check reads).
    std::vector<unsigned char> slot_a(0x4100, 0);
    std::vector<unsigned char> slot_b(0x4100, 0);
    std::vector<unsigned char> cursor_a(8, 0);
    std::vector<unsigned char> cursor_b(8, 0);
    std::vector<unsigned char> gen_a(8, 0);
    std::vector<unsigned char> gen_b(8, 0);
    const uintptr_t players = uintptr_t(input.data() + 0x100);
    StoreQ(self.data() + 0x10, uintptr_t(input.data()));
    StoreQ(self.data() + 0x4028, players);
    StoreQ(self.data() + 0x4030, players + 8);
    // GetKeyBlockSlot's self+0x08 is the slot's input object; that object holds the cursor and
    // generated-serial pointers at +0x08/+0x10 (the same shape HookUnknownRecv models).
    StoreQ(self_a.data() + 0x08, uintptr_t(slot_a.data()));
    StoreQ(self_b.data() + 0x08, uintptr_t(slot_b.data()));
    StoreQ(slot_a.data() + 0x08, uintptr_t(cursor_a.data()));
    StoreQ(slot_a.data() + 0x10, uintptr_t(gen_a.data()));
    StoreQ(slot_b.data() + 0x08, uintptr_t(cursor_b.data()));
    StoreQ(slot_b.data() + 0x10, uintptr_t(gen_b.data()));

    using ExecFn = void (*)(void*);
    using SlotFn = void* (*)(void*, uint32_t);
    auto exec = reinterpret_cast<ExecFn>(LoadQ(image.data + kVtExec));
    auto slot_a_fn = reinterpret_cast<SlotFn>(LoadQ(image.data + kVtA));
    auto slot_b_fn = reinterpret_cast<SlotFn>(LoadQ(image.data + kVtB));

    constexpr int kFrames = 600;
    for (int i = 0; i < kFrames; ++i) {
        const uint32_t generated = uint32_t(i) + 4; // Execute is ahead of the consumed cursor by D
        std::memcpy(input.data(), &generated, sizeof(generated));
        std::memcpy(gen_a.data(), &generated, sizeof(generated));
        std::memcpy(gen_b.data(), &generated, sizeof(generated));
        cursor_a[0] = static_cast<unsigned char>(i & 0xff);
        cursor_b[0] = static_cast<unsigned char>(i & 0xff);
        exec(self.data());
        (void)slot_a_fn(self_a.data(), 0);
        (void)slot_b_fn(self_b.data(), 0);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const uint32_t state_samples = runtime_rollback_diag_test_state_samples();
    const int coverage = runtime_desync_test_impl_coverage();
    sanctuary_net_diag_shutdown();
    FreeFakeImage(image);

    const std::string text = NewestJsonl(std::getenv("EXMBO_USER_DIR"));
    const std::string cat = "\"cat\":\"desync\"";
    const std::string sample_row = "\"cat\":\"desync\",\"name\":\"sample\"";
    int samples = 0;
    for (size_t at = text.find(cat); at != std::string::npos; at = text.find(cat, at + 1)) {
        if (text.compare(at, sample_row.size(), sample_row) == 0) ++samples;
    }
    const bool refused = text.find("\"cat\":\"desync\",\"name\":\"refused\"") != std::string::npos;
    if (refused) {
        return Fail("the real call pattern (no Update hook) refused the desync samples");
    }
    // Frame 0 starts the session (the sample at index 0 is not emitted), so 600 frames at 60
    // give indices 60..540: nine rows.
    if (samples != 9) {
        std::printf("desync-hooks: expected 9 desync/sample rows for 600 frames at 60, got %d\n",
                    samples);
        return 1;
    }
    if (text.find("\"name\":\"sample\",\"frame\":540") == std::string::npos) {
        return Fail("the last desync/sample row is not at consumed frame 540");
    }
    if (text.find("\"name\":\"sample\",\"frame\":256") != std::string::npos ||
        text.find("\"name\":\"sample\",\"frame\":0,") != std::string::npos) {
        return Fail("the desync/sample cadence is not the linear consumed serial");
    }
    // R3 C4: the sampler's label is the linear consumed serial. In this drive the cursor byte
    // is index & 0xff and serial_gen is index + 4, so a label of 540 is neither (544, 28).
    const int32_t state_label = runtime_rollback_diag_test_last_state_serial();
    if (state_label != 540) {
        std::printf("desync-hooks: state_hash label %d is not the linear serial 540\n",
                    state_label);
        return 1;
    }
    if (state_label % 60 != 0) {
        return Fail("the state_hash label is not the linear consumed serial cadence");
    }
    if (state_samples != 10) {
        std::printf("desync-hooks: expected 10 state_hash samples for 600 frames at 60, got %u\n",
                    state_samples);
        return 1;
    }
    if (coverage != 2) {
        std::printf("desync-hooks: expected the two slot-hook input objects, got %d\n", coverage);
        return 1;
    }
    std::printf("desync-hooks-ok samples=%d state=%u impls=%d\n", samples, state_samples,
                coverage);
    return 0;
}
// Split/route rows through the real writer: the transport's field builder
// (P2PSplitLog::FormatFields) and sanctuary_net_diag_peer_event must produce rows a tester can
// read, carrying the battle frame and aliases only - never the endpoint, the member id or a key.
int SplitRows() {
    const char* dir = std::getenv("EXMBO_USER_DIR");
    if (!dir || !*dir) {
        return Fail("EXMBO_USER_DIR is required");
    }
    if (!sanctuary_net_diag_start(dir, "NetDiagSplitRows", "CUSA00000", "online")) {
        return Fail("diagnostics did not start");
    }
    // A frame must not report a battle frame before the game produced one.
    if (sanctuary_net_diag_battle_frame() != -1) {
        return Fail("battle frame is not -1 before the first input frame");
    }
    SanctuaryNetDiagInputFrame frame{};
    frame.serial_gen = 500;
    frame.d_frames = 4;
    frame.serial_con = 240;
    frame.players = 4;
    frame.impl = 0;
    frame.player = 2;
    if (sanctuary_net_diag_local_seat() != -1) {
        return Fail("local seat is not -1 before the first input frame");
    }
    sanctuary_net_diag_input_frame(&frame);
    if (sanctuary_net_diag_local_seat() != 2) {
        return Fail("the local seat is not the player argument of the input frame");
    }
    if (sanctuary_net_diag_battle_frame() != 496) {
        return Fail("the battle frame is not the linear consumed serial (serial_gen - d_frames)");
    }

    // The real source: the split log's own state machine decides, FormatFields builds the row.
    P2PSplitLog::Peer peer{};
    P2PSplitLog::Observed seed{};
    seed.present = true;
    seed.battle_active = true;
    seed.silence_ms = 16;
    (void)P2PSplitLog::Observe(peer, seed, 1000, 496);
    seed.route = 1;
    seed.relay = 9;
    P2PSplitLog::Result routed = P2PSplitLog::Observe(peer, seed, 2000, 496);
    seed.silence_ms = 1600;
    P2PSplitLog::Result out = P2PSplitLog::Observe(peer, seed, 3000, 496);
    seed.silence_ms = 16;
    P2PSplitLog::Result back = P2PSplitLog::Observe(peer, seed, 4000, 496);
    if (routed.count != 1 || out.count != 2 || back.count != 2) {
        return Fail("the split log did not produce the expected episodes");
    }

    const std::string member_alias = sanctuary_net_diag_alias("member", 7);
    const std::string relay_alias = sanctuary_net_diag_alias("member", 9);
    const uint32_t peer_addr = 0x0100007f; // 127.0.0.1
    const uint16_t peer_port = 0x8f89;
    const auto emit = [&](const char* name, const P2PSplitLog::Event& event) {
        const std::string fields =
            P2PSplitLog::FormatFields(event, member_alias, relay_alias);
        sanctuary_net_diag_peer_event("p2p", name, peer_addr, peer_port, fields.c_str());
    };
    // The addendum rows (R2 condition): the battle-start roster and a relay expiry, through the
    // same builders the transport and the matching2 glue call, with the same privacy canaries.
    const std::string roster = member_alias + "," + relay_alias + "," +
                               sanctuary_net_diag_alias("member", 8) + "," +
                               sanctuary_net_diag_alias("member", 6);
    sanctuary_net_diag_event(
        "p2p", "battle_roster",
        P2PSplitLog::FormatBattleRoster(1, 2, 4, true, member_alias, roster, 496).c_str());
    sanctuary_net_diag_event(
        "signaling", "relay_expired",
        P2PSplitLog::FormatRelayExpired("grant", member_alias, relay_alias, member_alias).c_str());
    emit("route", routed.events[0]);
    emit("blackout", out.events[0]);
    emit("split", out.events[1]);
    emit("blackout", back.events[0]);
    emit("split", back.events[1]);
    // The desync row family through the same writer and the real receive path (fresh R2
    // condition): one local sample, one remote sample with a different hash, so the product
    // decides "mismatch" and sanctuary_net_diag_peer_event has to alias the endpoint.
    runtime_desync_test_reset();
    runtime_desync_test_enable();
    runtime_desync_test_add_sample(120, 0x11223344u);
    {
        uint8_t body[EXMBO_DESYNC_BODY_SIZE];
        std::memset(body, 0, sizeof(body));
        const uint16_t seq = 1, frame_lo = 120, kinds = EXMBO_DESYNC_KIND_V1;
        const uint8_t layout = EXMBO_DESYNC_LAYOUT_VER, title = 0;
        const uint32_t hash = 0xdeadbeefu;
        std::memcpy(body + 0, &seq, 2);
        std::memcpy(body + 2, &frame_lo, 2);
        std::memcpy(body + 4, &kinds, 2);
        std::memcpy(body + 6, &layout, 1);
        std::memcpy(body + 7, &title, 1);
        std::memcpy(body + 8, &hash, 4);
        (void)runtime_desync_rx(7, peer_addr, peer_port, body, sizeof(body));
    }
    // The writer's own alias for that endpoint, read while diagnostics are still enabled (the
    // alias accessor is a no-op once they stop).
    const std::string desync_peer = sanctuary_net_diag_alias(
        "peer", (static_cast<uint64_t>(peer_addr) << 16) | peer_port);
    sanctuary_net_diag_shutdown();

    const std::string text = NewestJsonl(dir);
    if (text.empty()) {
        return Fail("no diagnostics file was written");
    }
    if (text.find("\"cat\":\"p2p\",\"name\":\"route\"") == std::string::npos ||
        text.find("\"cat\":\"p2p\",\"name\":\"blackout\"") == std::string::npos ||
        text.find("\"cat\":\"p2p\",\"name\":\"split\"") == std::string::npos) {
        return Fail("the split/route rows did not reach the file");
    }
    if (text.find("\"member\":\"" + member_alias + "\"") == std::string::npos) {
        return Fail("the member alias is missing from the rows");
    }
    if (text.find("\"relay\":\"" + relay_alias + "\"") == std::string::npos) {
        return Fail("the relay alias is missing from the relayed rows");
    }
    if (text.find("\"frame\":496") == std::string::npos) {
        return Fail("the battle frame is missing from the rows");
    }
    if (text.find("\"name\":\"battle_roster\"") == std::string::npos ||
        text.find("\"pos_matches_pad\":0") == std::string::npos ||
        text.find("\"members\":4") == std::string::npos ||
        text.find("\"self_pos\":2") == std::string::npos ||
        text.find("\"order\":\"server\"") == std::string::npos) {
        return Fail("the battle-start roster row is missing or does not name seat vs order");
    }
    if (text.find("\"name\":\"relay_expired\"") == std::string::npos ||
        text.find("\"kind\":\"grant\"") == std::string::npos) {
        return Fail("the relay-expiry row is missing");
    }
    if (text.find("\"kind\":\"blackout\"") == std::string::npos ||
        text.find("\"state\":\"end\"") == std::string::npos ||
        text.find("\"length_ms\":2600") == std::string::npos) {
        return Fail("the split row does not name its episode, state and length");
    }
    // The desync row family (fresh R2 condition): the row exists and its peer is the writer's
    // salted alias of the endpoint, not the endpoint itself.
    if (text.find("\"cat\":\"desync\",\"name\":\"mismatch\"") == std::string::npos) {
        return Fail("the desync mismatch row did not reach the file");
    }
    if (desync_peer.empty() ||
        text.find("\"cat\":\"desync\",\"name\":\"mismatch\",\"peer\":\"" + desync_peer + "\"") ==
            std::string::npos) {
        return Fail("the desync row does not carry the aliased peer");
    }
    // Privacy canaries: the endpoint, the raw member ids and any key material must be absent.
    if (text.find("7f000001") != std::string::npos || text.find("7F000001") != std::string::npos ||
        text.find("8f89") != std::string::npos || text.find("8F89") != std::string::npos) {
        return Fail("a raw endpoint reached the file");
    }
    if (text.find("\"member\":\"7\"") != std::string::npos ||
        text.find("\"relay\":\"9\"") != std::string::npos) {
        return Fail("a raw member id reached the file");
    }
    if (text.find("\"addr\"") != std::string::npos || text.find("\"port\"") != std::string::npos ||
        text.find("\"key\"") != std::string::npos) {
        return Fail("an address/port/key field exists in a split row");
    }
    if (sanctuary_net_diag_battle_frame() != -1 || sanctuary_net_diag_local_seat() != -1) {
        return Fail("the battle frame/seat did not reset when diagnostics stopped");
    }
    std::printf("split-rows-ok rows=8\n");
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--bench") == 0) {
        return Bench();
    }
    if (argc > 1 && std::strcmp(argv[1], "--off-check") == 0) {
        return OffCheck();
    }
    if (argc > 1 && std::strcmp(argv[1], "--refused-dir") == 0) {
        return RefusedDir();
    }
    if (argc > 1 && std::strcmp(argv[1], "--refusal-token") == 0) {
        return RefusalTokens();
    }
    if (argc > 1 && std::strcmp(argv[1], "--saturate") == 0) {
        return Saturate();
    }
    if (argc > 1 && std::strcmp(argv[1], "--cap") == 0) {
        return CapProbe();
    }
    if (argc > 1 && std::strcmp(argv[1], "--input-records") == 0) {
        return InputRecords();
    }
    if (argc > 1 && std::strcmp(argv[1], "--rollback-refuse") == 0) {
        return RollbackRefuse();
    }
#ifdef RD_TESTING
    if (argc > 1 && std::strcmp(argv[1], "--rollback-title-refuse") == 0) {
        return RollbackTitleRefuse();
    }
    if (argc > 1 && std::strcmp(argv[1], "--rollback-vtable-refuse") == 0) {
        return RollbackVtableRefuse();
    }
    if (argc > 1 && std::strcmp(argv[1], "--rollback-positive") == 0) {
        return RollbackPositive();
    }
    if (argc > 1 && std::strcmp(argv[1], "--rollback-2p") == 0) {
        return RollbackTwoPlayers();
    }
    if (argc > 1 && std::strcmp(argv[1], "--boot-linked-layout") == 0) {
        return BootLinkedLayout();
    }
    if (argc > 1 && std::strcmp(argv[1], "--input-ring-stress") == 0) {
        return InputRingStress();
    }
    if (argc > 1 && std::strcmp(argv[1], "--input-flight") == 0) {
        return InputFlight();
    }
    if (argc > 1 && std::strcmp(argv[1], "--hook-menu-gate") == 0) {
        return HookMenuGate();
    }
    if (argc > 1 && std::strcmp(argv[1], "--hook-single-local") == 0) {
        return HookSingleLocal();
    }
    if (argc > 1 && std::strcmp(argv[1], "--battle-peer-rate") == 0) {
        return BattlePeerRate();
    }
    if (argc > 1 && std::strcmp(argv[1], "--battle-established-peer") == 0) {
        return BattleEstablishedPeer();
    }
    if (argc > 1 && std::strcmp(argv[1], "--battle-observed-endpoint") == 0) {
        return BattleObservedEndpoint();
    }
    if (argc > 1 && std::strcmp(argv[1], "--writer-flush-visible") == 0) {
        return WriterFlushVisible();
    }
    if (argc > 1 && std::strcmp(argv[1], "--input-two-battles") == 0) {
        return TwoBattles();
    }
    if (argc > 1 && std::strcmp(argv[1], "--input-trigger-calibration") == 0) {
        return InputTriggerCalibration();
    }
    if (argc > 1 && std::strcmp(argv[1], "--input-recv-gap-4p") == 0) {
        return InputRecvGap4P();
    }
    if (argc > 1 && std::strcmp(argv[1], "--battle-teardown-end") == 0) {
        return BattleTeardownEnd();
    }
    if (argc > 1 && std::strcmp(argv[1], "--battle-teardown-delayed-writer") == 0) {
        return BattleTeardownDelayedWriter();
    }
    if (argc > 1 && std::strcmp(argv[1], "--hook-serial-stall") == 0) {
        return HookSerialStall();
    }
    if (argc > 1 && std::strcmp(argv[1], "--hook-dedup-tick") == 0) {
        return HookDedupTick();
    }
    if (argc > 1 && std::strcmp(argv[1], "--hook-execute-update") == 0) {
        return HookExecuteUpdate();
    }
    if (argc > 1 && std::strcmp(argv[1], "--desync-hooks") == 0) {
        return DesyncHooks();
    }
    if (argc > 1 && std::strcmp(argv[1], "--hook-unknown-recv") == 0) {
        return HookUnknownRecv();
    }
    if (argc > 1 && std::strcmp(argv[1], "--hook-recv-site") == 0) {
        return HookRecvSite();
    }
    if (argc > 1 && std::strcmp(argv[1], "--hook-recv-site-fail") == 0) {
        return HookRecvSiteFail();
    }
    if (argc > 1 && std::strcmp(argv[1], "--input-capture-hour-cap") == 0) {
        return InputCaptureHourCap();
    }
    if (argc > 1 && std::strcmp(argv[1], "--input-battle-end") == 0) {
        return InputBattleEnd();
    }
    if (argc > 1 && std::strcmp(argv[1], "--writer-stall") == 0) {
        return WriterStall();
    }
    if (argc > 1 && std::strcmp(argv[1], "--input-stall-recovery") == 0) {
        return InputStallRecovery();
    }
    if (argc > 1 && std::strcmp(argv[1], "--guest-writable") == 0) {
        return GuestWritable();
    }
    if (argc > 1 && std::strcmp(argv[1], "--split-rows") == 0) {
        return SplitRows();
    }
#endif
    return RunSession(argc > 0 ? argv[0] : "net-diag-test");
}
