// Reviewer repro: one interface carries both a public /24 and a private alias. An on-link
// public destination must stay INTERNET; the private subnet on the same NIC stays LOCAL.
// Run inside a fresh network namespace (`unshare -rn`) with CAP_NET_ADMIN.
#include "platform.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <linux/if_link.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

int NlOpen() {
    const int fd = ::socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    if (fd < 0) return -1;
    sockaddr_nl local{};
    local.nl_family = AF_NETLINK;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool NlTalk(int fd, nlmsghdr* request) {
    sockaddr_nl kernel{};
    kernel.nl_family = AF_NETLINK;
    if (::sendto(fd, request, request->nlmsg_len, 0,
                 reinterpret_cast<sockaddr*>(&kernel), sizeof(kernel)) < 0) {
        return false;
    }
    char reply[4096];
    ssize_t received = ::recv(fd, reply, sizeof(reply), 0);
    if (received < static_cast<ssize_t>(sizeof(nlmsghdr))) return false;
    for (nlmsghdr* nlh = reinterpret_cast<nlmsghdr*>(reply);
         NLMSG_OK(nlh, static_cast<unsigned>(received)); nlh = NLMSG_NEXT(nlh, received)) {
        if (nlh->nlmsg_type == NLMSG_ERROR) {
            const auto* error = static_cast<const nlmsgerr*>(NLMSG_DATA(nlh));
            return error->error == 0;
        }
    }
    return false;
}

void AddAttr(nlmsghdr* nlh, size_t max, int type, const void* data, size_t len) {
    const size_t offset = NLMSG_ALIGN(nlh->nlmsg_len);
    const size_t needed = RTA_ALIGN(RTA_LENGTH(len));
    if (offset + needed > max) return;
    auto* attr = reinterpret_cast<rtattr*>(reinterpret_cast<char*>(nlh) + offset);
    attr->rta_type = static_cast<unsigned short>(type);
    attr->rta_len = static_cast<unsigned short>(RTA_LENGTH(len));
    std::memcpy(RTA_DATA(attr), data, len);
    nlh->nlmsg_len = static_cast<unsigned>(offset + needed);
}

bool SetLinkUp(int fd, unsigned index) {
    struct {
        nlmsghdr nlh;
        ifinfomsg info;
    } up{};
    up.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(ifinfomsg));
    up.nlh.nlmsg_type = RTM_NEWLINK;
    up.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    up.info.ifi_family = AF_UNSPEC;
    up.info.ifi_index = static_cast<int>(index);
    up.info.ifi_flags = IFF_UP;
    up.info.ifi_change = IFF_UP;
    return NlTalk(fd, &up.nlh);
}

bool CreateDummy(int fd, const char* name, const char* address, unsigned prefix) {
    if (::if_nametoindex(name) == 0) {
        struct {
            nlmsghdr nlh;
            ifinfomsg info;
            char attrs[512];
        } link{};
        link.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(ifinfomsg));
        link.nlh.nlmsg_type = RTM_NEWLINK;
        link.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL;
        link.info.ifi_family = AF_UNSPEC;
        AddAttr(&link.nlh, sizeof(link), IFLA_IFNAME, name, std::strlen(name) + 1);
        const size_t nest_offset = NLMSG_ALIGN(link.nlh.nlmsg_len);
        auto* info = reinterpret_cast<rtattr*>(reinterpret_cast<char*>(&link) + nest_offset);
        info->rta_type = IFLA_LINKINFO;
        info->rta_len = RTA_LENGTH(0);
        link.nlh.nlmsg_len = static_cast<unsigned>(nest_offset + RTA_ALIGN(info->rta_len));
        AddAttr(&link.nlh, sizeof(link), IFLA_INFO_KIND, "dummy", 6);
        info->rta_len = static_cast<unsigned short>(link.nlh.nlmsg_len - nest_offset);
        if (!NlTalk(fd, &link.nlh)) {
            std::fprintf(stderr, "cannot create %s: %s\n", name, std::strerror(errno));
            return false;
        }
    }
    const unsigned index = ::if_nametoindex(name);
    if (index == 0) return false;

    struct {
        nlmsghdr nlh;
        ifaddrmsg info;
        char attrs[128];
    } addr{};
    addr.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(ifaddrmsg));
    addr.nlh.nlmsg_type = RTM_NEWADDR;
    addr.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE;
    addr.info.ifa_family = AF_INET;
    addr.info.ifa_prefixlen = static_cast<unsigned char>(prefix);
    addr.info.ifa_index = index;
    addr.info.ifa_scope = RT_SCOPE_UNIVERSE;
    in_addr parsed{};
    if (::inet_pton(AF_INET, address, &parsed) != 1) return false;
    AddAttr(&addr.nlh, sizeof(addr), IFA_LOCAL, &parsed, sizeof(parsed));
    AddAttr(&addr.nlh, sizeof(addr), IFA_ADDRESS, &parsed, sizeof(parsed));
    if (prefix > 0 && prefix <= 30) {
        // Dummy links are IFF_BROADCAST; without IFA_BROADCAST the kernel reports the address
        // itself, which is not what a real NIC does.
        const uint32_t mask = 0xFFFFFFFFu << (32 - prefix);
        const uint32_t broadcast = htonl((ntohl(parsed.s_addr) & mask) | ~mask);
        AddAttr(&addr.nlh, sizeof(addr), IFA_BROADCAST, &broadcast, sizeof(broadcast));
    }
    if (!NlTalk(fd, &addr.nlh)) return false;

    return SetLinkUp(fd, index);
}

bool Check(const char* ip, bool want_local) {
    const gvnet::platform::RouteInfo route = gvnet::platform::QueryRoute(ip);
    const bool local = route.found && route.prefix_len > 1 &&
                       (route.vpn_interface || (route.on_link && route.local_interface));
    std::printf("%s found=%d prefix=%u on_link=%d vpn=%d local_if=%d if=%s local=%d want=%d\n",
                ip, route.found, route.prefix_len, route.on_link, route.vpn_interface,
                route.local_interface, route.interface_name.c_str(), local, want_local);
    return local == want_local;
}

} // namespace

int main(int argc, char** argv) {
    const int fd = NlOpen();
    if (fd < 0) {
        std::fprintf(stderr, "netlink unavailable\n");
        return 2;
    }
    if (argc > 1 && std::strcmp(argv[1], "--setup-discovery") == 0) {
        // One /24 with the server address and a second host address, so the raw-socket test
        // can spoof the subnet broadcast as a source and also send a real unicast query.
        // A new network namespace starts with loopback down; local-to-local delivery (the raw
        // spoofed packet and the unicast client) needs it up.
        const unsigned loopback = ::if_nametoindex("lo");
        const bool ok = loopback != 0 && SetLinkUp(fd, loopback) &&
                        CreateDummy(fd, "dummy0", "192.168.1.1", 24) &&
                        CreateDummy(fd, "dummy0", "192.168.1.2", 24);
        ::close(fd);
        return ok ? 0 : 2;
    }
    bool ok = CreateDummy(fd, "dummy0", "203.0.113.1", 24) &&
              CreateDummy(fd, "dummy0", "192.168.50.1", 24);
    ::close(fd);
    if (!ok) return 2;
    ok = Check("203.0.113.9", false);
    ok = Check("192.168.50.9", true) && ok;
    return ok ? 0 : 1;
}
