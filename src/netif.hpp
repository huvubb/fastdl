#pragma once

#include <optional>
#include <string>
#include <vector>

namespace fastdl {

struct NetInterface {
    std::string name;
    std::string ip;
    bool up = true;
    std::string kind; // "physical" | "virtual" | "loopback"
};

std::vector<NetInterface> list_interfaces(bool include_down = false);
std::optional<NetInterface> default_interface();

} // namespace fastdl
