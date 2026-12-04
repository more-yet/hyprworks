#include "../runtime/invocation.hpp"

#include <array>

namespace hyprworks::lua {
namespace {

constexpr char metatable[] = "hyprworks.keyring";

KeyringBinding& handle(lua_State* lua, bool allow_closed = false) {
    auto& binding = **static_cast<KeyringBinding**>(luaL_checkudata(lua, 1, metatable));
    if (invocation(lua).closing) luaL_error(lua, "invocation is shutting down");
    if (binding.closed && !allow_closed) luaL_error(lua, "keyring is closed");
    return binding;
}

int open(lua_State* lua) {
    auto& state = invocation(lua);
    if (state.closing) return luaL_error(lua, "invocation is shutting down");
    if (!state.keyring) {
        auto& binding = state.keyring.emplace();
        const auto started = binding.connection.start();
        binding.status_pending = !started;
    }
    return retain_handle(lua, *state.keyring, metatable);
}

int status(lua_State* lua) {
    const auto& binding = handle(lua, true);
    const auto& status = binding.connection.status();
    static const char* phases[] = {"stopped", "connecting", "ready", "failed"};
    return connection_status(lua, binding.closed ? "closed" : phases[static_cast<unsigned>(status.phase)], status.error);
}

int on_status(lua_State* lua) {
    auto& binding = handle(lua);
    binding.status_pending = replace_callback(lua, 2, binding.on_status, binding.closed);
    return 0;
}

int on_result(lua_State* lua) {
    auto& binding = handle(lua);
    replace_callback(lua, 2, binding.on_result, binding.closed);
    return 0;
}

void push_result(lua_State* lua, const keyring::Result& result, bool include_secret) {
    push_action_result(lua, result);
    if (result.found) { lua_pushboolean(lua, *result.found); lua_setfield(lua, -2, "found"); }
    if (result.locked) { lua_pushboolean(lua, *result.locked); lua_setfield(lua, -2, "locked"); }
    if (include_secret && result.secret) {
        const auto bytes = result.secret->bytes();
        lua_pushlstring(lua, bytes.empty() ? "" : reinterpret_cast<const char*>(bytes.data()), bytes.size());
        lua_setfield(lua, -2, "secret");
        string_field(lua, "content_type", result.secret->content_type());
    }
}

int close(lua_State* lua) {
    auto& binding = handle(lua, true);
    auto stopped = binding.connection.stop();
    auto pending = std::exchange(binding.result, {});
    binding.closed = true;
    ++binding.generation;
    binding.status_pending = false;
    unref(lua, binding.on_status);
    unref(lua, binding.on_result);
    return protected_call(lua, [&](lua_State* lua) {
        if (pending) push_result(lua, *pending, false);
        else if (stopped) push_result(lua, *stopped, false);
        else lua_pushnil(lua);
        return 1;
    }, 1);
}

int restart(lua_State* lua) {
    auto& binding = handle(lua, true);
    if (binding.result) return operation_result(lua, std::unexpected(std::string("a keyring result awaits delivery")));
    const auto before = binding.connection.status();
    const auto result = binding.connection.start();
    if (result || before != binding.connection.status()) {
        binding.closed = false;
        ++binding.generation;
        binding.status_pending = true;
    }
    return operation_result(lua, result);
}

std::size_t read_attributes(lua_State* lua, int index, std::array<keyring::Attribute, 32>& attributes) {
    luaL_checktype(lua, index, LUA_TTABLE);
    index = lua_absindex(lua, index);
    luaL_checkstack(lua, 68, "keyring attributes");
    std::size_t count = 0;
    lua_pushnil(lua);
    while (lua_next(lua, index)) {
        if (count == attributes.size()) luaL_argerror(lua, index, "expected at most 32 keyring attributes");
        attributes[count++] = {check_view(lua, -2), check_view(lua, -1)};
        lua_pushvalue(lua, -2);
    }
    return count;
}

keyring::Options read_options(lua_State* lua, int index) {
    keyring::Options options;
    if (lua_isnoneornil(lua, index)) return options;
    luaL_checktype(lua, index, LUA_TTABLE);
    options.timeout = std::chrono::milliseconds(integer_field(lua, index, "timeout_ms", 30000, 1, 120000));
    return options;
}

int lookup(lua_State* lua) {
    lua_settop(lua, 3);
    std::array<keyring::Attribute, 32> attributes;
    const auto count = read_attributes(lua, 2, attributes);
    const auto options = read_options(lua, 3);
    const bool unlock = !lua_isnoneornil(lua, 3) && boolean_field(lua, 3, "unlock", false);
    auto& binding = handle(lua);
    if (binding.result) return request_result(lua, std::unexpected(std::string("a keyring result awaits delivery")));
    return request_result(lua, binding.connection.lookup(std::span(attributes).first(count), unlock, options));
}

int store(lua_State* lua) {
    lua_settop(lua, 5);
    std::array<keyring::Attribute, 32> attributes;
    const auto count = read_attributes(lua, 2, attributes);
    const auto secret = check_view(lua, 3);
    const auto label = check_view(lua, 4);
    const auto options = read_options(lua, 5);
    std::string_view content_type = "application/octet-stream", collection = "default";
    if (!lua_isnoneornil(lua, 5)) {
        field(lua, 5, "content_type");
        if (!lua_isnil(lua, -1)) content_type = check_view(lua, -1);
        field(lua, 5, "collection");
        if (!lua_isnil(lua, -1)) collection = check_view(lua, -1);
    }
    auto& binding = handle(lua);
    if (binding.result) return request_result(lua, std::unexpected(std::string("a keyring result awaits delivery")));
    return request_result(lua, binding.connection.store(std::span(attributes).first(count),
        std::as_bytes(std::span(secret.data(), secret.size())), label, content_type, collection, options));
}

int remove(lua_State* lua) {
    lua_settop(lua, 3);
    std::array<keyring::Attribute, 32> attributes;
    const auto count = read_attributes(lua, 2, attributes);
    const auto options = read_options(lua, 3);
    auto& binding = handle(lua);
    if (binding.result) return request_result(lua, std::unexpected(std::string("a keyring result awaits delivery")));
    return request_result(lua, binding.connection.remove(std::span(attributes).first(count), options));
}

int cancel(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    return operation_result(lua, handle(lua).connection.cancel(id));
}

}

int dispatch_keyring(lua_State* lua, KeyringBinding& binding) {
    const auto generation = binding.generation;
    if (std::exchange(binding.status_pending, false) &&
        dispatch_callback(lua, binding, binding.on_status, generation, [](lua_State*) { return 0; }) < 0) return -1;
    const auto result = binding.result;
    if (!result) return 0;
    return dispatch_callback(lua, binding, binding.on_result, generation, [&](lua_State* lua) {
        push_result(lua, *result, true);
        return 1;
    }, [&] {
        if (binding.result != result) return false;
        binding.result.reset();
        return true;
    }) < 0 ? -1 : 0;
}

void register_keyring(lua_State* lua) {
    luaL_newmetatable(lua, metatable);
    const luaL_Reg methods[] = {
        {"status", guarded<status>}, {"on_status", guarded<on_status>}, {"on_result", guarded<on_result>},
        {"lookup", guarded<lookup>}, {"store", guarded<store>}, {"remove", guarded<remove>},
        {"cancel", guarded<cancel>}, {"close", guarded<close>}, {"restart", guarded<restart>}, {nullptr, nullptr},
    };
    luaL_setfuncs(lua, methods, 0);
    lua_pushvalue(lua, -1); lua_setfield(lua, -2, "__index");
    lua_pushcfunction(lua, guarded<close>); lua_setfield(lua, -2, "__close");
    lua_pushliteral(lua, "hyprworks keyring"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
    lua_pushcfunction(lua, guarded<open>); lua_setfield(lua, -2, "keyring");
}

}
