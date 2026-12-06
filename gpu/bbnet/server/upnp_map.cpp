// SPDX-License-Identifier: GPL-2.0-or-later

#include "upnp_map.h"

#include "public_addr.h"

#include <algorithm>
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
enum WanClass : int { kWanUnknown = 0, kWanPublic, kWanPrivate, kWanCgnat };

// UPnP AddPortMapping error 718: the port/protocol already has a mapping.
constexpr int kConflictInMappingEntry = 718;

std::atomic<int> g_state{kOff};
std::thread g_thread;
std::atomic<bool> g_stop{false};
std::atomic<int> g_wan_class{kWanUnknown};
std::atomic<unsigned> g_retry_in{0};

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

int ClassifyIPv4(const std::string& text) {
    in_addr addr{};
    if (inet_pton(AF_INET, text.c_str(), &addr) != 1) return kWanUnknown;
    const unsigned long host = ntohl(addr.s_addr);
    const unsigned a = (host >> 24) & 0xff;
    const unsigned b = (host >> 16) & 0xff;
    // CGNAT is the address family the launcher has to name specifically.
    if (a == 100 && b >= 64 && b <= 127) return kWanCgnat;
    // Anything PublicUnicastIPv4 refuses is not public: private/LAN/loopback, but also the
    // documentation, benchmarking, multicast, reserved and broadcast blocks. Those are "unknown"
    // rather than "private" (the router is not double-NAT, it answered with a bogus address).
    if (PublicAddr::PublicUnicastIPv4(text, false)) return kWanPublic;
    if (a == 0 || a == 10 || a == 127) return kWanPrivate;
    if (a == 169 && b == 254) return kWanPrivate;
    if (a == 172 && b >= 16 && b <= 31) return kWanPrivate;
    if (a == 192 && b == 168) return kWanPrivate;
    return kWanUnknown;
}

// The IGD's external-IP action is authoritative. Only a public unicast address is published; a
// private one is the double-NAT case this feature must diagnose. Never log the address itself:
// the launcher writes this stream to out/gvnet-server.log, which a user may share.
void RefreshExternalIp(const UPNPUrls& urls, const IGDdatas& data, bool allow_documentation) {
    char external[40]{};
    if (UPNP_GetExternalIPAddress(urls.controlURL, data.first.servicetype, external) ==
        UPNPCOMMAND_SUCCESS) {
        // The usable check is the authority: AddressClass is strict about documentation
        // addresses (the production /status view), while the gate may accept TEST-NET.
        if (PublicAddr::PublicUnicastIPv4(external, allow_documentation)) {
            g_wan_class.store(kWanPublic, std::memory_order_relaxed);
            SetExternalIp(external);
            std::printf("gvnet: upnp: external IP found\n");
            std::fflush(stdout);
            return;
        }
        // A private or CGNAT WAN address is the double-NAT case the launcher must name; never
        // log the address itself. The previous public address is cleared: a stale value must not
        // be handed to peers or turned into an invite code after the WAN changed.
        const int wan = ClassifyIPv4(external);
        g_wan_class.store(wan == kWanPublic ? kWanUnknown : wan, std::memory_order_relaxed);
        SetExternalIp({});
        if (wan == kWanPrivate || wan == kWanCgnat) {
            std::printf(
                "gvnet: upnp: router reports a private address: double NAT? set --public-ip\n");
        } else {
            std::printf("gvnet: upnp: IGD reported an unusable external IP\n");
        }
        std::fflush(stdout);
        return;
    }
    g_wan_class.store(kWanUnknown, std::memory_order_relaxed);
    SetExternalIp({});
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

unsigned RetryInSeconds() {
    return g_retry_in.load(std::memory_order_relaxed);
}

const char* AddressClass(const std::string& text) {
    switch (ClassifyIPv4(text)) {
    case kWanPublic: return "public";
    case kWanPrivate: return "private";
    case kWanCgnat: return "cgnat";
    default: return "unknown";
    }
}

const char* ExternalAddressClass() {
    switch (g_wan_class.load(std::memory_order_relaxed)) {
    case kWanPublic: return "public";
    case kWanPrivate: return "private";
    case kWanCgnat: return "cgnat";
    default: return "unknown";
    }
}

unsigned RetryDelaySeconds(unsigned attempt) {
    switch (attempt) {
    case 0: return 5;
    case 1: return 15;
    case 2: return 60;
    default: return 300;
    }
}

unsigned RenewIntervalSeconds(unsigned lease_seconds, unsigned renew_seconds) {
    if (lease_seconds <= 1) return 1;
    // Never let a mapping's lease expire between two renewals.
    return std::max(1u, std::min(renew_seconds, lease_seconds / 2));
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

namespace {

// One mapper session: a discovered IGD, the mappings this process added and the IGD handles.
// Discovery and mapping are repeated by the thread below with backoff, so this is rebuilt after
// every failure instead of ending the mapper for the session.
struct Mapper {
    unsigned tcp_port;
    unsigned udp_port;
    unsigned p2p_port;
    unsigned lease_seconds;
    bool allow_documentation;
    UPNPUrls urls{};
    IGDdatas data{};
    char lan_addr[64]{};
    bool connected = false;
    bool mapped = false;
    bool private_igd = false;
    std::vector<Mapping> wanted;
    std::vector<Mapping> added;

    Mapper(int tcp, int udp, int p2p, unsigned lease, bool allow_docs)
        : tcp_port(static_cast<unsigned>(tcp)),
          udp_port(static_cast<unsigned>(udp)),
          p2p_port(static_cast<unsigned>(p2p)),
          lease_seconds(lease),
          allow_documentation(allow_docs) {
        wanted.push_back({tcp_port, "TCP"});
        if (udp_port != p2p_port) wanted.push_back({udp_port, "UDP"});
        wanted.push_back({p2p_port, "UDP"});
    }

    void FreeIgd() {
        if (connected) FreeUPNPUrls(&urls);
        urls = {};
        data = {};
        lan_addr[0] = '\0';
        connected = false;
        private_igd = false;
    }

    // Only delete mappings this process added; never delete a port that failed, because it may
    // belong to another program on the same router.
    void DeleteMappings() {
        for (const Mapping& mapping : added) {
            const std::string port = PortText(mapping.port);
            UPNP_DeletePortMapping(urls.controlURL, data.first.servicetype, port.c_str(),
                                   mapping.protocol, nullptr);
        }
        added.clear();
    }

    void Track(const Mapping& mapping) {
        for (const Mapping& known : added) {
            if (known.port == mapping.port &&
                std::strcmp(known.protocol, mapping.protocol) == 0) {
                return;
            }
        }
        added.push_back(mapping);
    }

    bool AddOne(Mapping& mapping) {
        const std::string port = PortText(mapping.port);
        int rc = UPNP_AddPortMapping(
            urls.controlURL, data.first.servicetype, port.c_str(), port.c_str(), lan_addr,
            "exmbo", mapping.protocol, nullptr, std::to_string(lease_seconds).c_str());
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
                if (UPNP_DeletePortMapping(urls.controlURL, data.first.servicetype, port.c_str(),
                                           mapping.protocol, nullptr) == UPNPCOMMAND_SUCCESS) {
                    std::printf("gvnet: upnp: replaced stale %s %u mapping\n",
                                mapping.protocol, mapping.port);
                    std::fflush(stdout);
                    rc = UPNP_AddPortMapping(urls.controlURL, data.first.servicetype, port.c_str(),
                                             port.c_str(), lan_addr, "exmbo",
                                             mapping.protocol, nullptr,
                                             std::to_string(lease_seconds).c_str());
                }
            }
        }
        if (rc != UPNPCOMMAND_SUCCESS) {
            std::printf("gvnet: upnp: %s %u refused (%s)\n", mapping.protocol, mapping.port,
                        strupnperror(rc));
            std::fflush(stdout);
            return false;
        }
        // A router may report 718 again on the next renewal for the mapping we just replaced.
        // Allow one delete/re-add per renewal; foreign mappings still fail closed.
        mapping.conflict_retried = false;
        Track(mapping);
        return true;
    }

    bool AddAll() {
        bool all = true;
        for (Mapping& mapping : wanted) all = AddOne(mapping) && all;
        std::fflush(stdout);
        return all;
    }

    // Discovery, the IGD checks (the same bounded, confined path the game module uses) and the
    // initial mapping. False leaves the reason in g_state; the thread retries later.
    bool ConnectAndMap() {
        g_wan_class.store(kWanUnknown, std::memory_order_relaxed);
        // A new session must not inherit the previous one's public address; RefreshExternalIp
        // publishes a fresh, usable value or nothing.
        SetExternalIp({});
        int error = 0;
        UPNPDev* devices =
            upnpDiscover(2000, nullptr, nullptr, UPNP_LOCAL_PORT_ANY, 0, 2, &error);
        if (devices == nullptr) {
            std::printf("gvnet: upnp: no IGD found (error=%d); retrying\n", error);
            std::fflush(stdout);
            g_state.store(kNoRouter, std::memory_order_relaxed);
            return false;
        }

        // Same bounded path as the game module: cap the SSDP list, fetch each description with a
        // hard 64 KiB/time limit and reject malformed XML before minixml sees it. The description
        // URL itself must be a literal private/LAN address, and the control URL must stay on it.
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

            int connected_now =
                control_ok(parsed) ? UPNPIGD_IsConnected(&candidate_urls, &parsed) : -1;
            if (connected_now < 0 && parsed.second.servicetype[0] != '\0') {
                // Some routers expose the WANCommon service first; try the WANIP service too.
                FreeUPNPUrls(&candidate_urls);
                parsed.tmp = parsed.first;
                parsed.first = parsed.second;
                parsed.second = parsed.tmp;
                GetUPNPUrls(&candidate_urls, &parsed, dev->descURL, 0);
                connected_now = control_ok(parsed)
                                    ? UPNPIGD_IsConnected(&candidate_urls, &parsed)
                                    : -1;
            }
            if (connected_now < 0) {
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
            connected = true;
            std::strncpy(lan_addr, local_addr.c_str(), sizeof(lan_addr) - 1);
            lan_addr[sizeof(lan_addr) - 1] = '\0';
            have_igd = true;
            break;
        }
        freeUPNPDevlist(devices);

        if (!have_igd) {
            std::printf("gvnet: upnp: no usable IGD (ports stay closed); retrying\n");
            std::fflush(stdout);
            g_state.store(saw_refusal ? kRefused : kNoRouter, std::memory_order_relaxed);
            FreeIgd();
            return false;
        }

        // A WANConnectionDevice that reports "not connected" is still usable for mapping; only
        // its external address is not trustworthy. In production that is the double-NAT case.
        private_igd = UPNPIGD_IsConnected(&urls, &data) != 1 && !allow_documentation;
        if (private_igd) {
            g_wan_class.store(kWanPrivate, std::memory_order_relaxed);
            SetExternalIp({});
            std::printf("gvnet: upnp: IGD reports a private address: double NAT? no external IP "
                        "published\n");
            std::fflush(stdout);
        }
        if (!UsableLanAddress(lan_addr)) {
            std::printf("gvnet: upnp: IGD reported no usable LAN address; ports stay closed\n");
            std::fflush(stdout);
            FreeIgd();
            g_state.store(kRefused, std::memory_order_relaxed);
            return false;
        }

        if (!private_igd) RefreshExternalIp(urls, data, allow_documentation);

        std::printf("gvnet: upnp: IGD found; mapping TCP %u, UDP %u, UDP %u (lease %us)\n",
                    tcp_port, udp_port, p2p_port, lease_seconds);
        std::fflush(stdout);
        if (!AddAll()) {
            DeleteMappings();
            FreeIgd();
            g_state.store(kRefused, std::memory_order_relaxed);
            return false;
        }
        mapped = true;
        g_state.store(kMapped, std::memory_order_relaxed);
        return true;
    }

    // Re-adds every mapping and refreshes the external IP. A failure is retried from discovery.
    bool Renew() {
        if (!connected) return false;
        if (!private_igd) RefreshExternalIp(urls, data, allow_documentation);
        if (!AddAll()) {
            g_state.store(kRefused, std::memory_order_relaxed);
            return false;
        }
        g_state.store(kMapped, std::memory_order_relaxed);
        return true;
    }
};

} // namespace

void Start(int tcp_port, int udp_port, int p2p_port, unsigned lease_seconds,
           unsigned renew_seconds, bool allow_documentation) {
    if (g_thread.joinable() || tcp_port <= 0 || udp_port <= 0 || p2p_port <= 0) return;
    if (lease_seconds == 0 || renew_seconds == 0) return;
    const unsigned renew =
        RenewIntervalSeconds(lease_seconds, renew_seconds);
    g_stop.store(false, std::memory_order_relaxed);
    g_wan_class.store(kWanUnknown, std::memory_order_relaxed);
    g_retry_in.store(0, std::memory_order_relaxed);
    g_state.store(kSearching, std::memory_order_relaxed);
    g_thread = std::thread([tcp_port, udp_port, p2p_port, lease_seconds, renew,
                            allow_documentation] {
        Mapper mapper(tcp_port, udp_port, p2p_port, lease_seconds, allow_documentation);
        unsigned attempt = 0;
        auto next_attempt = std::chrono::steady_clock::now();
        auto next_renew = std::chrono::steady_clock::now();
        while (!g_stop.load(std::memory_order_relaxed)) {
            const auto now = std::chrono::steady_clock::now();
            if (!mapper.mapped) {
                if (now < next_attempt) {
                    const auto left = std::chrono::duration_cast<std::chrono::seconds>(
                                          next_attempt - now)
                                          .count();
                    g_retry_in.store(static_cast<unsigned>(std::max<long long>(left, 0)),
                                     std::memory_order_relaxed);
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    continue;
                }
                g_retry_in.store(0, std::memory_order_relaxed);
                g_state.store(kSearching, std::memory_order_relaxed);
                if (mapper.ConnectAndMap()) {
                    attempt = 0;
                    next_renew = std::chrono::steady_clock::now() + std::chrono::seconds(renew);
                } else {
                    const unsigned delay = RetryDelaySeconds(attempt++);
                    next_attempt = std::chrono::steady_clock::now() +
                                   std::chrono::seconds(delay);
                    g_retry_in.store(delay, std::memory_order_relaxed);
                }
                continue;
            }
            if (now >= next_renew) {
                if (mapper.Renew()) {
                    next_renew = std::chrono::steady_clock::now() + std::chrono::seconds(renew);
                } else {
                    // The router or the lease went away: delete what is left, go back to
                    // discovery and retry on the first backoff step.
                    mapper.mapped = false;
                    mapper.DeleteMappings();
                    mapper.FreeIgd();
                    attempt = 0;
                    const unsigned delay = RetryDelaySeconds(0);
                    next_attempt = std::chrono::steady_clock::now() +
                                   std::chrono::seconds(delay);
                    g_retry_in.store(delay, std::memory_order_relaxed);
                    g_state.store(kRefused, std::memory_order_relaxed);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        if (mapper.mapped) {
            mapper.DeleteMappings();
            mapper.FreeIgd();
        }
        std::printf("gvnet: upnp: mappings removed\n");
        std::fflush(stdout);
    });
}

void Stop() {
    g_stop.store(true, std::memory_order_relaxed);
    if (g_thread.joinable()) g_thread.join();
    SetExternalIp({});
    g_state.store(kOff, std::memory_order_relaxed);
    g_wan_class.store(kWanUnknown, std::memory_order_relaxed);
    g_retry_in.store(0, std::memory_order_relaxed);
}

} // namespace UpnpMap
