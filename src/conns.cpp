#include "conns.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <iostream>
#include <set>
#include <vector>

namespace fastdl {

namespace {

std::string tcp_state_name(DWORD state) {
    switch (state) {
        case MIB_TCP_STATE_CLOSED:     return "CLOSED";
        case MIB_TCP_STATE_LISTEN:     return "LISTEN";
        case MIB_TCP_STATE_SYN_SENT:   return "SYN_SENT";
        case MIB_TCP_STATE_SYN_RCVD:   return "SYN_RECV";
        case MIB_TCP_STATE_ESTAB:      return "ESTABLISHED";
        case MIB_TCP_STATE_FIN_WAIT1:  return "FIN_WAIT1";
        case MIB_TCP_STATE_FIN_WAIT2:  return "FIN_WAIT2";
        case MIB_TCP_STATE_CLOSE_WAIT: return "CLOSE_WAIT";
        case MIB_TCP_STATE_CLOSING:    return "CLOSING";
        case MIB_TCP_STATE_LAST_ACK:   return "LAST_ACK";
        case MIB_TCP_STATE_TIME_WAIT:  return "TIME_WAIT";
        case MIB_TCP_STATE_DELETE_TCB: return "DELETE_TCB";
        default:                       return "UNKNOWN";
    }
}

bool is_invalid_state(DWORD state) {
    switch (state) {
        case MIB_TCP_STATE_SYN_SENT:
        case MIB_TCP_STATE_SYN_RCVD:
        case MIB_TCP_STATE_FIN_WAIT1:
        case MIB_TCP_STATE_FIN_WAIT2:
        case MIB_TCP_STATE_CLOSE_WAIT:
        case MIB_TCP_STATE_LAST_ACK:
        case MIB_TCP_STATE_CLOSING:
            return true;
        default:
            return false;
    }
}

std::string ipv4_to_str(DWORD addr) {
    in_addr a{};
    a.s_addr = addr;
    char buf[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &a, buf, sizeof(buf));
    return buf;
}

} // namespace

std::vector<TcpConnInfo> scan_tcp_connections(bool only_invalid) {
    std::vector<TcpConnInfo> out;
    DWORD size = 0;
    GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0);
    if (size == 0) return out;

    std::vector<uint8_t> buf(size);
    if (GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0) != NO_ERROR) {
        return out;
    }

    auto* table = reinterpret_cast<PMIB_TCPTABLE_OWNER_PID>(buf.data());
    out.reserve(table->dwNumEntries);
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& r = table->table[i];
        bool inv = is_invalid_state(r.dwState);
        if (only_invalid && !inv) continue;

        TcpConnInfo info;
        info.status = tcp_state_name(r.dwState);
        info.local_ip = ipv4_to_str(r.dwLocalAddr);
        info.local_port = ntohs(static_cast<u_short>(r.dwLocalPort));
        info.laddr_s = info.local_ip + ":" + std::to_string(info.local_port);
        info.has_remote = (r.dwState != MIB_TCP_STATE_LISTEN && (r.dwRemoteAddr != 0 || r.dwRemotePort != 0));
        if (info.has_remote) {
            info.remote_ip = ipv4_to_str(r.dwRemoteAddr);
            info.remote_port = ntohs(static_cast<u_short>(r.dwRemotePort));
            info.raddr_s = info.remote_ip + ":" + std::to_string(info.remote_port);
        } else {
            info.raddr_s = "*";
        }
        info.pid = r.dwOwningPid;
        info.invalid = inv;
        out.push_back(std::move(info));
    }
    return out;
}

std::pair<bool, std::string> close_tcp_connection(const std::string& local_ip, uint16_t local_port,
                                                  const std::string& remote_ip, uint16_t remote_port) {
    if (remote_ip.empty()) return {false, "无远端地址（监听态），跳过"};
    if (local_ip.find(':') != std::string::npos || remote_ip.find(':') != std::string::npos) {
        return {false, "IPv6 连接暂不支持清理"};
    }
    in_addr la{}, ra{};
    if (inet_pton(AF_INET, local_ip.c_str(), &la) != 1 || inet_pton(AF_INET, remote_ip.c_str(), &ra) != 1) {
        return {false, "无效 IP 地址"};
    }
    MIB_TCPROW row{};
    row.dwState = MIB_TCP_STATE_DELETE_TCB;
    row.dwLocalAddr = la.s_addr;
    row.dwLocalPort = htons(local_port);
    row.dwRemoteAddr = ra.s_addr;
    row.dwRemotePort = htons(remote_port);

    DWORD ret = SetTcpEntry(&row);
    if (ret == NO_ERROR) return {true, ""};
    if (ret == ERROR_ACCESS_DENIED || ret == ERROR_ELEVATION_REQUIRED) {
        return {false, "需要管理员权限"};
    }
    return {false, "错误码 " + std::to_string(ret)};
}

std::tuple<int, int, std::vector<std::string>> clear_invalid_connections(bool verbose) {
    auto items = scan_tcp_connections(true);
    int tried = 0, ok = 0;
    std::set<std::string> err_set;
    for (const auto& c : items) {
        if (!c.has_remote) continue;
        ++tried;
        auto [good, msg] = close_tcp_connection(c.local_ip, c.local_port, c.remote_ip, c.remote_port);
        if (good) {
            ++ok;
            if (verbose) {
                std::cout << "  已断开 " << c.laddr_s << " -> " << c.raddr_s << " (" << c.status << ")\n";
            }
        } else if (!msg.empty()) {
            err_set.insert(msg);
        }
    }
    return {tried, ok, std::vector<std::string>(err_set.begin(), err_set.end())};
}

} // namespace fastdl
