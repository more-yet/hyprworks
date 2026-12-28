#pragma once

#include <hyprworks/host.hpp>
#include <hyprworks/lua.hpp>
#include <lua.hpp>

namespace hyprworks::lua {

struct Gui;
struct Reload;

struct RuntimeContext {
    lua_State* lua = nullptr;
    std::atomic<unsigned> requests{0};
    SignalSource* signals = nullptr;
    int wake_fd = -1;
    std::unique_ptr<Reload> reload;
    bool closing = false;
    int exit_code = 0;
    std::unique_ptr<Gui> gui;
};

inline RuntimeContext& context(lua_State* lua) noexcept {
    return **static_cast<RuntimeContext**>(lua_getextraspace(lua));
}

void wake(RuntimeContext& state) noexcept;
int read_signals(RuntimeContext& state) noexcept;

}
