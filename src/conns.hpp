#pragma once

#include <cstdint>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace fastdl {

struct TcpConnInfo {
    std::string status;
    std::string local_ip;
    uint16_t local_port = 0;
    std::string remote_ip;
    uint16_t remote_port = 0;
    std::string laddr_s;
    std::string raddr_s;
    uint32_t pid = 0;
    bool has_remote = false;
    bool invalid = false;
};

std::vector<TcpConnInfo> scan_tcp_connections(bool only_invalid = false);
std::pair<bool, std::string> close_tcp_connection(const std::string& local_ip, uint16_t local_port,
                                                  const std::string& remote_ip, uint16_t remote_port);
std::tuple<int, int, std::vector<std::string>> clear_invalid_connections(bool verbose = false);

} // namespace fastdl
