#include "config.hpp"

#include "mini_json.hpp"
#include "utils.hpp"

#include <filesystem>

namespace fs = std::filesystem;

namespace fastdl {

std::string Config::userhash_hex() const {
    return to_hex(userhash);
}

std::string default_config_path() {
    fs::path p = to_path(user_home_dir()) / ".fastdl" / "config.json";
    return from_path(p);
}

Config load_config(const std::string& path_in) {
    std::string path = path_in.empty() ? default_config_path() : path_in;
    Config cfg;
    if (auto txt = read_text_file(path)) {
        try {
            auto root = json::parse(*txt);
            if (auto v = root.get("userhash"); v && v->is_string() && v->as_string().size() == 32) {
                if (auto h = from_hex(v->as_string())) cfg.userhash = *h;
            }
            if (auto v = root.get("tcp_port")) cfg.tcp_port = static_cast<uint16_t>(v->as_int(4662));
            if (auto v = root.get("threads")) cfg.threads = static_cast<int>(v->as_int(128));
            if (auto v = root.get("max_sources")) cfg.max_sources = static_cast<int>(v->as_int(6));
            if (auto v = root.get("servers"); v && v->is_array()) {
                for (const auto& item : v->as_array()) {
                    if (item.is_array() && item.as_array().size() >= 2) {
                        cfg.servers.emplace_back(
                            item.as_array()[0].as_string(),
                            static_cast<uint16_t>(item.as_array()[1].as_int())
                        );
                    }
                }
            }
            if (auto v = root.get("download_dir")) cfg.download_dir = v->as_string();
            if (auto v = root.get("iface_ip")) cfg.iface_ip = v->as_string();
            if (auto v = root.get("iface_name")) cfg.iface_name = v->as_string();
            if (auto v = root.get("proxy")) cfg.proxy = v->as_string();
            if (auto v = root.get("gh_accel")) cfg.gh_accel = v->as_bool(true);
        } catch (...) {
            // 配置损坏则使用默认值
        }
    }
    if (cfg.userhash.size() != 16) {
        cfg.userhash = random_bytes(16);
        save_config(cfg, path);
    }
    return cfg;
}

void save_config(const Config& cfg, const std::string& path_in) {
    std::string path = path_in.empty() ? default_config_path() : path_in;
    json::Array servers_arr;
    for (const auto& [h, p] : cfg.servers) {
        json::Array pair;
        pair.emplace_back(h);
        pair.emplace_back(static_cast<int64_t>(p));
        servers_arr.emplace_back(std::move(pair));
    }
    json::Object obj;
    obj["userhash"] = cfg.userhash_hex();
    obj["tcp_port"] = static_cast<int64_t>(cfg.tcp_port);
    obj["threads"] = static_cast<int64_t>(cfg.threads);
    obj["max_sources"] = static_cast<int64_t>(cfg.max_sources);
    obj["servers"] = std::move(servers_arr);
    obj["download_dir"] = cfg.download_dir;
    obj["iface_ip"] = cfg.iface_ip;
    obj["iface_name"] = cfg.iface_name;
    obj["proxy"] = cfg.proxy;
    obj["gh_accel"] = cfg.gh_accel;
    write_text_file(path, json::dump(json::Value(std::move(obj)), 2));
}

} // namespace fastdl
