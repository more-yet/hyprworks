#pragma once

#include "../native/gsettings.hpp"
#include "../runtime/wait.hpp"
#include <array>
#include <lua.hpp>

namespace hyprworks::lua {

struct SettingWatch {
    static constexpr std::size_t limit = 64;
    std::optional<Setting> setting;
    int handle = LUA_NOREF, callback = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false;
};

struct SettingsWatches {
    std::unique_ptr<GMainContext, decltype(&g_main_context_unref)> context{g_main_context_new(), g_main_context_unref};
    std::vector<std::shared_ptr<SettingWatch>> watches;
    std::array<GPollFD, 16> polls{};
    std::size_t offset = 0;
    int priority = 0, count = 0;

    void prepare(WaitSet& wait);
    int dispatch(lua_State* lua, const WaitSet& wait);
};

void register_gsettings(lua_State* lua);

}
