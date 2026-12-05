// SPDX-License-Identifier: GPL-2.0-or-later
// Wine gate case W5: drive the module's real UPnP client (DESIGN §9.2).
//
// With EXMBO_UPNP=0 the client must return without starting discovery, so the fake IGD
// recorder on UDP 1900 sees nothing. With EXMBO_UPNP=1 the same binary acts as the positive
// control: discovery sends an SSDP M-SEARCH and, once a fake IGD answers, AddMapping issues the
// SOAP request. The gate script asserts both the recorder counts and the process output.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "core/emulator_settings.h"
#include "core/libraries/network/net_upnp.h"

#ifdef _WIN32
#include <winsock2.h>
#endif

int main(int argc, char** argv) {
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::fprintf(stderr, "win-net-upnp: WSAStartup failed\n");
        return 2;
    }
#endif
    unsigned port = 0;
    int wait_ms = 2500;
    bool map = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--map") && i + 1 < argc) {
            map = true;
            port = static_cast<unsigned>(std::stoul(argv[++i]));
        } else if (!std::strcmp(argv[i], "--wait-ms") && i + 1 < argc) {
            wait_ms = std::stoi(argv[++i]);
        } else {
            std::fprintf(stderr, "usage: win-net-upnp [--map PORT] [--wait-ms N]\n");
            return 2;
        }
    }

    std::printf("W5: upnp_enabled=%d\n", EmulatorSettings.IsUPnPEnabled() ? 1 : 0);
    auto& upnp = Libraries::Net::UPnPClient::Instance();
    upnp.SetP2PFeaturesEnabled(true);
    upnp.Start();
    const bool ready = upnp.WaitReady(wait_ms);
    std::printf("W5: ready=%d available=%d external=%s\n", ready ? 1 : 0,
                upnp.IsAvailable() ? 1 : 0, upnp.GetExternalIpString().c_str());
    if (map && ready) {
        upnp.AddMapping(static_cast<u16>(port));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        upnp.RemoveMapping(static_cast<u16>(port));
        std::printf("W5: mapped=%u external_port=%u\n", port, upnp.GetExternalPort());
    }
    upnp.Shutdown();
    std::printf("W5: done\n");
#ifdef _WIN32
    WSACleanup();
#endif
    return ready || !map ? 0 : 1;
}
