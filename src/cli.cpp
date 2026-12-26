#include "cli.hpp"

#include "config.hpp"
#include "conns.hpp"
#include "direct.hpp"
#include "netif.hpp"
#include "utils.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>

namespace fs = std::filesystem;

namespace fastdl {

namespace {

std::atomic<bool> g_stop{false};

BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT) {
        g_stop.store(true);
        return TRUE;
    }
    return FALSE;
}

std::string cfg_proxy_for(const std::string& url, const std::string& cfg_proxy) {
    if (cfg_proxy.empty()) return {};
    ParsedUrl u = parse_url(url);
    if (!u.valid) return cfg_proxy;
    if (u.host == "localhost" || u.host == "::1" || u.host.rfind("127.", 0) == 0) {
        return {};
    }
    return cfg_proxy;
}

bool ask_line(const std::string& prompt, std::string& out) {
    std::cout << prompt << std::flush;
    if (!std::getline(std::cin, out)) return false;
    if (!out.empty() && out.back() == '\r') out.pop_back();
    return true;
}

void print_help() {
    std::cout
        << "fastdl " << FASTDL_VERSION << " —— 多线程直链高速下载工具 (C++ 原生零依赖版)\n\n"
        << "用法:\n"
        << "  fastdl                                  进入交互模式（直接粘贴链接下载）\n"
        << "  fastdl direct <URL> [选项]              多线程直链下载 (HTTP/HTTPS/FTP)\n"
        << "  fastdl <URL> [选项]                     等同于 fastdl direct <URL>\n"
        << "  fastdl --version                        查看版本号\n"
        << "  fastdl --help                           查看帮助\n\n"
        << "direct 选项:\n"
        << "  -t, --threads <N>         并行线程数（默认读配置，1~512）\n"
        << "  -o, --output <目录>       保存目录（默认当前目录）\n"
        << "  --no-resume               禁用断点续传\n"
        << "  --engine <native|aria2>   直链引擎（默认 native；aria2 需已安装 aria2c）\n"
        << "  --timeout <秒>            超时秒数（默认 30）\n"
        << "  --header <KEY:VALUE>      自定义请求头（可多次指定）\n"
        << "  --cookie <STR>            Cookie 请求头\n"
        << "  --referer <URL>           Referer 请求头\n"
        << "  --ua, --user-agent <STR>  自定义 User-Agent\n"
        << "  --proxy <URL>             代理地址，如 http://127.0.0.1:7890 或 socks5://127.0.0.1:1080\n"
        << "  --limit <速率>            全局限速，如 5M / 512K\n"
        << "  --no-gh-accel             禁用 GitHub 镜像自动加速\n";
}

int cmd_direct(const std::vector<std::string>& args) {
    Config cfg = load_config();
    DirectOptions opts;
    opts.dest_dir = ".";
    opts.threads = cfg.threads;
    opts.gh_accel = cfg.gh_accel;
    opts.source_ip = cfg.iface_ip;
    opts.stop = &g_stop;

    std::string url;
    std::string cli_proxy;
    std::string limit_str;

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto need_val = [&](const std::string& flag) -> std::string {
            if (i + 1 >= args.size()) throw std::invalid_argument("参数 " + flag + " 缺少值");
            return args[++i];
        };

        if (a == "-h" || a == "--help") {
            print_help();
            return 0;
        } else if (a == "-t" || a == "--threads") {
            opts.threads = std::stoi(need_val(a));
            if (opts.threads < 1 || opts.threads > 512) {
                throw std::invalid_argument("线程数范围 1~512");
            }
        } else if (a == "-o" || a == "--output") {
            opts.dest_dir = need_val(a);
        } else if (a == "--no-resume") {
            opts.resume = false;
        } else if (a == "--engine") {
            opts.engine = need_val(a);
            if (opts.engine != "native" && opts.engine != "aria2") {
                throw std::invalid_argument("--engine 仅支持 native 或 aria2");
            }
        } else if (a == "--timeout") {
            opts.timeout = std::stoi(need_val(a));
        } else if (a == "--header") {
            std::string h = need_val(a);
            auto col = h.find(':');
            if (col == std::string::npos) {
                throw std::invalid_argument("--header 格式应为 KEY:VALUE，收到: " + h);
            }
            opts.headers[trim(h.substr(0, col))] = trim(h.substr(col + 1));
        } else if (a == "--cookie") {
            opts.headers["Cookie"] = need_val(a);
        } else if (a == "--referer") {
            opts.headers["Referer"] = need_val(a);
        } else if (a == "--ua" || a == "--user-agent") {
            opts.headers["User-Agent"] = need_val(a);
        } else if (a == "--proxy") {
            cli_proxy = need_val(a);
        } else if (a == "--limit") {
            limit_str = need_val(a);
        } else if (a == "--no-gh-accel") {
            opts.gh_accel = false;
        } else if (!a.empty() && a[0] == '-') {
            throw std::invalid_argument("未知选项: " + a);
        } else if (url.empty()) {
            url = a;
        } else {
            throw std::invalid_argument("多余的位置参数: " + a);
        }
    }

    if (url.empty()) {
        throw std::invalid_argument("缺少下载 URL");
    }

    opts.proxy = !cli_proxy.empty() ? cli_proxy : cfg_proxy_for(url, cfg.proxy);
    opts.limit_bps = parse_limit(limit_str);
    g_stop.store(false);
    return direct_download(url, opts);
}

int download_link(const std::string& link, const std::string& dest_dir, const Config& cfg) {
    if (!starts_with_ci(link, "http://") && !starts_with_ci(link, "https://") && !starts_with_ci(link, "ftp://")) {
        throw std::invalid_argument("无法识别的链接类型（仅支持 http/https/ftp）: " + link.substr(0, 60));
    }
    DirectOptions opts;
    opts.dest_dir = dest_dir;
    opts.threads = cfg.threads;
    opts.source_ip = cfg.iface_ip;
    opts.proxy = cfg_proxy_for(link, cfg.proxy);
    opts.gh_accel = cfg.gh_accel;
    opts.stop = &g_stop;
    g_stop.store(false);
    return direct_download(link, opts);
}

void pick_iface(Config& cfg) {
    auto ifaces = list_interfaces();
    std::cout << "\n本机网卡（选中后，只有下载器的 TCP 会走它）：\n";
    std::cout << "  [0] 自动（跟随系统默认路由）\n";
    for (size_t i = 0; i < ifaces.size(); ++i) {
        const auto& it = ifaces[i];
        std::string tag = (it.kind == "physical") ? "物理" : (it.kind == "virtual" ? "虚拟" : "回环");
        std::string cur = (!cfg.iface_ip.empty() && it.ip == cfg.iface_ip) ? "  <-当前" : "";
        std::cout << "  [" << (i + 1) << "] " << it.name << "    " << it.ip << "    (" << tag << ")" << cur << "\n";
    }
    if (auto d = default_interface()) {
        std::cout << "  提示：系统当前默认出口是 " << d->ip << "\n";
    }

    std::string sel;
    if (!ask_line("请选择编号（直接回车=取消）：", sel)) return;
    sel = trim(sel);
    if (sel.empty()) {
        std::cout << "  已取消。\n";
        return;
    }
    if (!std::all_of(sel.begin(), sel.end(), ::isdigit)) {
        std::cout << "  输入无效。\n";
        return;
    }
    size_t n = std::stoul(sel);
    if (n == 0) {
        cfg.iface_ip.clear();
        cfg.iface_name.clear();
        save_config(cfg);
        std::cout << "  已设为：自动（跟随系统）\n";
    } else if (n >= 1 && n <= ifaces.size()) {
        const auto& it = ifaces[n - 1];
        cfg.iface_ip = it.ip;
        cfg.iface_name = it.name;
        save_config(cfg);
        std::cout << "  已选定：" << it.name << " (" << it.ip << ")\n";
        std::cout << "  之后下载的 TCP 会绑定这张网卡，其它软件不受影响。\n";
    } else {
        std::cout << "  编号超出范围。\n";
    }
}

void clear_conns() {
    auto items = scan_tcp_connections(true);
    if (items.empty()) {
        std::cout << "\n没有发现无效连接（半死/僵尸状态）。\n";
        return;
    }
    std::cout << "\n发现 " << items.size() << " 条无效连接：\n";
    size_t show = std::min<size_t>(items.size(), 20);
    for (size_t i = 0; i < show; ++i) {
        const auto& c = items[i];
        std::cout << "  " << std::left << std::setw(10) << c.status << " "
                  << c.laddr_s << " -> " << c.raddr_s << "   pid=" << c.pid << "\n";
    }
    if (items.size() > 20) {
        std::cout << "  ... 还有 " << (items.size() - 20) << " 条\n";
    }
    std::string ans;
    if (!ask_line("确认全部清理？[y/N]：", ans)) return;
    std::string low = to_lower(trim(ans));
    if (low != "y" && low != "yes") {
        std::cout << "  已取消。\n";
        return;
    }
    auto [tried, ok, errs] = clear_invalid_connections(false);
    std::cout << "  已清理 " << ok << "/" << tried << " 条。\n";
    for (const auto& e : errs) {
        std::cout << "  提示：" << e << "\n";
    }
}

void show_conns() {
    auto items = scan_tcp_connections(false);
    if (items.empty()) {
        std::cout << "\n（读不到连接：可能需要权限，或系统不支持）\n";
        return;
    }
    std::map<std::string, int> cnt;
    for (const auto& c : items) cnt[c.status]++;
    std::vector<std::pair<std::string, int>> vec(cnt.begin(), cnt.end());
    std::sort(vec.begin(), vec.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    std::cout << "\n本机 TCP 连接共 " << items.size() << " 条：\n";
    for (const auto& [st, n] : vec) {
        std::cout << "  " << std::left << std::setw(12) << st << " " << n << "\n";
    }
}

void set_dir(Config& cfg) {
    std::string ans;
    if (!ask_line("新的下载目录 [当前: " + cfg.download_dir + "]：", ans)) return;
    ans = trim(ans);
    if (ans.empty()) {
        std::cout << "  已取消。\n";
        return;
    }
    cfg.download_dir = ans;
    save_config(cfg);
    std::error_code ec;
    fs::create_directories(to_path(cfg.download_dir), ec);
    std::cout << "  已设为：" << cfg.download_dir << "\n";
}

void set_threads(Config& cfg) {
    std::string ans;
    if (!ask_line("并行线程数 [当前: " + std::to_string(cfg.threads) + "，建议 64~256，速度优先但吃连接/带宽]：", ans)) return;
    ans = trim(ans);
    if (ans.empty()) {
        std::cout << "  已取消。\n";
        return;
    }
    int n = 0;
    try { n = std::stoi(ans); } catch (...) {
        std::cout << "  请输入数字。\n";
        return;
    }
    if (n < 1 || n > 512) {
        std::cout << "  范围 1~512。\n";
        return;
    }
    cfg.threads = n;
    save_config(cfg);
    std::cout << "  已设为：" << n << " 线程\n";
}

void menu_download(Config& cfg) {
    std::cout << "\n粘贴下载链接（http/https/ftp 直链；可一次粘贴多个，每行一个）\n";
    std::cout << "输入 q 返回主菜单\n";
    std::string line;
    while (ask_line("> ", line)) {
        line = trim(line);
        if (line.empty()) continue;
        std::string low = to_lower(line);
        if (low == "q" || low == "quit" || low == "exit" || line == "退出" || line == "返回") return;
        try {
            std::cout << "\n[开始下载] " << line << "\n";
            int rc = download_link(line, cfg.download_dir, cfg);
            if (rc == 0) std::cout << "[完成]\n";
            else if (rc == 1) std::cout << "[部分完成] 重新运行可续传\n";
            else std::cout << "[失败] 请检查链接或重试\n";
        } catch (const std::exception& e) {
            std::cout << "[下载出错] " << e.what() << "\n";
        }
    }
}

void set_proxy(Config& cfg, const std::string& line) {
    std::string arg;
    auto sp = line.find(' ');
    if (sp != std::string::npos) arg = trim(line.substr(sp + 1));
    std::string low = to_lower(arg);
    if (arg.empty() || low == "off" || low == "none" || arg == "直连" || arg == "关闭") {
        cfg.proxy.clear();
        save_config(cfg);
        std::cout << "  已恢复直连。\n";
        return;
    }
    if (arg.find("://") == std::string::npos) {
        std::cout << "  格式应为 proxy http://127.0.0.1:7890 或 socks5://127.0.0.1:1080\n";
        return;
    }
    cfg.proxy = arg;
    save_config(cfg);
    std::cout << "  代理已设为 " << arg << " 并保存（proxy off 可关闭）\n";
}

void show_menu(Config& cfg) {
    while (true) {
        std::string iface = !cfg.iface_ip.empty()
            ? (cfg.iface_name + " (" + cfg.iface_ip + ")")
            : "自动（跟随系统）";
        std::cout << "\n下载目录：" << cfg.download_dir << "\n";
        std::cout << "下载网卡：" << iface << "\n";
        std::cout << "并行线程：" << cfg.threads << "\n";
        std::cout << "  [1] 下载（粘贴链接）\n";
        std::cout << "  [2] 选择下载网卡\n";
        std::cout << "  [3] 清理无效连接\n";
        std::cout << "  [4] 查看网络连接\n";
        std::cout << "  [5] 修改下载目录\n";
        std::cout << "  [6] 设置线程数\n";
        std::cout << "  [0] 返回下载\n";

        std::string sel;
        if (!ask_line("请选择：", sel)) return;
        sel = trim(sel);
        if (sel == "1") menu_download(cfg);
        else if (sel == "2") pick_iface(cfg);
        else if (sel == "3") clear_conns();
        else if (sel == "4") show_conns();
        else if (sel == "5") set_dir(cfg);
        else if (sel == "6") set_threads(cfg);
        else if (sel == "0" || sel == "q" || sel == "quit" || sel == "exit" || sel == "退出") return;
        else if (!sel.empty()) std::cout << "  无效选择，请输入数字。\n";
    }
}

int interactive_mode(Config cfg) {
    std::cout << "========================================================\n";
    std::cout << "  fastdl " << FASTDL_VERSION << " —— 多线程直链高速下载器 (C++)\n";
    std::cout << "  高速模式：自动分片、重试、断点续传、GitHub 加速\n";
    std::cout << "========================================================\n";
    if (cfg.download_dir.empty()) {
        cfg.download_dir = default_download_dir();
        save_config(cfg);
    }
    std::error_code ec;
    fs::create_directories(to_path(cfg.download_dir), ec);

    std::string iface = !cfg.iface_ip.empty()
        ? (cfg.iface_name + " (" + cfg.iface_ip + ")")
        : "系统默认网卡";
    std::cout << "下载目录：" << cfg.download_dir << "\n";
    std::cout << "下载网卡：" << iface << "\n";
    std::cout << "并行线程：" << cfg.threads << "\n";
    std::cout << "下载代理：" << (cfg.proxy.empty()
        ? "直连（境外慢可输入 proxy http://127.0.0.1:7890 开启）"
        : cfg.proxy) << "\n";
    std::cout << "直接粘贴下载链接并回车；menu=设置菜单，q=退出。\n";

    std::string line;
    while (ask_line("> ", line)) {
        line = trim(line);
        if (line.empty()) continue;
        std::string low = to_lower(line);
        if (low == "q" || low == "quit" || low == "exit" || line == "退出") break;
        if (low == "menu" || low == "m" || line == "设置" || line == "菜单") {
            show_menu(cfg);
            continue;
        }
        if (low == "proxy" || low.rfind("proxy ", 0) == 0) {
            set_proxy(cfg, line);
            continue;
        }
        try {
            std::cout << "\n[开始下载] " << line << "\n";
            int rc = download_link(line, cfg.download_dir, cfg);
            if (rc == 0) std::cout << "[完成]\n";
            else if (rc == 2) std::cout << "[失败] 请检查链接或网络。\n";
            else std::cout << "[未完成] 已保存 .fastdl，重新运行可续传。\n";
        } catch (const std::exception& e) {
            std::cout << "[下载出错] " << e.what() << "\n";
        }
    }
    std::cout << "\n已退出，下次见！\n";
    return 0;
}

} // namespace

int run_cli(const std::vector<std::string>& args) {
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    if (args.empty()) {
        return interactive_mode(load_config());
    }

    const std::string& cmd = args[0];
    if (cmd == "--version" || cmd == "-V") {
        std::cout << "fastdl " << FASTDL_VERSION << "\n";
        return 0;
    }
    if (cmd == "--help" || cmd == "-h" || cmd == "help") {
        print_help();
        return 0;
    }

    try {
        if (cmd == "direct") {
            std::vector<std::string> sub(args.begin() + 1, args.end());
            return cmd_direct(sub);
        }
        if (starts_with_ci(cmd, "http://") || starts_with_ci(cmd, "https://") || starts_with_ci(cmd, "ftp://")) {
            return cmd_direct(args);
        }
        std::cerr << "未知命令: " << cmd << "\n使用 fastdl --help 查看用法。\n";
        return 2;
    } catch (const std::exception& e) {
        std::cerr << "错误: " << e.what() << "\n";
        return 2;
    }
}

} // namespace fastdl
