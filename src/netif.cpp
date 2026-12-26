#include "netif.hpp"

#include "utils.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <algorithm>
#include <vector>

namespace fastdl {

namespace {

bool is_virtual_name(const std::string& name) {
    static const char* hints[] = {
        "vmware", "vethernet", "hyper-v", "virtual", "tap", "tun", "wintun", "loopback",
        "bluetooth", "teredo", "isatap", "vpn", "clash", "mihomo", "虚拟", "蓝牙", "加速",
        "docker", "veth", "virbr", "br-", "tailscale", "zerotier", "wg", "lxd"
    };
    std::string low = to_lower(name);
    for (const char* h : hints) {
        if (low.find(h) != std::string::npos) return true;
    }
    return false;
}

} // namespace

std::vector<NetInterface> list_interfaces(bool include_down) {
    std::vector<NetInterface> out;
    ULONG buf_len = 16 * 1024;
    std::vector<uint8_t> buf(buf_len);
    ULONG ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                     nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &buf_len);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(buf_len);
        ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                   nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &buf_len);
    }
    if (ret != NO_ERROR) return out;

    for (auto* a = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()); a; a = a->Next) {
        bool up = (a->OperStatus == IfOperStatusUp);
        if (!include_down && !up) continue;
        std::string name = a->FriendlyName ? wide_to_utf8(a->FriendlyName) : (a->AdapterName ? a->AdapterName : "");
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
            char ip_buf[INET_ADDRSTRLEN] = {};
            if (!inet_ntop(AF_INET, &sin->sin_addr, ip_buf, sizeof(ip_buf))) continue;
            std::string ip = ip_buf;
            std::string kind;
            if (ip.rfind("127.", 0) == 0 || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
                kind = "loopback";
            } else if (is_virtual_name(name)) {
                kind = "virtual";
            } else {
                kind = "physical";
            }
            out.push_back(NetInterface{name, ip, up, kind});
        }
    }

    std::sort(out.begin(), out.end(), [](const NetInterface& a, const NetInterface& b) {
        bool ap = (a.kind != "physical");
        bool bp = (b.kind != "physical");
        if (ap != bp) return ap < bp;
        if (a.up != b.up) return a.up > b.up;
        return a.name < b.name;
    });
    return out;
}

std::optional<NetInterface> default_interface() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return std::nullopt;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(80);
    inet_pton(AF_INET, "223.5.5.5", &dst.sin_addr);

    std::string ip;
    if (connect(s, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) == 0) {
        sockaddr_in local{};
        int len = sizeof(local);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            char ip_buf[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, &local.sin_addr, ip_buf, sizeof(ip_buf))) {
                ip = ip_buf;
            }
        }
    }
    closesocket(s);
    if (ip.empty()) return std::nullopt;

    for (const auto& it : list_interfaces()) {
        if (it.ip == ip) return it;
    }
    return NetInterface{"默认出口", ip, true, "physical"};
}

} // namespace fastdl
