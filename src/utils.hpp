#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace fastdl {

// UTF-8 <-> UTF-16 转换（Windows 宽字符 API 与 filesystem::path 互通）
std::wstring utf8_to_wide(const std::string& s);
std::string wide_to_utf8(const std::wstring& w);
std::filesystem::path to_path(const std::string& utf8);
std::string from_path(const std::filesystem::path& p);

// 用户目录与默认下载目录
std::string user_home_dir();
std::string default_download_dir();
std::string exe_dir();

// 人类可读格式化
std::string human_bytes(double n);
std::string human_rate(double bps);
std::string human_eta(double secs); // secs < 0 表示未知

// 文件名清洗（Windows 规则）
std::string sanitize_filename(const std::string& name, const std::string& fallback = "download");

// 磁盘剩余空间（字节）
uint64_t disk_free(const std::string& path);

// 大小/限速字符串解析（如 "8M", "512K"）
int64_t parse_size(const std::string& s);
double parse_limit(const std::string& s);

// URL 编解码与拆分
struct ParsedUrl {
    std::string scheme;   // 小写 http/https/ftp
    std::string user;
    std::string password;
    std::string host;     // 小写，IPv6 不含方括号
    uint16_t port = 0;    // 0 表示未显式指定
    std::string path;     // 含前导 /
    std::string query;    // 不含 ?
    bool valid = false;

    uint16_t effective_port() const;
    std::string path_and_query() const;
};

ParsedUrl parse_url(const std::string& url);
std::string url_decode(const std::string& s);
std::string url_encode(const std::string& s, const std::string& safe = "");
std::string get_query_param(const std::string& query, const std::string& key);

// 十六进制与随机字节
std::string to_hex(const uint8_t* data, size_t len);
std::string to_hex(const std::vector<uint8_t>& data);
std::optional<std::vector<uint8_t>> from_hex(const std::string& hex);
std::vector<uint8_t> random_bytes(size_t n);

// 字符串工具
std::string trim(const std::string& s);
std::string to_lower(std::string s);
bool starts_with_ci(const std::string& s, const std::string& prefix);

// SHA-256（基于 Windows CNG BCrypt）
std::string sha256_file(const std::string& path);

// 文件读写辅助
std::optional<std::string> read_text_file(const std::string& path);
bool write_text_file(const std::string& path, const std::string& content);

// 单调时钟（秒）
double monotonic_seconds();
double epoch_seconds();

} // namespace fastdl
