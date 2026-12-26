#pragma once

#include <hyprworks/keyring.hpp>
#include <lua.hpp>
#include <vector>
#include <stdexcept>

namespace hyprworks::lua {

struct KeyringBinding {
    keyring::Connection connection;
    keyring::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || (on_result >= 0 && bool(result)); }
    void retain(keyring::Update update) {
        status_pending |= update.status_changed;
        if (update.result) result = std::make_shared<const keyring::Result>(std::move(*update.result));
    }
    std::shared_ptr<const keyring::Result> result;
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_result = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, status_pending = false;
};

}
