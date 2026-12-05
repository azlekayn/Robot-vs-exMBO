// SPDX-License-Identifier: GPL-2.0-or-later

#include "net_upnp_bounds.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>

#include "core/libraries/network/sockets.h"

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace Libraries::Net::UPnPBounds {
namespace {

bool IsNameStart(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_' || c == ':';
}

bool IsNameChar(char c) {
    return IsNameStart(c) || std::isdigit(static_cast<unsigned char>(c)) || c == '-' || c == '.';
}

bool StartsWith(const char* p, std::size_t n, std::size_t i, const char* text) {
    const std::size_t len = std::strlen(text);
    return i + len <= n && std::memcmp(p + i, text, len) == 0;
}

std::size_t BoundedLen(const char* p, std::size_t max) {
    std::size_t len = 0;
    while (len <= max && p[len] != '\0') {
        ++len;
    }
    return len;
}

std::size_t Find(const char* p, std::size_t n, std::size_t from, const char* text) {
    const std::size_t len = std::strlen(text);
    if (len == 0 || from > n) {
        return std::string::npos;
    }
    for (std::size_t i = from; i + len <= n; ++i) {
        if (std::memcmp(p + i, text, len) == 0) {
            return i;
        }
    }
    return std::string::npos;
}

} // namespace

bool ValidDeviceStrings(const char* service_type, const char* description_url) {
    if (!service_type || !description_url) {
        return false;
    }
    const std::size_t service_len = BoundedLen(service_type, kMaxServiceType + 1);
    const std::size_t url_len = BoundedLen(description_url, kMaxControlUrl + 1);
    return service_len > 0 && service_len <= kMaxServiceType && url_len > 0 &&
           url_len <= kMaxControlUrl;
}

bool IsWellFormedXml(const char* data, std::size_t size) {
    if (!data || size == 0 || size > kMaxDescription || std::memchr(data, '\0', size)) {
        return false;
    }

    std::size_t i = 0;
    int depth = 0;
    bool root_seen = false;
    bool root_closed = false;

    auto skip_ws = [&] {
        while (i < size && std::isspace(static_cast<unsigned char>(data[i]))) {
            ++i;
        }
    };

    while (i < size) {
        if (data[i] != '<') {
            // Text is only legal inside the root element, and never contains a raw '<'.
            if (!root_seen || root_closed) {
                if (!std::isspace(static_cast<unsigned char>(data[i]))) {
                    return false;
                }
                ++i;
                continue;
            }
            ++i;
            continue;
        }

        if (StartsWith(data, size, i, "<!--")) {
            const std::size_t end = Find(data, size, i + 4, "-->");
            if (end == std::string::npos) {
                return false;
            }
            i = end + 3;
            continue;
        }
        if (StartsWith(data, size, i, "<![CDATA[")) {
            if (!root_seen || root_closed) {
                return false;
            }
            const std::size_t end = Find(data, size, i + 9, "]]>");
            if (end == std::string::npos) {
                return false;
            }
            i = end + 3;
            continue;
        }
        if (StartsWith(data, size, i, "<?")) {
            const std::size_t end = Find(data, size, i + 2, "?>");
            if (end == std::string::npos) {
                return false;
            }
            i = end + 2;
            continue;
        }
        if (StartsWith(data, size, i, "<!")) {
            // DOCTYPE without an internal subset only; reject entities/conditional sections.
            const char* end = static_cast<const char*>(
                std::find(data + i + 2, data + size, '>'));
            if (end == data + size ||
                std::find(data + i + 2, end, '[') != end) {
                return false;
            }
            i = static_cast<std::size_t>(end - data) + 1;
            continue;
        }
        if (i + 1 < size && data[i + 1] == '/') {
            i += 2;
            if (depth <= 0 || i >= size || !IsNameStart(data[i])) {
                return false;
            }
            while (i < size && IsNameChar(data[i])) {
                ++i;
            }
            skip_ws();
            if (i >= size || data[i] != '>') {
                return false;
            }
            ++i;
            --depth;
            if (depth == 0) {
                root_closed = true;
            }
            continue;
        }

        // Start tag.
        ++i;
        if (i >= size || !IsNameStart(data[i])) {
            return false;
        }
        while (i < size && IsNameChar(data[i])) {
            ++i;
        }
        if (!root_seen) {
            root_seen = true;
        } else if (root_closed) {
            return false;
        }

        bool self_closing = false;
        while (i < size) {
            skip_ws();
            if (i >= size) {
                return false;
            }
            if (data[i] == '>') {
                ++i;
                break;
            }
            if (data[i] == '/') {
                ++i;
                if (i >= size || data[i] != '>') {
                    return false;
                }
                ++i;
                self_closing = true;
                break;
            }
            if (!IsNameStart(data[i])) {
                return false;
            }
            while (i < size && IsNameChar(data[i])) {
                ++i;
            }
            skip_ws();
            if (i >= size || data[i] != '=') {
                return false;
            }
            ++i;
            skip_ws();
            if (i >= size || (data[i] != '"' && data[i] != '\'')) {
                return false;
            }
            const char quote = data[i++];
            const std::size_t value_start = i;
            while (i < size && data[i] != quote) {
                if (data[i] == '<') {
                    return false;
                }
                ++i;
            }
            if (i >= size || i == value_start) {
                return false;
            }
            ++i;
        }

        if (!self_closing) {
            if (++depth > static_cast<int>(kMaxXmlDepth)) {
                return false;
            }
        } else if (depth == 0) {
            root_closed = true;
        }
    }
    return root_seen && root_closed && depth == 0;
}

bool ParseHttpUrl(const char* url, std::string& host, std::string& port, std::string& path) {
    if (!url) {
        return false;
    }
    const std::size_t len = BoundedLen(url, kMaxControlUrl + 1);
    if (len == 0 || len > kMaxControlUrl) {
        return false;
    }
    std::string s(url, len);
    std::string lower = s;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower.rfind("http://", 0) != 0) {
        return false; // https, ftp and relative URLs are not accepted for discovery descriptions
    }
    std::size_t i = 7;
    const std::size_t host_start = i;
    while (i < s.size() && s[i] != ':' && s[i] != '/' && s[i] != '@' && s[i] != '[') {
        ++i;
    }
    if (i == host_start || i - host_start > 255) {
        return false;
    }
    host = s.substr(host_start, i - host_start);
    for (char c : host) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '-') {
            return false;
        }
    }
    port = "80";
    if (i < s.size() && s[i] == ':') {
        ++i;
        const std::size_t port_start = i;
        while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
            ++i;
        }
        if (i == port_start || i - port_start > 5) {
            return false;
        }
        port = s.substr(port_start, i - port_start);
        const long value = std::strtol(port.c_str(), nullptr, 10);
        if (value <= 0 || value > 65535) {
            return false;
        }
    }
    if (i < s.size() && s[i] != '/') {
        return false;
    }
    path = i < s.size() ? s.substr(i) : std::string("/");
    if (path.size() > 512) {
        return false;
    }
    for (char c : path) {
        if (static_cast<unsigned char>(c) <= 0x20) {
            return false;
        }
    }
    return true;
}

namespace {

#ifdef _WIN32
bool SetNonBlocking(net_socket s) {
    u_long mode = 1;
    return ioctlsocket(s, FIONBIO, &mode) == 0;
}
bool ConnectInProgress() {
    return WSAGetLastError() == WSAEWOULDBLOCK;
}
int LastConnectError(net_socket s) {
    int error = 0;
    int len = sizeof(error);
    getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &len);
    return error;
}
#else
bool SetNonBlocking(net_socket s) {
    const int flags = fcntl(s, F_GETFL, 0);
    return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}
bool ConnectInProgress() {
    return errno == EINPROGRESS;
}
int LastConnectError(net_socket s) {
    int error = 0;
    socklen_t len = sizeof(error);
    getsockopt(s, SOL_SOCKET, SO_ERROR, &error, &len);
    return error;
}
#endif

bool WaitReady(net_socket s, bool write, int timeout_ms) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s, &set);
    timeval timeout{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
#ifdef _WIN32
    const int rc = select(0, write ? nullptr : &set, write ? &set : nullptr, nullptr, &timeout);
#else
    const int rc = select(s + 1, write ? nullptr : &set, write ? &set : nullptr, nullptr, &timeout);
#endif
    return rc > 0;
}

void CloseSocket(net_socket s) {
#ifdef _WIN32
    ::closesocket(s);
#else
    ::close(s);
#endif
}

} // namespace

bool FetchDescription(const char* url, std::string& body, std::string* local_addr) {
    body.clear();
    std::string host;
    std::string port;
    std::string path;
    if (!ParseHttpUrl(url, host, port, path)) {
        return false;
    }

    // One total budget for connect, send and receive. Per-read timeouts alone let a hostile
    // server trickle bytes forever and hold UpnpMap::Stop.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    const auto remaining_ms = [&]() -> int {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - std::chrono::steady_clock::now())
                              .count();
        return left > 0 ? static_cast<int>(left) : 0;
    };

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* result = nullptr;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &result) != 0 || !result) {
        return false;
    }

    net_socket s = CreateSocketEx(result->ai_family, result->ai_socktype, result->ai_protocol);
#ifdef _WIN32
    const bool invalid = s == INVALID_SOCKET;
#else
    const bool invalid = s < 0;
#endif
    if (invalid) {
        freeaddrinfo(result);
        return false;
    }
    if (!SetNonBlocking(s)) {
        CloseSocket(s);
        freeaddrinfo(result);
        return false;
    }

    if (::connect(s, result->ai_addr, static_cast<socklen_t>(result->ai_addrlen)) != 0) {
        if (!ConnectInProgress() || remaining_ms() == 0 || !WaitReady(s, true, remaining_ms()) ||
            LastConnectError(s) != 0) {
            CloseSocket(s);
            freeaddrinfo(result);
            return false;
        }
    }
    freeaddrinfo(result);

    if (local_addr) {
        sockaddr_in local{};
        socklen_t len = sizeof(local);
        char text[INET_ADDRSTRLEN]{};
        if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0 &&
            inet_ntop(AF_INET, &local.sin_addr, text, sizeof(text))) {
            *local_addr = text;
        }
    }

    std::string request = "GET " + path + " HTTP/1.1\r\nHost: " + host + "\r\n" +
                          "Connection: close\r\nAccept: text/xml\r\n\r\n";
    std::size_t sent = 0;
    while (sent < request.size()) {
#ifdef _WIN32
        const int n = ::send(s, request.data() + sent, static_cast<int>(request.size() - sent), 0);
#else
        const ssize_t n = ::send(s, request.data() + sent, request.size() - sent, MSG_NOSIGNAL);
#endif
        if (n <= 0) {
            CloseSocket(s);
            return false;
        }
        sent += static_cast<std::size_t>(n);
    }

    std::string response;
    response.reserve(16 * 1024);
    char buffer[4096];
    while (true) {
        if (remaining_ms() == 0 || !WaitReady(s, false, remaining_ms())) {
            CloseSocket(s);
            return false;
        }
#ifdef _WIN32
        const int n = ::recv(s, buffer, sizeof(buffer), 0);
#else
        const ssize_t n = ::recv(s, buffer, sizeof(buffer), 0);
#endif
        if (n < 0) {
#ifndef _WIN32
            if (errno == EINTR) {
                continue;
            }
#endif
            CloseSocket(s);
            return false;
        }
        if (n == 0) {
            break;
        }
        if (response.size() + static_cast<std::size_t>(n) > kMaxDescription + 8192) {
            CloseSocket(s);
            return false;
        }
        response.append(buffer, static_cast<std::size_t>(n));
    }
    CloseSocket(s);

    const std::size_t header_end = response.find("\r\n\r\n");
    if (header_end == std::string::npos) {
        return false;
    }
    const std::string head = response.substr(0, header_end);
    if (head.rfind("HTTP/1.", 0) != 0 || head.find(" 200 ") == std::string::npos) {
        return false;
    }
    std::string lower = head;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower.find("transfer-encoding:") != std::string::npos &&
        lower.find("chunked") != std::string::npos) {
        return false;
    }
    const std::size_t content_length = lower.find("content-length:");
    if (content_length != std::string::npos) {
        const std::size_t value_start =
            lower.find_first_not_of(" \t", content_length + std::strlen("content-length:"));
        const long long value = value_start == std::string::npos
                                    ? -1
                                    : std::strtoll(lower.c_str() + value_start, nullptr, 10);
        if (value < 0 || static_cast<std::size_t>(value) > kMaxDescription) {
            return false;
        }
    }

    body = response.substr(header_end + 4);
    return body.size() <= kMaxDescription;
}

} // namespace Libraries::Net::UPnPBounds
