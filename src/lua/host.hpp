#pragma once

#include <hyprworks/host.hpp>
#include <lua.hpp>
#include <memory>
#include <vector>
#include <stdexcept>

namespace hyprworks::lua {

struct TimerBinding {
    static constexpr std::size_t limit = 128;
    host::Timer timer;
    int handle = LUA_NOREF, callback = LUA_NOREF;
    std::uint64_t pending = 0, generation = 0;
    bool closed = false;
};

struct ProcessBinding {
    static constexpr std::size_t limit = 64;
    std::shared_ptr<host::Process> child = std::make_shared<host::Process>();
    host::ProcessWait wait;
    std::size_t offset = 0;
    int handle = LUA_NOREF, on_exit = LUA_NOREF, on_output = LUA_NOREF, on_drain = LUA_NOREF;
    std::array<std::string, 2> chunks;
    std::array<std::uint64_t, 2> delivered{};
    bool drain_pending = false;
    bool output_pending() const {
        return on_output >= 0 && (delivered[0] < child->output_offset(false) + child->output(false).size() ||
            delivered[1] < child->output_offset(true) + child->output(true).size());
    }
    std::uint64_t generation = 0;
    bool exit_pending = false, closed = false;
};

struct WatchBinding {
    static constexpr std::size_t limit = 64;
    host::FileWatch watch;
    std::size_t offset = 0;
    int handle = LUA_NOREF, callback = LUA_NOREF;
    host::FileUpdate pending;
    std::uint64_t generation = 0;
    bool closed = false;
};

}
