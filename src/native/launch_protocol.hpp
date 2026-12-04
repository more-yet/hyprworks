#pragma once

#include <cstddef>
#include <cstdint>

namespace hyprworks::native::launch_protocol {

constexpr int request_fd = 3, reply_fd = 4;
constexpr std::size_t payload_limit = 1024 * 1024, string_limit = 65536, uri_limit = 256, error_limit = 4096;
constexpr std::uint32_t magic = 0x48574c01;

enum class Message : std::uint32_t { ready, authorize, acknowledged, failed };

struct Packet {
    std::uint32_t version = magic;
    Message message{};
};

}
