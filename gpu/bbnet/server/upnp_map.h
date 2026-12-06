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
//
// The mapper retries a failed discovery/mapping while hosting: 5 s, 15 s, 60 s, then every
// 5 minutes, so a router that comes back (or a probe that raced the network) recovers without a
// server restart. A successful mapping refreshes the public IP and resets the backoff.
void Start(int tcp_port, int udp_port, int p2p_port, unsigned lease_seconds = 3600,
           unsigned renew_seconds = 1800, bool allow_documentation = false);

// Stops the thread and deletes every mapping this process added. Safe to call when Start was
// never called or when discovery is still running.
void Stop();

// "off", "searching", "mapped", "no_router" or "refused". Lock-free and safe from the HTTP
// status thread.
const char* StateName();

// Seconds until the next retry after a failed attempt (0 while mapping, renewing or stopped).
unsigned RetryInSeconds();

// The IGD's external IPv4 as reported by GetExternalIPAddress on the same IGD handle the mapper
// uses, or an empty string when it is not known yet. Safe from the game/HTTP threads.
std::string ExternalIp();

// The class of the IGD's external address (or of an IPv4 literal): "public", "private", "cgnat"
// or "unknown". Used by /status so the launcher can tell a router problem from carrier-grade NAT.
const char* AddressClass(const std::string& text);
const char* ExternalAddressClass();

// The retry schedule: attempt 0 gives 5 s, 1 gives 15 s, 2 gives 60 s, later ones 300 s. Exposed
// for the predicate test so the policy is checked without a router.
unsigned RetryDelaySeconds(unsigned attempt);

// The renewal interval: `renew_seconds`, clamped to half the lease so a mapping is always
// refreshed before it expires. Exposed for the predicate test.
unsigned RenewIntervalSeconds(unsigned lease_seconds, unsigned renew_seconds);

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
