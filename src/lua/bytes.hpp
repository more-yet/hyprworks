#pragma once

#include <cstddef>
#include <string_view>

namespace hyprworks::lua {

inline bool same_bytes(std::string_view bytes, std::string_view previous, std::size_t& mismatch) {
    if (bytes.size() != previous.size()) return false;
    if (bytes.size() <= 8) return bytes == previous;
    if (!bytes.ends_with(previous.substr(previous.size() - 8))) return false;
    constexpr std::size_t block = 64 * 1024;
    if (mismatch < bytes.size() && bytes.substr(mismatch, block) != previous.substr(mismatch, block)) return false;
    for (std::size_t offset = 0; offset < bytes.size(); offset += block) {
        if (offset == mismatch) continue;
        if (bytes.substr(offset, block) != previous.substr(offset, block)) {
            mismatch = offset;
            return false;
        }
    }
    return true;
}

}
