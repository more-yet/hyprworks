#pragma once

#include <hyprworks/dbus.hpp>
#include <cstddef>
#include <stdexcept>
#include <string_view>

namespace hyprworks::dbus {

std::string_view take_type(std::string_view& signature);

struct BodyBudget {
    static constexpr std::size_t max_nodes = 262144, max_bytes = 8 * 1024 * 1024;
    std::size_t nodes = 0, bytes = 0, fds = 0;

    void node(unsigned depth, std::size_t count = 1) {
        if (depth > 32 || count > max_nodes - nodes) throw std::length_error("D-Bus value limit exceeded");
        nodes += count;
    }
    void payload(std::size_t size) {
        if (size > max_bytes - bytes) throw std::length_error("D-Bus payload exceeds 8 MiB");
        bytes += size;
    }
    void descriptor() {
        if (++fds > 64) throw std::length_error("D-Bus body exceeds 64 file descriptors");
    }
};

inline void count_resources(const Value& value, std::size_t& bytes, std::size_t& descriptors) {
    bytes += sizeof(value) + value.signature.size();
    if (const auto* text = std::get_if<std::string>(&value.data)) bytes += text->size();
    else if (std::holds_alternative<FileDescriptor>(value.data)) ++descriptors;
    else if (const auto* body = std::get_if<Body>(&value.data))
        for (const auto& item : *body) count_resources(item, bytes, descriptors);
}

inline void count_resources(const Event& event, std::size_t& bytes, std::size_t& descriptors) {
    bytes += event.sender.size() + event.path.size() + event.interface.size() + event.member.size() +
        event.error_name.size() + event.error.size();
    for (const auto& value : event.arguments) count_resources(value, bytes, descriptors);
    if (bytes > 16 * 1024 * 1024) throw std::length_error("D-Bus event queue exceeds 16 MiB");
    if (descriptors > 256) throw std::length_error("D-Bus event queue exceeds 256 file descriptors");
}

}
