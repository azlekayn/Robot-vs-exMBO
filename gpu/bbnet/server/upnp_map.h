// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host-side UPnP mapping for gvnet-server. The server owns the mapping lifetime: it maps the
// matching TCP port, the signaling UDP port (TCP + 1) and the game's P2P UDP port when it starts
// hosting on a non-loopback bind, renews one fixed lease, and deletes the mappings on normal
// shutdown. miniupnpc is the pinned, patched 2.3.5 release from packaging/net-deps.
#pragma once

#include <string>

namespace UpnpMap {

// Starts the background mapper. Called once, after the server's sockets are bound. `lease_seconds`
// is the router lease and `renew_seconds` refreshes it; the production defaults are one hour and
// thirty minutes. A short lease is used only by the lifetime test. `allow_documentation` is for
// tests only: a TEST-NET address is accepted as the IGD's external IP.
void Start(int tcp_port, int udp_port, int p2p_port, unsigned lease_seconds = 3600,
           unsigned renew_seconds = 1800, bool allow_documentation = false);

// Stops the thread and deletes every mapping this process added. Safe to call when Start was
// never called or when discovery is still running.
void Stop();

// "off", "searching", "mapped", "no_router" or "refused". Lock-free and safe from the HTTP
// status thread.
const char* StateName();

// The IGD's external IPv4 as reported by GetExternalIPAddress on the same IGD handle the mapper
// uses, or an empty string when it is not known yet. Safe from the game/HTTP threads.
std::string ExternalIp();

#ifdef GVNET_TEST
// Test-only: publish an IGD result without a real router, so the predicate binary can check that
// /status detail and PublicIpForMembers() use the mapper's address.
void SetExternalIpForTest(const std::string& ip);
#endif

// True when the IGD result and external address may be published: a connected IGD (1) and a
// public unicast IPv4. A private-IP IGD (2), private/loopback/CGNAT/link-local/multicast or a
// malformed address is refused. Exposed for the predicate test.
bool ExternalAddressUsable(int valid_igd, const std::string& external,
                           bool allow_documentation = false);

// RFC1918 or link-local IPv4 literal. The IGD description URL and its control URL must both be
// on a literal private/LAN address.
bool IsPrivateLanIPv4(const std::string& text);

// The control URL must use the description URL's exact host and port. Exposed for the predicate
// test; the mapper refuses a cross-host control URL before any SOAP call.
bool ControlUrlConfined(const std::string& desc_url, const std::string& control_url);

// A 718 ConflictInMappingEntry may be repaired only when the existing mapping's internal client
// is this host. A mapping for another client is never deleted.
bool ConflictMayReplace(const char* existing_client, const char* existing_description,
                        const std::string& lan_addr);

} // namespace UpnpMap
