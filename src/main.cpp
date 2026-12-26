#include "cli.hpp"
#include "utils.hpp"

#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>

#include <iostream>
#include <string>
#include <vector>

int main() {
    // 控制台 UTF-8 与 ANSI VT100 序列支持
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut != INVALID_HANDLE_VALUE) {
        DWORD mode = 0;
        if (GetConsoleMode(hOut, &mode)) {
            SetConsoleMode(hOut, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }
    }

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "错误: WSAStartup 初始化失败\n";
        return 2;
    }

    int argc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> args;
    if (wargv) {
        for (int i = 1; i < argc; ++i) {
            args.push_back(fastdl::wide_to_utf8(wargv[i]));
        }
        LocalFree(wargv);
    }

    int rc = fastdl::run_cli(args);
    WSACleanup();
    return rc;
}
