#include "ftp.hpp"

#include "utils.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <regex>
#include <stdexcept>

namespace fs = std::filesystem;

namespace fastdl {

namespace {

SOCKET ftp_connect_tcp(const std::string& host, uint16_t port, int timeout_sec) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) {
        throw std::runtime_error("FTP DNS 解析失败: " + host);
    }
    SOCKET s = INVALID_SOCKET;
    for (addrinfo* p = res; p; p = p->ai_next) {
        s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s == INVALID_SOCKET) continue;
        DWORD tv = static_cast<DWORD>(std::max(1, timeout_sec) * 1000);
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
        if (connect(s, p->ai_addr, static_cast<int>(p->ai_addrlen)) == 0) break;
        closesocket(s);
        s = INVALID_SOCKET;
    }
    freeaddrinfo(res);
    if (s == INVALID_SOCKET) throw std::runtime_error("FTP 连接失败: " + host + ":" + std::to_string(port));
    return s;
}

std::string ftp_read_line(SOCKET s) {
    std::string line;
    char c;
    while (line.size() < 4096) {
        int n = recv(s, &c, 1, 0);
        if (n <= 0) throw std::runtime_error("FTP 控制连接中断");
        if (c == '\n') break;
        if (c != '\r') line.push_back(c);
    }
    return line;
}

std::pair<int, std::string> ftp_read_resp(SOCKET s) {
    std::string first = ftp_read_line(s);
    if (first.size() < 3) throw std::runtime_error("FTP 响应格式错误: " + first);
    int code = std::stoi(first.substr(0, 3));
    std::string full = first;
    if (first.size() >= 4 && first[3] == '-') {
        std::string end_prefix = first.substr(0, 3) + " ";
        while (true) {
            std::string ln = ftp_read_line(s);
            full += "\n" + ln;
            if (ln.rfind(end_prefix, 0) == 0) break;
        }
    }
    return {code, full};
}

std::pair<int, std::string> ftp_cmd(SOCKET s, const std::string& cmd) {
    std::string line = cmd + "\r\n";
    if (send(s, line.data(), static_cast<int>(line.size()), 0) <= 0) {
        throw std::runtime_error("FTP 发送命令失败: " + cmd);
    }
    return ftp_read_resp(s);
}

} // namespace

int ftp_download(const std::string& url, const std::string& dest_dir,
                 bool resume, int timeout_sec, std::atomic<bool>* stop) {
    ParsedUrl u = parse_url(url);
    if (!u.valid || u.scheme != "ftp" || u.host.empty() || u.path.empty()) {
        throw std::runtime_error("FTP URL 非法: " + url);
    }
    std::string path = url_decode(u.path);
    auto slash = path.rfind('/');
    std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    std::string fn = sanitize_filename(base.empty() ? "download" : base);
    fs::path dest = to_path(dest_dir) / to_path(fn);

    SOCKET ctrl = ftp_connect_tcp(u.host, u.effective_port(), timeout_sec);
    struct Guard { SOCKET s; ~Guard() { if (s != INVALID_SOCKET) closesocket(s); } } g_ctrl{ctrl};

    auto [greet_code, _] = ftp_read_resp(ctrl);
    if (greet_code >= 400) throw std::runtime_error("FTP 服务器拒绝连接");

    std::string user = u.user.empty() ? "anonymous" : u.user;
    std::string pass = u.user.empty() ? "anonymous@" : u.password;
    auto [uc, um] = ftp_cmd(ctrl, "USER " + user);
    if (uc == 331) {
        auto [pc, pm] = ftp_cmd(ctrl, "PASS " + pass);
        if (pc >= 400) throw std::runtime_error("FTP 登录失败: " + pm);
    } else if (uc >= 400) {
        throw std::runtime_error("FTP 登录失败: " + um);
    }

    ftp_cmd(ctrl, "TYPE I");

    int64_t total = -1;
    auto [sc, sm] = ftp_cmd(ctrl, "SIZE " + path);
    if (sc == 213) {
        try { total = std::stoll(trim(sm.substr(4))); } catch (...) {}
    }

    std::error_code ec;
    int64_t have = (resume && fs::exists(dest, ec)) ? static_cast<int64_t>(fs::file_size(dest, ec)) : 0;
    if (total >= 0 && have >= total) {
        ftp_cmd(ctrl, "QUIT");
        return 0;
    }

    bool rest_ok = false;
    auto [rc0, rm0] = ftp_cmd(ctrl, "REST 0");
    if (rc0 >= 200 && rc0 < 400) rest_ok = true;

    auto [pc, pm] = ftp_cmd(ctrl, "PASV");
    if (pc != 227) throw std::runtime_error("FTP PASV 失败: " + pm);
    std::smatch m;
    std::regex re(R"(\((\d+),(\d+),(\d+),(\d+),(\d+),(\d+)\))");
    if (!std::regex_search(pm, m, re)) throw std::runtime_error("FTP PASV 解析失败: " + pm);
    std::string data_host = m[1].str() + "." + m[2].str() + "." + m[3].str() + "." + m[4].str();
    uint16_t data_port = static_cast<uint16_t>(std::stoi(m[5].str()) * 256 + std::stoi(m[6].str()));

    SOCKET data_sock = ftp_connect_tcp(data_host, data_port, timeout_sec);
    Guard g_data{data_sock};

    bool append = (resume && have > 0 && rest_ok);
    if (append) {
        auto [rc, rm] = ftp_cmd(ctrl, "REST " + std::to_string(have));
        if (rc >= 400) append = false;
    }
    auto [retr_c, retr_m] = ftp_cmd(ctrl, "RETR " + path);
    if (retr_c >= 400) throw std::runtime_error("FTP RETR 失败: " + retr_m);

    std::ofstream out(dest, std::ios::binary | (append ? std::ios::app : std::ios::trunc));
    if (!out) throw std::runtime_error("无法打开输出文件: " + from_path(dest));

    char buf[65536];
    while (true) {
        if (stop && stop->load()) throw std::runtime_error("已停止");
        int n = recv(data_sock, buf, sizeof(buf), 0);
        if (n == 0) break;
        if (n < 0) throw std::runtime_error("FTP 数据传输中断");
        out.write(buf, n);
    }
    out.close();
    closesocket(data_sock);
    g_data.s = INVALID_SOCKET;

    try {
        ftp_read_resp(ctrl);
        ftp_cmd(ctrl, "QUIT");
    } catch (...) {}

    int64_t final_sz = static_cast<int64_t>(fs::file_size(dest, ec));
    return (total < 0 || final_sz == total) ? 0 : 1;
}

} // namespace fastdl
