#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace fastdl {

class SingleLineProgress {
public:
    explicit SingleLineProgress(int64_t total, std::string label = "",
                                std::vector<std::string> detail_names = {});

    void add(int64_t delta, const std::string& rate_key = "", double rate_val = 0.0);
    void set_done(int64_t val);
    int64_t done() const { return done_.load(std::memory_order_relaxed); }
    double current_rate() const { return current_rate_.load(std::memory_order_relaxed); }

    std::string render();
    void paint();
    void finish(const std::string& msg = "");

private:
    double compute_rate();

    int64_t total_;
    std::string label_;
    std::vector<std::string> detail_names_;
    std::atomic<int64_t> done_{0};
    std::atomic<double> current_rate_{0.0};

    std::mutex mu_;
    std::map<std::string, double> rates_;
    std::deque<std::pair<double, int64_t>> samples_;
    double last_plain_print_ = 0.0;
    bool is_tty_ = false;
};

} // namespace fastdl
