#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace fastdl {

class HttpError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct HttpRequestOptions {
    std::map<std::string, std::string> headers;
    std::string proxy;        // http://... 或 socks5://...
    std::string source_ip;    // 绑定源 IP（空=不绑定）
    int connect_timeout_sec = 10;
    int read_timeout_sec = 10;
    int max_redirects = 10;
    bool read_body = true;    // false 表示只读响应头（用于探针或 stream）
    std::atomic<bool>* stop = nullptr;
};

struct HttpResponse {
    int status_code = 0;
    std::map<std::string, std::string> headers; // key 全小写
    std::string final_url;
    std::string body;

    std::string header(const std::string& key_lower) const;
};

// 流式 GET：on_headers 可选（返回 false 可提前中止，不读 body）；
// on_chunk 返回 false 可主动中止（如 stop/yield）
HttpResponse http_get_stream(
    const std::string& url,
    const HttpRequestOptions& opts,
    const std::function<bool(const HttpResponse&)>& on_headers,
    const std::function<bool(const uint8_t*, size_t)>& on_chunk);

// 简单 GET（把 body 读入 HttpResponse::body）
HttpResponse http_get(const std::string& url, const HttpRequestOptions& opts = {});

// 验证源 IP 当前是否能外连
bool bind_ip_ok(const std::string& ip);

} // namespace fastdl
