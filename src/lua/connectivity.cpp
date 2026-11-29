#include "../runtime/invocation.hpp"

namespace hyprworks::lua {
namespace {

constexpr char metatable[] = "hyprworks.connectivity";
using connectivity::Service;

ConnectivityBinding& handle(lua_State* lua, bool allow_closed = false) {
    auto& binding = **static_cast<ConnectivityBinding**>(luaL_checkudata(lua, 1, metatable));
    if (invocation(lua).closing) luaL_error(lua, "invocation is shutting down");
    if (binding.closed && !allow_closed) luaL_error(lua, "connectivity connection is closed");
    return binding;
}
int open(lua_State* lua) {
    auto& state = invocation(lua);
    if (state.closing) return luaL_error(lua, "invocation is shutting down");
    if (!state.connectivity) {
        state.connectivity.emplace();
        const auto started = state.connectivity->connection.start();
        state.connectivity->status_pending = !started;
    }
    return retain_handle(lua, *state.connectivity, metatable);
}
void id_field(lua_State* lua, const char* key, std::uint64_t value) {
    identifier(lua, value); lua_setfield(lua, -2, key);
}
void bool_field(lua_State* lua, const char* key, bool value) {
    lua_pushboolean(lua, value); lua_setfield(lua, -2, key);
}
void number_field(lua_State* lua, const char* key, lua_Integer value) {
    lua_pushinteger(lua, value); lua_setfield(lua, -2, key);
}
void push_object(lua_State* lua, const connectivity::Object& object, int fields) {
    lua_createtable(lua, 0, fields + 2);
    id_field(lua, "id", object.id); string_field(lua, "path", object.path);
}
void push_ids(lua_State* lua, const char* key, const std::vector<std::uint64_t>& values) {
    lua_createtable(lua, static_cast<int>(values.size()), 0);
    lua_Integer index = 1;
    for (const auto id : values) { identifier(lua, id); lua_rawseti(lua, -2, index++); }
    lua_setfield(lua, -2, key);
}
void push_strings(lua_State* lua, const char* key, const std::vector<std::string>& values) {
    lua_createtable(lua, static_cast<int>(values.size()), 0);
    lua_Integer index = 1;
    for (const auto& value : values) { lua_pushlstring(lua, value.data(), value.size()); lua_rawseti(lua, -2, index++); }
    lua_setfield(lua, -2, key);
}
void push_service(lua_State* lua, const connectivity::ServiceStatus& status) {
    static const char* phases[] = {"unavailable", "synchronizing", "ready", "failed"};
    lua_pushstring(lua, phases[static_cast<unsigned>(status.phase)]); lua_setfield(lua, -2, "phase");
    string_field(lua, "owner", status.owner); string_field(lua, "error", status.error);
    bool_field(lua, "agent", status.agent);
}
void push_wifi(lua_State* lua, const connectivity::WifiSettings& wifi) {
    lua_createtable(lua, 0, 13);
    for (const auto& [name, value] : {std::pair{"name", &wifi.name}, {"ssid", &wifi.ssid}, {"security", &wifi.security},
        {"eap", &wifi.eap}, {"identity", &wifi.identity}, {"anonymous_identity", &wifi.anonymous_identity},
        {"domain", &wifi.domain}, {"inner", &wifi.inner}, {"ca_certificate", &wifi.ca_certificate},
        {"client_certificate", &wifi.client_certificate}, {"private_key", &wifi.private_key}})
        string_field(lua, name, *value);
    bool_field(lua, "hidden", wifi.hidden); bool_field(lua, "autoconnect", wifi.autoconnect);
}
void push_network(lua_State* lua, const connectivity::Network& network) {
    lua_createtable(lua, 0, 14); push_service(lua, network.status);
    bool_field(lua, "enabled", network.enabled); bool_field(lua, "wireless", network.wireless);
    bool_field(lua, "wireless_hardware", network.wireless_hardware);
    number_field(lua, "state", network.state); number_field(lua, "connectivity", network.connectivity);
    id_field(lua, "primary", network.primary);
    lua_createtable(lua, static_cast<int>(network.devices.size()), 0);
    lua_Integer index = 1;
    for (const auto& device : network.devices) {
        push_object(lua, device, 10);
        string_field(lua, "interface", device.interface); string_field(lua, "address", device.address);
        number_field(lua, "type", device.type); number_field(lua, "state", device.state); number_field(lua, "reason", device.reason);
        bool_field(lua, "managed", device.managed); id_field(lua, "active", device.active); id_field(lua, "access_point", device.access_point);
        push_ids(lua, "profiles", device.profiles); push_ids(lua, "access_points", device.access_points);
        lua_rawseti(lua, -2, index++);
    }
    lua_setfield(lua, -2, "devices");
    lua_createtable(lua, static_cast<int>(network.access_points.size()), 0); index = 1;
    for (const auto& ap : network.access_points) {
        push_object(lua, ap, 7); string_field(lua, "ssid", ap.ssid); string_field(lua, "address", ap.address);
        number_field(lua, "strength", ap.strength); number_field(lua, "frequency", ap.frequency);
        number_field(lua, "flags", ap.flags); number_field(lua, "wpa_flags", ap.wpa_flags); number_field(lua, "rsn_flags", ap.rsn_flags);
        lua_rawseti(lua, -2, index++);
    }
    lua_setfield(lua, -2, "access_points");
    lua_createtable(lua, static_cast<int>(network.profiles.size()), 0); index = 1;
    for (const auto& profile : network.profiles) {
        push_object(lua, profile, 4); string_field(lua, "name", profile.name);
        string_field(lua, "uuid", profile.uuid); string_field(lua, "type", profile.type);
        if (profile.wifi) { push_wifi(lua, *profile.wifi); lua_setfield(lua, -2, "wifi"); }
        lua_rawseti(lua, -2, index++);
    }
    lua_setfield(lua, -2, "profiles");
    lua_createtable(lua, static_cast<int>(network.active.size()), 0); index = 1;
    for (const auto& active : network.active) {
        push_object(lua, active, 8);
        string_field(lua, "name", active.name); string_field(lua, "uuid", active.uuid); string_field(lua, "type", active.type);
        id_field(lua, "profile", active.profile); push_ids(lua, "devices", active.devices); number_field(lua, "state", active.state);
        bool_field(lua, "default_ipv4", active.default_ipv4); bool_field(lua, "default_ipv6", active.default_ipv6);
        lua_rawseti(lua, -2, index++);
    }
    lua_setfield(lua, -2, "active");
}
void push_bluetooth(lua_State* lua, const connectivity::Bluetooth& bluetooth) {
    lua_createtable(lua, 0, 6); push_service(lua, bluetooth.status);
    lua_createtable(lua, static_cast<int>(bluetooth.adapters.size()), 0);
    lua_Integer index = 1;
    for (const auto& adapter : bluetooth.adapters) {
        push_object(lua, adapter, 7); string_field(lua, "name", adapter.name); string_field(lua, "address", adapter.address);
        bool_field(lua, "powered", adapter.powered); bool_field(lua, "discovering", adapter.discovering);
        bool_field(lua, "discoverable", adapter.discoverable); bool_field(lua, "pairable", adapter.pairable);
        bool_field(lua, "discovery_owned", adapter.discovery_owned); lua_rawseti(lua, -2, index++);
    }
    lua_setfield(lua, -2, "adapters");
    lua_createtable(lua, static_cast<int>(bluetooth.devices.size()), 0); index = 1;
    for (const auto& device : bluetooth.devices) {
        push_object(lua, device, 12); id_field(lua, "adapter", device.adapter);
        string_field(lua, "name", device.name); string_field(lua, "address", device.address); string_field(lua, "icon", device.icon);
        bool_field(lua, "paired", device.paired); bool_field(lua, "connected", device.connected);
        bool_field(lua, "trusted", device.trusted); bool_field(lua, "blocked", device.blocked);
        bool_field(lua, "services_resolved", device.services_resolved); push_strings(lua, "uuids", device.uuids);
        if (device.rssi) number_field(lua, "rssi", *device.rssi);
        if (device.battery) number_field(lua, "battery", *device.battery);
        lua_rawseti(lua, -2, index++);
    }
    lua_setfield(lua, -2, "devices");
}
int snapshot(lua_State* lua) {
    const auto snapshot = handle(lua, true).connection.snapshot();
    return protected_call(lua, [&](lua_State* lua) {
        if (!snapshot) { lua_pushnil(lua); return 1; }
        lua_createtable(lua, 0, 5); id_field(lua, "revision", snapshot->revision);
        push_network(lua, snapshot->network); lua_setfield(lua, -2, "network");
        push_bluetooth(lua, snapshot->bluetooth); lua_setfield(lua, -2, "bluetooth");
        lua_createtable(lua, static_cast<int>(snapshot->requests.size()), 0);
        lua_Integer index = 1;
        static const char* kinds[] = {"secrets", "pin", "passkey", "confirmation", "authorization", "service", "display_pin", "display_passkey"};
        for (const auto& request : snapshot->requests) {
            lua_createtable(lua, 0, 13);
            id_field(lua, "id", request.id); id_field(lua, "object", request.object);
            id_field(lua, "interaction", request.interaction);
            lua_pushstring(lua, request.service == Service::network ? "network" : "bluetooth"); lua_setfield(lua, -2, "service");
            lua_pushstring(lua, kinds[static_cast<unsigned>(request.kind)]); lua_setfield(lua, -2, "kind");
            string_field(lua, "name", request.name); string_field(lua, "setting", request.setting); string_field(lua, "uuid", request.uuid);
            string_field(lua, "value", request.value); push_strings(lua, "fields", request.fields);
            number_field(lua, "flags", request.flags); number_field(lua, "passkey", request.passkey); number_field(lua, "entered", request.entered);
            lua_rawseti(lua, -2, index++);
        }
        lua_setfield(lua, -2, "requests");
        lua_createtable(lua, static_cast<int>(snapshot->interactions.size()), 0); index = 1;
        for (const auto& interaction : snapshot->interactions) {
            lua_createtable(lua, 0, 5);
            id_field(lua, "id", interaction.id); id_field(lua, "object", interaction.object);
            lua_pushstring(lua, interaction.service == Service::network ? "network" : "bluetooth"); lua_setfield(lua, -2, "service");
            string_field(lua, "uuid", interaction.uuid); string_field(lua, "active", interaction.active);
            lua_rawseti(lua, -2, index++);
        }
        lua_setfield(lua, -2, "interactions");
        return 1;
    }, 1);
}
int status(lua_State* lua) {
    const auto& binding = handle(lua, true);
    const auto& status = binding.connection.status();
    static const char* phases[] = {"stopped", "connecting", "ready", "failed"};
    return connection_status(lua, binding.closed ? "closed" : phases[static_cast<unsigned>(status.phase)],
        status.error, bool(binding.connection.snapshot()));
}
template<int ConnectivityBinding::* callback>
int subscribe(lua_State* lua) {
    auto& binding = handle(lua);
    const auto installed = replace_callback(lua, 2, binding.*callback, binding.closed);
    if constexpr (callback == &ConnectivityBinding::on_change) binding.change_pending = installed;
    if constexpr (callback == &ConnectivityBinding::on_status) binding.status_pending = installed;
    return 0;
}
void push_result(lua_State* lua, const connectivity::Result& result) {
    push_action_result(lua, result); string_field(lua, "path", result.path);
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
        for (const auto& result : results) { push_result(lua, result); lua_rawseti(lua, -2, index++); }
        return 1;
    }, 1);
}
int restart(lua_State* lua) {
    auto& binding = handle(lua, true);
    if (!binding.results.empty()) return operation_result(lua, std::unexpected(std::string("connectivity results await delivery")));
    const auto before = binding.connection.status();
    const bool published = bool(binding.connection.snapshot());
    const auto result = binding.connection.start();
    if (result || before != binding.connection.status()) {
        binding.closed = false; ++binding.generation;
        binding.status_pending = true;
    }
    binding.change_pending |= published && !binding.connection.snapshot();
    return operation_result(lua, result);
}
int refresh(lua_State* lua) { handle(lua).connection.refresh(); return 0; }
int agent(lua_State* lua) {
    static const char* services[] = {"network", "bluetooth", nullptr};
    const auto service = static_cast<Service>(check_option(lua, 2, nullptr, services));
    luaL_checktype(lua, 3, LUA_TBOOLEAN);
    return operation_result(lua, handle(lua).connection.agent(service, lua_toboolean(lua, 3)));
}
template<class Submit>
int action(lua_State* lua, Submit submit) {
    auto& binding = handle(lua);
    if (!binding.results.empty()) return request_result(lua, std::unexpected(std::string("connectivity results await delivery")));
    return request_result(lua, submit(binding.connection));
}
template<auto method>
int object_action(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    return action(lua, [&](auto& connection) { return (connection.*method)(id); });
}
template<auto method>
int set_enabled(lua_State* lua) {
    luaL_checktype(lua, 2, LUA_TBOOLEAN);
    const bool enabled = lua_toboolean(lua, 2);
    return action(lua, [&](auto& connection) { return (connection.*method)(enabled); });
}
template<auto method>
int set_property(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    luaL_checktype(lua, 3, LUA_TBOOLEAN);
    const bool enabled = lua_toboolean(lua, 3);
    return action(lua, [&](auto& connection) { return (connection.*method)(id, enabled); });
}
int activate(lua_State* lua) {
    const auto device = check_uint64(lua, 2, 1), profile = check_uint64(lua, 3, 1);
    const auto ap = lua_isnoneornil(lua, 4) ? 0 : check_uint64(lua, 4, 1);
    return action(lua, [&](auto& connection) { return connection.activate(device, profile, ap); });
}
void read_wifi(lua_State* lua, int index, connectivity::WifiSettings& wifi) {
    for (const auto& [key, value] : {std::pair{"name", &wifi.name}, {"ssid", &wifi.ssid}, {"security", &wifi.security},
        {"password", &wifi.password}, {"eap", &wifi.eap}, {"identity", &wifi.identity}, {"anonymous_identity", &wifi.anonymous_identity},
        {"domain", &wifi.domain}, {"inner", &wifi.inner}, {"ca_certificate", &wifi.ca_certificate},
        {"client_certificate", &wifi.client_certificate}, {"private_key", &wifi.private_key}}) {
        field(lua, index, key);
        if (!lua_isnil(lua, -1)) {
            std::size_t size;
            const auto* text = check_string(lua, -1, &size);
            if (size > 4096) luaL_error(lua, "Wi-Fi field exceeds 4096 bytes");
            value->assign(text, size);
        }
        lua_pop(lua, 1);
    }
    for (const auto& [key, value] : {std::pair{"hidden", &wifi.hidden}, {"autoconnect", &wifi.autoconnect}}) {
        field(lua, index, key);
        if (!lua_isnil(lua, -1)) { luaL_checktype(lua, -1, LUA_TBOOLEAN); *value = lua_toboolean(lua, -1); }
        lua_pop(lua, 1);
    }
}
template<bool update>
int write_wifi(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    luaL_checktype(lua, 3, LUA_TTABLE);
    const auto ap = update || lua_isnoneornil(lua, 4) ? 0 : check_uint64(lua, 4, 1);
    connectivity::WifiSettings wifi;
    lua_pushvalue(lua, 3);
    if (protected_call(lua, [&](lua_State* lua) { read_wifi(lua, 2, wifi); return 0; }, 0, 0, 1) < 0) return -1;
    return action(lua, [&](auto& connection) {
        if constexpr (update) return connection.update_wifi(id, wifi);
        else return connection.connect_wifi(id, wifi, ap);
    });
}
int discover(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    const auto duration = lua_isnoneornil(lua, 3) ? 30 : check_integer(lua, 3);
    return action(lua, [&](auto& connection) { return connection.discover(id, std::chrono::seconds(duration)); });
}
int stop_discovery(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    return operation_result(lua, handle(lua).connection.stop_discovery(id));
}
int cancel(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    return operation_result(lua, handle(lua).connection.cancel(id));
}
int respond(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    luaL_checktype(lua, 3, LUA_TTABLE);
    connectivity::Answer answer;
    lua_pushvalue(lua, 3);
    if (protected_call(lua, [&](lua_State* lua) {
        field(lua, 2, "accept"); luaL_checktype(lua, -1, LUA_TBOOLEAN); answer.accept = lua_toboolean(lua, -1); lua_pop(lua, 1);
        if (!answer.accept) return 0;
        field(lua, 2, "value");
        if (!lua_isnil(lua, -1)) {
            std::size_t size; const auto* text = check_string(lua, -1, &size);
            if (size > 4096) luaL_error(lua, "credential exceeds 4096 bytes");
            answer.value.assign(text, size);
        }
        lua_pop(lua, 1);
        field(lua, 2, "secrets");
        if (!lua_isnil(lua, -1)) {
            luaL_checktype(lua, -1, LUA_TTABLE);
            lua_pushnil(lua);
            while (lua_next(lua, -2)) {
                if (answer.secrets.size() == 16) luaL_error(lua, "credential field limit reached");
                std::size_t key_size, value_size;
                const auto* key = check_string(lua, -2, &key_size);
                const auto* value = check_string(lua, -1, &value_size);
                if (key_size > 255 || value_size > 4096) luaL_error(lua, "credential field exceeds limit");
                answer.secrets.emplace_back(std::string(key, key_size), std::string(value, value_size));
                lua_pop(lua, 1);
            }
        }
        return 0;
    }, 0, 0, 1) < 0) return -1;
    return operation_result(lua, handle(lua).connection.respond(id, answer));
}

}

int dispatch_connectivity(lua_State* lua, ConnectivityBinding& binding) {
    const auto generation = binding.generation;
    if (deliver_observer(lua, binding) < 0) return -1;
    for (std::size_t count = 0; count < 16 && binding.on_result >= 0 && !binding.results.empty() && !binding.closed &&
        binding.generation == generation && !invocation(lua).requests.load(); ++count) {
        const auto result = binding.results.front();
        bool admitted = false;
        if (dispatch_callback(lua, binding, binding.on_result, generation, [&](lua_State* lua) {
            push_result(lua, result); return 1;
        }, [&] {
            binding.results.erase(binding.results.begin()); admitted = true; return true;
        }) < 0) return -1;
        if (!admitted) break;
    }
    return 0;
}

void register_connectivity(lua_State* lua) {
    using Connection = connectivity::Connection;
    luaL_newmetatable(lua, metatable);
    const luaL_Reg methods[] = {
        {"snapshot", guarded<snapshot>}, {"status", guarded<status>},
        {"on_change", guarded<subscribe<&ConnectivityBinding::on_change>>},
        {"on_status", guarded<subscribe<&ConnectivityBinding::on_status>>},
        {"on_result", guarded<subscribe<&ConnectivityBinding::on_result>>},
        {"refresh", guarded<refresh>}, {"restart", guarded<restart>}, {"close", guarded<close>},
        {"agent", guarded<agent>}, {"respond", guarded<respond>}, {"cancel", guarded<cancel>},
        {"set_networking", guarded<set_enabled<&Connection::set_networking>>},
        {"set_wireless", guarded<set_enabled<&Connection::set_wireless>>},
        {"scan", guarded<object_action<&Connection::scan>>}, {"activate", guarded<activate>},
        {"connect_wifi", guarded<write_wifi<false>>}, {"update_wifi", guarded<write_wifi<true>>},
        {"deactivate", guarded<object_action<&Connection::deactivate>>},
        {"forget_network", guarded<object_action<&Connection::forget_network>>},
        {"set_bluetooth_powered", guarded<set_property<&Connection::set_bluetooth_powered>>},
        {"set_trusted", guarded<set_property<&Connection::set_trusted>>},
        {"discover", guarded<discover>}, {"stop_discovery", guarded<stop_discovery>},
        {"pair", guarded<object_action<&Connection::pair>>},
        {"connect_bluetooth", guarded<object_action<&Connection::connect_bluetooth>>},
        {"disconnect_bluetooth", guarded<object_action<&Connection::disconnect_bluetooth>>},
        {"forget_bluetooth", guarded<object_action<&Connection::forget_bluetooth>>}, {nullptr, nullptr}
    };
    luaL_setfuncs(lua, methods, 0);
    lua_pushvalue(lua, -1); lua_setfield(lua, -2, "__index");
    lua_pushcfunction(lua, guarded<close>); lua_setfield(lua, -2, "__close");
    lua_pushliteral(lua, "hyprworks connectivity connection"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
    lua_pushcfunction(lua, guarded<open>); lua_setfield(lua, -2, "connectivity");
}

}
