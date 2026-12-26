#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>

namespace fastdl {

class DownloadError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct DirectOptions {
    std::string dest_dir = ".";
    int threads = 128;
    int64_t chunk_size = 0; // 0 = 自动
    bool resume = true;
    std::string engine = "native"; // "native" | "aria2"
    int timeout = 30;
    std::atomic<bool>* stop = nullptr;
    std::map<std::string, std::string> headers;
    std::string proxy;
    double limit_bps = 0.0;
    std::string source_ip;
    bool gh_accel = true;
};

// 返回：0 成功，1 部分/可续传，2 失败；不可恢复错误抛 DownloadError
int direct_download(const std::string& url, const DirectOptions& opts);

} // namespace fastdl
