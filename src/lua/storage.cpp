#include "../runtime/invocation.hpp"

namespace hyprworks::lua {
namespace {
constexpr char metatable[] = "hyprworks.storage";

StorageBinding& handle(lua_State* lua, bool allow_closed = false) {
    auto& binding = **static_cast<StorageBinding**>(luaL_checkudata(lua, 1, metatable));
    if (invocation(lua).closing) luaL_error(lua, "invocation is shutting down");
    if (binding.closed && !allow_closed) luaL_error(lua, "storage connection is closed");
    return binding;
}
int open(lua_State* lua) {
    auto& state = invocation(lua);
    if (state.closing) return luaL_error(lua, "invocation is shutting down");
    if (!state.storage) {
        state.storage.emplace();
        const auto started = state.storage->connection.start();
        state.storage->status_pending = !started;
    }
    return retain_handle(lua, *state.storage, metatable);
}
void id_field(lua_State* lua, const char* name, std::uint64_t value) {
    identifier(lua, value); lua_setfield(lua, -2, name);
}
void bool_field(lua_State* lua, const char* name, bool value) {
    lua_pushboolean(lua, value); lua_setfield(lua, -2, name);
}
int snapshot(lua_State* lua) {
    const auto snapshot = handle(lua, true).connection.snapshot();
    return protected_call(lua, [&](lua_State* lua) {
        if (!snapshot) { lua_pushnil(lua); return 1; }
        static const char* phases[]{"unavailable", "synchronizing", "ready", "failed"};
        lua_createtable(lua, 0, 7);
        id_field(lua, "revision", snapshot->revision);
        string_field(lua, "phase", phases[static_cast<unsigned>(snapshot->phase)]);
        string_field(lua, "owner", snapshot->owner); string_field(lua, "error", snapshot->error);
        lua_createtable(lua, static_cast<int>(snapshot->drives.size()), 0);
        lua_Integer index = 1;
        for (const auto& drive : snapshot->drives) {
            lua_createtable(lua, 0, 10);
            id_field(lua, "id", drive.id); string_field(lua, "path", drive.path);
            string_field(lua, "vendor", drive.vendor); string_field(lua, "model", drive.model);
            string_field(lua, "serial", drive.serial); string_field(lua, "connection_bus", drive.connection_bus);
            bool_field(lua, "removable", drive.removable); bool_field(lua, "media_available", drive.media_available);
            bool_field(lua, "ejectable", drive.ejectable); bool_field(lua, "can_power_off", drive.can_power_off);
            lua_rawseti(lua, -2, index++);
        }
        lua_setfield(lua, -2, "drives");
        lua_createtable(lua, static_cast<int>(snapshot->blocks.size()), 0);
        index = 1;
        for (const auto& block : snapshot->blocks) {
            lua_createtable(lua, 0, 20);
            id_field(lua, "id", block.id); id_field(lua, "size", block.size);
            string_field(lua, "path", block.path); string_field(lua, "device", block.device);
            string_field(lua, "label", block.label); string_field(lua, "uuid", block.uuid);
            string_field(lua, "type", block.type); string_field(lua, "usage", block.usage);
            string_field(lua, "hint_name", block.hint_name); string_field(lua, "hint_icon", block.hint_icon);
            if (block.drive) string_field(lua, "drive", *block.drive);
            if (block.crypto_backing) string_field(lua, "crypto_backing", *block.crypto_backing);
            if (block.cleartext) string_field(lua, "cleartext", *block.cleartext);
            bool_field(lua, "encrypted", block.encrypted); bool_field(lua, "read_only", block.read_only);
            bool_field(lua, "hint_ignore", block.hint_ignore); bool_field(lua, "hint_system", block.hint_system);
            bool_field(lua, "hint_auto", block.hint_auto);
            if (block.filesystem) {
                lua_createtable(lua, 0, 1);
                push_strings(lua, block.filesystem->mount_points); lua_setfield(lua, -2, "mount_points");
                lua_setfield(lua, -2, "filesystem");
            }
            lua_rawseti(lua, -2, index++);
        }
        lua_setfield(lua, -2, "blocks");
        lua_createtable(lua, static_cast<int>(snapshot->jobs.size()), 0);
        index = 1;
        for (const auto& job : snapshot->jobs) {
            lua_createtable(lua, 0, 7);
            id_field(lua, "id", job.id); string_field(lua, "path", job.path);
            string_field(lua, "operation", job.operation);
            lua_pushinteger(lua, job.started_by_uid); lua_setfield(lua, -2, "started_by_uid");
            bool_field(lua, "cancelable", job.cancelable);
            if (job.progress) { lua_pushnumber(lua, *job.progress); lua_setfield(lua, -2, "progress"); }
            push_strings(lua, job.objects); lua_setfield(lua, -2, "objects");
            lua_rawseti(lua, -2, index++);
        }
        lua_setfield(lua, -2, "jobs");
        return 1;
    }, 1);
}
int status(lua_State* lua) {
    const auto& binding = handle(lua, true);
    const auto& status = binding.connection.status();
    static const char* phases[]{"stopped", "connecting", "ready", "failed"};
    return connection_status(lua, binding.closed ? "closed" : phases[static_cast<unsigned>(status.phase)],
        status.error, bool(binding.connection.snapshot()));
}
template<int StorageBinding::* callback> int subscribe(lua_State* lua) {
    auto& binding = handle(lua);
    const auto installed = replace_callback(lua, 2, binding.*callback, binding.closed);
    if constexpr (callback == &StorageBinding::on_change) binding.change_pending = installed;
    if constexpr (callback == &StorageBinding::on_status) binding.status_pending = installed;
    return 0;
}
int close(lua_State* lua) {
    auto& binding = handle(lua, true);
    auto results = binding.connection.stop();
    for (auto& result : binding.results) results.push_back(std::move(result));
    binding.results.clear(); binding.closed = true; ++binding.generation;
    binding.change_pending = binding.status_pending = false;
    unref(lua, binding.on_change); unref(lua, binding.on_status); unref(lua, binding.on_result);
    return protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, static_cast<int>(results.size()), 0);
        lua_Integer index = 1;
        for (const auto& result : results) { push_storage_result(lua, result); lua_rawseti(lua, -2, index++); }
        return 1;
    }, 1);
}
int restart(lua_State* lua) {
    auto& binding = handle(lua, true);
    if (!binding.results.empty()) return operation_result(lua, std::unexpected(std::string("storage results await delivery")));
    const auto before = binding.connection.status();
    const bool published = bool(binding.connection.snapshot());
    const auto result = binding.connection.start();
    if (result || before != binding.connection.status()) {
        binding.closed = false; ++binding.generation; binding.status_pending = true;
    }
    binding.change_pending |= published && !binding.connection.snapshot();
    return operation_result(lua, result);
}
int refresh(lua_State* lua) { handle(lua).connection.refresh(); return 0; }
template<auto method> int action(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    if (!lua_isnoneornil(lua, 3)) luaL_checktype(lua, 3, LUA_TBOOLEAN);
    const bool interactive = lua_toboolean(lua, 3);
    auto& binding = handle(lua);
    if (!binding.results.empty()) return request_result(lua, std::unexpected(std::string("storage results await delivery")));
    return request_result(lua, (binding.connection.*method)(id, interactive));
}
int mount(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    auto& binding = handle(lua);
    storage::MountOptions options;
    if (!lua_isnoneornil(lua, 3)) {
        luaL_checktype(lua, 3, LUA_TTABLE);
        lua_pushvalue(lua, 3);
        if (protected_call(lua, [&](lua_State* lua) {
            text_field(lua, 2, "filesystem", options.filesystem, 4096);
            text_field(lua, 2, "options", options.options, 4096);
            options.interactive = boolean_field(lua, 2, "interactive", false);
            return 0;
        }, 0, 0, 1) < 0) return -1;
    }
    if (!binding.results.empty()) return request_result(lua, std::unexpected(std::string("storage results await delivery")));
    return request_result(lua, binding.connection.mount(id, options));
}
int unlock(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    const auto passphrase = check_view(lua, 3);
    if (!lua_isnoneornil(lua, 4)) luaL_checktype(lua, 4, LUA_TBOOLEAN);
    const bool interactive = lua_toboolean(lua, 4);
    auto& binding = handle(lua);
    if (!binding.results.empty()) return request_result(lua, std::unexpected(std::string("storage results await delivery")));
    return request_result(lua, binding.connection.unlock(id, passphrase, interactive));
}
int cancel(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    return operation_result(lua, handle(lua).connection.cancel(id));
}
}
void push_storage_result(lua_State* lua, const storage::Result& result) {
    push_action_result(lua, result);
    if (result.value) string_field(lua, "value", *result.value);
}
void register_storage(lua_State* lua) {
    using Connection = storage::Connection;
    luaL_newmetatable(lua, metatable);
    const luaL_Reg methods[]{
        {"snapshot", guarded<snapshot>}, {"status", guarded<status>},
        {"on_change", guarded<subscribe<&StorageBinding::on_change>>},
        {"on_status", guarded<subscribe<&StorageBinding::on_status>>},
        {"on_result", guarded<subscribe<&StorageBinding::on_result>>},
        {"refresh", guarded<refresh>}, {"restart", guarded<restart>}, {"close", guarded<close>},
        {"mount", guarded<mount>}, {"unlock", guarded<unlock>}, {"cancel", guarded<cancel>},
        {"unmount", guarded<action<&Connection::unmount>>}, {"lock", guarded<action<&Connection::lock>>},
        {"eject", guarded<action<&Connection::eject>>}, {"power_off", guarded<action<&Connection::power_off>>},
        {"cancel_job", guarded<action<&Connection::cancel_job>>}, {nullptr, nullptr}
    };
    luaL_setfuncs(lua, methods, 0);
    lua_pushvalue(lua, -1); lua_setfield(lua, -2, "__index");
    lua_pushcfunction(lua, guarded<close>); lua_setfield(lua, -2, "__close");
    lua_pushliteral(lua, "hyprworks storage connection"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
    lua_pushcfunction(lua, guarded<open>); lua_setfield(lua, -2, "storage");
}
}
