#pragma once

#include "windows.hpp"
#include <hyprworks/dbus.hpp>
#include <pipewire/pipewire.h>

namespace hyprworks::lua {

struct Portal;
struct PortalSource;

struct PortalPipeWire {
    pw_loop* loop = nullptr;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    spa_hook listener{};
    std::size_t stream_bytes = 0;
    bool failed = false;
    ~PortalPipeWire();
};

struct PortalStream {
    Portal& owner;
    std::uint32_t type;
    int x, y, width, height;
    Capture capture;
    std::shared_ptr<Image> image;
    pw_stream* stream = nullptr;
    spa_hook listener{};
    pw_stream_state state = PW_STREAM_STATE_UNCONNECTED;
    std::uint32_t format_width = 0, format_height = 0, sequence = 0;
    std::uint64_t serial = 0;
    std::size_t reserved = 0;
    std::optional<dbus::Clock::time_point> next_process;
    bool failed = false;
    PortalStream(Portal& owner, const PortalSource& source, bool cursor);
    ~PortalStream();
    void publish(std::shared_ptr<Image> image);
    bool advance();
    dbus::Value description(bool remote) const;
};

}
