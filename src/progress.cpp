#include "progress.hpp"

#include "utils.hpp"

#include <windows.h>
#include <io.h>

#include <algorithm>
#include <cstdio>
#include <iostream>

namespace fastdl {

SingleLineProgress::SingleLineProgress(int64_t total, std::string label,
                                       std::vector<std::string> detail_names)
    : total_(total), label_(std::move(label)), detail_names_(std::move(detail_names)) {
    is_tty_ = (_isatty(_fileno(stdout)) != 0);
}

void SingleLineProgress::add(int64_t delta, const std::string& rate_key, double rate_val) {
    int64_t cur = done_.fetch_add(delta, std::memory_order_relaxed) + delta;
    if (total_ > 0 && cur > total_) {
        done_.store(total_, std::memory_order_relaxed);
    } else if (cur < 0) {
        done_.store(0, std::memory_order_relaxed);
    }
    if (!rate_key.empty()) {
        std::lock_guard<std::mutex> lk(mu_);
        rates_[rate_key] = rate_val;
    }
}

void SingleLineProgress::set_done(int64_t val) {
    if (val < 0) val = 0;
    if (total_ > 0 && val > total_) val = total_;
    done_.store(val, std::memory_order_relaxed);
}

double SingleLineProgress::compute_rate() {
    double now = monotonic_seconds();
    int64_t cur = done_.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(mu_);
    samples_.emplace_back(now, cur);
    double cutoff = now - 3.0;
    while (samples_.size() > 1 && samples_.front().first < cutoff) {
        samples_.pop_front();
    }
    auto [t0, d0] = samples_.front();
    double dt = now - t0;
    return (dt > 0.0 && cur >= d0) ? static_cast<double>(cur - d0) / dt : 0.0;
}

std::string SingleLineProgress::render() {
    int64_t cur = done_.load(std::memory_order_relaxed);
    double pct = (total_ <= 0) ? (cur > 0 ? 100.0 : 0.0)
                               : std::min(100.0, static_cast<double>(cur) / static_cast<double>(total_) * 100.0);
    double rate = compute_rate();
    current_rate_.store(rate, std::memory_order_relaxed);
    double eta = (rate > 0.0 && total_ > cur) ? static_cast<double>(total_ - cur) / rate : -1.0;

    constexpr int bar_w = 22;
    constexpr int inner = (bar_w - 8 > 8) ? (bar_w - 8) : 8;
    int filled = static_cast<int>(inner * pct / 100.0);
    filled = std::clamp(filled, 0, inner);
    std::string bar(filled, '=');
    bar.append(inner - filled, ' ');

    char pct_buf[16];
    std::snprintf(pct_buf, sizeof(pct_buf), "%5.1f%%", pct);

    std::string line = label_ + "[" + bar.substr(0, inner / 2) + " " + pct_buf + " " + bar.substr(inner / 2) + "]  ";
    line += human_bytes(static_cast<double>(cur)) + "/" + human_bytes(static_cast<double>(total_)) + "  ";
    line += human_rate(rate) + "  ETA " + human_eta(eta);

    if (!detail_names_.empty()) {
        std::lock_guard<std::mutex> lk(mu_);
        std::string extra;
        int shown = 0;
        for (const auto& n : detail_names_) {
            if (shown >= 5) break;
            auto it = rates_.find(n);
            if (it != rates_.end()) {
                if (!extra.empty()) extra += " ";
                extra += n + ":" + human_rate(it->second);
                ++shown;
            }
        }
        if (!extra.empty()) line += "  | " + extra;
    }
    return line;
}

void SingleLineProgress::paint() {
    std::string line = render();
    if (is_tty_) {
        std::cout << "\r\033[K" << line << std::flush;
    } else {
        double now = monotonic_seconds();
        if (now - last_plain_print_ < 1.0 && done() < total_) return;
        last_plain_print_ = now;
        std::cout << line << "\n" << std::flush;
    }
}

void SingleLineProgress::finish(const std::string& msg) {
    if (is_tty_) {
        std::cout << "\r\033[K" << msg << "\n" << std::flush;
    } else if (!msg.empty()) {
        std::cout << msg << "\n" << std::flush;
    }
}

} // namespace fastdl
