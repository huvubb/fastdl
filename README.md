# fastdl —— C++ 原生多线程直链高速下载工具

![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?style=flat-square&logo=cplusplus) ![Windows](https://img.shields.io/badge/Platform-Windows%2010%2F11-0078D6?style=flat-square&logo=windows) ![Size](https://img.shields.io/badge/Single%20EXE-1.69%20MB-2EE679?style=flat-square) ![License](https://img.shields.io/badge/License-MIT-yellow?style=flat-square)

对抗限速的正当开源方案：**纯 C++20 + Windows 原生 API（Winsock2 / SChannel / IP Helper / CNG）编写的独立下载工具**，零外部依赖，单文件 `fastdl.exe` 开箱即用。

## 核心特性

- **零外部依赖单文件**：静态编译单个 `fastdl.exe`，无需 Python / OpenSSL / libcurl 运行时。
- **自适应多线程分片**：`2MiB ~ 128MiB` 自动分片并行下载，支持断点续传（`.fastdl/` 目录保存 `.part.<i>` 与 `.dlmeta`，ETag 变化自动重来）；服务器不支持 Range 时自动回退单流下载。
- **GitHub 直连加速**：自动竞速公益加速镜像并缓存 7 天，签名 `release-assets` 直链自动规范化；走镜像下载完成后自动对照 GitHub 官方 SHA-256 校验完整性；携带鉴权头（Cookie / Authorization / Token）时自动跳过镜像以保护凭据。
- **低速 `curl` 自动兜底**：聚合速度过低时自动拉起系统 `curl` 协助分片，并带安全让位机制，主下载恢复高速后自动收队。
- **指定下载网卡**：通过 socket 源地址绑定，仅让下载器流量走选定网卡，不影响系统其他软件。
- **TCP 僵尸连接清理**：内置 Windows TCP 连接扫描与半死连接（`CLOSE_WAIT` / `SYN_SENT` / `FIN_WAIT` 等）强制清理。
- **完整直链增强**：支持 `--header` / `--cookie` / `--referer` / `--ua`、`http://` & `socks5://` 代理、`--limit` 跨线程全局令牌桶限速、FTP 单流 + `REST` 续传，以及 `--engine aria2` 调度。

## 安装

### 方式一：直接下载单文件（免安装 · 仅 1.69 MB，推荐即刻体验）

前往 [GitHub Releases](https://github.com/huvubb/fastdl/releases/latest) 下载最新的单个 `fastdl.exe`（仅 **1.69 MB**，零外部依赖）。

- **零参数交互式使用**：下载后直接**双击运行 `fastdl.exe`**，粘贴下载链接并按回车即可满速开下。
- **关于 Windows SmartScreen 提示**：由于本项目为个人开源免费软件，未购买商业代码签名证书，首次运行可能弹出“Windows 已保护你的电脑”，点击「更多信息 → 仍要运行」即可；亦可通过下方说明自行从源码编译核验。

### 方式二：通过 winget 安装

```powershell
winget install fastdl
```

> 注：完整包 ID 为 `huvubb.fastdl`（若刚发布的新版仍在 `winget-pkgs` 审核同步中，请优先使用上方 Releases 单文件）。

### 从源码编译（Windows）

需要支持 C++20 的编译器（MinGW-w64 `g++` 或 MSVC）与 CMake：

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

生成的单文件可执行程序位于 `build/fastdl.exe`。

## 快速开始

### 1. 交互模式（直接运行，无参数）

直接运行 `fastdl.exe`，粘贴链接即可下载；输入 `menu` 打开设置菜单，`proxy http://127.0.0.1:7890` / `proxy off` 随时开关代理：

```text
========================================================
  fastdl 2.0.0 —— 多线程直链高速下载器 (C++)
  高速模式：自动分片、重试、断点续传、GitHub 加速
========================================================
下载目录：C:\Users\你\Downloads
下载网卡：系统默认网卡
并行线程：128
下载代理：直连（境外慢可输入 proxy http://127.0.0.1:7890 开启）
直接粘贴下载链接并回车；menu=设置菜单，q=退出。
>
```

设置菜单选项：
- `[1]` 下载（粘贴链接）
- `[2]` 选择下载网卡（仅绑定下载器 TCP）
- `[3]` 清理无效连接
- `[4]` 查看网络连接
- `[5]` 修改下载目录
- `[6]` 设置线程数

> 📌 **未完成文件标记**：下载中保存在 `<文件名>.fastdl` 目录（单流模式为 `<文件名>.fastdl` 文件），下完自动合并/改回正式文件名；中断后重跑自动续传。

### 2. 命令行直链下载

```powershell
# 基础多线程下载（支持省略 direct 子命令）
fastdl "https://example.com/big.iso" -t 64 -o D:\downloads
fastdl direct "https://example.com/big.iso" -t 32 -o D:\downloads

# FTP 单流 + REST 断点续传
fastdl direct "ftp://example.com/pub/file.bin" -o D:\downloads

# 自定义请求头 / Cookie / Referer / User-Agent
fastdl direct "https://example.com/file" `
    --header "X-Token: abc123" --cookie "sid=888" `
    --referer "https://example.com/" --ua "Mozilla/5.0"

# 指定代理（HTTP 或 SOCKS5）
fastdl direct "https://example.com/file" --proxy "http://127.0.0.1:7890"
fastdl direct "https://example.com/file" --proxy "socks5://127.0.0.1:1080"

# 全局令牌桶限速（跨线程总速率上限）
fastdl direct "https://example.com/file" --limit 5M

# 调用本地 aria2c 引擎
fastdl direct "https://example.com/file" --engine aria2 -t 64
```

> 💡 **Windows Defender 提速提示**：建议将下载目录加入 Windows Defender 排除项，避免实时扫描拖慢 `.part` 分片写入。

## 目录结构

```text
fastdl/
├── CMakeLists.txt
├── LICENSE
├── README.md
└── src/
    ├── main.cpp           入口：UTF-8/ANSI 控制台与 Winsock 初始化
    ├── cli.cpp/.hpp       命令行参数解析与交互式菜单
    ├── direct.cpp/.hpp    直链多线程下载、GitHub 加速、curl 兜底、aria2 引擎
    ├── http_client.cpp/.hpp  Winsock2 + SChannel TLS 原生 HTTP/HTTPS 客户端
    ├── ftp.cpp/.hpp       Winsock2 原生 FTP 客户端（支持 REST 续传）
    ├── netif.cpp/.hpp     Windows 网卡枚举与默认出口探测
    ├── conns.cpp/.hpp     Windows TCP 连接扫描与无效连接清理
    ├── progress.cpp/.hpp  线程安全单行 ANSI 进度条
    ├── config.cpp/.hpp    ~/.fastdl/config.json 配置持久化
    ├── utils.cpp/.hpp     编码、URL、SHA-256(CNG)、大小解析等通用工具
    └── mini_json.hpp      零依赖轻量 JSON 解析/序列化库
```

## License

MIT
