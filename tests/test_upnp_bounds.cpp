// SPDX-License-Identifier: GPL-2.0-or-later
// Unit tests for the bounded UPnP/IGD description layer (patch 04).

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "core/libraries/network/net_upnp_bounds.h"

using namespace Libraries::Net::UPnPBounds;

namespace {
int failures = 0;

void Check(bool condition, const char* name) {
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", name);
        ++failures;
    }
}

// Serves one HTTP response on loopback after an optional delay. Returns the port, or 0 on
// failure.
int ServeOnce(const std::string& response, std::thread& worker, int delay_ms = 0) {
    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listener, 1) != 0) {
        ::close(listener);
        return 0;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(listener);
        return 0;
    }
    worker = std::thread([listener, response, delay_ms] {
        if (delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        const int client = ::accept(listener, nullptr, nullptr);
        if (client >= 0) {
            char request[2048];
            (void)::recv(client, request, sizeof(request), 0);
            std::size_t sent = 0;
            while (sent < response.size()) {
                const ssize_t n =
                    ::send(client, response.data() + sent, response.size() - sent, MSG_NOSIGNAL);
                if (n <= 0) break;
                sent += static_cast<std::size_t>(n);
            }
            ::close(client);
        }
        ::close(listener);
    });
    return ntohs(addr.sin_port);
}

std::string Nested(int depth) {
    std::string xml;
    for (int i = 0; i < depth; ++i) {
        xml += "<a>";
    }
    xml += "x";
    for (int i = 0; i < depth; ++i) {
        xml += "</a>";
    }
    return xml;
}
} // namespace

int main() {
    Check(kMaxCandidates == 16, "candidate cap is 16");
    Check(kMaxServiceType == 256, "service bound is 256");
    Check(kMaxControlUrl == 1024, "control URL bound is 1024");
    Check(kMaxDescription == 64 * 1024, "description bound is 64 KiB");

    Check(ValidDeviceStrings("urn:schemas-upnp-org:device:InternetGatewayDevice:1",
                             "http://192.168.1.1:5000/rootDesc.xml"),
          "normal candidate strings accepted");
    Check(!ValidDeviceStrings("", "http://192.168.1.1/rootDesc.xml"), "empty service rejected");
    Check(!ValidDeviceStrings("urn:x", ""), "empty URL rejected");
    Check(!ValidDeviceStrings(std::string(kMaxServiceType + 1, 'a').c_str(),
                              "http://192.168.1.1/rootDesc.xml"),
          "oversized service rejected");
    Check(!ValidDeviceStrings("urn:x", std::string(kMaxControlUrl + 1, 'a').c_str()),
          "oversized URL rejected");

    const std::string igd =
        "<?xml version=\"1.0\"?><root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
        "<device><serviceList><service>"
        "<serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>"
        "<controlURL>/ctl/IPConn</controlURL>"
        "</service></serviceList></device></root>";
    Check(IsWellFormedXml(igd.data(), igd.size()), "well-formed IGD description accepted");

    const std::string empty_root = "<root/>";
    Check(IsWellFormedXml(empty_root.data(), empty_root.size()), "self-closing root accepted");

    const std::string unclosed = "<root><device></root>";
    Check(!IsWellFormedXml(unclosed.data(), unclosed.size()), "mismatched depth rejected");

    const std::string unquoted = "<root a=b></root>";
    Check(!IsWellFormedXml(unquoted.data(), unquoted.size()), "unquoted attribute rejected");

    const std::string two_roots = "<a></a><b></b>";
    Check(!IsWellFormedXml(two_roots.data(), two_roots.size()), "two roots rejected");

    const std::string text_outside = "junk<root></root>";
    Check(!IsWellFormedXml(text_outside.data(), text_outside.size()), "leading text rejected");

    const std::string bad_comment = "<root><!-- never closed </root>";
    Check(!IsWellFormedXml(bad_comment.data(), bad_comment.size()), "unclosed comment rejected");

    const std::string doctype = "<!DOCTYPE root><root></root>";
    Check(IsWellFormedXml(doctype.data(), doctype.size()), "plain doctype accepted");
    const std::string entity_doctype = "<!DOCTYPE root [<!ENTITY x \"y\">]><root></root>";
    Check(!IsWellFormedXml(entity_doctype.data(), entity_doctype.size()),
          "internal-subset doctype rejected");

    const std::string deep = Nested(static_cast<int>(kMaxXmlDepth));
    Check(IsWellFormedXml(deep.data(), deep.size()), "depth at the cap accepted");
    const std::string too_deep = Nested(static_cast<int>(kMaxXmlDepth) + 1);
    Check(!IsWellFormedXml(too_deep.data(), too_deep.size()), "depth over the cap rejected");

    const std::string nul("<root>\0</root>", 14);
    Check(!IsWellFormedXml(nul.data(), nul.size()), "NUL byte rejected");

    std::string oversized(kMaxDescription + 1, 'a');
    Check(!IsWellFormedXml(oversized.data(), oversized.size()), "oversized description rejected");

    std::string host, port, path;
    Check(ParseHttpUrl("http://192.168.1.1:5000/rootDesc.xml", host, port, path) &&
              host == "192.168.1.1" && port == "5000" && path == "/rootDesc.xml",
          "http URL parsed");
    Check(ParseHttpUrl("http://router/", host, port, path) && port == "80" && path == "/",
          "default port and path");
    Check(!ParseHttpUrl("https://192.168.1.1/rootDesc.xml", host, port, path),
          "https discovery URL rejected");
    Check(!ParseHttpUrl("http://user@192.168.1.1/rootDesc.xml", host, port, path),
          "credentials rejected");
    Check(!ParseHttpUrl("http://[::1]/rootDesc.xml", host, port, path), "IPv6 literal rejected");
    Check(!ParseHttpUrl("http://192.168.1.1:70000/rootDesc.xml", host, port, path),
          "invalid port rejected");
    const std::string long_path = "http://192.168.1.1/" + std::string(600, 'a');
    Check(!ParseHttpUrl(long_path.c_str(), host, port, path), "overlong path rejected");

    // A bounded fetch: a small description is accepted; an advertised Content-Length over the
    // cap is refused before the body is read, so a hostile LAN IGD cannot make the server buffer
    // an arbitrarily large document.
    {
        const std::string small = "<root/>";
        const std::string small_response = "HTTP/1.1 200 OK\r\nContent-Length: 7\r\n\r\n" + small;
        std::thread worker;
        const int small_port = ServeOnce(small_response, worker);
        std::string body;
        const bool ok = small_port != 0 &&
                        FetchDescription(("http://127.0.0.1:" + std::to_string(small_port) + "/root.xml").c_str(),
                                         body, nullptr);
        if (worker.joinable()) worker.join();
        Check(ok && body == small, "bounded description fetch accepts a small body");

        const std::string huge_response =
            "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(kMaxDescription + 1) +
            "\r\n\r\n";
        std::thread huge_worker;
        const int huge_port = ServeOnce(huge_response, huge_worker);
        std::string huge_body;
        const bool huge_ok =
            huge_port != 0 &&
            FetchDescription(("http://127.0.0.1:" + std::to_string(huge_port) + "/root.xml").c_str(),
                             huge_body, nullptr);
        if (huge_worker.joinable()) huge_worker.join();
        Check(!huge_ok && huge_body.empty(), "bounded description fetch refuses an oversized body");
    }

    // A total deadline, not just a per-read timeout: a server that never sends headers must not
    // hold the mapper beyond it.
    {
        std::thread worker;
        const int port = ServeOnce("", worker, 6500);
        const auto started = std::chrono::steady_clock::now();
        std::string body;
        const bool ok =
            port != 0 &&
            FetchDescription(("http://127.0.0.1:" + std::to_string(port) + "/root.xml").c_str(),
                             body, nullptr);
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                                 std::chrono::steady_clock::now() - started)
                                 .count();
        if (worker.joinable()) worker.join();
        Check(!ok && body.empty() && elapsed >= 4 && elapsed <= 8,
              "bounded description fetch has a total deadline");
    }

    if (failures == 0) {
        std::puts("upnp bounds: ok");
    }
    return failures == 0 ? 0 : 1;
}
