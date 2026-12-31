#include "dbus.hpp"
#include "callback.hpp"
#include "dbus_value.hpp"
#include "../native/dbus_body.hpp"
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace hyprworks::lua {
namespace {

constexpr char metatable[] = "hyprworks.dbus";
constexpr char fd_metatable[] = "hyprworks.dbus.fd";
constexpr std::size_t sealed_limit = 8 * 1024 * 1024;
char sealed_reads;
constexpr int sealed_result = 1, sealed_source = 2;

}

dbus::FileDescriptor& read_descriptor(lua_State* lua, int index) {
    auto* fd = static_cast<dbus::FileDescriptor*>(luaL_testudata(lua, index, fd_metatable));
    if (!fd) throw std::runtime_error("owned D-Bus file descriptor expected");
    return *fd;
}

void push_descriptor(lua_State* lua, const dbus::FileDescriptor& fd) {
    auto* storage = lua_newuserdatauv(lua, sizeof(dbus::FileDescriptor), 0);
    new (storage) dbus::FileDescriptor(fd);
    luaL_setmetatable(lua, fd_metatable);
}

namespace {

int fd_close(lua_State* lua) { read_descriptor(lua, 1) = {}; return 0; }
int fd_gc(lua_State* lua) {
    auto& fd = read_descriptor(lua, 1);
    lua_pushnil(lua); lua_setmetatable(lua, 1);
    std::destroy_at(&fd); return 0;
}
int fd_number(lua_State* lua) { lua_pushinteger(lua, read_descriptor(lua, 1).get()); return 1; }

int read_sealed(lua_State* lua, int fd, std::size_t size) {
    std::string bytes;
    bytes.resize_and_overwrite(size, [&](char* data, std::size_t) noexcept {
        std::size_t offset = 0;
        while (offset < size) {
            const auto count = pread(fd, data + offset, size - offset, static_cast<off_t>(offset));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) break;
            offset += static_cast<std::size_t>(count);
        }
        return offset;
    });
    if (bytes.size() != size) throw std::runtime_error("cannot read sealed bytes");
    return protected_call(lua, [&](lua_State* lua) { push_bytes(lua, std::move(bytes)); return 1; }, 1);
}

void share_sealed_reads(lua_State* lua, int input, int descriptor) {
    const auto* identity = lua_topointer(lua, input);
    lua_rawgetp(lua, LUA_REGISTRYINDEX, &sealed_reads);
    const int cache = lua_gettop(lua);
    lua_pushvalue(lua, descriptor);
    if (lua_rawgetp(lua, cache, identity) != LUA_TTABLE) {
        lua_pop(lua, 1);
        lua_createtable(lua, 2, 0);
        lua_pushvalue(lua, input);
        lua_rawseti(lua, -2, sealed_source);
        lua_pushvalue(lua, -1);
        lua_rawsetp(lua, cache, identity);
    }
    lua_rawset(lua, cache);
    lua_pop(lua, 1);
}

int fd_read(lua_State* lua) {
    const int fd = read_descriptor(lua, 1).get();
    const auto limit = check_integer(lua, 2);
    if (limit < 0 || static_cast<std::uint64_t>(limit) > sealed_limit) throw std::runtime_error("descriptor read limit exceeds 8 MiB");
    struct stat status{};
    constexpr int seals = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK;
    const int actual = fcntl(fd, F_GET_SEALS);
    if (fstat(fd, &status) < 0 || !S_ISREG(status.st_mode) || status.st_size < 0 ||
        status.st_size > limit || actual < 0 || (actual & seals) != seals)
        throw std::runtime_error("expected bounded sealed bytes");
    const auto size = static_cast<std::size_t>(status.st_size);
    if (size <= LUAL_BUFFERSIZE) return read_sealed(lua, fd, size);

    lua_rawgetp(lua, LUA_REGISTRYINDEX, &sealed_reads);
    const int cache = lua_gettop(lua);
    lua_pushvalue(lua, 1);
    const bool has_entry = lua_rawget(lua, cache) == LUA_TTABLE;
    const int entry = lua_gettop(lua);
    if (has_entry) {
        if (lua_rawgeti(lua, entry, sealed_result) == LUA_TSTRING) return 1;
        lua_pop(lua, 1);
    }
    if (read_sealed(lua, fd, size) < 0) return -1;
    if (!has_entry) {
        lua_createtable(lua, 1, 0);
        lua_replace(lua, entry);
        lua_pushvalue(lua, 1);
        lua_pushvalue(lua, entry);
        lua_rawset(lua, cache);
    }
    lua_pushvalue(lua, -1);
    lua_rawseti(lua, entry, sealed_result);
    return 1;
}

int sealed_bytes(lua_State* lua) {
    const auto bytes = check_view(lua, 1);
    if (bytes.size() > sealed_limit) throw std::runtime_error("sealed bytes exceed 8 MiB");
    const int raw = memfd_create("hyprworks-bytes", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (raw < 0) throw std::runtime_error("cannot create sealed bytes");
    const auto fd = dbus::FileDescriptor::duplicate(raw);
    close(raw);
    if (!fd) throw std::runtime_error(fd.error());
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto count = pwrite(fd->get(), bytes.data() + offset, bytes.size() - offset, static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw std::runtime_error("cannot write sealed bytes");
        offset += static_cast<std::size_t>(count);
    }
    if (fcntl(fd->get(), F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0)
        throw std::runtime_error("cannot seal bytes");
    lua_pushvalue(lua, 1);
    return protected_call(lua, [&](lua_State* lua) {
        push_descriptor(lua, *fd);
        if (bytes.size() > LUAL_BUFFERSIZE) share_sealed_reads(lua, 2, 3);
        return 1;
    }, 1, 0, 1);
}
int fd_duplicate(lua_State* lua) {
    const auto number = luaL_checkinteger(lua, 1);
    if (number < 0 || number > INT_MAX) return luaL_error(lua, "invalid file descriptor");
    const auto result = dbus::FileDescriptor::duplicate(static_cast<int>(number));
    if (!result) return operation_error(lua, result.error());
    return protected_call(lua, [&](lua_State* lua) { push_descriptor(lua, *result); return 1; }, 1);
}

BusBinding& bus_handle(lua_State* lua, bool closed = false) {
    auto* handle = static_cast<std::shared_ptr<BusBinding>*>(luaL_testudata(lua, 1, metatable));
    if (!handle) throw std::runtime_error("D-Bus handle expected");
    if (invocation(lua).closing) throw std::runtime_error("invocation is shutting down");
    auto& bus = **handle;
    if (bus.closed && !closed) throw std::runtime_error("D-Bus connection is closed");
    return bus;
}

std::string text(lua_State* lua, int index, std::size_t limit = 16384) {
    if (lua_type(lua, index) != LUA_TSTRING) throw std::runtime_error("expected D-Bus string");
    std::size_t size;
    const char* data = lua_tolstring(lua, index, &size);
    if (size > limit) throw std::length_error("D-Bus string exceeds limit");
    return {data, size};
}

void read_value(lua_State* lua, int index, dbus::Value& value, dbus::BodyBudget& budget, unsigned depth) {
    budget.node(depth);
    if (!lua_checkstack(lua, 8)) throw std::runtime_error("cannot grow Lua stack");
    index = lua_absindex(lua, index);
    const char type = value.signature[0];
    if (type == 's' || type == 'o' || type == 'g' || value.signature == "ay") {
        if (lua_type(lua, index) != LUA_TSTRING) throw std::runtime_error("expected D-Bus string");
        std::size_t size;
        const char* data = lua_tolstring(lua, index, &size);
        budget.payload(size);
        value.data = std::string(data, size);
    } else if (type == 'h') {
        budget.descriptor();
        value.data = read_descriptor(lua, index);
    } else if (type == 'b') {
        if (lua_type(lua, index) != LUA_TBOOLEAN) throw std::runtime_error("expected D-Bus boolean");
        value.data = lua_toboolean(lua, index) != 0;
    } else if (type == 'd') {
        if (lua_type(lua, index) != LUA_TNUMBER) throw std::runtime_error("expected D-Bus number");
        value.data = static_cast<double>(lua_tonumber(lua, index));
    } else if (std::string_view("ynqiuxt").contains(type)) {
        if (type == 't' && lua_type(lua, index) == LUA_TSTRING) {
            value.data = check_uint64(lua, index);
        } else {
            if (!lua_isinteger(lua, index)) throw std::runtime_error("expected D-Bus integer");
            const auto number = lua_tointeger(lua, index);
            if (type == 'n' || type == 'i' || type == 'x') value.data = static_cast<std::int64_t>(number);
            else {
                if (number < 0) throw std::runtime_error("negative unsigned D-Bus integer");
                value.data = static_cast<std::uint64_t>(number);
            }
        }
    } else {
        if (lua_type(lua, index) != LUA_TTABLE) throw std::runtime_error("expected D-Bus container table");
        value.data = dbus::Body{};
        auto& body = std::get<dbus::Body>(value.data);
        if (type == 'v') {
            field(lua, index, "signature");
            body.push_back({text(lua, -1, 255), false});
            lua_pop(lua, 1);
            std::string_view rest = body[0].signature;
            dbus::take_type(rest);
            if (!rest.empty()) throw std::runtime_error("variant needs one complete type");
            field(lua, index, "value");
            read_value(lua, -1, body[0], budget, depth + 1);
            lua_pop(lua, 1);
        } else if (value.signature.starts_with("a{")) {
            const auto dict = std::string_view(value.signature);
            lua_pushnil(lua);
            while (lua_next(lua, index)) {
                budget.node(depth + 1);
                body.push_back({value.signature.substr(1), dbus::Body{{std::string(dict.substr(2, 1)), false},
                    {std::string(dict.substr(3, dict.size() - 4)), false}}});
                auto& pair = std::get<dbus::Body>(body.back().data);
                read_value(lua, -2, pair[0], budget, depth + 2);
                read_value(lua, -1, pair[1], budget, depth + 2);
                lua_pop(lua, 1);
            }
        } else {
            const bool array = type == 'a';
            auto types = std::string_view(value.signature).substr(1, array ? std::string_view::npos : value.signature.size() - 2);
            const auto size = lua_rawlen(lua, index);
            if (size > dbus::BodyBudget::max_nodes - budget.nodes)
                throw std::runtime_error("invalid D-Bus container length");
            if (array && types.size() == 1 && types != "v" && types != "h") body.reserve(size);
            for (std::size_t i = 0; i < size; ++i) {
                body.push_back({std::string(array ? types : dbus::take_type(types)), false});
                lua_rawgeti(lua, index, static_cast<lua_Integer>(i + 1));
                read_value(lua, -1, body.back(), budget, depth + 1);
                lua_pop(lua, 1);
            }
            if (!array && !types.empty()) throw std::runtime_error("invalid D-Bus struct length");
        }
    }
}

void read_body(lua_State* lua, int index, std::string_view signature, dbus::Body& body) {
    if (lua_type(lua, index) != LUA_TTABLE) throw std::runtime_error("expected D-Bus arguments");
    dbus::BodyBudget budget;
    index = lua_absindex(lua, index);
    const auto count = lua_rawlen(lua, index);
    if (count > signature.size()) throw std::runtime_error("D-Bus arguments must match signature arity");
    body.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        body.push_back({std::string(dbus::take_type(signature)), false});
        lua_rawgeti(lua, index, static_cast<lua_Integer>(i + 1));
        read_value(lua, -1, body.back(), budget, 0);
        lua_pop(lua, 1);
    }
    if (!signature.empty()) throw std::runtime_error("D-Bus arguments must match signature arity");
}

}

void push_bus_value(lua_State* lua, const dbus::Value& value) {
    if (!lua_checkstack(lua, 8)) throw std::runtime_error("cannot grow Lua stack");
    if (const auto* data = std::get_if<bool>(&value.data)) lua_pushboolean(lua, *data);
    else if (const auto* data = std::get_if<std::int64_t>(&value.data)) lua_pushinteger(lua, *data);
    else if (const auto* data = std::get_if<std::uint64_t>(&value.data)) {
        if (*data > static_cast<std::uint64_t>(LUA_MAXINTEGER)) identifier(lua, *data);
        else lua_pushinteger(lua, static_cast<lua_Integer>(*data));
    } else if (const auto* data = std::get_if<double>(&value.data)) lua_pushnumber(lua, *data);
    else if (const auto* data = std::get_if<std::string>(&value.data)) lua_pushlstring(lua, data->data(), data->size());
    else if (const auto* data = std::get_if<dbus::FileDescriptor>(&value.data)) push_descriptor(lua, *data);
    else {
        const auto& body = std::get<dbus::Body>(value.data);
        if (value.signature == "v") {
            lua_createtable(lua, 0, 2);
            string_field(lua, "signature", body[0].signature);
            push_bus_value(lua, body[0]); lua_setfield(lua, -2, "value");
        } else if (value.signature.starts_with("a{")) {
            lua_createtable(lua, 0, static_cast<int>(body.size()));
            for (const auto& entry : body) {
                const auto& pair = std::get<dbus::Body>(entry.data);
                push_bus_value(lua, pair[0]);
                push_bus_value(lua, pair[1]);
                lua_rawset(lua, -3);
            }
        } else {
            lua_createtable(lua, static_cast<int>(body.size()), 0);
            lua_Integer index = 1;
            for (const auto& item : body) { push_bus_value(lua, item); lua_rawseti(lua, -2, index++); }
        }
    }
}

namespace {

int bus_open(lua_State* lua) {
    auto& state = invocation(lua);
    if (state.closing) return luaL_error(lua, "invocation is shutting down");
    luaL_checktype(lua, 1, LUA_TTABLE);
    std::string address;
    bool system = false;
    lua_pushvalue(lua, 1);
    const int parsed = protected_call(lua, [&](lua_State* lua) {
        static const char* choices[] = {"session", "system", nullptr};
        system = enum_field(lua, 2, "bus", choices) == 1;
        text_field(lua, 2, "address", address);
        return 0;
    }, 0, 0, 1);
    if (parsed < 0) return -1;
    auto& slot = vacant_slot(state.buses);
    auto bus = std::make_shared<BusBinding>();
    const auto result = bus->connection.start(system, address);
    if (!result) return operation_result(lua, result);
    return open_active(lua, slot, bus, metatable);
}

int bus_call(lua_State* lua) {
    luaL_checktype(lua, 2, LUA_TTABLE);
    dbus::Call call;
    std::string signature;
    lua_pushvalue(lua, 2);
    const auto parsed = protected_call(lua, [&](lua_State* lua) {
        text_field(lua, 2, "destination", call.destination);
        text_field(lua, 2, "path", call.path);
        text_field(lua, 2, "interface", call.interface);
        text_field(lua, 2, "member", call.member);
        call.interactive = boolean_field(lua, 2, "interactive", false);
        text_field(lua, 2, "signature", signature, 255);
        field(lua, 2, "arguments");
        if (!signature.empty() || !lua_isnil(lua, -1)) read_body(lua, -1, signature, call.arguments);
        return 0;
    }, 0, 0, 1);
    if (parsed < 0) return -1;
    return request_result(lua, bus_handle(lua).connection.call(call));
}

int bus_subscribe(lua_State* lua) {
    auto& bus = bus_handle(lua);
    return request_result(lua, bus.connection.subscribe(text(lua, 2)));
}

int bus_cancel(lua_State* lua) {
    auto& bus = bus_handle(lua);
    const auto id = check_uint64(lua, 2, 1);
    if (std::erase_if(bus.events, [id](const auto& event) {
        return event->kind == dbus::EventKind::reply && event->id == id;
    })) {
        ++bus.generation;
        return operation_result(lua, {});
    }
    return operation_result(lua, bus.connection.cancel(id));
}

int bus_unsubscribe(lua_State* lua) {
    auto& bus = bus_handle(lua);
    const auto id = check_uint64(lua, 2, 1);
    const auto result = bus.connection.unsubscribe(id);
    if (result) {
        ++bus.generation;
        std::erase_if(bus.events, [id](const auto& event) {
            return event->kind == dbus::EventKind::signal && event->id == id;
        });
    }
    return operation_result(lua, result);
}

int bus_export(lua_State* lua) {
    luaL_checktype(lua, 2, LUA_TTABLE);
    std::string path, interface;
    std::vector<dbus::Method> methods;
    std::vector<dbus::Signal> signals;
    std::vector<dbus::Property> properties;
    lua_pushvalue(lua, 2);
    const auto parsed = protected_call(lua, [&](lua_State* lua) {
        text_field(lua, 2, "path", path); text_field(lua, 2, "interface", interface);
        field(lua, 2, "methods");
        if (!lua_isnil(lua, -1)) luaL_checktype(lua, -1, LUA_TTABLE);
        const auto count = lua_isnil(lua, -1) ? 0 : lua_rawlen(lua, -1);
        if (count > 32) throw std::runtime_error("D-Bus export exceeds 32 methods");
        methods.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
            lua_rawgeti(lua, -1, static_cast<lua_Integer>(i + 1)); luaL_checktype(lua, -1, LUA_TTABLE);
            text_field(lua, -1, "name", methods[i].name, 255);
            text_field(lua, -1, "input", methods[i].input, 255);
            text_field(lua, -1, "output", methods[i].output, 255);
            lua_pop(lua, 1);
        }
        lua_pop(lua, 1);
        field(lua, 2, "signals");
        if (!lua_isnil(lua, -1)) luaL_checktype(lua, -1, LUA_TTABLE);
        const auto signal_count = lua_isnil(lua, -1) ? 0 : lua_rawlen(lua, -1);
        if (signal_count > 32) throw std::runtime_error("D-Bus export exceeds 32 signals");
        signals.resize(signal_count);
        for (std::size_t i = 0; i < signal_count; ++i) {
            lua_rawgeti(lua, -1, static_cast<lua_Integer>(i + 1)); luaL_checktype(lua, -1, LUA_TTABLE);
            text_field(lua, -1, "name", signals[i].name, 255);
            text_field(lua, -1, "signature", signals[i].signature, 255);
            lua_pop(lua, 1);
        }
        lua_pop(lua, 1);
        field(lua, 2, "properties");
        if (!lua_isnil(lua, -1)) luaL_checktype(lua, -1, LUA_TTABLE);
        const auto property_count = lua_isnil(lua, -1) ? 0 : lua_rawlen(lua, -1);
        if (property_count > 32) throw std::runtime_error("D-Bus export exceeds 32 properties");
        properties.resize(property_count);
        dbus::BodyBudget budget;
        for (std::size_t i = 0; i < property_count; ++i) {
            lua_rawgeti(lua, -1, static_cast<lua_Integer>(i + 1)); luaL_checktype(lua, -1, LUA_TTABLE);
            auto& property = properties[i];
            text_field(lua, -1, "name", property.name, 255);
            text_field(lua, -1, "signature", property.value.signature, 255);
            std::string_view rest = property.value.signature;
            dbus::take_type(rest);
            if (!rest.empty()) throw std::runtime_error("property needs one complete type");
            property.constant = boolean_field(lua, -1, "constant", false);
            field(lua, -1, "value");
            read_value(lua, -1, property.value, budget, 0);
            lua_pop(lua, 2);
        }
        return 0;
    }, 0, 0, 1);
    if (parsed < 0) return -1;
    return operation_result(lua, bus_handle(lua).connection.export_interface(path, interface, methods, signals, properties));
}

int bus_request_name(lua_State* lua) {
    return operation_result(lua, bus_handle(lua).connection.request_name(text(lua, 2, 255)));
}

int bus_release_name(lua_State* lua) {
    return operation_result(lua, bus_handle(lua).connection.release_name(text(lua, 2, 255)));
}

int bus_owned_names(lua_State* lua) {
    const auto names = bus_handle(lua).connection.owned_names();
    return protected_call(lua, [&](lua_State* lua) {
        push_strings(lua, names);
        return 1;
    }, 1);
}

int bus_unexport(lua_State* lua) {
    const auto path = text(lua, 2), interface = text(lua, 3, 255);
    auto& binding = bus_handle(lua);
    const auto result = binding.connection.unexport(path, interface);
    if (result) {
        ++binding.generation;
        std::erase_if(binding.events, [&](const auto& event) {
            return event->kind == dbus::EventKind::method && event->path == path && event->interface == interface;
        });
    }
    return operation_result(lua, result);
}

int bus_emit(lua_State* lua) {
    luaL_checktype(lua, 2, LUA_TTABLE);
    std::string path, interface, member, destination, signature;
    dbus::Body body;
    lua_pushvalue(lua, 2);
    const auto parsed = protected_call(lua, [&](lua_State* lua) {
        text_field(lua, 2, "path", path); text_field(lua, 2, "interface", interface);
        text_field(lua, 2, "member", member); text_field(lua, 2, "destination", destination);
        text_field(lua, 2, "signature", signature, 255);
        field(lua, 2, "arguments");
        if (!signature.empty() || !lua_isnil(lua, -1)) read_body(lua, -1, signature, body);
        return 0;
    }, 0, 0, 1);
    if (parsed < 0) return -1;
    return operation_result(lua, bus_handle(lua).connection.emit(path, interface, member, body, destination));
}

int bus_set_property(lua_State* lua) {
    const auto path = text(lua, 2), interface = text(lua, 3, 255), name = text(lua, 4, 255);
    dbus::Value value{text(lua, 5, 255), false};
    std::string_view rest = value.signature;
    dbus::take_type(rest);
    if (!rest.empty()) throw std::runtime_error("property needs one complete type");
    lua_pushvalue(lua, 6);
    const auto parsed = protected_call(lua, [&](lua_State* lua) {
        dbus::BodyBudget budget;
        read_value(lua, 2, value, budget, 0);
        return 0;
    }, 0, 0, 1);
    if (parsed < 0) return -1;
    return operation_result(lua, bus_handle(lua).connection.set_property(path, interface, name, value));
}

int bus_reply(lua_State* lua) {
    const auto id = check_uint64(lua, 2, 1);
    const auto signature = text(lua, 3, 255);
    dbus::Body body;
    lua_pushvalue(lua, 4);
    const auto parsed = protected_call(lua, [&](lua_State* lua) {
        read_body(lua, 2, signature, body); return 0;
    }, 0, 0, 1);
    if (parsed < 0) return -1;
    return operation_result(lua, bus_handle(lua).connection.reply(id, body));
}

int bus_error(lua_State* lua) {
    auto& bus = bus_handle(lua);
    return operation_result(lua, bus.connection.error(check_uint64(lua, 2, 1), text(lua, 3), text(lua, 4)));
}

int bus_status(lua_State* lua) {
    const auto& bus = bus_handle(lua, true);
    const auto& status = bus.connection.status();
    static const char* phases[] = {"stopped", "connecting", "ready", "failed"};
    return connection_status(lua, bus.closed ? "closed" : phases[static_cast<unsigned>(status.phase)], status.error);
}

int bus_close(lua_State* lua) {
    auto& bus = bus_handle(lua, true);
    ++bus.generation; bus.status_pending = false;
    bus.connection.stop(); bus.events.clear();
    unref(lua, bus.on_event); unref(lua, bus.on_status);
    untrack(lua, invocation(lua).buses, bus);
    return 0;
}

}

void BusBinding::retain(dbus::Update update) {
    status_pending |= update.status_changed;
    if (!update.events.empty()) try {
        for (const auto& retired : update.events) if (retired.kind == dbus::EventKind::retired)
            std::erase_if(events, [&](const auto& event) { return event->kind == dbus::EventKind::method && event->id == retired.id; });
        const bool merging = !events.empty();
        std::size_t bytes = 0, descriptors = 0;
        for (const auto& event : events) dbus::count_resources(*event, bytes, descriptors);
        for (auto& event : update.events) {
            if (events.size() == 256) throw std::length_error("D-Bus event queue exceeds 256 entries");
            if (merging) dbus::count_resources(event, bytes, descriptors);
            events.push_back(std::make_shared<const dbus::Event>(std::move(event)));
        }
    } catch (const std::length_error& error) {
        connection.fail(error.what());
        status_pending = true;
    }
    if (connection.status().phase == dbus::Phase::failed)
        std::erase_if(events, [](const auto& event) { return event->kind == dbus::EventKind::method; });
}

void push_event(lua_State* lua, const std::shared_ptr<const dbus::Event>& queued) {
    const auto& event = *queued;
    static const char* kinds[] = {"reply", "signal", "method", "retired", "name_acquired", "name_lost", "name_failed", "peer_gone"};
    lua_createtable(lua, 0, 9);
    lua_pushstring(lua, kinds[static_cast<unsigned>(event.kind)]); lua_setfield(lua, -2, "kind");
    identifier(lua, event.id); lua_setfield(lua, -2, "id");
    string_field(lua, "sender", event.sender); string_field(lua, "path", event.path);
    string_field(lua, "interface", event.interface); string_field(lua, "member", event.member);
    if (!event.error.empty()) { string_field(lua, "error", event.error); string_field(lua, "error_name", event.error_name); }
    lua_createtable(lua, static_cast<int>(event.arguments.size()), 0);
    lua_Integer index = 1;
    for (const auto& value : event.arguments) { push_bus_value(lua, value); lua_rawseti(lua, -2, index++); }
    lua_setfield(lua, -2, "arguments");
}

void read_bus_value(lua_State* lua, int index, std::string_view signature, dbus::Value& value) {
    auto remaining = signature;
    dbus::take_type(remaining);
    if (!remaining.empty()) throw std::runtime_error("expected one complete D-Bus type");
    value = {std::string(signature), false};
    dbus::BodyBudget budget;
    read_value(lua, index, value, budget, 0);
}

void register_dbus(lua_State* lua) {
    lua_pushcfunction(lua, guarded<sealed_bytes>); lua_setfield(lua, -2, "sealed_bytes");
    lua_newtable(lua);
    lua_createtable(lua, 0, 1);
    lua_pushliteral(lua, "kv"); lua_setfield(lua, -2, "__mode");
    lua_setmetatable(lua, -2);
    lua_rawsetp(lua, LUA_REGISTRYINDEX, &sealed_reads);
    luaL_newmetatable(lua, fd_metatable);
    const luaL_Reg fd_methods[] = {{"close", guarded<fd_close>}, {"fileno", guarded<fd_number>},
        {"read", guarded<fd_read>}, {nullptr, nullptr}};
    userdata_methods(lua, fd_methods);
    lua_pushcfunction(lua, guarded<fd_gc>); lua_setfield(lua, -2, "__gc");
    lua_pushcfunction(lua, guarded<fd_close>); lua_setfield(lua, -2, "__close");
    lua_pushliteral(lua, "hyprworks owned D-Bus file descriptor"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
    lua_pushcfunction(lua, guarded<fd_duplicate>); lua_setfield(lua, -2, "dbus_fd");
    luaL_newmetatable(lua, metatable);
    const luaL_Reg methods[] = {
        {"call", guarded<bus_call>}, {"cancel", guarded<bus_cancel>},
        {"subscribe", guarded<bus_subscribe>}, {"unsubscribe", guarded<bus_unsubscribe>},
        {"export", guarded<bus_export>}, {"reply", guarded<bus_reply>}, {"error", guarded<bus_error>},
        {"request_name", guarded<bus_request_name>}, {"release_name", guarded<bus_release_name>},
        {"owned_names", guarded<bus_owned_names>}, {"unexport", guarded<bus_unexport>},
        {"emit", guarded<bus_emit>}, {"set_property", guarded<bus_set_property>},
        {"status", guarded<bus_status>}, {"on_status", guarded<observe_status<bus_handle>>}, {"on_event", guarded<observe_event<bus_handle>>},
        {"close", guarded<bus_close>}, {nullptr, nullptr},
    };
    userdata_methods(lua, methods);
    lua_pushcfunction(lua, release_userdata<BusBinding>); lua_setfield(lua, -2, "__gc");
    lua_pushcfunction(lua, guarded<bus_close>); lua_setfield(lua, -2, "__close");
    lua_pushliteral(lua, "hyprworks D-Bus connection"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
    lua_pushcfunction(lua, operation_call<bus_open>); lua_setfield(lua, -2, "dbus");
}

}
