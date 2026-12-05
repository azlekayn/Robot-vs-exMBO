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
        } else {
            std::fprintf(stderr,
                         "usage: win-net-upnp-map --tcp N --udp N --p2p N "
                         "[--lease S] [--renew S] [--wait-ms N] [--external A.B.C.D]\n");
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
    while (std::chrono::steady_clock::now() < deadline) {
        const std::string state = UpnpMap::StateName();
        if (state != "searching") break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    const std::string state = UpnpMap::StateName();
    // The gate's fake IGD answers GetExternalIPAddress; the mapper must publish that address so
    // gvnet-server can hand it to internet peers without a second discovery.
    const std::string external = UpnpMap::ExternalIp();
    std::printf("W5c: state=%s tcp=%d udp=%d p2p=%d lease=%u renew=%u external=%s\n",
                state.c_str(), tcp, udp, p2p, lease, renew, external.c_str());
    // Let the renew timer fire at least once before stopping.
    std::this_thread::sleep_for(std::chrono::seconds(renew + 1));
    UpnpMap::Stop();
    const std::string cleared = UpnpMap::ExternalIp();
    std::printf("W5c: done state=%s external=%s\n", UpnpMap::StateName(), cleared.c_str());
    std::fflush(stdout);
#ifdef _WIN32
    WSACleanup();
#endif
    const bool ok = expect_refused
                        ? state == "refused" && cleared.empty()
                        : state == "mapped" && external == expect_external && cleared.empty();
    return ok ? 0 : 1;
}
