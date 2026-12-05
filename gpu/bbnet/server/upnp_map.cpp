// SPDX-License-Identifier: GPL-2.0-or-later

#include "upnp_map.h"

#include "public_addr.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <miniupnpc.h>
#include <upnpcommands.h>
#include <upnperrors.h>

#include "core/libraries/network/net_upnp_bounds.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

namespace UpnpMap {
namespace {

using Libraries::Net::UPnPBounds::FetchDescription;
using Libraries::Net::UPnPBounds::IsWellFormedXml;
using Libraries::Net::UPnPBounds::kMaxCandidates;
using Libraries::Net::UPnPBounds::ParseHttpUrl;
using Libraries::Net::UPnPBounds::ValidDeviceStrings;

// The status values are read by the HTTP thread while the mapper runs.
enum State : int { kOff = 0, kSearching, kMapped, kNoRouter, kRefused };

// UPnP AddPortMapping error 718: the port/protocol already has a mapping.
constexpr int kConflictInMappingEntry = 718;

std::atomic<int> g_state{kOff};
std::thread g_thread;
std::atomic<bool> g_stop{false};

// Published to the member/signaling serializers by ExternalIp(). The mapper thread owns the IGD
// handle; this is the only place GetExternalIPAddress is called.
std::mutex g_ip_mutex;
std::string g_external_ip;

struct Mapping {
    unsigned port;
    const char* protocol;
    bool conflict_retried = false;
};

// The LAN address used for the mapping must be a real interface address, never loopback or
// unspecified.
bool UsableLanAddress(const char* text) {
    if (text == nullptr || text[0] == '\0') return false;
    in_addr addr{};
    if (inet_pton(AF_INET, text, &addr) != 1) return false;
    const unsigned long host = ntohl(addr.s_addr);
    return host != 0 && (host >> 24) != 127;
}

bool SameIPv4(const char* a, const char* b) {
    if (a == nullptr || b == nullptr) return false;
    in_addr left{};
    in_addr right{};
    return inet_pton(AF_INET, a, &left) == 1 && inet_pton(AF_INET, b, &right) == 1 &&
           left.s_addr == right.s_addr;
}

std::string PortText(unsigned port) {
    return std::to_string(port);
}

void SetExternalIp(const std::string& ip) {
    std::lock_guard lock(g_ip_mutex);
    g_external_ip = ip;
}

// The IGD's external-IP action is authoritative. Only a public unicast address is published; a
// private one is the double-NAT case this feature must diagnose. Never log the address itself:
// the launcher writes this stream to out/gvnet-server.log, which a user may share.
void RefreshExternalIp(const UPNPUrls& urls, const IGDdatas& data, bool allow_documentation) {
    char external[40]{};
    if (UPNP_GetExternalIPAddress(urls.controlURL, data.first.servicetype, external) ==
        UPNPCOMMAND_SUCCESS) {
        if (PublicAddr::PublicUnicastIPv4(external, allow_documentation)) {
            SetExternalIp(external);
            std::printf("gvnet: upnp: external IP found\n");
            std::fflush(stdout);
            return;
        }
        std::printf("gvnet: upnp: router reports a private address: double NAT? set --public-ip\n");
        std::fflush(stdout);
        return;
    }
    std::printf("gvnet: upnp: IGD did not report a usable external IP\n");
    std::fflush(stdout);
}

// The control URL must stay on the IGD that served the description: same host, same port. The
// description URL must itself be a literal private/LAN address, so a hostile SSDP responder
// cannot redirect the SOAP exchange to another host or port.
bool CheckControlUrl(const char* desc_url, const char* control_url) {
    std::string desc_host;
    std::string desc_port;
    std::string desc_path;
    std::string control_host;
    std::string control_port;
    std::string control_path;
    if (!ParseHttpUrl(desc_url, desc_host, desc_port, desc_path) ||
        !IsPrivateLanIPv4(desc_host)) {
        return false;
    }
    if (!ParseHttpUrl(control_url, control_host, control_port, control_path)) {
        return false;
    }
    return desc_port == control_port && SameIPv4(desc_host.c_str(), control_host.c_str());
}

} // namespace

bool IsPrivateLanIPv4(const std::string& text) {
    in_addr addr{};
    if (inet_pton(AF_INET, text.c_str(), &addr) != 1) return false;
    const unsigned long host = ntohl(addr.s_addr);
    const unsigned a = (host >> 24) & 0xff;
    const unsigned b = (host >> 16) & 0xff;
    return a == 10 || (a == 172 && b >= 16 && b <= 31) ||
           (a == 192 && b == 168) || (a == 169 && b == 254);
}

bool ControlUrlConfined(const std::string& desc_url, const std::string& control_url) {
    return CheckControlUrl(desc_url.c_str(), control_url.c_str());
}

bool ConflictMayReplace(const char* existing_client, const char* existing_description,
                        const std::string& lan_addr) {
    return existing_client != nullptr && existing_description != nullptr &&
           std::strcmp(existing_description, "exmbo") == 0 &&
           SameIPv4(existing_client, lan_addr.c_str());
}

const char* StateName() {
    switch (g_state.load(std::memory_order_relaxed)) {
    case kSearching: return "searching";
    case kMapped: return "mapped";
    case kNoRouter: return "no_router";
    case kRefused: return "refused";
    default: return "off";
    }
}

std::string ExternalIp() {
    std::lock_guard lock(g_ip_mutex);
    return g_external_ip;
}

#ifdef GVNET_TEST
void SetExternalIpForTest(const std::string& ip) {
    SetExternalIp(ip);
}
#endif

bool ExternalAddressUsable(int valid_igd, const std::string& external,
                           bool allow_documentation) {
    return valid_igd == 1 && PublicAddr::PublicUnicastIPv4(external, allow_documentation);
}

void Start(int tcp_port, int udp_port, int p2p_port, unsigned lease_seconds,
           unsigned renew_seconds, bool allow_documentation) {
    if (g_thread.joinable() || tcp_port <= 0 || udp_port <= 0 || p2p_port <= 0) return;
    if (lease_seconds == 0 || renew_seconds == 0) return;
    g_stop.store(false, std::memory_order_relaxed);
    g_state.store(kSearching, std::memory_order_relaxed);
    g_thread = std::thread([tcp_port, udp_port, p2p_port, lease_seconds, renew_seconds,
                            allow_documentation] {
        // One fixed lease, refreshed by the timer. A crash leaves the mapping until the router's
        // lease expires; normal shutdown deletes it below.
        const std::string lease = std::to_string(lease_seconds);
        std::vector<Mapping> wanted;
        wanted.push_back({static_cast<unsigned>(tcp_port), "TCP"});
        if (static_cast<unsigned>(udp_port) != static_cast<unsigned>(p2p_port)) {
            wanted.push_back({static_cast<unsigned>(udp_port), "UDP"});
        }
        wanted.push_back({static_cast<unsigned>(p2p_port), "UDP"});

        int error = 0;
        UPNPDev* devices =
            upnpDiscover(2000, nullptr, nullptr, UPNP_LOCAL_PORT_ANY, 0, 2, &error);
        if (devices == nullptr) {
            std::printf("gvnet: upnp: no IGD found (error=%d); ports stay closed\n", error);
            std::fflush(stdout);
            g_state.store(kNoRouter, std::memory_order_relaxed);
            return;
        }

        // Same bounded path as the game module: cap the SSDP list, fetch each description with a
        // hard 64 KiB/time limit and reject malformed XML before minixml sees it. The description
        // URL itself must be a literal private/LAN address, and the control URL must stay on it.
        UPNPUrls urls{};
        IGDdatas data{};
        char lan_addr[64]{};
        bool have_igd = false;
        bool saw_refusal = false;
        std::size_t candidates = 0;
        for (UPNPDev* dev = devices; dev && candidates < kMaxCandidates;
             dev = dev->pNext, ++candidates) {
            if (!ValidDeviceStrings(dev->st, dev->descURL)) {
                std::printf("gvnet: upnp: candidate %zu has an oversized/invalid service or URL\n",
                            candidates);
                std::fflush(stdout);
                continue;
            }
            // The LOCATION must be a literal private/LAN IPv4 before any GET. A hostname or a
            // public/loopback address is refused without a connection, so a hostile SSDP reply
            // cannot turn the mapper into a fetcher for another host.
            std::string desc_host;
            std::string desc_port;
            std::string desc_path;
            if (!ParseHttpUrl(dev->descURL, desc_host, desc_port, desc_path) ||
                !IsPrivateLanIPv4(desc_host)) {
                std::printf("gvnet: upnp: candidate %zu description URL is not a private LAN "
                            "literal\n",
                            candidates);
                std::fflush(stdout);
                saw_refusal = true;
                continue;
            }
            std::string xml;
            std::string local_addr;
            if (!FetchDescription(dev->descURL, xml, &local_addr)) {
                std::printf("gvnet: upnp: candidate %zu description fetch failed or exceeded "
                            "bounds\n",
                            candidates);
                std::fflush(stdout);
                continue;
            }
            if (!IsWellFormedXml(xml.data(), xml.size())) {
                std::printf("gvnet: upnp: candidate %zu description is malformed or oversized\n",
                            candidates);
                std::fflush(stdout);
                continue;
            }

            IGDdatas parsed{};
            parserootdesc(xml.data(), static_cast<int>(xml.size()), &parsed);
            UPNPUrls candidate_urls{};
            GetUPNPUrls(&candidate_urls, &parsed, dev->descURL, 0);

            const auto control_ok = [&](const IGDdatas& igd) {
                if (!ValidDeviceStrings(igd.first.servicetype, candidate_urls.controlURL)) {
                    return false;
                }
                if (!CheckControlUrl(dev->descURL, candidate_urls.controlURL)) {
                    std::printf("gvnet: upnp: router UPnP refused (control URL points "
                                "elsewhere)\n");
                    std::fflush(stdout);
                    saw_refusal = true;
                    return false;
                }
                return true;
            };

            int connected = control_ok(parsed) ? UPNPIGD_IsConnected(&candidate_urls, &parsed) : -1;
            if (connected < 0 && parsed.second.servicetype[0] != '\0') {
                // Some routers expose the WANCommon service first; try the WANIP service too.
                FreeUPNPUrls(&candidate_urls);
                parsed.tmp = parsed.first;
                parsed.first = parsed.second;
                parsed.second = parsed.tmp;
                GetUPNPUrls(&candidate_urls, &parsed, dev->descURL, 0);
                connected = control_ok(parsed) ? UPNPIGD_IsConnected(&candidate_urls, &parsed) : -1;
            }
            if (connected < 0) {
                FreeUPNPUrls(&candidate_urls);
                continue;
            }
            if (!IsPrivateLanIPv4(local_addr) || !UsableLanAddress(local_addr.c_str())) {
                std::printf("gvnet: upnp: IGD reported no usable LAN address; ports stay closed\n");
                std::fflush(stdout);
                FreeUPNPUrls(&candidate_urls);
                saw_refusal = true;
                continue;
            }

            urls = candidate_urls;
            data = parsed;
            std::strncpy(lan_addr, local_addr.c_str(), sizeof(lan_addr) - 1);
            lan_addr[sizeof(lan_addr) - 1] = '\0';
            have_igd = true;
            break;
        }
        freeUPNPDevlist(devices);

        if (!have_igd) {
            std::printf("gvnet: upnp: no usable IGD (ports stay closed)\n");
            std::fflush(stdout);
            g_state.store(saw_refusal ? kRefused : kNoRouter, std::memory_order_relaxed);
            return;
        }

        // A WANConnectionDevice that reports "not connected" is still usable for mapping; only
        // its external address is not trustworthy. In production that is the double-NAT case.
        const bool private_igd = UPNPIGD_IsConnected(&urls, &data) != 1 && !allow_documentation;
        if (private_igd) {
            std::printf("gvnet: upnp: IGD reports a private address: double NAT? no external IP "
                        "published\n");
            std::fflush(stdout);
        }
        if (!UsableLanAddress(lan_addr)) {
            std::printf("gvnet: upnp: IGD reported no usable LAN address; ports stay closed\n");
            std::fflush(stdout);
            FreeUPNPUrls(&urls);
            g_state.store(kRefused, std::memory_order_relaxed);
            return;
        }

        if (!private_igd) RefreshExternalIp(urls, data, allow_documentation);

        // Only delete mappings this process added; never delete a port that failed, because it
        // may belong to another program on the same router.
        std::vector<Mapping> added;
        const auto track = [&](const Mapping& mapping) {
            for (const Mapping& known : added) {
                if (known.port == mapping.port &&
                    std::strcmp(known.protocol, mapping.protocol) == 0) {
                    return;
                }
            }
            added.push_back(mapping);
        };
        const auto add_one = [&](Mapping& mapping) {
            const std::string port = PortText(mapping.port);
            int rc = UPNP_AddPortMapping(
                urls.controlURL, data.first.servicetype, port.c_str(), port.c_str(), lan_addr,
                "exmbo", mapping.protocol, nullptr, lease.c_str());
            if (rc == kConflictInMappingEntry && !mapping.conflict_retried) {
                mapping.conflict_retried = true;
                char existing_client[64]{};
                char existing_port[16]{};
                char description[128]{};
                char enabled[8]{};
                char existing_lease[32]{};
                if (UPNP_GetSpecificPortMappingEntry(
                        urls.controlURL, data.first.servicetype, port.c_str(), mapping.protocol,
                        nullptr, existing_client, existing_port, description, enabled,
                        existing_lease) == UPNPCOMMAND_SUCCESS &&
                    ConflictMayReplace(existing_client, description, lan_addr)) {
                    // The stale entry belongs to this host (a crashed previous instance). Replace
                    // it once; a mapping for any other internal client is never touched.
                    if (UPNP_DeletePortMapping(urls.controlURL, data.first.servicetype,
                                               port.c_str(), mapping.protocol, nullptr) ==
                        UPNPCOMMAND_SUCCESS) {
                        std::printf("gvnet: upnp: replaced stale %s %u mapping\n",
                                    mapping.protocol, mapping.port);
                        std::fflush(stdout);
                        rc = UPNP_AddPortMapping(urls.controlURL, data.first.servicetype,
                                                 port.c_str(), port.c_str(), lan_addr, "exmbo",
                                                 mapping.protocol, nullptr, lease.c_str());
                    }
                }
            }
            if (rc != UPNPCOMMAND_SUCCESS) {
                std::printf("gvnet: upnp: %s %u refused (%s)\n", mapping.protocol, mapping.port,
                            strupnperror(rc));
                std::fflush(stdout);
                return false;
            }
            // A router may report 718 again on the next renewal for the mapping we just
            // replaced. Allow one delete/re-add per renewal; foreign mappings still fail closed.
            mapping.conflict_retried = false;
            track(mapping);
            return true;
        };
        const auto add_all = [&]() {
            bool all = true;
            for (Mapping& mapping : wanted) all = add_one(mapping) && all;
            std::fflush(stdout);
            return all;
        };

        std::printf("gvnet: upnp: IGD at %s; mapping TCP %d, UDP %d, UDP %d (lease %us)\n",
                    lan_addr, tcp_port, udp_port, p2p_port, lease_seconds);
        std::fflush(stdout);
        g_state.store(add_all() ? kMapped : kRefused, std::memory_order_relaxed);

        const auto interval = std::chrono::seconds(renew_seconds);
        auto next = std::chrono::steady_clock::now() + interval;
        while (!g_stop.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            if (g_stop.load(std::memory_order_relaxed)) break;
            if (std::chrono::steady_clock::now() >= next) {
                if (!private_igd) RefreshExternalIp(urls, data, allow_documentation);
                if (!add_all()) g_state.store(kRefused, std::memory_order_relaxed);
                next = std::chrono::steady_clock::now() + interval;
            }
        }

        for (const Mapping& mapping : added) {
            const std::string port = PortText(mapping.port);
            UPNP_DeletePortMapping(urls.controlURL, data.first.servicetype, port.c_str(),
                                   mapping.protocol, nullptr);
        }
        std::printf("gvnet: upnp: mappings removed\n");
        std::fflush(stdout);
        FreeUPNPUrls(&urls);
    });
}

void Stop() {
    g_stop.store(true, std::memory_order_relaxed);
    if (g_thread.joinable()) g_thread.join();
    SetExternalIp({});
    g_state.store(kOff, std::memory_order_relaxed);
}

} // namespace UpnpMap
