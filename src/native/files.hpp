#pragma once

#include <cstddef>
#include <expected>
#include <functional>
#include <string>

namespace hyprworks::host {

std::expected<std::string, std::string> read_file(const std::string& path, std::size_t limit,
    const std::function<void(std::size_t)>& reserve);

}
