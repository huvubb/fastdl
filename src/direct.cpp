#include "direct.hpp"

#include "ftp.hpp"
#include "http_client.hpp"
#include "mini_json.hpp"
#include "netif.hpp"
#include "progress.hpp"
#include "utils.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace fastdl {

namespace {

constexpr int64_t MIN_INIT_CHUNK = 2LL << 20;   // 初始分片下限 2 MiB
constexpr int64_t MIN_SPLIT_REM = 512LL << 10;  // 动态切尾最小剩余 512 KiB
constexpr size_t WRITE_BUF_SIZE = 256 << 10;    // 每线程写缓冲 256 KiB（消灭逐包 flush）
constexpr int READ_TIMEOUT_CAP = 8;             // 无数据 8s 超时，快速释放僵死连接
constexpr int MAX_SEG_HARD_RETRIES = 8;         // 硬故障最大重试次数
constexpr int MAX_SEG_STALL_RETRIES = 10;       // 慢连熔断最大换线次数

// 慢连接实时熔断参数（彻底消灭最后 20% 掉到 10KB/s）
constexpr double STALL_GRACE_SEC = 3.0;         // 建连后给 3s 慢启动预热
constexpr double STALL_WINDOW_SEC = 2.5;        // 滑动测速窗口 2.5s
constexpr double STALL_MIN_BPS = 64.0 * 1024.0; // 单连接低于 64 KB/s 视为僵尸慢连接
constexpr double HEDGE_DELAY_SEC = 1.5;         // 小尾巴超过 1.5s 未完 → 发起双连竞赛

// GitHub 镜像加速参数
constexpr int64_t GH_PROBE_BYTES = 1LL << 20;
constexpr double GH_PROBE_BUDGET = 2.0;
constexpr double GH_RACE_BUDGET = 3.0;
constexpr double GH_PROBE_GOOD_MBS = 3.0;
constexpr double GH_CACHE_TTL = 7.0 * 86400.0;

const std::vector<std::string>& gh_mirrors() {
    static const std::vector<std::string> m = {
        "https://edgeone.gh-proxy.org",
        "https://gh-proxy.org",
        "https://v6.gh-proxy.org",
        "https://ghfast.top",
        "https://ghproxy.net",
        "https://gh-proxy.com",
    };
    return m;
}

bool is_loopback_url(const std::string& url) {
    ParsedUrl u = parse_url(url);
    if (!u.valid) return false;
    return u.host == "localhost" || u.host == "::1" || u.host.rfind("127.", 0) == 0;
}

bool is_github_url(const std::string& url) {
    static const std::set<std::string> hosts = {
        "github.com", "codeload.github.com", "raw.githubusercontent.com",
        "gist.githubusercontent.com", "objects.githubusercontent.com"
    };
    ParsedUrl u = parse_url(url);
    return u.valid && hosts.count(u.host) > 0;
}

bool dns_poisoned(const std::string& url) {
    if (is_loopback_url(url)) return false;
    ParsedUrl u = parse_url(url);
    if (!u.valid) return false;
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* res = nullptr;
    if (getaddrinfo(u.host.c_str(), "443", &hints, &res) != 0 || !res) return false;

    bool any = false;
    bool all_bad = true;
    for (addrinfo* p = res; p; p = p->ai_next) {
        char buf[INET6_ADDRSTRLEN] = {};
        if (p->ai_family == AF_INET) {
            auto* sin = reinterpret_cast<sockaddr_in*>(p->ai_addr);
            if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
                any = true;
                std::string ip = buf;
                if (ip.rfind("127.", 0) != 0 && ip.rfind("0.", 0) != 0) all_bad = false;
            }
        } else if (p->ai_family == AF_INET6) {
            auto* sin6 = reinterpret_cast<sockaddr_in6*>(p->ai_addr);
            if (inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf))) {
                any = true;
                std::string ip = buf;
                if (ip != "::1" && ip != "::") all_bad = false;
            }
        }
    }
    freeaddrinfo(res);
    return any && all_bad;
}

std::string resolve_effective_source_ip(const std::string& requested_ip,
                                        const std::string& proxy,
                                        bool auto_bind) {
    std::string bind_ip = requested_ip;
    if (bind_ip.empty() && proxy.empty() && auto_bind) {
        if (auto def = default_interface()) {
            bind_ip = def->ip;
        }
    }
    if (!bind_ip.empty() && !proxy.empty()) {
        ParsedUrl px = parse_url(proxy);
        if (px.host == "127.0.0.1" || px.host == "localhost" || px.host == "::1") {
            bind_ip.clear();
        }
    }
    if (!bind_ip.empty() && !bind_ip_ok(bind_ip)) {
        bind_ip.clear();
    }
    return bind_ip;
}

std::string canonicalize_github_asset(const std::string& url) {
    static const std::set<std::string> asset_hosts = {
        "release-assets.githubusercontent.com",
        "objects.githubusercontent.com",
        "github-releases.githubusercontent.com"
    };
    ParsedUrl u = parse_url(url);
    if (!u.valid || !asset_hosts.count(u.host) ||
        u.path.find("github-production-release-asset") == std::string::npos) {
        return {};
    }
    std::string p = u.path;
    while (!p.empty() && p.front() == '/') p.erase(p.begin());
    auto s1 = p.find('/');
    if (s1 == std::string::npos) return {};
    auto s2 = p.find('/', s1 + 1);
    std::string repo_id = (s2 == std::string::npos) ? p.substr(s1 + 1) : p.substr(s1 + 1, s2 - s1 - 1);
    if (repo_id.empty() || !std::all_of(repo_id.begin(), repo_id.end(), ::isdigit)) return {};

    std::string disp = get_query_param(u.query, "response-content-disposition");
    std::smatch m;
    std::regex re(R"(filename=\"?([^\";]+)\"?)");
    if (!std::regex_search(disp, m, re)) return {};
    std::string fname = url_decode(m[1].str());

    for (const auto& prefix : gh_mirrors()) {
        try {
            HttpRequestOptions opt;
            opt.headers["Accept"] = "application/vnd.github+json";
            opt.headers["User-Agent"] = "fastdl";
            opt.connect_timeout_sec = 3;
            opt.read_timeout_sec = 6;
            auto r1 = http_get(prefix + "/https://api.github.com/repositories/" + repo_id, opt);
            if (r1.status_code != 200) continue;
            auto j1 = json::parse(r1.body);
            auto* fn_v = j1.get("full_name");
            if (!fn_v || !fn_v->is_string() || fn_v->as_string().empty()) continue;
            std::string full = fn_v->as_string();

            opt.read_timeout_sec = 10;
            auto r2 = http_get(prefix + "/https://api.github.com/repos/" + full + "/releases?per_page=100", opt);
            if (r2.status_code != 200) continue;
            auto j2 = json::parse(r2.body);
            for (const auto& rel : j2.as_array()) {
                auto* assets = rel.get("assets");
                if (!assets || !assets->is_array()) continue;
                for (const auto& a : assets->as_array()) {
                    auto* nm = a.get("name");
                    auto* dl = a.get("browser_download_url");
                    if (nm && dl && nm->as_string() == fname && !dl->as_string().empty()) {
                        return dl->as_string();
                    }
                }
            }
        } catch (...) {
            continue;
        }
    }
    return {};
}

std::string gh_cache_path() {
    return from_path(to_path(user_home_dir()) / ".fastdl" / "gh_mirror.json");
}

std::string load_mirror_cache() {
    if (auto txt = read_text_file(gh_cache_path())) {
        try {
            auto j = json::parse(*txt);
            double ts = j.get("ts") ? j.get("ts")->as_double(0.0) : 0.0;
            if (epoch_seconds() - ts > GH_CACHE_TTL) return {};
            return j.get("mirror") ? j.get("mirror")->as_string() : "";
        } catch (...) {}
    }
    return {};
}

void save_mirror_cache(const std::string& prefix) {
    json::Object o;
    o["mirror"] = prefix;
    o["ts"] = epoch_seconds();
    write_text_file(gh_cache_path(), json::dump(json::Value(std::move(o))));
}

struct RaceResult {
    std::vector<std::string> chain;
    double best_mbs = 0.0;
};

std::optional<RaceResult> race_github_mirror(const std::string& url, const std::string& source_ip) {
    std::string cached = load_mirror_cache();
    std::vector<std::string> cands;
    if (!cached.empty()) cands.push_back(cached + "/" + url);
    for (const auto& m : gh_mirrors()) {
        if (m != cached) cands.push_back(m + "/" + url);
    }
    cands.push_back(url);

    std::mutex mu;
    std::map<std::string, double> results;
    std::atomic<bool> good{false};
    std::atomic<bool> stop_probe{false};

    std::vector<std::thread> ths;
    for (const auto& cand : cands) {
        ths.emplace_back([cand, source_ip, &mu, &results, &good, &stop_probe]() {
            try {
                HttpRequestOptions opt;
                opt.source_ip = source_ip;
                opt.headers["Accept-Encoding"] = "identity";
                opt.headers["Range"] = "bytes=0-" + std::to_string(GH_PROBE_BYTES - 1);
                opt.connect_timeout_sec = 3;
                opt.read_timeout_sec = static_cast<int>(GH_PROBE_BUDGET);
                opt.stop = &stop_probe;

                double t0 = monotonic_seconds();
                int64_t got = 0;
                bool ok206 = false;
                http_get_stream(cand, opt,
                    [&](const HttpResponse& r) {
                        ok206 = (r.status_code == 206);
                        return ok206;
                    },
                    [&](const uint8_t*, size_t n) {
                        got += static_cast<int64_t>(n);
                        return got < GH_PROBE_BYTES && !stop_probe.load();
                    });
                double dt = monotonic_seconds() - t0;
                if (ok206 && dt > 0.0 && got > 0) {
                    double rate = static_cast<double>(got) / dt;
                    {
                        std::lock_guard<std::mutex> lk(mu);
                        results[cand] = rate;
                    }
                    if (rate >= GH_PROBE_GOOD_MBS * 1e6) {
                        good.store(true);
                    }
                }
            } catch (...) {}
        });
    }

    double deadline = monotonic_seconds() + GH_RACE_BUDGET;
    while (!good.load() && monotonic_seconds() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    stop_probe.store(true);
    for (auto& t : ths) {
        if (t.joinable()) t.join();
    }

    std::map<std::string, double> snap;
    {
        std::lock_guard<std::mutex> lk(mu);
        snap = results;
    }
    if (snap.empty()) return std::nullopt;

    double direct_rate = snap.count(url) ? snap[url] : 0.0;
    std::vector<std::string> mirrors;
    for (const auto& [u, r] : snap) {
        if (u != url) mirrors.push_back(u);
    }
    if (mirrors.empty()) return std::nullopt;
    std::sort(mirrors.begin(), mirrors.end(), [&](const std::string& a, const std::string& b) {
        return snap[a] > snap[b];
    });

    const std::string& best = mirrors.front();
    double best_rate = snap[best];
    if (best_rate < std::max(static_cast<double>(256 << 10), direct_rate * 1.2)) {
        return std::nullopt;
    }
    if (best.size() > url.size()) {
        std::string prefix = best.substr(0, best.size() - url.size());
        while (!prefix.empty() && prefix.back() == '/') prefix.pop_back();
        if (!prefix.empty()) save_mirror_cache(prefix);
    }

    RaceResult res;
    for (const auto& u : mirrors) {
        if (snap[u] >= static_cast<double>(256 << 10)) res.chain.push_back(u);
    }
    res.chain.push_back(url);
    res.best_mbs = best_rate / 1e6;
    return res;
}

class RateLimiter {
public:
    explicit RateLimiter(double limit_bps) : limit_(limit_bps), next_time_(monotonic_seconds()) {}

    double limit_bps() const { return limit_; }

    void wait(size_t n) {
        if (limit_ <= 0.0 || n == 0) return;
        double wait_sec = 0.0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            double now = monotonic_seconds();
            if (next_time_ < now - 0.25) next_time_ = now - 0.25;
            next_time_ += static_cast<double>(n) / limit_;
            if (next_time_ > now) {
                wait_sec = next_time_ - now;
            }
        }
        if (wait_sec > 0.0) {
            std::this_thread::sleep_for(std::chrono::duration<double>(wait_sec));
        }
    }

private:
    double limit_;
    double next_time_ = 0.0;
    std::mutex mu_;
};

struct ProbeResult {
    std::string url;
    int64_t size = 0;
    bool ranges = false;
    std::string etag;
    std::string last_modified;
    std::string filename;
    std::string final_url;
};

std::string filename_from_headers(const HttpResponse& r, const std::string& url) {
    std::string cd = r.header("content-disposition");
    auto pos = cd.find("filename=");
    if (pos != std::string::npos) {
        std::string fn = cd.substr(pos + 9);
        auto semi = fn.find(';');
        if (semi != std::string::npos) fn.resize(semi);
        fn = trim(fn);
        if (fn.size() >= 2 && fn.front() == '"' && fn.back() == '"') {
            fn = fn.substr(1, fn.size() - 2);
        }
        if (!fn.empty()) return url_decode(fn);
    }
    ParsedUrl u = parse_url(url);
    std::string p = u.path;
    while (!p.empty() && p.back() == '/') p.pop_back();
    auto sl = p.rfind('/');
    std::string last = (sl == std::string::npos) ? p : p.substr(sl + 1);
    return last.empty() ? "download" : url_decode(last);
}

ProbeResult probe_url(const std::string& url, int timeout,
                      const std::map<std::string, std::string>& headers,
                      const std::string& proxy,
                      const std::string& source_ip,
                      std::atomic<bool>* stop) {
    if (dns_poisoned(url)) {
        ParsedUrl u = parse_url(url);
        throw DownloadError(
            "DNS 被本地拦截: " + u.host + " 解析到 127.0.0.1"
            "（hosts 黑名单或 DNS 缓存，Windows 检查 C:\\Windows\\System32\\drivers\\etc\\hosts）");
    }

    HttpRequestOptions opt;
    opt.headers = headers;
    opt.headers["Accept-Encoding"] = "identity";
    opt.headers["Range"] = "bytes=0-0";
    opt.proxy = proxy;
    opt.source_ip = source_ip;
    opt.connect_timeout_sec = std::min(timeout, 10);
    opt.read_timeout_sec = std::min(timeout, READ_TIMEOUT_CAP);
    opt.read_body = false;
    opt.stop = stop;

    HttpResponse r;
    std::string last_err;
    bool ok = false;
    for (int i = 0; i < 6; ++i) {
        if (stop && stop->load()) throw DownloadError("已停止");
        try {
            r = http_get_stream(url, opt, nullptr, nullptr);
            ok = true;
            break;
        } catch (const HttpError& e) {
            last_err = e.what();
            if (i < 5) {
                double delay = std::min(0.25 * (1 << i), 0.5);
                std::this_thread::sleep_for(std::chrono::duration<double>(delay));
            }
        }
    }
    if (!ok) {
        throw DownloadError("探针失败: 连接失败（已重试 6 次）: " + last_err);
    }

    ProbeResult pr;
    pr.url = url;
    if (r.status_code == 206 && !r.header("content-range").empty()) {
        std::string cr = r.header("content-range");
        auto sl = cr.rfind('/');
        if (sl == std::string::npos) throw DownloadError("Content-Range 格式无效: " + cr);
        pr.size = std::stoll(cr.substr(sl + 1));
        pr.ranges = true;
    } else if (r.status_code == 200) {
        std::string cl = r.header("content-length");
        if (cl.empty()) throw DownloadError("服务器未返回 Content-Length");
        pr.size = std::stoll(cl);
        pr.ranges = false;
    } else {
        throw DownloadError("探针 HTTP " + std::to_string(r.status_code));
    }

    pr.etag = r.header("etag");
    pr.last_modified = r.header("last-modified");
    pr.filename = filename_from_headers(r, url);
    if (!r.final_url.empty() && r.final_url != url) {
        pr.final_url = r.final_url;
    }
    return pr;
}

int64_t file_size_or_zero(const fs::path& p) {
    std::error_code ec;
    if (!fs::exists(p, ec)) return 0;
    return static_cast<int64_t>(fs::file_size(p, ec));
}

void cleanup_workdir(const fs::path& workdir) {
    std::error_code ec;
    fs::remove_all(workdir, ec);
}

bool has_secret_headers(const std::map<std::string, std::string>& headers) {
    for (const auto& [k, _] : headers) {
        std::string lk = to_lower(k);
        if (lk == "authorization" || lk == "cookie" || lk == "x-api-key" ||
            lk == "x-auth" || lk == "private" ||
            lk.find("token") != std::string::npos || lk.find("auth") != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::string github_expected_digest(const std::string& url) {
    std::regex re(R"(^https://github\.com/([^/]+)/([^/]+)/releases/download/([^/]+)/(.+)$)");
    std::smatch m;
    if (!std::regex_match(url, m, re)) return {};
    std::string owner = m[1].str(), repo = m[2].str(), tag = m[3].str(), asset = url_decode(m[4].str());
    try {
        HttpRequestOptions opt;
        opt.connect_timeout_sec = 5;
        opt.read_timeout_sec = 10;
        opt.headers["User-Agent"] = "fastdl";
        opt.headers["Accept"] = "application/vnd.github+json";
        auto r = http_get("https://api.github.com/repos/" + owner + "/" + repo + "/releases/tags/" + tag, opt);
        if (r.status_code != 200) return {};
        auto j = json::parse(r.body);
        auto* assets = j.get("assets");
        if (!assets || !assets->is_array()) return {};
        for (const auto& a : assets->as_array()) {
            auto* nm = a.get("name");
            auto* dg = a.get("digest");
            if (nm && dg && nm->as_string() == asset) {
                std::string d = dg->as_string();
                if (d.rfind("sha256:", 0) == 0) return d.substr(7);
            }
        }
    } catch (...) {}
    return {};
}

std::string quote_win_arg(const std::string& arg) {
    if (arg.empty()) return "\"\"";
    if (arg.find_first_of(" \t\"") == std::string::npos) return arg;
    std::string out = "\"";
    for (char c : arg) {
        if (c == '"') out += "\\\"";
        else out.push_back(c);
    }
    out += "\"";
    return out;
}

// 预分配单文件：支持多线程零锁 OVERLAPPED 偏移随机写
bool preallocate_file(const fs::path& path, int64_t size, bool keep_existing) {
    std::wstring wp = path.wstring();
    DWORD disp = keep_existing ? OPEN_ALWAYS : CREATE_ALWAYS;
    HANDLE h = CreateFileW(wp.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, disp, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER cur_sz{};
    GetFileSizeEx(h, &cur_sz);
    if (!keep_existing || cur_sz.QuadPart != size) {
        LARGE_INTEGER li{};
        li.QuadPart = size;
        if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN) || !SetEndOfFile(h)) {
            CloseHandle(h);
            return false;
        }
    }
    CloseHandle(h);
    return true;
}

bool write_at_offset(HANDLE h, int64_t offset, const uint8_t* data, size_t len) {
    size_t done = 0;
    while (done < len) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - done, 16 << 20));
        uint64_t off = static_cast<uint64_t>(offset) + done;
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(off & 0xFFFFFFFFULL);
        ov.OffsetHigh = static_cast<DWORD>(off >> 32);
        DWORD written = 0;
        if (!WriteFile(h, data + done, chunk, &written, &ov) || written == 0) {
            return false;
        }
        done += written;
    }
    return true;
}

// 动态区间任务：支持工作窃取（切尾）+ Hedged 双连竞赛 + 精准无溢出进度统计
struct Segment {
    int id = 0;
    int64_t start = 0;
    int64_t cur = 0;
    int64_t end = 0;
    int active_workers = 0;
    double first_active_t = 0.0;
    int hard_retries = 0;
    int stall_retries = 0;
    int chain_idx = 0;
    bool failed = false;

    bool done() const { return cur >= end; }
    int64_t remaining() const { return std::max<int64_t>(0, end - cur); }
};

int download_aria2(const std::string& url, const DirectOptions& opts) {
    ParsedUrl u = parse_url(url);
    std::string p = u.path;
    while (!p.empty() && p.back() == '/') p.pop_back();
    auto sl = p.rfind('/');
    std::string raw_fn = (sl == std::string::npos) ? p : p.substr(sl + 1);
    std::string fn = sanitize_filename(url_decode(raw_fn.empty() ? "download" : raw_fn));

    std::vector<std::string> args = {
        "aria2c", "-x", std::to_string(opts.threads), "-s", std::to_string(opts.threads),
        "-k", "8M", "--max-tries=3", "--retry-wait=1", "--timeout", std::to_string(opts.timeout),
        "--auto-file-renaming=false"
    };
    for (const auto& [k, v] : opts.headers) {
        args.push_back("--header");
        args.push_back(k + ": " + v);
    }
    if (!opts.proxy.empty()) {
        args.push_back("--all-proxy");
        args.push_back(opts.proxy);
    }
    if (opts.limit_bps > 0.0) {
        args.push_back("--max-download-limit");
        args.push_back(std::to_string(static_cast<int64_t>(opts.limit_bps)));
    }
    if (opts.resume) args.push_back("--continue=true");
    args.push_back("-o");
    args.push_back(fn);
    args.push_back(url);

    std::string cmdline;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i) cmdline += " ";
        cmdline += quote_win_arg(args[i]);
    }
    std::cout << "调用 aria2c: " << cmdline << "\n";

    std::wstring wcmd = utf8_to_wide(cmdline);
    std::wstring wdir = utf8_to_wide(opts.dest_dir);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, FALSE, 0, nullptr, wdir.c_str(), &si, &pi)) {
        throw DownloadError("aria2c 未安装或启动失败");
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return exit_code == 0 ? 0 : 1;
}

int download_native(std::string url, const DirectOptions& opts) {
    std::string source_ip = is_loopback_url(url)
        ? ""
        : resolve_effective_source_ip(opts.source_ip, opts.proxy, true);
    std::unique_ptr<RateLimiter> limiter;
    if (opts.limit_bps > 0.0) limiter = std::make_unique<RateLimiter>(opts.limit_bps);

    // 签名 release-assets 直链规范化
    std::string canon = canonicalize_github_asset(url);
    if (!canon.empty()) {
        auto s1 = canon.rfind('/');
        auto s2 = (s1 != std::string::npos) ? canon.rfind('/', s1 - 1) : std::string::npos;
        std::string tail = (s2 != std::string::npos) ? canon.substr(s2 + 1) : canon;
        std::cout << "签名直链已规范化: " << tail << "\n";
        url = canon;
    }

    bool poisoned = dns_poisoned(url);
    if (poisoned) {
        std::cout << "检测到 DNS 拦截（本机 hosts 把该域名指向 127.0.0.1），直连已跳过，走镜像候选链\n";
    }

    std::vector<std::string> chain;
    if (opts.gh_accel && opts.proxy.empty() && is_github_url(url)) {
        if (has_secret_headers(opts.headers)) {
            std::cout << "检测到鉴权请求头，跳过镜像加速（避免泄露凭据）\n";
        } else {
            if (auto raced = race_github_mirror(url, source_ip)) {
                chain = std::move(raced->chain);
                ParsedUrl first_u = parse_url(chain[0]);
                char buf[128];
                std::snprintf(buf, sizeof(buf), "GitHub 加速: 首选 %s（探测 %.1fMB/s，共 %zu 个候选可自动降级）\n",
                              first_u.host.c_str(), raced->best_mbs, chain.size());
                std::cout << buf;
            }
        }
    }
    if (poisoned && chain.empty() && is_github_url(url)) {
        for (const auto& m : gh_mirrors()) chain.push_back(m + "/" + url);
        std::cout << "竞速未选出快节点，按默认顺序尝试全部镜像...\n";
    }

    // 沿候选链探测
    std::optional<ProbeResult> pr;
    std::string probed = url;
    std::string probe_err;
    std::vector<std::string> probe_cands = chain.empty() ? std::vector<std::string>{url} : chain;
    for (const auto& cand : probe_cands) {
        try {
            pr = probe_url(cand, opts.timeout, opts.headers, opts.proxy, source_ip, opts.stop);
            probed = cand;
            break;
        } catch (const DownloadError& e) {
            probe_err = e.what();
            if (cand != url) {
                std::cout << "节点 " << parse_url(cand).host << " 探针失败，换下一个...\n";
            }
        }
    }
    if (!pr) {
        std::string hint = poisoned
            ? "本机 DNS 把该域名指向 127.0.0.1（hosts 黑名单）且镜像候选全部不可用；可检查拦截工具/hosts，或用 --proxy 指定代理"
            : "境外站点（如 github）连接被重置/超时多为网络问题——可尝试 --proxy 指定可用代理，或稍后重试（镜像节点可能临时限流）；境内站点不受影响。";
        throw DownloadError("探针失败: " + probe_err + "\n提示：" + hint);
    }

    std::string fetch_url = (probed != url) ? probed : (!pr->final_url.empty() ? pr->final_url : url);
    {
        std::vector<std::string> new_chain = {fetch_url};
        for (const auto& c : chain) {
            if (c != fetch_url && c != probed) new_chain.push_back(c);
        }
        chain = std::move(new_chain);
    }

    std::string fn = sanitize_filename(pr->filename.empty() ? "download" : pr->filename);
    fs::path dest_dir_p = to_path(opts.dest_dir);
    fs::path final_p = dest_dir_p / to_path(fn);
    fs::path workdir = dest_dir_p / to_path(fn + ".fastdl");
    fs::path dlmeta_path = workdir / ".dlmeta";
    fs::path data_path = workdir / "data.bin";

    std::error_code ec;
    // 已存在完整文件则跳过
    if (opts.resume && pr->size > 0 && fs::exists(final_p, ec) &&
        file_size_or_zero(final_p) == pr->size && !fs::is_directory(workdir, ec)) {
        std::cout << "已存在完整文件（大小一致），跳过: " << from_path(final_p) << "\n";
        return 0;
    }

    if (pr->size == 0) {
        std::ofstream(final_p, std::ios::binary | std::ios::trunc).close();
        cleanup_workdir(workdir);
        return 0;
    }

    // 不支持 Range → 单线程流式回退
    if (!pr->ranges) {
        fs::path part_file = to_path(from_path(final_p) + ".fastdl");
        if (fs::is_directory(part_file, ec)) {
            part_file = to_path(from_path(final_p) + ".fastdl.part");
        }
        if (opts.resume && fs::exists(final_p, ec) && file_size_or_zero(final_p) == pr->size) {
            return 0;
        }
        int64_t have = opts.resume ? file_size_or_zero(part_file) : 0;
        int retries = std::max(MAX_SEG_HARD_RETRIES, static_cast<int>(chain.size()) * 2);
        SingleLineProgress progress(pr->size, fn + " ");
        progress.set_done(have);

        for (int attempt = 0; attempt < retries; ++attempt) {
            if (opts.stop && opts.stop->load()) return 1;
            const std::string& use = chain[std::min(attempt / 2, static_cast<int>(chain.size()) - 1)];
            HttpRequestOptions ropt;
            ropt.headers = opts.headers;
            ropt.headers["Accept-Encoding"] = "identity";
            if (have > 0) ropt.headers["Range"] = "bytes=" + std::to_string(have) + "-";
            ropt.proxy = opts.proxy;
            ropt.source_ip = source_ip;
            ropt.connect_timeout_sec = std::min(opts.timeout, 10);
            ropt.read_timeout_sec = std::min(opts.timeout, READ_TIMEOUT_CAP);
            ropt.stop = opts.stop;

            std::ofstream f;
            bool opened = false;
            try {
                http_get_stream(use, ropt,
                    [&](const HttpResponse& r) -> bool {
                        bool resume_ok = (opts.resume && have > 0 && r.status_code == 206);
                        if (!resume_ok) {
                            have = 0;
                            progress.set_done(0);
                        }
                        auto mode = std::ios::binary | (resume_ok ? std::ios::app : std::ios::trunc);
                        f.open(part_file, mode);
                        opened = f.good();
                        return opened;
                    },
                    [&](const uint8_t* data, size_t n) -> bool {
                        if (opts.stop && opts.stop->load()) return false;
                        f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(n));
                        have += static_cast<int64_t>(n);
                        if (limiter) limiter->wait(n);
                        progress.set_done(have);
                        progress.paint();
                        return true;
                    });
                if (opened) f.close();
            } catch (const HttpError& e) {
                if (opened) f.close();
                if (attempt == retries - 1) {
                    progress.finish("");
                    std::cout << "\n连接中断，进度已保留（.fastdl 文件续传）: " << e.what() << "\n";
                    return 1;
                }
                std::this_thread::sleep_for(std::chrono::seconds(std::min(1 << attempt, 8)));
                continue;
            }
            if (file_size_or_zero(part_file) == pr->size) {
                progress.finish("");
                fs::remove(final_p, ec);
                fs::rename(part_file, final_p, ec);
                return 0;
            }
        }
        progress.finish("");
        return file_size_or_zero(final_p) == pr->size ? 0 : 1;
    }

    // ---------- 动态区间多线程引擎（零合并 + 动态切尾 + 慢连熔断 + Hedged 竞赛） ----------
    fs::create_directories(workdir, ec);
    uint64_t free_sp = disk_free(from_path(workdir));
    bool resumed_layout = false;
    std::vector<std::unique_ptr<Segment>> segments;

    if (opts.resume && fs::exists(dlmeta_path, ec) && fs::exists(data_path, ec) &&
        file_size_or_zero(data_path) == pr->size) {
        if (auto txt = read_text_file(from_path(dlmeta_path))) {
            try {
                auto meta = json::parse(*txt);
                std::string m_url = meta.get("url") ? meta.get("url")->as_string() : "";
                int64_t m_size = meta.get("size") ? meta.get("size")->as_int(-1) : -1;
                std::string m_etag = meta.get("etag") ? meta.get("etag")->as_string() : "";
                int m_ver = meta.get("v") ? static_cast<int>(meta.get("v")->as_int(0)) : 0;
                if (m_ver == 2 && m_url == url && m_size == pr->size && m_etag == pr->etag) {
                    if (auto* segs = meta.get("segments"); segs && segs->is_array() && !segs->as_array().empty()) {
                        int idx = 0;
                        for (const auto& s : segs->as_array()) {
                            if (s.is_array() && s.as_array().size() >= 3) {
                                auto sg = std::make_unique<Segment>();
                                sg->id = idx++;
                                sg->start = s.as_array()[0].as_int(0);
                                sg->cur = std::clamp(s.as_array()[1].as_int(0), sg->start, pr->size);
                                sg->end = std::clamp(s.as_array()[2].as_int(0), sg->cur, pr->size);
                                segments.push_back(std::move(sg));
                            }
                        }
                        if (!segments.empty()) resumed_layout = true;
                    }
                }
            } catch (...) {
                segments.clear();
            }
        }
    }

    int n_workers = std::clamp(opts.threads, 1, 128);
    if (!resumed_layout) {
        if (free_sp > 0 && free_sp < static_cast<uint64_t>(pr->size + (4LL << 20))) {
            throw DownloadError("磁盘空间不足");
        }
        // 清理旧版本残余 .part.* 文件
        for (const auto& entry : fs::directory_iterator(workdir, ec)) {
            std::string name = from_path(entry.path().filename());
            if (name.rfind(".part.", 0) == 0) fs::remove(entry.path(), ec);
        }
        if (!preallocate_file(data_path, pr->size, false)) {
            throw DownloadError("无法预分配临时文件: " + from_path(data_path));
        }
        int64_t init_chunk = opts.chunk_size > 0
            ? opts.chunk_size
            : std::max(MIN_INIT_CHUNK, (pr->size + n_workers - 1) / n_workers);
        int init_n = static_cast<int>((pr->size + init_chunk - 1) / init_chunk);
        init_n = std::clamp(init_n, 1, n_workers);
        int64_t step = (pr->size + init_n - 1) / init_n;
        for (int i = 0; i < init_n; ++i) {
            int64_t s = static_cast<int64_t>(i) * step;
            if (s >= pr->size) break;
            int64_t e = std::min(s + step, pr->size);
            auto sg = std::make_unique<Segment>();
            sg->id = i;
            sg->start = s;
            sg->cur = s;
            sg->end = e;
            segments.push_back(std::move(sg));
        }
    } else {
        if (!preallocate_file(data_path, pr->size, true)) {
            throw DownloadError("无法打开断点文件: " + from_path(data_path));
        }
    }

    int actual_workers = std::min<int>(n_workers, std::max<int>(1, static_cast<int>((pr->size + MIN_SPLIT_REM - 1) / MIN_SPLIT_REM)));
    std::cout << "动态分片：初始 " << segments.size() << " 段，" << actual_workers
              << " 线程并行（动态切尾 + 慢连熔断 + 零合并直写）"
              << (!pr->final_url.empty() ? "（重定向直链）" : "") << "\n";

    std::mutex sched_mu;
    int next_seg_id = static_cast<int>(segments.size());
    std::atomic<int> active_worker_cnt{actual_workers};
    std::atomic<int64_t> total_done_bytes{0};
    {
        int64_t init_done = 0;
        for (const auto& sg : segments) init_done += (sg->cur - sg->start);
        total_done_bytes.store(init_done, std::memory_order_relaxed);
    }

    SingleLineProgress progress(pr->size, fn + " ");
    progress.set_done(total_done_bytes.load());

    auto save_meta = [&]() {
        json::Array arr;
        {
            std::lock_guard<std::mutex> lk(sched_mu);
            for (const auto& sg : segments) {
                json::Array item;
                item.emplace_back(sg->start);
                item.emplace_back(sg->cur);
                item.emplace_back(sg->end);
                arr.emplace_back(std::move(item));
            }
        }
        json::Object mo;
        mo["v"] = static_cast<int64_t>(2);
        mo["url"] = url;
        mo["size"] = pr->size;
        mo["etag"] = pr->etag;
        mo["last_modified"] = pr->last_modified;
        mo["segments"] = std::move(arr);
        write_text_file(from_path(dlmeta_path), json::dump(json::Value(std::move(mo))));
    };
    save_meta();

    struct ClaimedTask {
        Segment* seg = nullptr;
        bool hedged = false;
        int chain_idx = 0;
        int64_t req_start = 0;
        int64_t req_end = 0;
    };

    auto claim_task = [&](ClaimedTask& out) -> int {
        // 返回: 1=拿到任务, 0=暂无可偷任务但仍有活跃线程(等待), -1=全部完成或无任务可做(退出)
        std::lock_guard<std::mutex> lk(sched_mu);
        double now = monotonic_seconds();

        // 1) 优先领一个未完成、无活跃线程且未彻底失败的段
        for (auto& sp : segments) {
            if (!sp->done() && !sp->failed && sp->active_workers == 0) {
                sp->active_workers = 1;
                sp->first_active_t = now;
                out.seg = sp.get();
                out.hedged = false;
                out.chain_idx = sp->chain_idx;
                out.req_start = sp->cur;
                out.req_end = sp->end;
                return 1;
            }
        }

        // 2) 动态切尾（Work Stealing）：找剩余字节最多的活跃段，把它后半段劈出来！
        Segment* best_split = nullptr;
        int64_t best_rem = 0;
        for (auto& sp : segments) {
            if (!sp->done() && !sp->failed && sp->active_workers > 0) {
                int64_t rem = sp->remaining();
                if (rem >= MIN_SPLIT_REM * 2 && rem > best_rem) {
                    best_rem = rem;
                    best_split = sp.get();
                }
            }
        }
        if (best_split) {
            int64_t half = (best_rem / 2) & ~65535LL;
            if (half < MIN_SPLIT_REM) half = best_rem / 2;
            int64_t mid = best_split->cur + half;
            int64_t old_end = best_split->end;
            best_split->end = mid;

            auto ns = std::make_unique<Segment>();
            ns->id = next_seg_id++;
            ns->start = mid;
            ns->cur = mid;
            ns->end = old_end;
            ns->active_workers = 1;
            ns->first_active_t = now;
            ns->chain_idx = (best_split->chain_idx + 1) % static_cast<int>(chain.size());
            Segment* ptr = ns.get();
            segments.push_back(std::move(ns));

            out.seg = ptr;
            out.hedged = false;
            out.chain_idx = ptr->chain_idx;
            out.req_start = ptr->cur;
            out.req_end = ptr->end;
            return 1;
        }

        // 3) 小尾巴竞赛（Hedged Request）：剩余 < 1MiB 不可再劈但卡了 >= 1.5s，加派 1 个竞赛线程抢下！
        Segment* best_hedge = nullptr;
        double oldest_t = now;
        for (auto& sp : segments) {
            if (!sp->done() && !sp->failed && sp->active_workers == 1 &&
                now - sp->first_active_t >= HEDGE_DELAY_SEC) {
                if (sp->first_active_t < oldest_t) {
                    oldest_t = sp->first_active_t;
                    best_hedge = sp.get();
                }
            }
        }
        if (best_hedge) {
            best_hedge->active_workers += 1;
            out.seg = best_hedge;
            out.hedged = true;
            out.chain_idx = (best_hedge->chain_idx + 1) % static_cast<int>(chain.size());
            out.req_start = best_hedge->cur;
            out.req_end = best_hedge->end;
            return 1;
        }

        // 4) 检查是否还有未完成且未失败的段
        for (auto& sp : segments) {
            if (!sp->done() && !sp->failed) return 0;
        }
        return -1;
    };

    std::atomic<int> stall_kills{0};
    std::vector<std::thread> workers;
    workers.reserve(actual_workers);

    for (int w = 0; w < actual_workers; ++w) {
        workers.emplace_back([&]() {
            struct Guard { std::atomic<int>& a; ~Guard() { a.fetch_sub(1); } } dg{active_worker_cnt};
            std::wstring wdp = data_path.wstring();
            HANDLE hFile = CreateFileW(wdp.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile == INVALID_HANDLE_VALUE) return;

            std::vector<uint8_t> wbuf;
            wbuf.reserve(WRITE_BUF_SIZE + 65536);

            while (true) {
                if (opts.stop && opts.stop->load()) break;
                ClaimedTask task;
                int st = claim_task(task);
                if (st < 0) break;
                if (st == 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(120));
                    continue;
                }

                Segment* seg = task.seg;
                const std::string& use_url = chain[task.chain_idx % static_cast<int>(chain.size())];
                int64_t pos = task.req_start;
                int64_t wbuf_off = pos;
                wbuf.clear();

                bool stalled = false;
                bool hard_err = false;
                bool range_gone = false;
                std::string err_msg;

                auto flush_buf = [&]() -> bool {
                    if (wbuf.empty()) return true;
                    int64_t allow_end = 0;
                    {
                        std::lock_guard<std::mutex> lk(sched_mu);
                        allow_end = seg->end;
                    }
                    int64_t allow = std::min<int64_t>(static_cast<int64_t>(wbuf.size()), allow_end - wbuf_off);
                    if (allow <= 0) {
                        wbuf.clear();
                        return false; // 本段已被劈短/完成
                    }
                    if (!write_at_offset(hFile, wbuf_off, wbuf.data(), static_cast<size_t>(allow))) {
                        hard_err = true;
                        err_msg = "写盘失败";
                        wbuf.clear();
                        return false;
                    }
                    int64_t new_end = wbuf_off + allow;
                    int64_t advance = 0;
                    bool finished = false;
                    {
                        std::lock_guard<std::mutex> lk(sched_mu);
                        int64_t clamped_new = std::min(new_end, seg->end);
                        if (wbuf_off <= seg->cur && clamped_new > seg->cur) {
                            advance = clamped_new - seg->cur;
                            seg->cur = clamped_new;
                        }
                        finished = (seg->cur >= seg->end || clamped_new >= seg->end);
                    }
                    if (advance > 0) {
                        int64_t tot = total_done_bytes.fetch_add(advance, std::memory_order_relaxed) + advance;
                        progress.set_done(tot);
                    }
                    wbuf.clear();
                    wbuf_off = new_end;
                    return !finished;
                };

                HttpRequestOptions ropt;
                ropt.headers = opts.headers;
                ropt.headers["Accept-Encoding"] = "identity";
                ropt.headers["Range"] = "bytes=" + std::to_string(task.req_start) + "-" + std::to_string(task.req_end - 1);
                ropt.proxy = opts.proxy;
                ropt.source_ip = source_ip;
                ropt.connect_timeout_sec = std::min(opts.timeout, 8);
                ropt.read_timeout_sec = std::min(opts.timeout, READ_TIMEOUT_CAP);
                ropt.stop = opts.stop;

                double conn_t0 = monotonic_seconds();
                int64_t conn_bytes = 0;
                std::deque<std::pair<double, int64_t>> win;
                win.emplace_back(conn_t0, 0);

                try {
                    http_get_stream(use_url, ropt,
                        [&](const HttpResponse& r) -> bool {
                            if (r.status_code != 206) {
                                hard_err = true;
                                err_msg = "HTTP " + std::to_string(r.status_code);
                                return false;
                            }
                            conn_t0 = monotonic_seconds();
                            win.clear();
                            win.emplace_back(conn_t0, 0);
                            return true;
                        },
                        [&](const uint8_t* data, size_t n) -> bool {
                            if (opts.stop && opts.stop->load()) return false;
                            if (limiter) limiter->wait(n);

                            if (wbuf.empty()) wbuf_off = pos;
                            wbuf.insert(wbuf.end(), data, data + n);
                            pos += static_cast<int64_t>(n);
                            conn_bytes += static_cast<int64_t>(n);

                            bool need_flush = (wbuf.size() >= WRITE_BUF_SIZE);
                            if (!need_flush) {
                                int64_t cur_end = 0;
                                bool already_done = false;
                                {
                                    std::lock_guard<std::mutex> lk(sched_mu);
                                    cur_end = seg->end;
                                    already_done = seg->done();
                                }
                                if (already_done || pos >= cur_end) {
                                    need_flush = true;
                                }
                            }
                            if (need_flush) {
                                if (!flush_buf()) {
                                    range_gone = true;
                                    return false;
                                }
                            }

                            // 慢连接实时熔断（未开启严格限速时生效）
                            if (!limiter || limiter->limit_bps() > STALL_MIN_BPS * 4.0) {
                                double now = monotonic_seconds();
                                win.emplace_back(now, conn_bytes);
                                while (win.size() > 1 && win.front().first < now - STALL_WINDOW_SEC) {
                                    win.pop_front();
                                }
                                if (now - conn_t0 >= STALL_GRACE_SEC) {
                                    double dt = now - win.front().first;
                                    if (dt >= 1.5) {
                                        double rate = static_cast<double>(conn_bytes - win.front().second) / dt;
                                        double agg = progress.current_rate();
                                        double dynamic_floor = STALL_MIN_BPS;
                                        if (agg > 1.5e6) {
                                            double avg_w = agg / std::max(1, actual_workers);
                                            dynamic_floor = std::max(STALL_MIN_BPS, std::min(192.0 * 1024.0, avg_w * 0.12));
                                        }
                                        if (rate < dynamic_floor) {
                                            stalled = true;
                                            stall_kills.fetch_add(1, std::memory_order_relaxed);
                                            return false;
                                        }
                                    }
                                }
                            }
                            return true;
                        });
                } catch (const HttpError& e) {
                    hard_err = true;
                    err_msg = e.what();
                }

                // 把残留在缓冲里的数据刷盘
                flush_buf();

                // 归还/结算段状态
                bool need_sleep = false;
                double sleep_sec = 0.0;
                {
                    std::lock_guard<std::mutex> lk(sched_mu);
                    seg->active_workers = std::max(0, seg->active_workers - 1);
                    if (!seg->done() && !task.hedged && !range_gone && !(opts.stop && opts.stop->load())) {
                        if (stalled) {
                            seg->stall_retries += 1;
                            seg->chain_idx = (seg->chain_idx + 1) % static_cast<int>(chain.size());
                            if (seg->stall_retries > MAX_SEG_STALL_RETRIES) {
                                // 降级继续跑但不无限熔断，仅重置重试计数并稍等
                                seg->stall_retries = 0;
                                need_sleep = true;
                                sleep_sec = 0.5;
                            }
                        } else if (hard_err || pos < seg->end) {
                            seg->hard_retries += 1;
                            seg->chain_idx = (seg->chain_idx + 1) % static_cast<int>(chain.size());
                            int max_r = std::max(MAX_SEG_HARD_RETRIES, static_cast<int>(chain.size()) * 2);
                            if (seg->hard_retries > max_r) {
                                seg->failed = true;
                            } else {
                                need_sleep = true;
                                sleep_sec = std::min(0.25 * (1 << std::min(seg->hard_retries - 1, 3)), 1.0);
                            }
                        }
                    }
                }
                if (need_sleep) {
                    std::this_thread::sleep_for(std::chrono::duration<double>(sleep_sec));
                }
            }

            CloseHandle(hFile);
        });
    }

    double last_save_t = monotonic_seconds();
    while (true) {
        progress.paint();
        if (opts.stop && opts.stop->load()) break;
        if (active_worker_cnt.load() == 0) break;
        double now = monotonic_seconds();
        if (now - last_save_t >= 1.5) {
            save_meta();
            last_save_t = now;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }

    for (auto& t : workers) {
        if (t.joinable()) t.join();
    }
    save_meta();
    progress.paint();
    progress.finish("");

    if (opts.stop && opts.stop->load()) return 1;

    bool complete = true;
    {
        std::lock_guard<std::mutex> lk(sched_mu);
        for (const auto& sg : segments) {
            if (!sg->done()) {
                complete = false;
                break;
            }
        }
    }
    if (!complete) {
        std::cout << "部分分片未完成（进度已保存到 .fastdl，重新运行可断点续传）\n";
        return 1;
    }

    if (file_size_or_zero(data_path) != pr->size) {
        throw DownloadError("文件大小不符: " + std::to_string(file_size_or_zero(data_path)) +
                            " != " + std::to_string(pr->size));
    }

    // 零合并等待：直接原盘原子重命名！
    fs::remove(final_p, ec);
    fs::rename(data_path, final_p, ec);
    if (ec) {
        fs::copy_file(data_path, final_p, fs::copy_options::overwrite_existing, ec);
        if (ec) throw DownloadError("移动最终文件失败: " + ec.message());
    }

    if (stall_kills.load() > 0) {
        std::cout << "（已自动熔断并换线 " << stall_kills.load() << " 次低速僵死连接）\n";
    }

    // 走了第三方镜像 → 用 GitHub 官方 sha256 校验
    if (probed != url) {
        std::string expect = github_expected_digest(url);
        if (!expect.empty()) {
            std::cout << "校验 SHA-256（镜像下载，对照 GitHub 官方值）...\n";
            std::string actual = sha256_file(from_path(final_p));
            if (actual != expect) {
                fs::path bad = to_path(from_path(final_p) + ".bad");
                fs::rename(final_p, bad, ec);
                cleanup_workdir(workdir);
                throw DownloadError(
                    "镜像文件校验失败！期望 " + expect.substr(0, 16) + "... 实际 " + actual.substr(0, 16) + "...\n"
                    "损坏文件已改名为 " + from_path(bad.filename()) + "，请重试或换节点。");
            }
            std::cout << "SHA-256 校验通过。\n";
        } else {
            std::cout << "（未取到官方 sha256，跳过校验）\n";
        }
    }

    cleanup_workdir(workdir);
    return 0;
}

} // namespace

int direct_download(const std::string& url, const DirectOptions& opts) {
    std::error_code ec;
    fs::create_directories(to_path(opts.dest_dir), ec);

    if (opts.engine == "aria2") {
        return download_aria2(url, opts);
    }
    if (starts_with_ci(url, "ftp://")) {
        return ftp_download(url, opts.dest_dir, opts.resume, opts.timeout, opts.stop);
    }
    if (!starts_with_ci(url, "http://") && !starts_with_ci(url, "https://")) {
        auto pos = url.find(':');
        std::string scheme = (pos == std::string::npos) ? url : url.substr(0, pos);
        throw DownloadError("不支持的协议: " + scheme);
    }
    return download_native(url, opts);
}

} // namespace fastdl
