// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <cstring>
#include <algorithm>
#include <upnperrors.h>
#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "net_upnp.h"
#include "net_upnp_bounds.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <net/if.h>
#endif

namespace Libraries::Net {

UPnPClient& UPnPClient::Instance() {
    static UPnPClient instance;
    return instance;
}

UPnPClient::~UPnPClient() {
    Shutdown();
}

void UPnPClient::Shutdown() {
    if (m_thread.joinable()) {
        m_thread.join();
    }
    {
        std::lock_guard lock(m_urls_mutex);
        {
            std::lock_guard mappings_lock(m_mappings_mutex);
            for (u16 port : m_mappings) {
                if (m_available.load()) {
                    const std::string port_str = std::to_string(port);
                    UPNP_DeletePortMapping(m_urls.controlURL, m_data.first.servicetype,
                                           port_str.c_str(), "UDP", nullptr);
                }
            }
            m_mappings.clear();
        }
        if (m_available.exchange(false)) {
            FreeUPNPUrls(&m_urls);
        }
        std::memset(&m_urls, 0, sizeof(m_urls));
        std::memset(&m_data, 0, sizeof(m_data));
        m_lan_addr[0] = '\0';
        m_external_ip_str[0] = '\0';
        m_external_ip_nbo.store(0);
        m_external_port.store(0);
    }
    m_started = false;
    m_done = false;
    m_cv.notify_all();
}

void UPnPClient::Start() {
    if (!EmulatorSettings.IsUPnPEnabled()) {
        LOG_INFO(Lib_Net, "UPNP: skipped because EXMBO_UPNP is off");
        return;
    }
    if (!m_p2p_features_enabled.load()) {
        LOG_INFO(Lib_Net, "UPNP: skipped because Matching2 is disabled");
        return;
    }

    bool expected = false;
    if (!m_started.compare_exchange_strong(expected, true))
        return;
    LOG_INFO(Lib_Net, "UPNP: starting discovery thread");
    m_thread = std::thread(&UPnPClient::DiscoverThread, this);
}

void UPnPClient::SetP2PFeaturesEnabled(bool enabled) {
    m_p2p_features_enabled.store(enabled);
}

bool UPnPClient::WaitReady(int timeout_ms) {
    std::unique_lock lock(m_mutex);
    m_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this] { return m_done.load(); });
    return m_available.load();
}

bool UPnPClient::IsAvailable() const {
    return m_available.load();
}

u32 UPnPClient::GetExternalIp() const {
    return m_external_ip_nbo.load();
}

std::string UPnPClient::GetExternalIpString() const {
    return m_available.load() ? std::string(m_external_ip_str) : std::string{};
}

u16 UPnPClient::GetExternalPort() const {
    return m_external_port.load();
}

void UPnPClient::DiscoverThread() {
    int error = 0;
    UPNPDev* devlist = upnpDiscover(2000, nullptr, nullptr, UPNP_LOCAL_PORT_ANY, 0, 2, &error);

    if (!devlist) {
        LOG_INFO(Lib_Net, "UPNP: no IGD found (error={})", error);
        m_done = true;
        m_cv.notify_all();
        return;
    }

    // Bounded candidate walk: cap the SSDP list, bound the advertised strings, fetch each
    // description with a hard size/time limit and reject malformed XML before minixml sees it.
    // This is defence in depth on top of miniupnpc 2.3.5's CVE fix.
    bool accepted = false;
    std::size_t candidates = 0;
    for (UPNPDev* dev = devlist; dev && candidates < UPnPBounds::kMaxCandidates;
         dev = dev->pNext, ++candidates) {
        if (!UPnPBounds::ValidDeviceStrings(dev->st, dev->descURL)) {
            LOG_WARNING(Lib_Net, "UPNP: candidate {} has an oversized/invalid service or URL", candidates);
            continue;
        }
        std::string xml;
        std::string local_addr;
        if (!UPnPBounds::FetchDescription(dev->descURL, xml, &local_addr)) {
            LOG_WARNING(Lib_Net, "UPNP: candidate {} description fetch failed or exceeded bounds",
                        candidates);
            continue;
        }
        if (!UPnPBounds::IsWellFormedXml(xml.data(), xml.size())) {
            LOG_WARNING(Lib_Net, "UPNP: candidate {} description is malformed or oversized",
                        candidates);
            continue;
        }

        IGDdatas data{};
        UPNPUrls urls{};
        parserootdesc(xml.data(), static_cast<int>(xml.size()), &data);
        GetUPNPUrls(&urls, &data, dev->descURL, 0);

        const bool strings_ok =
            UPnPBounds::ValidDeviceStrings(data.first.servicetype, urls.controlURL);
        bool connected = strings_ok && UPNPIGD_IsConnected(&urls, &data) == 1;
        if (!connected && strings_ok && data.second.servicetype[0] != '\0') {
            FreeUPNPUrls(&urls);
            data.tmp = data.first;
            data.first = data.second;
            data.second = data.tmp;
            GetUPNPUrls(&urls, &data, dev->descURL, 0);
            connected = UPnPBounds::ValidDeviceStrings(data.first.servicetype, urls.controlURL) &&
                        UPNPIGD_IsConnected(&urls, &data) == 1;
        }
        if (!connected) {
            FreeUPNPUrls(&urls);
            continue;
        }

        char external_ip[40]{};
        if (UPNP_GetExternalIPAddress(urls.controlURL, data.first.servicetype, external_ip) !=
            UPNPCOMMAND_SUCCESS) {
            LOG_WARNING(Lib_Net, "UPNP: candidate {} is connected but has no external IP",
                        candidates);
            FreeUPNPUrls(&urls);
            continue;
        }

        {
            std::lock_guard lock(m_urls_mutex);
            m_urls = urls;
            m_data = data;
            std::memset(&m_lan_addr, 0, sizeof(m_lan_addr));
            if (!local_addr.empty()) {
                std::strncpy(m_lan_addr, local_addr.c_str(), sizeof(m_lan_addr) - 1);
            }
            u32 ip_nbo = 0;
            inet_pton(AF_INET, external_ip, &ip_nbo);
            m_external_ip_nbo.store(ip_nbo);
            std::strncpy(m_external_ip_str, external_ip, sizeof(m_external_ip_str) - 1);
            m_external_ip_str[sizeof(m_external_ip_str) - 1] = '\0';
            m_available = true;
        }
        LOG_INFO(Lib_Net, "UPNP: IGD found - external IP={} lan={} (candidate {})", external_ip,
                 m_lan_addr, candidates);
        accepted = true;
        break;
    }

    freeUPNPDevlist(devlist);
    if (!accepted) {
        LOG_INFO(Lib_Net, "UPNP: no valid bounded IGD candidate (checked {})", candidates);
    }
    m_done = true;
    m_cv.notify_all();
}

void UPnPClient::AddMapping(u16 port) {
    if (!EmulatorSettings.IsUPnPEnabled())
        return;
    if (!m_p2p_features_enabled.load())
        return;

    if (!m_available.load())
        return;

    const std::string port_str = std::to_string(port);
    int ret = -1;
    {
        std::lock_guard lock(m_urls_mutex);
        if (!m_available.load()) {
            return;
        }
        ret = UPNP_AddPortMapping(m_urls.controlURL, m_data.first.servicetype, port_str.c_str(),
                                  port_str.c_str(), m_lan_addr, "shadPS4", "UDP", nullptr,
                                  "3600");
    }

    if (ret == UPNPCOMMAND_SUCCESS) {
        {
            std::lock_guard lock(m_mappings_mutex);
            if (std::find(m_mappings.begin(), m_mappings.end(), port) == m_mappings.end() &&
                m_mappings.size() < 16) {
                m_mappings.push_back(port);
            }
        }
        m_external_port.store(port);
        LOG_INFO(Lib_Net, "UPNP: mapped UDP port {}", port);
    } else {
        // Do not record a port we did not map: cleanup must only delete our mappings.
        LOG_WARNING(Lib_Net, "UPNP: failed to map port {} ({})", port, strupnperror(ret));
    }
}

void UPnPClient::RemoveMapping(u16 port) {
    {
        std::lock_guard lock(m_mappings_mutex);
        auto it = std::find(m_mappings.begin(), m_mappings.end(), port);
        if (it == m_mappings.end()) {
            return;
        }
        m_mappings.erase(it);
    }
    {
        std::lock_guard lock(m_urls_mutex);
        if (!m_available.load())
            return;
        const std::string port_str = std::to_string(port);
        UPNP_DeletePortMapping(m_urls.controlURL, m_data.first.servicetype, port_str.c_str(),
                               "UDP", nullptr);
    }

    LOG_INFO(Lib_Net, "UPNP: removed UDP port mapping {}", port);
}

} // namespace Libraries::Net
