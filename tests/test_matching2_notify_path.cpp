// SPDX-License-Identifier: GPL-2.0-or-later
// K17 call-site invariant: the ShadNet reader/reply thread must never start a peer handshake.
//
// A handshake start resolves the peer endpoint with RequestSignalingInfos. The reply to that
// request is delivered by the ShadNet reader thread, which is the same thread that would be
// waiting, so an inline start always waits its whole budget and then uses the room-copy fallback:
// every join paid exactly +1.0 s (2026-12-14 internet-test analysis, K17).
//
// tests/test_matching2_restart_queue.cpp proves the queue; it cannot see the call sites. This
// test enumerates every call site in the two matching2 sources (population, not one example):
//   * np_matching2_mm.cpp (all reader/reply callbacks) must contain no blocking start at all;
//   * in np_matching2_signaling.cpp the only place a start/refresh is called is the handshake
//     worker Matching2HandshakeThreadMain, and the room-entry helper only enqueues.
// It is a source invariant on purpose: the alternative would link the whole network module into a
// unit test. It fails on exactly the regression K17 was.
#include <cctype>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

namespace {

constexpr const char* kMm =
    "gpu/bbnet/shadps4/core/libraries/np/np_matching2/np_matching2_mm.cpp";
constexpr const char* kSignaling =
    "gpu/bbnet/shadps4/core/libraries/np/np_matching2/np_matching2_signaling.cpp";

std::vector<std::string> ReadLines(const char* path, bool* ok) {
    std::ifstream in(path);
    if (!in) {
        std::printf("FAIL cannot read %s\n", path);
        *ok = false;
        return {};
    }
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) lines.push_back(line);
    *ok = true;
    return lines;
}

std::string Trimmed(const std::string& line) {
    size_t first = 0;
    while (first < line.size() && std::isspace(static_cast<unsigned char>(line[first]))) ++first;
    return line.substr(first);
}

bool IsComment(const std::string& line) {
    const std::string t = Trimmed(line);
    return t.rfind("//", 0) == 0 || t.rfind("*", 0) == 0 || t.rfind("/*", 0) == 0;
}

// A line that starts in column 0 and opens a function body/new scope owner in this codebase's
// style: `void Name(...) {`, `static void Name(...)`, `Error CmdX(...) {`. A `}` in column 0 ends
// the current top-level function.
bool IsTopLevelOpener(const std::string& line) {
    if (line.empty()) return false;
    const char c = line[0];
    if (c == ' ' || c == '\t' || c == '#' || c == '}' || c == '/' || c == '*') return false;
    return line.find('(') != std::string::npos;
}

// The top-level function each call site belongs to, as a whole population: every line is visited,
// every occurrence of `needle` outside comments is attributed to the current function.
struct Site {
    int line = 0;
    std::string function;
    std::string text;
};

std::vector<Site> CallSites(const std::vector<std::string>& lines, const std::string& needle) {
    std::vector<Site> out;
    std::string current;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string& line = lines[i];
        if (!line.empty() && line[0] == '}') current.clear();
        if (IsTopLevelOpener(line)) {
            current = Trimmed(line);
            continue; // the definition/declaration itself is not a call
        }
        if (IsComment(line)) continue;
        size_t at = 0;
        while ((at = line.find(needle, at)) != std::string::npos) {
            out.push_back({static_cast<int>(i + 1), current, Trimmed(line)});
            at += needle.size();
        }
    }
    return out;
}

bool IsWorker(const std::string& function) {
    return function.find("Matching2HandshakeThreadMain") != std::string::npos;
}

} // namespace

int main() {
    int failures = 0;
    bool ok = false;
    const auto mm = ReadLines(kMm, &ok);
    if (!ok) return 1;
    const auto sig = ReadLines(kSignaling, &ok);
    if (!ok) return 1;

    // 1. The reader/reply callbacks (all of np_matching2_mm.cpp) must not start a handshake or
    //    refresh an endpoint: both resolve with RequestSignalingInfos and both would block the
    //    thread whose reply they are waiting for.
    for (const char* blocking : {"StartMatching2PeerHandshake(", "RefreshMatching2MemberEndpoint("}) {
        for (const auto& site : CallSites(mm, blocking)) {
            std::printf("FAIL %s:%d calls the blocking %s from '%s'\n", kMm, site.line, blocking,
                        site.function.c_str());
            ++failures;
        }
    }
    // 2. ... and the two reader-thread entry points must hand the start to the worker: the
    //    room-entry completion uses only-enqueues helper, the member-joined callback enqueues.
    int dispatch_sites = 0, member_join_sites = 0;
    for (const auto& site : CallSites(mm, "StartMatching2SignalingForRoomPeers(")) {
        if (site.function.find("DispatchRequestComplete") != std::string::npos) ++dispatch_sites;
    }
    for (const auto& site : CallSites(mm, "QueueMatching2PeerHandshakeRestart(")) {
        if (site.function.find("HandleRoomEvent") != std::string::npos) ++member_join_sites;
    }
    if (dispatch_sites < 1 || member_join_sites < 1) {
        std::printf("FAIL %s must queue the handshake start from DispatchRequestComplete and "
                    "HandleRoomEvent (found %d and %d)\n",
                    kMm, dispatch_sites, member_join_sites);
        ++failures;
    }

    // 3. In the signaling TU the blocking calls exist, and only the worker may run them.
    for (const char* blocking : {"StartMatching2PeerHandshake(", "RefreshMatching2MemberEndpoint("}) {
        const auto sites = CallSites(sig, blocking);
        if (sites.empty()) {
            std::printf("FAIL %s no longer calls %s at all (the worker drain is gone?)\n",
                        kSignaling, blocking);
            ++failures;
        }
        for (const auto& site : sites) {
            if (!IsWorker(site.function)) {
                std::printf("FAIL %s:%d calls the blocking %s from '%s' (worker only)\n",
                            kSignaling, site.line, blocking, site.function.c_str());
                ++failures;
            }
        }
    }
    // 4. The room-entry helper is the reader-thread path: it enqueues, it never starts.
    {
        std::string current;
        int queued = 0;
        int started = 0;
        for (size_t i = 0; i < sig.size(); ++i) {
            const std::string& line = sig[i];
            if (!line.empty() && line[0] == '}') current.clear();
            if (IsTopLevelOpener(line)) {
                current = Trimmed(line);
                continue;
            }
            if (IsComment(line)) continue;
            if (current.find("StartMatching2SignalingForRoomPeers") == std::string::npos) continue;
            if (line.find("QueueMatching2PeerHandshakeRestart(") != std::string::npos) ++queued;
            if (line.find("StartMatching2PeerHandshake(") != std::string::npos) ++started;
        }
        if (queued == 0 || started != 0) {
            std::printf("FAIL StartMatching2SignalingForRoomPeers must only enqueue (queued=%d "
                        "started=%d)\n",
                        queued, started);
            ++failures;
        }
    }

    if (failures) {
        std::printf("%d matching2 notify-path check(s) failed\n", failures);
        return 1;
    }
    std::puts("matching2 notify-path test: ok");
    return 0;
}
