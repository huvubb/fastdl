#pragma once

#include <atomic>
#include <string>

namespace fastdl {

// FTP 单流 + REST 断点续传；返回 0 成功，1 未完成，抛 std::runtime_error 表示错误
int ftp_download(const std::string& url, const std::string& dest_dir,
                 bool resume = true, int timeout_sec = 30,
                 std::atomic<bool>* stop = nullptr);

} // namespace fastdl
