#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace fastdl {

struct Config {
    std::vector<uint8_t> userhash;                       // 16 字节身份标识
    uint16_t tcp_port = 4662;                            // 广告端口
    std::vector<std::pair<std::string, uint16_t>> servers;
    int threads = 128;
    int max_sources = 6;
    std::string download_dir;
    std::string iface_ip;
    std::string iface_name;
    std::string proxy;
    bool gh_accel = true;

    std::string userhash_hex() const;
};

std::string default_config_path();
Config load_config(const std::string& path = "");
void save_config(const Config& cfg, const std::string& path = "");

} // namespace fastdl
