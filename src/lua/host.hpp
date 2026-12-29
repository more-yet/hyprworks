#pragma once

#include <hyprworks/host.hpp>
#include <lua.hpp>
#include <memory>
#include <utility>
#include <vector>
#include <stdexcept>

namespace hyprworks::lua {

struct TimerBinding {
    static constexpr std::size_t limit = 128;
    host::Timer timer;
    int handle = LUA_NOREF, callback = LUA_NOREF;
    std::uint64_t generation = 0;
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
    std::uint64_t generation = 0;
    bool exit_pending = false, drain_pending = false, closed = false;
    bool output_pending() const { return on_output >= 0 && delivered != child->output_counts(); }
    bool pending() const { return exit_pending || drain_pending || output_pending(); }
};

struct WatchBinding {
    static constexpr std::size_t limit = 64;
    int descriptor = -1;
    std::string parent, name;
    int handle = LUA_NOREF, callback = LUA_NOREF;
    host::FileUpdate pending;
    std::uint64_t generation = 0;
    bool closed = false;

    int detach() noexcept {
        parent = std::string{};
        name = std::string{};
        return std::exchange(descriptor, -1);
    }
};

}
