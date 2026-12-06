// SPDX-License-Identifier: GPL-2.0-or-later
// Wine gate case W5c: the real host mapper (server/upnp_map.cpp) against the recording fake IGD.
//
// Starts the mapper with a short lease/renew so the gate sees the initial mappings and at least
// one renewal, then stops it and checks that the same mappings were deleted. The gate compares
// the recorder's SOAP fields with the ports passed here.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "upnp_map.h"

#ifdef _WIN32
#include <winsock2.h>
#endif

int main(int argc, char** argv) {
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::fprintf(stderr, "win-net-upnp-map: WSAStartup failed\n");
        return 2;
    }
#endif
    int tcp = 0, udp = 0, p2p = 0;
    unsigned lease = 2;
    unsigned renew = 1;
    int wait_ms = 8000;
    std::string expect_external = "203.0.113.7";
    bool expect_refused = false;
    bool expect_retry = false;
    bool expect_cleared = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--tcp") && i + 1 < argc) {
            tcp = std::stoi(argv[++i]);
        } else if (!std::strcmp(argv[i], "--udp") && i + 1 < argc) {
            udp = std::stoi(argv[++i]);
        } else if (!std::strcmp(argv[i], "--p2p") && i + 1 < argc) {
            p2p = std::stoi(argv[++i]);
        } else if (!std::strcmp(argv[i], "--lease") && i + 1 < argc) {
            lease = static_cast<unsigned>(std::stoul(argv[++i]));
        } else if (!std::strcmp(argv[i], "--renew") && i + 1 < argc) {
            renew = static_cast<unsigned>(std::stoul(argv[++i]));
        } else if (!std::strcmp(argv[i], "--wait-ms") && i + 1 < argc) {
            wait_ms = std::stoi(argv[++i]);
        } else if (!std::strcmp(argv[i], "--external") && i + 1 < argc) {
            expect_external = argv[++i];
        } else if (!std::strcmp(argv[i], "--expect-refused")) {
            expect_refused = true;
        } else if (!std::strcmp(argv[i], "--expect-retry")) {
            expect_retry = true;
        } else if (!std::strcmp(argv[i], "--expect-cleared-after-failure")) {
            expect_cleared = true;
        } else {
            std::fprintf(stderr,
                         "usage: win-net-upnp-map --tcp N --udp N --p2p N "
                         "[--lease S] [--renew S] [--wait-ms N] [--external A.B.C.D] "
                         "[--expect-refused] [--expect-retry] "
                         "[--expect-cleared-after-failure]\n");
            return 2;
        }
    }
    if (tcp <= 0 || udp <= 0 || p2p <= 0) {
        std::fprintf(stderr, "win-net-upnp-map: --tcp/--udp/--p2p are required\n");
        return 2;
    }

    // The fake IGD answers a TEST-NET address; allow it only in this gate.
    UpnpMap::Start(tcp, udp, p2p, lease, renew, true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
    // A retry run first sees refused/no_router with a countdown, then mapped on a later attempt.
    bool saw_retry = false;
    // Refresh run: publish a public IP, then the fake IGD fails the next GetExternalIPAddress
    // and the mapper must withdraw the stale address.
    bool saw_public = false;
    bool saw_cleared = false;
    std::string published;
    while (std::chrono::steady_clock::now() < deadline) {
        const std::string state = UpnpMap::StateName();
        if (UpnpMap::RetryInSeconds() > 0) saw_retry = true;
        if (expect_cleared) {
            const std::string current = UpnpMap::ExternalIp();
            if (!current.empty()) {
                published = current;
                saw_public = true;
            } else if (saw_public) {
                saw_cleared = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        if (state == "mapped" || (!expect_retry && state != "searching")) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    const std::string state = UpnpMap::StateName();
    // The gate's fake IGD answers GetExternalIPAddress; the mapper must publish that address so
    // gvnet-server can hand it to internet peers without a second discovery.
    const std::string external = UpnpMap::ExternalIp();
    std::printf("W5c: state=%s tcp=%d udp=%d p2p=%d lease=%u renew=%u external=%s\n",
                state.c_str(), tcp, udp, p2p, lease, renew, external.c_str());
    if (expect_cleared) {
        std::printf("W5c: published=%s public_seen=%d cleared=%d\n", published.c_str(),
                    saw_public ? 1 : 0, saw_cleared ? 1 : 0);
    }
    // Let the renew timer fire at least once before stopping.
    std::this_thread::sleep_for(std::chrono::seconds(renew + 1));
    UpnpMap::Stop();
    const std::string cleared = UpnpMap::ExternalIp();
    std::printf("W5c: done state=%s external=%s\n", UpnpMap::StateName(), cleared.c_str());
    std::fflush(stdout);
#ifdef _WIN32
    WSACleanup();
#endif
    const bool ok =
        expect_refused
            ? state == "refused" && cleared.empty()
            : expect_cleared
                  ? state == "mapped" && saw_public && saw_cleared && published == expect_external &&
                        cleared.empty() && (!expect_retry || saw_retry)
                  : state == "mapped" && external == expect_external && cleared.empty() &&
                        (!expect_retry || saw_retry);
    return ok ? 0 : 1;
}
