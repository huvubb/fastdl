#include "http_client.hpp"

#include "utils.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <security.h>
#include <schannel.h>

#include <algorithm>
#include <cstring>
#include <sstream>

#ifndef SP_PROT_TLS1_2_CLIENT
#define SP_PROT_TLS1_2_CLIENT 0x00000800
#endif
#ifndef SP_PROT_TLS1_3_CLIENT
#define SP_PROT_TLS1_3_CLIENT 0x00002000
#endif
#ifndef SCH_USE_STRONG_CRYPTO
#define SCH_USE_STRONG_CRYPTO 0x00400000
#endif

namespace fastdl {

std::string HttpResponse::header(const std::string& key_lower) const {
    auto it = headers.find(to_lower(key_lower));
    return it == headers.end() ? "" : it->second;
}

namespace {

void configure_socket(SOCKET s, int read_timeout_sec) {
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
    int buf_sz = 4 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf_sz), sizeof(buf_sz));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buf_sz), sizeof(buf_sz));
    setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&one), sizeof(one));
    DWORD tv = static_cast<DWORD>(std::max(1, read_timeout_sec) * 1000);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
}

SOCKET connect_tcp(const std::string& host, uint16_t port, const std::string& source_ip,
                   int connect_timeout_sec, int read_timeout_sec, std::atomic<bool>* stop) {
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_family = source_ip.empty() ? AF_UNSPEC : AF_INET;

    addrinfo* res = nullptr;
    std::string port_s = std::to_string(port);
    int gai = getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res);
    if (gai != 0 || !res) {
        throw HttpError("DNS 解析失败 " + host + " (port=" + port_s + ")");
    }

    SOCKET sock = INVALID_SOCKET;
    int last_err = 0;

    for (addrinfo* p = res; p; p = p->ai_next) {
        if (stop && stop->load()) {
            freeaddrinfo(res);
            throw HttpError("已停止");
        }
        SOCKET s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s == INVALID_SOCKET) {
            last_err = WSAGetLastError();
            continue;
        }

        if (!source_ip.empty() && p->ai_family == AF_INET) {
            sockaddr_in local{};
            local.sin_family = AF_INET;
            local.sin_port = 0;
            if (inet_pton(AF_INET, source_ip.c_str(), &local.sin_addr) == 1) {
                if (bind(s, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
                    last_err = WSAGetLastError();
                    closesocket(s);
                    continue;
                }
            }
        }

        // 非阻塞 connect + select 实现超时
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        int rc = connect(s, p->ai_addr, static_cast<int>(p->ai_addrlen));
        if (rc == 0) {
            nb = 0;
            ioctlsocket(s, FIONBIO, &nb);
            sock = s;
            break;
        }
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS) {
            double deadline = monotonic_seconds() + std::max(1, connect_timeout_sec);
            bool connected = false;
            while (monotonic_seconds() < deadline) {
                if (stop && stop->load()) {
                    closesocket(s);
                    freeaddrinfo(res);
                    throw HttpError("已停止");
                }
                fd_set wfds, efds;
                FD_ZERO(&wfds);
                FD_ZERO(&efds);
                FD_SET(s, &wfds);
                FD_SET(s, &efds);
                double rem = deadline - monotonic_seconds();
                double slice = std::min(rem, 0.25);
                if (slice <= 0) break;
                timeval tv{};
                tv.tv_sec = static_cast<long>(slice);
                tv.tv_usec = static_cast<long>((slice - tv.tv_sec) * 1e6);
                int sel = select(0, nullptr, &wfds, &efds, &tv);
                if (sel > 0) {
                    int so_err = 0;
                    int len = sizeof(so_err);
                    getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &len);
                    if (so_err == 0 && FD_ISSET(s, &wfds)) {
                        connected = true;
                    } else {
                        last_err = so_err ? so_err : WSAECONNREFUSED;
                    }
                    break;
                } else if (sel < 0) {
                    last_err = WSAGetLastError();
                    break;
                }
            }
            if (connected) {
                nb = 0;
                ioctlsocket(s, FIONBIO, &nb);
                sock = s;
                break;
            }
            if (last_err == 0) last_err = WSAETIMEDOUT;
        } else {
            last_err = err;
        }
        closesocket(s);
    }
    freeaddrinfo(res);

    if (sock == INVALID_SOCKET) {
        throw HttpError("连接失败 host=" + host + " port=" + port_s + " (WSA=" + std::to_string(last_err) + ")");
    }
    configure_socket(sock, read_timeout_sec);
    return sock;
}

void raw_send_all(SOCKET s, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, reinterpret_cast<const char*>(data + sent),
                     static_cast<int>(std::min<size_t>(len - sent, 1 << 20)), 0);
        if (n <= 0) throw HttpError("发送失败 (WSA=" + std::to_string(WSAGetLastError()) + ")");
        sent += static_cast<size_t>(n);
    }
}

void raw_recv_exact(SOCKET s, uint8_t* buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        int n = recv(s, reinterpret_cast<char*>(buf + got), static_cast<int>(len - got), 0);
        if (n <= 0) throw HttpError("接收失败/连接关闭");
        got += static_cast<size_t>(n);
    }
}

void socks5_handshake(SOCKET s, const ParsedUrl& proxy, const std::string& target_host, uint16_t target_port) {
    bool has_auth = !proxy.user.empty();
    std::vector<uint8_t> greet;
    if (has_auth) {
        greet = {0x05, 0x02, 0x00, 0x02};
    } else {
        greet = {0x05, 0x01, 0x00};
    }
    raw_send_all(s, greet.data(), greet.size());

    uint8_t resp[2];
    raw_recv_exact(s, resp, 2);
    if (resp[0] != 0x05) throw HttpError("SOCKS5 代理协议版本错误");
    if (resp[1] == 0x02 && has_auth) {
        std::vector<uint8_t> auth;
        auth.push_back(0x01);
        auth.push_back(static_cast<uint8_t>(proxy.user.size()));
        auth.insert(auth.end(), proxy.user.begin(), proxy.user.end());
        auth.push_back(static_cast<uint8_t>(proxy.password.size()));
        auth.insert(auth.end(), proxy.password.begin(), proxy.password.end());
        raw_send_all(s, auth.data(), auth.size());
        uint8_t aresp[2];
        raw_recv_exact(s, aresp, 2);
        if (aresp[1] != 0x00) throw HttpError("SOCKS5 认证失败");
    } else if (resp[1] != 0x00) {
        throw HttpError("SOCKS5 不支持的认证方式");
    }

    std::vector<uint8_t> req = {0x05, 0x01, 0x00, 0x03, static_cast<uint8_t>(target_host.size())};
    req.insert(req.end(), target_host.begin(), target_host.end());
    req.push_back(static_cast<uint8_t>(target_port >> 8));
    req.push_back(static_cast<uint8_t>(target_port & 0xFF));
    raw_send_all(s, req.data(), req.size());

    uint8_t h[4];
    raw_recv_exact(s, h, 4);
    if (h[1] != 0x00) throw HttpError("SOCKS5 CONNECT 失败 code=" + std::to_string(h[1]));
    if (h[3] == 0x01) {
        uint8_t skip[6];
        raw_recv_exact(s, skip, 6);
    } else if (h[3] == 0x03) {
        uint8_t dlen = 0;
        raw_recv_exact(s, &dlen, 1);
        std::vector<uint8_t> skip(dlen + 2);
        raw_recv_exact(s, skip.data(), skip.size());
    } else if (h[3] == 0x04) {
        uint8_t skip[18];
        raw_recv_exact(s, skip, 18);
    }
}

void http_proxy_connect(SOCKET s, const std::string& target_host, uint16_t target_port) {
    std::string req = "CONNECT " + target_host + ":" + std::to_string(target_port) +
                      " HTTP/1.1\r\nHost: " + target_host + ":" + std::to_string(target_port) +
                      "\r\nProxy-Connection: Keep-Alive\r\n\r\n";
    raw_send_all(s, reinterpret_cast<const uint8_t*>(req.data()), req.size());

    std::string resp;
    char ch;
    while (resp.size() < 16384) {
        int n = recv(s, &ch, 1, 0);
        if (n <= 0) throw HttpError("HTTP 代理 CONNECT 响应中断");
        resp.push_back(ch);
        if (resp.size() >= 4 && resp.compare(resp.size() - 4, 4, "\r\n\r\n") == 0) break;
    }
    auto sp = resp.find(' ');
    int code = 0;
    if (sp != std::string::npos) {
        try { code = std::stoi(resp.substr(sp + 1, 3)); } catch (...) {}
    }
    if (code < 200 || code >= 300) {
        throw HttpError("HTTP 代理 CONNECT 拒绝 HTTP " + std::to_string(code));
    }
}

// 封装明文 TCP 或 SChannel TLS 连接
class StreamConn {
public:
    explicit StreamConn(SOCKET s) : sock_(s) {}
    ~StreamConn() { close(); }

    StreamConn(const StreamConn&) = delete;
    StreamConn& operator=(const StreamConn&) = delete;

    void upgrade_tls(const std::string& server_name) {
        SCHANNEL_CRED cred{};
        cred.dwVersion = SCHANNEL_CRED_VERSION;
        cred.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | SCH_CRED_AUTO_CRED_VALIDATION | SCH_USE_STRONG_CRYPTO;
        cred.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT | SP_PROT_TLS1_3_CLIENT;

        SECURITY_STATUS st = AcquireCredentialsHandleA(
            nullptr, const_cast<LPSTR>(UNISP_NAME_A), SECPKG_CRED_OUTBOUND,
            nullptr, &cred, nullptr, nullptr, &cred_handle_, nullptr);
        if (st != SEC_E_OK) {
            // 回退默认协议集
            cred.grbitEnabledProtocols = 0;
            st = AcquireCredentialsHandleA(
                nullptr, const_cast<LPSTR>(UNISP_NAME_A), SECPKG_CRED_OUTBOUND,
                nullptr, &cred, nullptr, nullptr, &cred_handle_, nullptr);
            if (st != SEC_E_OK) {
                throw HttpError("SChannel AcquireCredentialsHandle 失败");
            }
        }
        has_cred_ = true;

        DWORD flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT |
                      ISC_REQ_CONFIDENTIALITY | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
        DWORD out_flags = 0;

        SecBuffer out_buf{0, SECBUFFER_TOKEN, nullptr};
        SecBufferDesc out_desc{SECBUFFER_VERSION, 1, &out_buf};

        st = InitializeSecurityContextA(
            &cred_handle_, nullptr, const_cast<SEC_CHAR*>(server_name.c_str()),
            flags, 0, 0, nullptr, 0, &ctx_handle_, &out_desc, &out_flags, nullptr);
        if (st != SEC_I_CONTINUE_NEEDED) {
            throw HttpError("SChannel 初始握手失败");
        }
        has_ctx_ = true;

        if (out_buf.cbBuffer > 0 && out_buf.pvBuffer) {
            raw_send_all(sock_, static_cast<const uint8_t*>(out_buf.pvBuffer), out_buf.cbBuffer);
            FreeContextBuffer(out_buf.pvBuffer);
        }

        std::vector<uint8_t> in_data;
        in_data.reserve(32768);
        uint8_t tmp[16384];

        while (st == SEC_I_CONTINUE_NEEDED || st == SEC_E_INCOMPLETE_MESSAGE) {
            if (in_data.empty() || st == SEC_E_INCOMPLETE_MESSAGE) {
                int n = recv(sock_, reinterpret_cast<char*>(tmp), sizeof(tmp), 0);
                if (n <= 0) throw HttpError("TLS 握手期间连接断开");
                in_data.insert(in_data.end(), tmp, tmp + n);
            }

            SecBuffer in_bufs[2]{
                {static_cast<unsigned long>(in_data.size()), SECBUFFER_TOKEN, in_data.data()},
                {0, SECBUFFER_EMPTY, nullptr}
            };
            SecBufferDesc in_desc{SECBUFFER_VERSION, 2, in_bufs};

            SecBuffer obuf{0, SECBUFFER_TOKEN, nullptr};
            SecBufferDesc odesc{SECBUFFER_VERSION, 1, &obuf};

            st = InitializeSecurityContextA(
                &cred_handle_, &ctx_handle_, const_cast<SEC_CHAR*>(server_name.c_str()),
                flags, 0, 0, &in_desc, 0, nullptr, &odesc, &out_flags, nullptr);

            if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED ||
                (FAILED(st) && (out_flags & ISC_RET_EXTENDED_ERROR))) {
                if (obuf.cbBuffer > 0 && obuf.pvBuffer) {
                    raw_send_all(sock_, static_cast<const uint8_t*>(obuf.pvBuffer), obuf.cbBuffer);
                    FreeContextBuffer(obuf.pvBuffer);
                }
            } else if (obuf.pvBuffer) {
                FreeContextBuffer(obuf.pvBuffer);
            }

            if (st == SEC_E_INCOMPLETE_MESSAGE) {
                continue;
            }
            if (st != SEC_E_OK && st != SEC_I_CONTINUE_NEEDED) {
                throw HttpError("TLS 握手失败 (status=" + std::to_string(st) + ")");
            }

            if (in_bufs[1].BufferType == SECBUFFER_EXTRA && in_bufs[1].cbBuffer > 0) {
                size_t extra = in_bufs[1].cbBuffer;
                std::memmove(in_data.data(), in_data.data() + (in_data.size() - extra), extra);
                in_data.resize(extra);
            } else {
                in_data.clear();
            }
        }

        if (QueryContextAttributesA(&ctx_handle_, SECPKG_ATTR_STREAM_SIZES, &sizes_) != SEC_E_OK) {
            throw HttpError("SChannel QueryContextAttributes 失败");
        }
        tls_ = true;
        if (!in_data.empty()) {
            enc_buf_.insert(enc_buf_.end(), in_data.begin(), in_data.end());
        }
    }

    void write_all(const uint8_t* data, size_t len) {
        if (!tls_) {
            raw_send_all(sock_, data, len);
            return;
        }
        size_t offset = 0;
        std::vector<uint8_t> pkt(sizes_.cbHeader + sizes_.cbMaximumMessage + sizes_.cbTrailer);
        while (offset < len) {
            size_t chunk = std::min<size_t>(len - offset, sizes_.cbMaximumMessage);
            std::memcpy(pkt.data() + sizes_.cbHeader, data + offset, chunk);

            SecBuffer bufs[4]{
                {sizes_.cbHeader, SECBUFFER_STREAM_HEADER, pkt.data()},
                {static_cast<unsigned long>(chunk), SECBUFFER_DATA, pkt.data() + sizes_.cbHeader},
                {sizes_.cbTrailer, SECBUFFER_STREAM_TRAILER, pkt.data() + sizes_.cbHeader + chunk},
                {0, SECBUFFER_EMPTY, nullptr}
            };
            SecBufferDesc desc{SECBUFFER_VERSION, 4, bufs};
            SECURITY_STATUS st = EncryptMessage(&ctx_handle_, 0, &desc, 0);
            if (st != SEC_E_OK) throw HttpError("TLS 加密失败");
            size_t total = bufs[0].cbBuffer + bufs[1].cbBuffer + bufs[2].cbBuffer;
            raw_send_all(sock_, pkt.data(), total);
            offset += chunk;
        }
    }

    // 返回 >0 字节数；0 表示正常 EOF；错误抛 HttpError
    size_t read_some(uint8_t* out, size_t cap) {
        if (!plain_buf_.empty()) {
            size_t n = std::min(cap, plain_buf_.size());
            std::memcpy(out, plain_buf_.data(), n);
            plain_buf_.erase(plain_buf_.begin(), plain_buf_.begin() + n);
            return n;
        }
        if (!tls_) {
            int n = recv(sock_, reinterpret_cast<char*>(out), static_cast<int>(cap), 0);
            if (n > 0) return static_cast<size_t>(n);
            if (n == 0) return 0;
            throw HttpError("读取失败 (WSA=" + std::to_string(WSAGetLastError()) + ")");
        }

        uint8_t tmp[32768];
        while (true) {
            if (!enc_buf_.empty()) {
                SecBuffer bufs[4]{
                    {static_cast<unsigned long>(enc_buf_.size()), SECBUFFER_DATA, enc_buf_.data()},
                    {0, SECBUFFER_EMPTY, nullptr},
                    {0, SECBUFFER_EMPTY, nullptr},
                    {0, SECBUFFER_EMPTY, nullptr}
                };
                SecBufferDesc desc{SECBUFFER_VERSION, 4, bufs};
                SECURITY_STATUS st = DecryptMessage(&ctx_handle_, &desc, 0, nullptr);

                if (st == SEC_E_OK || st == SEC_I_CONTEXT_EXPIRED || st == SEC_I_RENEGOTIATE) {
                    std::vector<uint8_t> extra;
                    for (int i = 0; i < 4; ++i) {
                        if (bufs[i].BufferType == SECBUFFER_DATA && bufs[i].cbBuffer > 0) {
                            auto* p = static_cast<uint8_t*>(bufs[i].pvBuffer);
                            plain_buf_.insert(plain_buf_.end(), p, p + bufs[i].cbBuffer);
                        } else if (bufs[i].BufferType == SECBUFFER_EXTRA && bufs[i].cbBuffer > 0) {
                            auto* p = static_cast<uint8_t*>(bufs[i].pvBuffer);
                            extra.assign(p, p + bufs[i].cbBuffer);
                        }
                    }
                    enc_buf_.swap(extra);

                    if (!plain_buf_.empty()) {
                        size_t n = std::min(cap, plain_buf_.size());
                        std::memcpy(out, plain_buf_.data(), n);
                        plain_buf_.erase(plain_buf_.begin(), plain_buf_.begin() + n);
                        return n;
                    }
                    if (st == SEC_I_CONTEXT_EXPIRED) return 0;
                    continue;
                } else if (st == SEC_E_INCOMPLETE_MESSAGE) {
                    // 需要继续 recv 更多密文
                } else {
                    throw HttpError("TLS 解密失败 (status=" + std::to_string(st) + ")");
                }
            }

            int n = recv(sock_, reinterpret_cast<char*>(tmp), sizeof(tmp), 0);
            if (n == 0) {
                if (enc_buf_.empty()) return 0;
                throw HttpError("TLS 连接意外关闭");
            }
            if (n < 0) {
                throw HttpError("TLS 读取失败 (WSA=" + std::to_string(WSAGetLastError()) + ")");
            }
            enc_buf_.insert(enc_buf_.end(), tmp, tmp + n);
        }
    }

    void close() {
        if (has_ctx_) {
            DeleteSecurityContext(&ctx_handle_);
            has_ctx_ = false;
        }
        if (has_cred_) {
            FreeCredentialsHandle(&cred_handle_);
            has_cred_ = false;
        }
        if (sock_ != INVALID_SOCKET) {
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
    }

private:
    SOCKET sock_ = INVALID_SOCKET;
    bool tls_ = false;
    bool has_cred_ = false;
    bool has_ctx_ = false;
    CredHandle cred_handle_{};
    CtxtHandle ctx_handle_{};
    SecPkgContext_StreamSizes sizes_{};
    std::vector<uint8_t> enc_buf_;
    std::vector<uint8_t> plain_buf_;
};

std::string resolve_redirect_url(const std::string& base_url, const std::string& location) {
    if (starts_with_ci(location, "http://") || starts_with_ci(location, "https://")) {
        return location;
    }
    ParsedUrl base = parse_url(base_url);
    if (!base.valid) return location;
    std::string origin = base.scheme + "://" + base.host;
    if (base.port != 0 && base.port != base.effective_port()) {
        origin += ":" + std::to_string(base.port);
    } else if (base.port != 0) {
        bool def = (base.scheme == "http" && base.port == 80) || (base.scheme == "https" && base.port == 443);
        if (!def) origin += ":" + std::to_string(base.port);
    }
    if (location.rfind("//", 0) == 0) {
        return base.scheme + ":" + location;
    }
    if (!location.empty() && location.front() == '/') {
        return origin + location;
    }
    auto slash = base.path.rfind('/');
    std::string dir = (slash == std::string::npos) ? "/" : base.path.substr(0, slash + 1);
    return origin + dir + location;
}

} // namespace

bool bind_ip_ok(const std::string& ip) {
    if (ip.empty()) return false;
    try {
        SOCKET s = connect_tcp("223.5.5.5", 443, ip, 2, 2, nullptr);
        closesocket(s);
        return true;
    } catch (...) {
        return false;
    }
}

HttpResponse http_get_stream(
    const std::string& url_in,
    const HttpRequestOptions& opts,
    const std::function<bool(const HttpResponse&)>& on_headers,
    const std::function<bool(const uint8_t*, size_t)>& on_chunk) {

    std::string cur_url = url_in;

    for (int redir = 0; redir <= opts.max_redirects; ++redir) {
        if (opts.stop && opts.stop->load()) throw HttpError("已停止");
        ParsedUrl u = parse_url(cur_url);
        if (!u.valid || (u.scheme != "http" && u.scheme != "https")) {
            throw HttpError("非法 HTTP URL: " + cur_url);
        }

        bool use_proxy = !opts.proxy.empty();
        ParsedUrl px;
        bool use_http_proxy_plain = false;
        SOCKET s = INVALID_SOCKET;

        if (use_proxy) {
            px = parse_url(opts.proxy);
            if (!px.valid) throw HttpError("非法代理地址: " + opts.proxy);
            // 本地代理不能绑物理网卡源 IP
            std::string sip = opts.source_ip;
            if (px.host == "127.0.0.1" || px.host == "localhost" || px.host == "::1") {
                sip.clear();
            }
            s = connect_tcp(px.host, px.effective_port(), sip,
                            opts.connect_timeout_sec, opts.read_timeout_sec, opts.stop);
            if (px.scheme == "socks5" || px.scheme == "socks5h") {
                try {
                    socks5_handshake(s, px, u.host, u.effective_port());
                } catch (...) {
                    closesocket(s);
                    throw;
                }
            } else if (u.scheme == "https") {
                try {
                    http_proxy_connect(s, u.host, u.effective_port());
                } catch (...) {
                    closesocket(s);
                    throw;
                }
            } else {
                use_http_proxy_plain = true;
            }
        } else {
            s = connect_tcp(u.host, u.effective_port(), opts.source_ip,
                            opts.connect_timeout_sec, opts.read_timeout_sec, opts.stop);
        }

        StreamConn conn(s);
        if (u.scheme == "https") {
            conn.upgrade_tls(u.host);
        }

        // 构造 HTTP/1.1 请求
        std::string target = use_http_proxy_plain ? cur_url : u.path_and_query();
        std::string host_hdr = u.host;
        bool default_port = (u.scheme == "http" && u.effective_port() == 80) ||
                            (u.scheme == "https" && u.effective_port() == 443);
        if (!default_port) host_hdr += ":" + std::to_string(u.effective_port());

        std::ostringstream req;
        req << "GET " << target << " HTTP/1.1\r\n";
        req << "Host: " << host_hdr << "\r\n";
        bool has_ua = false, has_ae = false, has_conn = false;
        for (const auto& [k, v] : opts.headers) {
            std::string lk = to_lower(k);
            if (lk == "user-agent") has_ua = true;
            if (lk == "accept-encoding") has_ae = true;
            if (lk == "connection") has_conn = true;
            req << k << ": " << v << "\r\n";
        }
        if (!has_ua) req << "User-Agent: fastdl/" FASTDL_VERSION "\r\n";
        if (!has_ae) req << "Accept-Encoding: identity\r\n";
        if (!has_conn) req << "Connection: close\r\n";
        req << "\r\n";

        std::string req_str = req.str();
        conn.write_all(reinterpret_cast<const uint8_t*>(req_str.data()), req_str.size());

        // 读取响应头
        std::vector<uint8_t> raw;
        raw.reserve(8192);
        size_t hdr_end = std::string::npos;
        uint8_t buf[65536];

        while (hdr_end == std::string::npos) {
            if (opts.stop && opts.stop->load()) throw HttpError("已停止");
            size_t n = conn.read_some(buf, sizeof(buf));
            if (n == 0) throw HttpError("服务器未返回响应头即断开");
            size_t prev_sz = raw.size();
            raw.insert(raw.end(), buf, buf + n);
            size_t search_from = prev_sz >= 3 ? prev_sz - 3 : 0;
            for (size_t i = search_from; i + 3 < raw.size(); ++i) {
                if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
                    hdr_end = i + 4;
                    break;
                }
            }
            if (raw.size() > 256 * 1024) throw HttpError("HTTP 响应头过大");
        }

        HttpResponse resp;
        resp.final_url = cur_url;
        std::string hdr_text(reinterpret_cast<const char*>(raw.data()), hdr_end - 4);
        std::istringstream hs(hdr_text);
        std::string status_line;
        std::getline(hs, status_line);
        if (!status_line.empty() && status_line.back() == '\r') status_line.pop_back();
        {
            auto sp = status_line.find(' ');
            if (sp != std::string::npos) {
                try { resp.status_code = std::stoi(status_line.substr(sp + 1, 3)); } catch (...) {}
            }
        }
        std::string line;
        while (std::getline(hs, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            auto col = line.find(':');
            if (col != std::string::npos) {
                resp.headers[to_lower(trim(line.substr(0, col)))] = trim(line.substr(col + 1));
            }
        }

        // 重定向处理
        if (resp.status_code == 301 || resp.status_code == 302 || resp.status_code == 303 ||
            resp.status_code == 307 || resp.status_code == 308) {
            std::string loc = resp.header("location");
            if (!loc.empty() && redir < opts.max_redirects) {
                cur_url = resolve_redirect_url(cur_url, loc);
                continue;
            }
        }

        if (on_headers && !on_headers(resp)) {
            return resp;
        }
        if (!opts.read_body) {
            return resp;
        }

        // 读取 body
        std::vector<uint8_t> leftover(raw.begin() + hdr_end, raw.end());
        std::string te = to_lower(resp.header("transfer-encoding"));
        bool chunked = (te.find("chunked") != std::string::npos);

        int64_t content_length = -1;
        if (!chunked) {
            std::string cl = resp.header("content-length");
            if (!cl.empty()) {
                try { content_length = std::stoll(cl); } catch (...) {}
            }
        }

        auto emit = [&](const uint8_t* p, size_t n) -> bool {
            if (n == 0) return true;
            if (on_chunk) return on_chunk(p, n);
            resp.body.append(reinterpret_cast<const char*>(p), n);
            return true;
        };

        if (chunked) {
            std::vector<uint8_t> cbuf = std::move(leftover);
            auto ensure_bytes = [&](size_t need) {
                while (cbuf.size() < need) {
                    if (opts.stop && opts.stop->load()) throw HttpError("已停止");
                    size_t n = conn.read_some(buf, sizeof(buf));
                    if (n == 0) throw HttpError("chunked 传输提前断开");
                    cbuf.insert(cbuf.end(), buf, buf + n);
                }
            };
            while (true) {
                // 找 \r\n
                size_t crlf = std::string::npos;
                while (crlf == std::string::npos) {
                    for (size_t i = 0; i + 1 < cbuf.size(); ++i) {
                        if (cbuf[i] == '\r' && cbuf[i + 1] == '\n') { crlf = i; break; }
                    }
                    if (crlf == std::string::npos) {
                        if (opts.stop && opts.stop->load()) throw HttpError("已停止");
                        size_t n = conn.read_some(buf, sizeof(buf));
                        if (n == 0) throw HttpError("chunked 长度行截断");
                        cbuf.insert(cbuf.end(), buf, buf + n);
                    }
                }
                std::string sz_str(reinterpret_cast<const char*>(cbuf.data()), crlf);
                auto semi = sz_str.find(';');
                if (semi != std::string::npos) sz_str.resize(semi);
                size_t csz = std::stoull(trim(sz_str), nullptr, 16);
                cbuf.erase(cbuf.begin(), cbuf.begin() + crlf + 2);
                if (csz == 0) break;

                size_t rem = csz;
                while (rem > 0) {
                    if (!cbuf.empty()) {
                        size_t take = std::min(rem, cbuf.size());
                        if (!emit(cbuf.data(), take)) return resp;
                        cbuf.erase(cbuf.begin(), cbuf.begin() + take);
                        rem -= take;
                    } else {
                        if (opts.stop && opts.stop->load()) throw HttpError("已停止");
                        size_t n = conn.read_some(buf, std::min(sizeof(buf), rem));
                        if (n == 0) throw HttpError("chunked 数据截断");
                        if (!emit(buf, n)) return resp;
                        rem -= n;
                    }
                }
                ensure_bytes(2);
                cbuf.erase(cbuf.begin(), cbuf.begin() + 2); // \r\n
            }
        } else {
            int64_t got = 0;
            if (!leftover.empty()) {
                size_t take = leftover.size();
                if (content_length >= 0 && static_cast<int64_t>(take) > content_length) {
                    take = static_cast<size_t>(content_length);
                }
                if (!emit(leftover.data(), take)) return resp;
                got += static_cast<int64_t>(take);
            }
            while (content_length < 0 || got < content_length) {
                if (opts.stop && opts.stop->load()) throw HttpError("已停止");
                size_t want = sizeof(buf);
                if (content_length >= 0) {
                    want = static_cast<size_t>(std::min<int64_t>(want, content_length - got));
                }
                size_t n = conn.read_some(buf, want);
                if (n == 0) break;
                if (!emit(buf, n)) return resp;
                got += static_cast<int64_t>(n);
            }
            if (content_length >= 0 && got < content_length) {
                throw HttpError("传输中断: " + std::to_string(got) + " < " + std::to_string(content_length));
            }
        }

        return resp;
    }
    throw HttpError("重定向次数过多");
}

HttpResponse http_get(const std::string& url, const HttpRequestOptions& opts) {
    return http_get_stream(url, opts, nullptr, nullptr);
}

} // namespace fastdl
