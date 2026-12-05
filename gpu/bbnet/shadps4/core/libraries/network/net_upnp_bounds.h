// SPDX-License-Identifier: GPL-2.0-or-later
//
// Bounded SSDP/IGD description handling. miniupnpc 2.3.5 fixes the known minixml CVEs; this layer
// is defence in depth: candidate cap, string bounds, a bounded HTTP GET and a bounded XML
// well-formedness check before any description reaches the UPnP command layer.
#pragma once

#include <cstddef>
#include <string>

namespace Libraries::Net::UPnPBounds {

inline constexpr std::size_t kMaxCandidates = 16;
inline constexpr std::size_t kMaxServiceType = 256;
inline constexpr std::size_t kMaxControlUrl = 1024;
inline constexpr std::size_t kMaxDescription = 64 * 1024;
inline constexpr std::size_t kMaxXmlDepth = 64;

// A device is a candidate only when both strings are non-empty, bounded and plain (no NUL).
bool ValidDeviceStrings(const char* service_type, const char* description_url);

// Bounded, well-formed-enough XML check: balanced tags, quoted attributes, comments/CDATA closed,
// one root element, depth <= kMaxXmlDepth, no NUL and size <= kMaxDescription.
bool IsWellFormedXml(const char* data, std::size_t size);

// Parses an http://host[:port][/path] URL. Returns false for https, credentials, IPv6 literals,
// overlong host/path, or a missing host. `path` always starts with '/'.
bool ParseHttpUrl(const char* url, std::string& host, std::string& port, std::string& path);

// Bounded HTTP GET (IPv4, 3 s connect/read deadline, <= kMaxDescription body). `local_addr` gets
// the dotted-decimal local address used for the connection when available.
bool FetchDescription(const char* url, std::string& body, std::string* local_addr);

} // namespace Libraries::Net::UPnPBounds
