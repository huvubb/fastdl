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
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace fastdl {

namespace {

constexpr int64_t CHUNK_SIZE = 128LL << 20;
constexpr int64_t MIN_CHUNK = 2LL << 20;
constexpr int MAX_CHUNK_RETRIES = 4;
constexpr int MAX_CONNECT_RETRIES = 2;
constexpr int READ_TIMEOUT_CAP = 10;

// curl 兜底参数
constexpr double CURL_ASSIST_RATE = static_cast<double>(2 << 20);
constexpr double CURL_ASSIST_TRIGGER = 5.0;
constexpr double CURL_RECOVER_RATE = static_cast<double>(8 << 20);
constexpr double CURL_RECOVER_GRACE = 15.0;
constexpr int CURL_MAX_CONCURRENT = 12;
constexpr double CURL_RESPAWN_COOLDOWN = 15.0;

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

int64_t auto_chunk_size(int64_t size, int threads) {
    if (size <= 0) return CHUNK_SIZE;
    int64_t want = std::max(1, threads);
    int64_t cs = size / want;
    cs = std::max(MIN_CHUNK, std::min(CHUNK_SIZE, cs));
    return std::max(MIN_CHUNK, (cs / MIN_CHUNK) * MIN_CHUNK);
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
    // path: /github-production-release-asset-xxxxx/<repo_id>/...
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

std::pair<int64_t, int64_t> chunk_range(int index, int64_t chunk_size, int64_t size) {
    int64_t start = static_cast<int64_t>(index) * chunk_size;
    int64_t end = std::min(start + chunk_size, size);
    return {start, end};
}

fs::path part_path(const fs::path& workdir, int index) {
    return workdir / (".part." + std::to_string(index));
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

std::string resolve_curl_exe() {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = SearchPathW(nullptr, L"curl.exe", nullptr, static_cast<DWORD>(std::size(buf)), buf, nullptr);
    if (n > 0 && n < std::size(buf)) {
        return wide_to_utf8(std::wstring(buf, n));
    }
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

void fetch_chunk(const std::string& url, int index, int64_t size, int64_t chunk_size,
                 bool resume, int timeout, SingleLineProgress& progress,
                 std::atomic<bool>* stop, const fs::path& workdir,
                 const std::map<std::string, std::string>& headers,
                 const std::string& proxy, const std::string& source_ip,
                 RateLimiter* limiter,
                 std::mutex& yield_mu, std::map<int, bool>& yield_flags) {
    auto [start, end] = chunk_range(index, chunk_size, size);
    int64_t expect = end - start;
    fs::path pp = part_path(workdir, index);
    int64_t existing = resume ? file_size_or_zero(pp) : 0;
    if (existing > expect) {
        std::error_code ec;
        fs::resize_file(pp, static_cast<uintmax_t>(expect), ec);
        existing = expect;
    }
    if (existing >= expect) return;

    uint64_t free_sp = disk_free(from_path(workdir));
    if (free_sp > 0 && free_sp < static_cast<uint64_t>((expect - existing) + (1LL << 20))) {
        throw DownloadError("磁盘空间不足");
    }

    HttpRequestOptions opt;
    opt.headers = headers;
    opt.headers["Accept-Encoding"] = "identity";
    opt.headers["Range"] = "bytes=" + std::to_string(start + existing) + "-" + std::to_string(end - 1);
    opt.proxy = proxy;
    opt.source_ip = source_ip;
    opt.connect_timeout_sec = std::min(timeout, 10);
    opt.read_timeout_sec = std::min(timeout, READ_TIMEOUT_CAP);
    opt.stop = stop;

    int64_t got = 0;
    bool yielded = false;
    bool stopped = false;
    std::string hdr_err;

    std::ofstream f;
    bool opened = false;

    auto is_yielded = [&]() {
        std::lock_guard<std::mutex> lk(yield_mu);
        auto it = yield_flags.find(index);
        return it != yield_flags.end() && it->second;
    };

    try {
        http_get_stream(url, opt,
            [&](const HttpResponse& r) -> bool {
                if (r.status_code == 416) {
                    std::error_code ec;
                    fs::remove(pp, ec);
                    hdr_err = "chunk " + std::to_string(index) + " 416";
                    return false;
                }
                if (r.status_code == 200) {
                    hdr_err = "chunk " + std::to_string(index) + " 服务器无视 Range(200)";
                    return false;
                }
                if (r.status_code != 206) {
                    hdr_err = "chunk " + std::to_string(index) + " HTTP " + std::to_string(r.status_code);
                    return false;
                }
                auto mode = std::ios::binary | ((resume && existing > 0) ? std::ios::app : std::ios::trunc);
                f.open(pp, mode);
                if (!f) {
                    hdr_err = "chunk " + std::to_string(index) + " 无法打开写入文件";
                    return false;
                }
                opened = true;
                return true;
            },
            [&](const uint8_t* data, size_t n) -> bool {
                if (stop && stop->load()) { stopped = true; return false; }
                if (is_yielded()) { yielded = true; return false; }
                f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(n));
                f.flush();
                if (!f) throw DownloadError("chunk " + std::to_string(index) + " 写盘失败");
                got += static_cast<int64_t>(n);
                if (limiter) limiter->wait(n);
                progress.add(static_cast<int64_t>(n));
                return true;
            });
    } catch (const HttpError& e) {
        if (opened) f.close();
        throw DownloadError("chunk " + std::to_string(index) + " 传输中断: " + e.what());
    }
    if (opened) f.close();

    if (!hdr_err.empty()) throw DownloadError(hdr_err);
    if (stopped) throw DownloadError("已停止");
    if (yielded) throw DownloadError("chunk " + std::to_string(index) + " 已让位给 curl");
    if (got < (expect - existing)) {
        throw DownloadError("chunk " + std::to_string(index) + " 数据不足: " +
                            std::to_string(got) + " < " + std::to_string(expect - existing));
    }
    if (got > (expect - existing)) {
        throw DownloadError("chunk " + std::to_string(index) + " 数据超量: " +
                            std::to_string(got) + " > " + std::to_string(expect - existing));
    }
}

void merge_parts(const fs::path& dest, const fs::path& workdir, int n_chunks, int64_t size) {
    std::ofstream out(dest, std::ios::binary | std::ios::trunc);
    if (!out) throw DownloadError("无法创建最终文件: " + from_path(dest));
    std::vector<char> buf(4 << 20);
    for (int i = 0; i < n_chunks; ++i) {
        fs::path src = part_path(workdir, i);
        std::error_code ec;
        if (!fs::exists(src, ec)) {
            throw DownloadError("合并时缺少 .part." + std::to_string(i));
        }
        {
            std::ifstream in(src, std::ios::binary);
            while (in) {
                in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
                auto got = in.gcount();
                if (got > 0) out.write(buf.data(), got);
            }
        }
        fs::remove(src, ec);
    }
    out.close();
    int64_t actual = file_size_or_zero(dest);
    if (actual != size) {
        throw DownloadError("合并后大小不符: " + std::to_string(actual) + " != " + std::to_string(size));
    }
}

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

    int64_t chunk_size = opts.chunk_size > 0 ? opts.chunk_size : auto_chunk_size(pr->size, opts.threads);
    std::string fn = sanitize_filename(pr->filename.empty() ? "download" : pr->filename);
    fs::path dest_dir_p = to_path(opts.dest_dir);
    fs::path final_p = dest_dir_p / to_path(fn);
    fs::path workdir = dest_dir_p / to_path(fn + ".fastdl");
    fs::path dlmeta_path = workdir / ".dlmeta";

    std::optional<json::Value> meta;
    std::error_code ec;
    if (opts.resume && fs::exists(dlmeta_path, ec)) {
        if (auto txt = read_text_file(from_path(dlmeta_path))) {
            try { meta = json::parse(*txt); } catch (...) {}
        }
    }
    if (meta) {
        std::string m_url = meta->get("url") ? meta->get("url")->as_string() : "";
        int64_t m_size = meta->get("size") ? meta->get("size")->as_int(-1) : -1;
        std::string m_etag = meta->get("etag") ? meta->get("etag")->as_string() : "";
        bool same_file = (m_url == url && m_size == pr->size && m_etag == pr->etag);
        if (!same_file) {
            for (const auto& entry : fs::directory_iterator(workdir, ec)) {
                std::string name = from_path(entry.path().filename());
                if (name.rfind(".part.", 0) == 0) fs::remove(entry.path(), ec);
            }
            meta.reset();
        } else {
            int64_t old_cs = meta->get("chunk_size") ? meta->get("chunk_size")->as_int(0) : 0;
            if (old_cs > 0 && old_cs != chunk_size) {
                std::cout << "沿用未完成下载的 " << (old_cs >> 20) << "MiB 分片布局，保留已有进度\n";
                chunk_size = old_cs;
            }
        }
    }

    // 已存在完整文件则跳过
    if (opts.resume && pr->size > 0 && fs::exists(final_p, ec) &&
        file_size_or_zero(final_p) == pr->size &&
        (meta.has_value() || !fs::is_directory(workdir, ec))) {
        std::cout << "已存在完整文件（大小一致），跳过: " << from_path(final_p) << "\n";
        cleanup_workdir(workdir);
        return 0;
    }

    if (pr->size == 0) {
        std::ofstream(final_p, std::ios::binary | std::ios::trunc).close();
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
        int retries = std::max(MAX_CHUNK_RETRIES, static_cast<int>(chain.size()) * 2);
        SingleLineProgress progress(pr->size, fn + " ");
        progress.add(have);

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
                        if (!resume_ok) have = 0;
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
                        progress.add(static_cast<int64_t>(n));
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
                std::this_thread::sleep_for(std::chrono::seconds(std::min(1 << attempt, 15)));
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

    // 分片多线程模式
    int n_chunks = static_cast<int>((pr->size + chunk_size - 1) / chunk_size);
    fs::create_directories(workdir, ec);
    if (!meta) {
        json::Object mo;
        mo["url"] = url;
        mo["size"] = pr->size;
        mo["etag"] = pr->etag;
        mo["last_modified"] = pr->last_modified;
        mo["chunk_size"] = chunk_size;
        mo["n_chunks"] = n_chunks;
        write_text_file(from_path(dlmeta_path), json::dump(json::Value(std::move(mo))));
    }
    std::cout << "分片：" << n_chunks << " 块 × " << (chunk_size >> 20) << "MiB，"
              << opts.threads << " 线程并行"
              << (!pr->final_url.empty() ? "（已启用重定向直链）" : "") << "\n";

    SingleLineProgress progress(pr->size, fn + " ");
    // 已有断点进度计入 progress
    if (opts.resume) {
        int64_t already = 0;
        for (int i = 0; i < n_chunks; ++i) {
            auto [s, e] = chunk_range(i, chunk_size, pr->size);
            already += std::min(file_size_or_zero(part_path(workdir, i)), e - s);
        }
        if (already > 0) progress.add(already);
    }

    // curl 兜底状态
    std::string curl_exe = resolve_curl_exe();
    struct CurlProc {
        HANDLE hProcess = nullptr;
        HANDLE hReadPipe = nullptr;
        std::thread writer;
    };
    std::mutex curl_mu;
    std::map<int, std::unique_ptr<CurlProc>> curl_pool;
    std::set<int> curl_owned;
    std::map<int, bool> chunk_yield;
    std::map<int, double> curl_cooldown;
    std::atomic<int64_t> curl_bytes{0};
    double stalled_since = -1.0;
    double grace_deadline = -1.0;
    std::deque<std::pair<double, int64_t>> fastdl_win;
    double last_progress_t = monotonic_seconds();
    int64_t last_done = progress.done();

    auto stop_curls = [&]() {
        std::vector<std::unique_ptr<CurlProc>> to_close;
        {
            std::lock_guard<std::mutex> lk(curl_mu);
            for (auto& [_, cp] : curl_pool) to_close.push_back(std::move(cp));
            curl_pool.clear();
            curl_owned.clear();
            chunk_yield.clear();
            grace_deadline = -1.0;
        }
        for (auto& cp : to_close) {
            if (cp->hProcess) TerminateProcess(cp->hProcess, 1);
            if (cp->writer.joinable()) cp->writer.join();
            if (cp->hReadPipe) CloseHandle(cp->hReadPipe);
            if (cp->hProcess) CloseHandle(cp->hProcess);
        }
    };

    auto spawn_curl = [&](int idx) -> bool {
        auto [start, end] = chunk_range(idx, chunk_size, pr->size);
        int64_t expect = end - start;
        if (file_size_or_zero(part_path(workdir, idx)) >= expect) return false;
        {
            std::lock_guard<std::mutex> lk(curl_mu);
            chunk_yield[idx] = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        int64_t existing = file_size_or_zero(part_path(workdir, idx));
        if (existing >= expect) {
            std::lock_guard<std::mutex> lk(curl_mu);
            chunk_yield.erase(idx);
            return false;
        }

        std::vector<std::string> args = {
            curl_exe, "-sS", "-L", "--fail", "--connect-timeout", "10",
            "--speed-limit", "1024", "--speed-time", "30", "--retry", "2",
            "-r", std::to_string(start + existing) + "-" + std::to_string(end - 1),
            "-H", "Accept-Encoding: identity"
        };
        for (const auto& [k, v] : opts.headers) {
            args.push_back("-H");
            args.push_back(k + ": " + v);
        }
        if (!opts.proxy.empty()) {
            args.push_back("-x");
            args.push_back(opts.proxy);
        }
        args.push_back(fetch_url);

        std::string cmdline;
        for (size_t k = 0; k < args.size(); ++k) {
            if (k) cmdline += " ";
            cmdline += quote_win_arg(args[k]);
        }

        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE hRead = nullptr, hWrite = nullptr;
        if (!CreatePipe(&hRead, &hWrite, &sa, 0)) {
            std::lock_guard<std::mutex> lk(curl_mu);
            curl_cooldown[idx] = monotonic_seconds() + CURL_RESPAWN_COOLDOWN;
            chunk_yield.erase(idx);
            return false;
        }
        SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);

        HANDLE hNul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = hWrite;
        si.hStdError = hNul;
        si.hStdInput = nullptr;

        PROCESS_INFORMATION pi{};
        std::wstring wcmd = utf8_to_wide(cmdline);
        BOOL created = CreateProcessW(nullptr, wcmd.data(), nullptr, nullptr, TRUE,
                                      CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        CloseHandle(hWrite);
        if (hNul != INVALID_HANDLE_VALUE) CloseHandle(hNul);
        if (!created) {
            CloseHandle(hRead);
            std::lock_guard<std::mutex> lk(curl_mu);
            curl_cooldown[idx] = monotonic_seconds() + CURL_RESPAWN_COOLDOWN;
            chunk_yield.erase(idx);
            return false;
        }
        CloseHandle(pi.hThread);

        auto cp = std::make_unique<CurlProc>();
        cp->hProcess = pi.hProcess;
        cp->hReadPipe = hRead;
        fs::path pp = part_path(workdir, idx);
        HANDLE hp_copy = pi.hProcess;

        cp->writer = std::thread([hRead, hp_copy, pp, existing, expect, &curl_bytes, &progress, lim = limiter.get()]() {
            int64_t written = existing;
            std::ofstream f(pp, std::ios::binary | std::ios::app);
            std::vector<char> buf(256 << 10);
            DWORD got = 0;
            while (ReadFile(hRead, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr) && got > 0) {
                if (written + static_cast<int64_t>(got) > expect) {
                    f.close();
                    std::error_code ec2;
                    fs::remove(pp, ec2);
                    TerminateProcess(hp_copy, 1);
                    return;
                }
                f.write(buf.data(), got);
                f.flush();
                written += got;
                curl_bytes.fetch_add(got, std::memory_order_relaxed);
                if (lim) lim->wait(got);
                progress.add(got);
            }
        });

        {
            std::lock_guard<std::mutex> lk(curl_mu);
            curl_pool[idx] = std::move(cp);
            curl_owned.insert(idx);
            curl_cooldown[idx] = monotonic_seconds() + CURL_RESPAWN_COOLDOWN;
        }
        return true;
    };

    auto curl_supervise = [&]() {
        if (curl_exe.empty()) return;
        double now = monotonic_seconds();

        // 1) 收尸已结束的 curl
        std::vector<std::pair<int, std::unique_ptr<CurlProc>>> finished;
        {
            std::lock_guard<std::mutex> lk(curl_mu);
            for (auto it = curl_pool.begin(); it != curl_pool.end(); ) {
                DWORD ec_proc = STILL_ACTIVE;
                if (GetExitCodeProcess(it->second->hProcess, &ec_proc) && ec_proc != STILL_ACTIVE) {
                    int idx = it->first;
                    finished.emplace_back(idx, std::move(it->second));
                    it = curl_pool.erase(it);
                    curl_owned.erase(idx);
                    chunk_yield.erase(idx);
                } else {
                    ++it;
                }
            }
        }
        for (auto& [idx, cp] : finished) {
            if (cp->writer.joinable()) cp->writer.join();
            if (cp->hReadPipe) CloseHandle(cp->hReadPipe);
            if (cp->hProcess) CloseHandle(cp->hProcess);
            auto [s, e] = chunk_range(idx, chunk_size, pr->size);
            int64_t sz = file_size_or_zero(part_path(workdir, idx));
            if (sz > e - s) {
                std::error_code ec2;
                fs::remove(part_path(workdir, idx), ec2);
            } else if (sz >= e - s) {
                std::cout << "\ncurl 兜底完成: 分片 " << idx << "\n" << std::flush;
                last_progress_t = now;
            }
        }

        // 2) 速度监测
        int64_t cur_done = progress.done();
        if (cur_done > last_done) {
            last_done = cur_done;
            last_progress_t = now;
        }
        double rate = progress.current_rate();
        int64_t fastdl_self = std::max<int64_t>(0, cur_done - curl_bytes.load(std::memory_order_relaxed));
        fastdl_win.emplace_back(now, fastdl_self);
        while (fastdl_win.size() > 1 && fastdl_win.front().first < now - 3.0) {
            fastdl_win.pop_front();
        }
        double dt = now - fastdl_win.front().first;
        double fastdl_rate = dt > 0.2 ? static_cast<double>(fastdl_win.back().second - fastdl_win.front().second) / dt : 0.0;

        int n_curl = 0;
        std::vector<int> pending;
        {
            std::lock_guard<std::mutex> lk(curl_mu);
            n_curl = static_cast<int>(curl_pool.size());
            for (int i = 0; i < n_chunks; ++i) {
                if (curl_owned.count(i)) continue;
                auto [s, e] = chunk_range(i, chunk_size, pr->size);
                if (file_size_or_zero(part_path(workdir, i)) >= e - s) continue;
                auto cd = curl_cooldown.find(i);
                if (cd != curl_cooldown.end() && cd->second > now) continue;
                pending.push_back(i);
            }
        }

        // 3) 低速触发 curl 兜底（显式限速时不触发）
        if (rate < CURL_ASSIST_RATE && !limiter && !pending.empty()) {
            if (stalled_since < 0.0) stalled_since = now;
            if (now - stalled_since >= CURL_ASSIST_TRIGGER && n_curl < CURL_MAX_CONCURRENT) {
                int quota = CURL_MAX_CONCURRENT - n_curl;
                for (int i : pending) {
                    if (quota <= 0) break;
                    if (spawn_curl(i)) {
                        --quota;
                        ++n_curl;
                        char buf[160];
                        std::snprintf(buf, sizeof(buf),
                                      "\ncurl 兜底: 分片 %d 由 curl 接手（速度 %.2fMB/s 低于阈值，持续 %.0fs）\n",
                                      i, rate / 1e6, CURL_ASSIST_TRIGGER);
                        std::cout << buf << std::flush;
                    }
                }
            }
        } else {
            stalled_since = -1.0;
        }

        // 4) fastdl 自身速度恢复 → 宽限期后收队
        if (n_curl > 0 && fastdl_rate > CURL_RECOVER_RATE) {
            if (grace_deadline < 0.0) {
                grace_deadline = now + CURL_RECOVER_GRACE;
            } else if (now >= grace_deadline) {
                char buf[160];
                std::snprintf(buf, sizeof(buf),
                              "\ncurl 收队: fastdl 速度已恢复（%.1fMB/s），宽限 %.0fs 结束\n",
                              fastdl_rate / 1e6, CURL_RECOVER_GRACE);
                std::cout << buf << std::flush;
                stop_curls();
            }
        } else if (n_curl > 0) {
            grace_deadline = -1.0;
        }
    };

    // 工作线程池：动态认领分片任务
    std::atomic<int> next_chunk{0};
    std::atomic<int> active_workers{0};
    int n_workers = std::min(std::max(1, opts.threads), n_chunks);
    active_workers.store(n_workers);

    std::vector<std::thread> workers;
    workers.reserve(n_workers);
    for (int w = 0; w < n_workers; ++w) {
        workers.emplace_back([&]() {
            struct DoneGuard { std::atomic<int>& a; ~DoneGuard() { a.fetch_sub(1); } } dg{active_workers};
            while (true) {
                if (opts.stop && opts.stop->load()) return;
                int i = next_chunk.fetch_add(1);
                if (i >= n_chunks) return;

                int retries = std::max(MAX_CHUNK_RETRIES, static_cast<int>(chain.size()) * 2);
                std::string last_err;
                bool ok = false;
                for (int attempt = 0; attempt < retries; ++attempt) {
                    if (opts.stop && opts.stop->load()) return;
                    {
                        std::lock_guard<std::mutex> lk(curl_mu);
                        if (curl_owned.count(i)) { ok = true; break; }
                    }
                    const std::string& use = chain[std::min(attempt / 2, static_cast<int>(chain.size()) - 1)];
                    try {
                        fetch_chunk(use, i, pr->size, chunk_size, opts.resume, opts.timeout,
                                    progress, opts.stop, workdir, opts.headers, opts.proxy, source_ip,
                                    limiter.get(), curl_mu, chunk_yield);
                        ok = true;
                        break;
                    } catch (const DownloadError& e) {
                        last_err = e.what();
                        if (last_err.find("让位") != std::string::npos) { ok = true; break; }
                        if (attempt == 0) {
                            std::cout << "\n分片 " << i << " 首次请求失败，快速重连: " << last_err << "\n" << std::flush;
                        }
                        double delay = std::min(0.25 * (1 << attempt), 1.0);
                        std::this_thread::sleep_for(std::chrono::duration<double>(delay));
                    }
                }
                if (!ok && !(opts.stop && opts.stop->load())) {
                    std::cout << "\n分片 " << i << " 多次重试仍失败（进度已保留，重新运行可续传）: " << last_err << "\n" << std::flush;
                }
            }
        });
    }

    while (true) {
        progress.paint();
        curl_supervise();
        if (opts.stop && opts.stop->load()) break;
        bool workers_done = (active_workers.load() == 0);
        bool curls_empty = false;
        {
            std::lock_guard<std::mutex> lk(curl_mu);
            curls_empty = curl_pool.empty();
        }
        if (workers_done && curls_empty) break;
        if (workers_done && !curls_empty && monotonic_seconds() - last_progress_t > 120.0) {
            std::cout << "\ncurl 兜底多次尝试无进展，停止兜底（进度已保留，可续传）\n" << std::flush;
            stop_curls();
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    stop_curls();
    for (auto& t : workers) {
        if (t.joinable()) t.join();
    }
    progress.finish("");

    if (opts.stop && opts.stop->load()) return 1;

    bool complete = true;
    for (int i = 0; i < n_chunks; ++i) {
        auto [s, e] = chunk_range(i, chunk_size, pr->size);
        if (file_size_or_zero(part_path(workdir, i)) < e - s) {
            complete = false;
            break;
        }
    }
    if (!complete) return 1;

    fs::remove(final_p, ec);
    merge_parts(final_p, workdir, n_chunks, pr->size);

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
