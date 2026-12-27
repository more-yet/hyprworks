#pragma once

#include "action_observer.hpp"

namespace hyprworks::lua {

struct MimeBinding {
    desktop::MimeJob job;
    int handle = LUA_NOREF, callback = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false;
    MimeBinding(std::span<const std::string_view> paths, int wake) : job(paths, wake) {}
};

void close_mime(lua_State* lua, MimeBinding& binding);

}
