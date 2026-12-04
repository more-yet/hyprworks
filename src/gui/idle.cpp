#include "../runtime/invocation.hpp"
#include "gui.hpp"
#include "idle.hpp"

namespace hyprworks::lua {
namespace {
constexpr char metatable[] = "hyprworks.idle";
IdleNotification& handle(lua_State* lua, bool allow_closed = false) {
    auto& binding = **static_cast<std::shared_ptr<IdleNotification>*>(luaL_checkudata(lua, 1, metatable));
    if (invocation(lua).closing) throw std::runtime_error("invocation is shutting down");
    if (binding.closed && !allow_closed) throw std::runtime_error("idle notification is closed");
    return binding;
}
int open(lua_State* lua) {
    const auto timeout = check_integer(lua, 1);
    if (timeout < 0 || timeout > UINT32_MAX) throw std::runtime_error("idle timeout is out of range");
    luaL_checktype(lua, 2, LUA_TFUNCTION);
    const auto seat_id = lua_isnoneornil(lua, 3) ? 0 : check_integer(lua, 3);
    if (seat_id < 0 || seat_id > UINT32_MAX) throw std::runtime_error("seat ID is out of range");
    auto& gui = gui_state(lua);
    if (!gui.idle_notifier) throw std::runtime_error("compositor does not support idle notifications");
    Seat* seat = nullptr;
    for (const auto& candidate : gui.seats) if (!seat_id || candidate->id == seat_id) { seat = candidate.get(); break; }
    if (!seat) throw std::runtime_error("idle notification seat is unavailable");
    auto& slot = vacant_slot(gui.idle_notifications);
    auto binding = std::make_shared<IdleNotification>(gui);
    binding->seat = seat->id;
    binding->native = ext_idle_notifier_v1_get_idle_notification(gui.idle_notifier, static_cast<std::uint32_t>(timeout), seat->native);
    if (!binding->native) throw std::runtime_error("cannot create idle notification");
    static const ext_idle_notification_v1_listener listener{
        .idled = [](void* data, ext_idle_notification_v1*) {
            auto& binding = *static_cast<IdleNotification*>(data); binding.idle = true; binding.pending = true;
        },
        .resumed = [](void* data, ext_idle_notification_v1*) {
            auto& binding = *static_cast<IdleNotification*>(data); binding.idle = false; binding.pending = true;
        }
    };
    ext_idle_notification_v1_add_listener(binding->native, &listener, binding.get());
    return open_active(lua, slot, binding, metatable, &binding->on_change);
}
int status(lua_State* lua) {
    const auto& binding = handle(lua, true);
    const bool available = binding.native && !binding.closed, idle = binding.idle;
    const auto seat = binding.seat;
    return protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, 0, 3);
        lua_pushboolean(lua, available); lua_setfield(lua, -2, "available");
        lua_pushboolean(lua, idle); lua_setfield(lua, -2, "idle");
        lua_pushinteger(lua, seat); lua_setfield(lua, -2, "seat");
        return 1;
    }, 1);
}
int close(lua_State* lua) {
    auto& binding = handle(lua, true);
    if (binding.native) ext_idle_notification_v1_destroy(std::exchange(binding.native, nullptr));
    ++binding.generation;
    unref(lua, binding.on_change);
    untrack(lua, binding.gui.idle_notifications, binding);
    return 0;
}
}
IdleNotification::IdleNotification(Gui& owner) : gui(owner) {}
IdleNotification::~IdleNotification() { if (native) ext_idle_notification_v1_destroy(native); }

void remove_idle_seat(Gui& gui, std::uint32_t seat) {
    for (auto& binding : gui.idle_notifications) if (binding && binding->seat == seat) {
        if (binding->native) ext_idle_notification_v1_destroy(std::exchange(binding->native, nullptr));
        binding->idle = false;
        binding->pending = true;
    }
}
void close_idle(Gui& gui) {
    for (auto& binding : gui.idle_notifications) if (binding) {
        if (binding->native) ext_idle_notification_v1_destroy(std::exchange(binding->native, nullptr));
        binding->closed = true;
        unref(gui.owner.lua, binding->on_change);
        unref(gui.owner.lua, binding->handle);
    }
    gui.idle_notifications.clear();
}
int dispatch_idle(Gui& gui) {
    for (auto binding : std::span(gui.idle_notifications)) if (binding && std::exchange(binding->pending, false)) {
        if (dispatch_callback(gui.owner.lua, *binding, binding->on_change, binding->generation, [](lua_State*) { return 0; }) < 0) return -1;
    }
    return 0;
}
void register_idle(lua_State* lua) {
    luaL_newmetatable(lua, metatable);
    const luaL_Reg methods[]{{"status", guarded<status>}, {"close", guarded<close>}, {nullptr, nullptr}};
    luaL_setfuncs(lua, methods, 0);
    lua_pushvalue(lua, -1); lua_setfield(lua, -2, "__index");
    lua_pushcfunction(lua, guarded<close>); lua_setfield(lua, -2, "__close");
    lua_pushcfunction(lua, release_userdata<IdleNotification>); lua_setfield(lua, -2, "__gc");
    lua_pushliteral(lua, "hyprworks idle notification"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
    lua_pushcfunction(lua, operation_call<open>); lua_setfield(lua, -2, "idle");
}
}
