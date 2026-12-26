#include "utils.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <set>
#include <sstream>
#include <stdexcept>

namespace fs = std::filesystem;

namespace fastdl {

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

fs::path to_path(const std::string& utf8) {
    return fs::path(utf8_to_wide(utf8));
}

std::string from_path(const fs::path& p) {
    return wide_to_utf8(p.wstring());
}

std::string user_home_dir() {
    wchar_t buf[MAX_PATH * 2];
    DWORD len = GetEnvironmentVariableW(L"USERPROFILE", buf, static_cast<DWORD>(std::size(buf)));
    if (len > 0 && len < std::size(buf)) {
        return wide_to_utf8(std::wstring(buf, len));
    }
    return ".";
}

std::string default_download_dir() {
    std::string home = user_home_dir();
    for (const char* name : {"Downloads", "下载"}) {
        fs::path p = to_path(home) / to_path(name);
        std::error_code ec;
        if (fs::is_directory(p, ec)) {
            return from_path(p);
        }
    }
    return home;
}

std::string exe_dir() {
    wchar_t buf[MAX_PATH * 4];
    DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len > 0 && len < std::size(buf)) {
        return from_path(fs::path(std::wstring(buf, len)).parent_path());
    }
    return ".";
}

std::string human_bytes(double n) {
    if (std::isnan(n) || n < 0) return "?";
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int idx = 0;
    while (n >= 1024.0 && idx < 4) {
        n /= 1024.0;
        ++idx;
    }
    char buf[64];
    if (idx == 0) {
        std::snprintf(buf, sizeof(buf), "%.0fB", n);
    } else {
        std::snprintf(buf, sizeof(buf), "%.1f%s", n, units[idx]);
    }
    return buf;
}

std::string human_rate(double bps) {
    return human_bytes(bps) + "/s";
}

std::string human_eta(double secs) {
    if (std::isnan(secs) || std::isinf(secs) || secs < 0) return "--";
    int64_t total = static_cast<int64_t>(secs);
    int64_t h = total / 3600;
    int64_t m = (total % 3600) / 60;
    int64_t s = total % 60;
    char buf[64];
    if (h > 0) {
        std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld",
                      static_cast<long long>(h), static_cast<long long>(m), static_cast<long long>(s));
    } else if (m > 0) {
        std::snprintf(buf, sizeof(buf), "%lld:%02lld",
                      static_cast<long long>(m), static_cast<long long>(s));
    } else {
        std::snprintf(buf, sizeof(buf), "%llds", static_cast<long long>(s));
    }
    return buf;
}

std::string sanitize_filename(const std::string& name_in, const std::string& fallback) {
    std::string name = trim(name_in);
    std::string out;
    out.reserve(name.size());
    for (unsigned char c : name) {
        if (c < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' ||
            c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) {
        out.pop_back();
    }
    if (out.empty()) return fallback;

    static const std::set<std::string> reserved = {
        "con", "prn", "aux", "nul",
        "com1", "com2", "com3", "com4", "com5", "com6", "com7", "com8", "com9",
        "lpt1", "lpt2", "lpt3", "lpt4", "lpt5", "lpt6", "lpt7", "lpt8", "lpt9"
    };
    if (reserved.count(to_lower(out))) {
        out = "_" + out;
    }
    while (!out.empty() && out.back() == '.') {
        out.pop_back();
    }
    if (out.empty()) return fallback;
    if (out.size() > 200) out.resize(200);
    return out;
}

uint64_t disk_free(const std::string& path) {
    std::error_code ec;
    auto sp = fs::space(to_path(path), ec);
    if (ec) return 0;
    return sp.available;
}

int64_t parse_size(const std::string& s_in) {
    std::string s = trim(s_in);
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (s.empty()) throw std::invalid_argument("空的大小");
    int64_t mult = 1;
    char last = s.back();
    if (last == 'K') { mult = 1LL << 10; s.pop_back(); }
    else if (last == 'M') { mult = 1LL << 20; s.pop_back(); }
    else if (last == 'G') { mult = 1LL << 30; s.pop_back(); }
    else if (last == 'T') { mult = 1LL << 40; s.pop_back(); }
    else if (last == 'B') { s.pop_back(); }
    double v = std::stod(s);
    return static_cast<int64_t>(v * static_cast<double>(mult));
}

double parse_limit(const std::string& s) {
    if (trim(s).empty()) return 0.0;
    return static_cast<double>(parse_size(s));
}

uint16_t ParsedUrl::effective_port() const {
    if (port != 0) return port;
    if (scheme == "https") return 443;
    if (scheme == "http") return 80;
    if (scheme == "ftp") return 21;
    if (scheme == "socks5" || scheme == "socks5h") return 1080;
    return 80;
}

std::string ParsedUrl::path_and_query() const {
    std::string p = path.empty() ? "/" : path;
    if (!query.empty()) p += "?" + query;
    return p;
}

ParsedUrl parse_url(const std::string& url) {
    ParsedUrl res;
    auto pos = url.find("://");
    if (pos == std::string::npos) return res;
    res.scheme = to_lower(url.substr(0, pos));
    size_t auth_start = pos + 3;
    size_t path_start = url.find_first_of("/?#", auth_start);
    std::string authority = (path_start == std::string::npos)
        ? url.substr(auth_start)
        : url.substr(auth_start, path_start - auth_start);

    if (path_start != std::string::npos) {
        size_t qpos = url.find('?', path_start);
        size_t fpos = url.find('#', path_start);
        size_t end_all = (fpos == std::string::npos) ? url.size() : fpos;
        if (qpos != std::string::npos && qpos < end_all) {
            res.path = url.substr(path_start, qpos - path_start);
            res.query = url.substr(qpos + 1, end_all - (qpos + 1));
        } else {
            res.path = url.substr(path_start, end_all - path_start);
        }
    }
    if (res.path.empty()) res.path = "/";

    // user:pass@host:port
    auto at = authority.rfind('@');
    std::string hostport = authority;
    if (at != std::string::npos) {
        std::string userinfo = authority.substr(0, at);
        hostport = authority.substr(at + 1);
        auto colon = userinfo.find(':');
        if (colon != std::string::npos) {
            res.user = url_decode(userinfo.substr(0, colon));
            res.password = url_decode(userinfo.substr(colon + 1));
        } else {
            res.user = url_decode(userinfo);
        }
    }

    if (!hostport.empty() && hostport.front() == '[') {
        auto rb = hostport.find(']');
        if (rb == std::string::npos) return res;
        res.host = to_lower(hostport.substr(1, rb - 1));
        if (rb + 1 < hostport.size() && hostport[rb + 1] == ':') {
            try {
                res.port = static_cast<uint16_t>(std::stoi(hostport.substr(rb + 2)));
            } catch (...) { return res; }
        }
    } else {
        auto colon = hostport.rfind(':');
        if (colon != std::string::npos) {
            res.host = to_lower(hostport.substr(0, colon));
            try {
                res.port = static_cast<uint16_t>(std::stoi(hostport.substr(colon + 1)));
            } catch (...) { return res; }
        } else {
            res.host = to_lower(hostport);
        }
    }
    res.valid = !res.scheme.empty() && !res.host.empty();
    return res;
}

std::string url_decode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    auto hexv = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hexv(s[i + 1]);
            int lo = hexv(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string url_encode(const std::string& s, const std::string& safe) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' ||
            safe.find(static_cast<char>(c)) != std::string::npos) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

std::string get_query_param(const std::string& query, const std::string& key) {
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        if (amp == std::string::npos) amp = query.size();
        std::string pair = query.substr(pos, amp - pos);
        auto eq = pair.find('=');
        if (eq != std::string::npos) {
            if (url_decode(pair.substr(0, eq)) == key) {
                std::string val = pair.substr(eq + 1);
                for (char& c : val) if (c == '+') c = ' ';
                return url_decode(val);
            }
        }
        pos = amp + 1;
    }
    return {};
}

std::string to_hex(const uint8_t* data, size_t len) {
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(hex[data[i] >> 4]);
        out.push_back(hex[data[i] & 0x0F]);
    }
    return out;
}

std::string to_hex(const std::vector<uint8_t>& data) {
    return to_hex(data.data(), data.size());
}

std::optional<std::vector<uint8_t>> from_hex(const std::string& hex) {
    if (hex.size() % 2 != 0) return std::nullopt;
    auto hv = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<uint8_t> out(hex.size() / 2);
    for (size_t i = 0; i < out.size(); ++i) {
        int hi = hv(hex[i * 2]);
        int lo = hv(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return out;
}

std::vector<uint8_t> random_bytes(size_t n) {
    std::vector<uint8_t> buf(n);
    if (n > 0) {
        BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    }
    return buf;
}

std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool starts_with_ci(const std::string& s, const std::string& prefix) {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

std::string sha256_file(const std::string& path) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        return {};
    }
    DWORD hashObjSize = 0, cbData = 0, hashLen = 0;
    BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hashObjSize), sizeof(DWORD), &cbData, 0);
    BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(DWORD), &cbData, 0);
    std::vector<uint8_t> hashObj(hashObjSize);
    std::vector<uint8_t> digest(hashLen);

    std::string result;
    if (BCryptCreateHash(hAlg, &hHash, hashObj.data(), hashObjSize, nullptr, 0, 0) == 0) {
        std::ifstream f(to_path(path), std::ios::binary);
        std::vector<char> buf(4 << 20);
        while (f) {
            f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            auto got = f.gcount();
            if (got > 0) {
                BCryptHashData(hHash, reinterpret_cast<PUCHAR>(buf.data()), static_cast<ULONG>(got), 0);
            }
        }
        if (BCryptFinishHash(hHash, digest.data(), hashLen, 0) == 0) {
            result = to_hex(digest);
        }
        BCryptDestroyHash(hHash);
    }
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return result;
}

std::optional<std::string> read_text_file(const std::string& path) {
    std::ifstream f(to_path(path), std::ios::binary);
    if (!f) return std::nullopt;
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool write_text_file(const std::string& path, const std::string& content) {
    std::error_code ec;
    fs::path p = to_path(path);
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
    return f.good();
}

double monotonic_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

double epoch_seconds() {
    using namespace std::chrono;
    return duration<double>(system_clock::now().time_since_epoch()).count();
}

} // namespace fastdl
