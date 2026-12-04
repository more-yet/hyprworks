#include "../runtime/invocation.hpp"
#include "gui.hpp"
#include "displays.hpp"
#include <cmath>
#include <cstring>

namespace hyprworks::lua {
namespace {
using Clock = std::chrono::steady_clock;
constexpr char metatable[] = "hyprworks.displays";

const zwlr_output_mode_v1_listener mode_listener{
    .size = [](void* data, zwlr_output_mode_v1*, int width, int height) {
        auto& mode = static_cast<DisplayHeadSource::Mode*>(data)->state;
        mode.width = width; mode.height = height;
    },
    .refresh = [](void* data, zwlr_output_mode_v1*, int rate) {
        static_cast<DisplayHeadSource::Mode*>(data)->state.refresh_mhz = rate;
    },
    .preferred = [](void* data, zwlr_output_mode_v1*) {
        static_cast<DisplayHeadSource::Mode*>(data)->state.preferred = true;
    },
    .finished = [](void* data, zwlr_output_mode_v1*) {
        auto& mode = *static_cast<DisplayHeadSource::Mode*>(data);
        zwlr_output_mode_v1_destroy(std::exchange(mode.native, nullptr));
    }
};

template<std::string DisplayHead::* member>
void head_text(void* data, zwlr_output_head_v1*, const char* value) {
    auto& head = *static_cast<DisplayHeadSource*>(data);
    protocol(head.owner.gui, [&] {
        const auto size = strnlen(value, max_text + 1);
        if (size > max_text) throw std::runtime_error("display property exceeds limit");
        (head.state.*member).assign(value, size);
    });
}

const zwlr_output_head_v1_listener head_listener{
    .name = head_text<&DisplayHead::name>,
    .description = head_text<&DisplayHead::description>,
    .physical_size = [](void* data, zwlr_output_head_v1*, int width, int height) {
        static_cast<DisplayHeadSource*>(data)->state.physical_size = {width, height};
    },
    .mode = [](void* data, zwlr_output_head_v1*, zwlr_output_mode_v1* native) {
        auto& head = *static_cast<DisplayHeadSource*>(data);
        protocol(head.owner.gui, [&] {
            auto mode = std::make_unique<DisplayHeadSource::Mode>();
            mode->native = native;
            mode->state.id = ++head.owner.next_id;
            std::erase_if(head.modes, [](const auto& item) { return !item->native; });
            if (head.modes.size() == 256) throw std::runtime_error("display mode limit reached");
            zwlr_output_mode_v1_add_listener(native, &mode_listener, mode.get());
            head.modes.push_back(std::move(mode));
        });
    },
    .enabled = [](void* data, zwlr_output_head_v1*, int enabled) {
        auto& state = static_cast<DisplayHeadSource*>(data)->state;
        state.enabled = enabled != 0;
    },
    .current_mode = [](void* data, zwlr_output_head_v1*, zwlr_output_mode_v1* native) {
        auto& head = *static_cast<DisplayHeadSource*>(data);
        head.state.current_mode.reset();
        for (auto& mode : head.modes) if (mode->native == native) head.state.current_mode = mode->state.id;
        if (!head.state.current_mode) head.owner.gui.error = "unknown display mode";
    },
    .position = [](void* data, zwlr_output_head_v1*, int x, int y) {
        auto& state = static_cast<DisplayHeadSource*>(data)->state;
        state.x = x; state.y = y;
    },
    .transform = [](void* data, zwlr_output_head_v1*, int transform) {
        static_cast<DisplayHeadSource*>(data)->state.transform = transform;
    },
    .scale = [](void* data, zwlr_output_head_v1*, wl_fixed_t scale) {
        static_cast<DisplayHeadSource*>(data)->state.scale = wl_fixed_to_double(scale);
    },
    .finished = [](void* data, zwlr_output_head_v1*) {
        auto& head = *static_cast<DisplayHeadSource*>(data);
        zwlr_output_head_v1_destroy(std::exchange(head.native, nullptr));
    },
    .make = head_text<&DisplayHead::make>,
    .model = head_text<&DisplayHead::model>,
    .serial_number = head_text<&DisplayHead::serial_number>
};

const zwlr_output_manager_v1_listener manager_listener{
    .head = [](void* data, zwlr_output_manager_v1*, zwlr_output_head_v1* native) {
        auto& displays = *static_cast<Displays*>(data);
        protocol(displays.gui, [&] {
            auto head = std::make_unique<DisplayHeadSource>(displays);
            head->native = native;
            head->state.id = ++displays.next_id;
            if (displays.sources.size() == 128) throw std::runtime_error("display head limit reached");
            zwlr_output_head_v1_add_listener(native, &head_listener, head.get());
            displays.sources.push_back(std::move(head));
        });
    },
    .done = [](void* data, zwlr_output_manager_v1*, std::uint32_t serial) {
        auto& displays = *static_cast<Displays*>(data);
        protocol(displays.gui, [&] {
            std::vector<DisplayHead> snapshot;
            std::erase_if(displays.sources, [](const auto& head) { return !head->native; });
            for (auto& source : displays.sources) {
                auto& head = snapshot.emplace_back(source->state);
                for (auto& mode : source->modes) if (mode->native) head.modes.push_back(mode->state);
            }
            displays.heads = std::move(snapshot);
            displays.serial = serial;
            ++displays.revision;
            displays.pending = true;
        });
    },
    .finished = [](void* data, zwlr_output_manager_v1*) {
        static_cast<Displays*>(data)->unavailable();
    }
};

const zwlr_output_power_v1_listener power_listener{
    .mode = [](void* data, zwlr_output_power_v1*, std::uint32_t mode) {
        auto& output = *static_cast<Output*>(data);
        if (mode > 1) { output.gui->error = "invalid output power mode"; return; }
        output.powered = mode == ZWLR_OUTPUT_POWER_V1_MODE_ON;
        output.gui->outputs_pending = true;
    },
    .failed = [](void* data, zwlr_output_power_v1*) {
        auto& output = *static_cast<Output*>(data);
        zwlr_output_power_v1_destroy(std::exchange(output.power, nullptr));
        output.power_failed = true;
        output.powered.reset();
        output.gui->outputs_pending = true;
    }
};

Displays& handle(lua_State* lua) {
    auto& displays = **static_cast<Displays**>(luaL_checkudata(lua, 1, metatable));
    if (invocation(lua).closing) throw std::runtime_error("invocation is shutting down");
    return displays;
}

int open(lua_State* lua) {
    return retain_handle(lua, *gui_state(lua).displays, metatable);
}

int snapshot(lua_State* lua) {
    const auto& displays = handle(lua);
    const auto heads = displays.heads;
    const bool available = displays.serial.has_value();
    const auto revision = displays.revision;
    return protected_call(lua, [&](lua_State* lua) {
        lua_createtable(lua, 0, 3);
        lua_pushboolean(lua, available); lua_setfield(lua, -2, "available");
        identifier(lua, revision); lua_setfield(lua, -2, "revision");
        lua_createtable(lua, static_cast<int>(heads.size()), 0);
        lua_Integer index = 1;
        for (const auto& head : heads) {
            lua_createtable(lua, 0, 16);
            identifier(lua, head.id); lua_setfield(lua, -2, "id");
            string_field(lua, "name", head.name); string_field(lua, "description", head.description);
            string_field(lua, "make", head.make); string_field(lua, "model", head.model);
            string_field(lua, "serial_number", head.serial_number);
            lua_pushboolean(lua, head.enabled); lua_setfield(lua, -2, "enabled");
            if (head.physical_size) {
                lua_pushinteger(lua, head.physical_size->first); lua_setfield(lua, -2, "physical_width_mm");
                lua_pushinteger(lua, head.physical_size->second); lua_setfield(lua, -2, "physical_height_mm");
            }
            if (head.enabled) {
                lua_pushinteger(lua, head.x); lua_setfield(lua, -2, "x");
                lua_pushinteger(lua, head.y); lua_setfield(lua, -2, "y");
                lua_pushinteger(lua, head.transform); lua_setfield(lua, -2, "transform");
                lua_pushnumber(lua, head.scale); lua_setfield(lua, -2, "scale");
                if (head.current_mode) { identifier(lua, *head.current_mode); lua_setfield(lua, -2, "current_mode"); }
            }
            lua_createtable(lua, static_cast<int>(head.modes.size()), 0);
            lua_Integer mode_index = 1;
            for (const auto& mode : head.modes) {
                lua_createtable(lua, 0, 5);
                identifier(lua, mode.id); lua_setfield(lua, -2, "id");
                lua_pushinteger(lua, mode.width); lua_setfield(lua, -2, "width");
                lua_pushinteger(lua, mode.height); lua_setfield(lua, -2, "height");
                if (mode.refresh_mhz) { lua_pushinteger(lua, *mode.refresh_mhz); lua_setfield(lua, -2, "refresh_mhz"); }
                lua_pushboolean(lua, mode.preferred); lua_setfield(lua, -2, "preferred");
                lua_rawseti(lua, -2, mode_index++);
            }
            lua_setfield(lua, -2, "modes");
            lua_rawseti(lua, -2, index++);
        }
        lua_setfield(lua, -2, "heads");
        return 1;
    }, 1);
}

template<int Displays::* member> int subscribe(lua_State* lua) {
    auto& displays = handle(lua);
    const bool installed = replace_callback(lua, 2, displays.*member, displays.closed);
    if constexpr (member == &Displays::on_change) displays.pending |= installed;
    return 0;
}

int set_power(lua_State* lua) {
    const auto id = check_integer(lua, 2);
    luaL_checktype(lua, 3, LUA_TBOOLEAN);
    const bool powered = lua_toboolean(lua, 3);
    auto& displays = handle(lua);
    for (const auto& output : displays.gui.outputs) if (output->id == id) {
        if (!output->power) throw std::runtime_error("output power management is unavailable");
        zwlr_output_power_v1_set_mode(output->power, powered ? ZWLR_OUTPUT_POWER_V1_MODE_ON : ZWLR_OUTPUT_POWER_V1_MODE_OFF);
        lua_pushboolean(lua, true);
        return 1;
    }
    throw std::runtime_error("output is unavailable");
}

template<bool apply> int configure(lua_State* lua) {
    const auto revision = check_uint64(lua, 2, 1);
    luaL_checktype(lua, 3, LUA_TTABLE);
    auto& displays = handle(lua);
    if (!displays.native || !displays.serial) throw std::runtime_error("output configuration is unavailable");
    if (revision != displays.revision) throw std::runtime_error("output configuration is stale");
    if (displays.configurations.size() == 8) throw std::runtime_error("output configuration limit reached");
    struct Setting {
        DisplayHeadSource* head = nullptr;
        zwlr_output_mode_v1* mode = nullptr;
        bool enabled = false;
        int width = 0, height = 0, refresh = 0, x = 0, y = 0, transform = 0;
        double scale = 1;
    };
    std::vector<Setting> settings;
    lua_pushvalue(lua, 3);
    if (protected_call(lua, [&](lua_State* lua) {
        const auto count = lua_rawlen(lua, 2);
        if (count != displays.heads.size()) throw std::runtime_error("configuration must include every head exactly once");
        settings.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            lua_rawgeti(lua, 2, static_cast<lua_Integer>(i + 1));
            luaL_checktype(lua, -1, LUA_TTABLE);
            const int table = lua_gettop(lua);
            field(lua, table, "id");
            const auto id = check_uint64(lua, -1, 1);
            lua_pop(lua, 1);
            Setting setting;
            for (const auto& source : displays.sources)
                if (source->native && source->state.id == id) setting.head = source.get();
            if (!setting.head) throw std::runtime_error("display head is unavailable");
            if (std::ranges::any_of(settings, [&](const auto& item) { return item.head == setting.head; }))
                throw std::runtime_error("duplicate display head");
            setting.enabled = boolean_field(lua, table, "enabled", {});
            if (setting.enabled) {
                field(lua, table, "mode");
                if (!lua_isnil(lua, -1)) {
                    const auto mode_id = check_uint64(lua, -1, 1);
                    for (const auto& mode : setting.head->modes)
                        if (mode->native && mode->state.id == mode_id) setting.mode = mode->native;
                    if (!setting.mode) throw std::runtime_error("mode does not belong to display head");
                }
                lua_pop(lua, 1);
                field(lua, table, "custom_mode");
                if (setting.mode && !lua_isnil(lua, -1)) throw std::runtime_error("mode and custom_mode are mutually exclusive");
                if (!setting.mode) {
                    luaL_checktype(lua, -1, LUA_TTABLE);
                    const int custom = lua_gettop(lua);
                    setting.width = static_cast<int>(integer_field(lua, custom, "width", {}, 1, 32768));
                    setting.height = static_cast<int>(integer_field(lua, custom, "height", {}, 1, 32768));
                    setting.refresh = static_cast<int>(integer_field(lua, custom, "refresh_mhz", 0, 0, 1000000));
                }
                lua_pop(lua, 1);
                setting.x = static_cast<int>(integer_field(lua, table, "x", {}, INT32_MIN, INT32_MAX));
                setting.y = static_cast<int>(integer_field(lua, table, "y", {}, INT32_MIN, INT32_MAX));
                setting.transform = static_cast<int>(integer_field(lua, table, "transform", {}, 0, 7));
                field(lua, table, "scale");
                setting.scale = check_number(lua, -1);
                lua_pop(lua, 1);
                if (!std::isfinite(setting.scale) || setting.scale < 1.0 / 256 || setting.scale > 256)
                    throw std::runtime_error("display scale is out of range");
            }
            settings.push_back(setting);
            lua_pop(lua, 1);
        }
        return 0;
    }, 0, 0, 1) < 0) return -1;
    auto configuration = std::make_unique<DisplayConfiguration>();
    configuration->heads.reserve(settings.size());
    displays.configurations.reserve(8);
    configuration->result.id = ++displays.next_id;
    configuration->apply = apply;
    configuration->deadline = Clock::now() + std::chrono::seconds(5);
    configuration->native = zwlr_output_manager_v1_create_configuration(displays.native, *displays.serial);
    if (!configuration->native) throw std::runtime_error("cannot create output configuration");
    static const zwlr_output_configuration_v1_listener listener{
        .succeeded = [](void* data, zwlr_output_configuration_v1*) {
            static_cast<DisplayConfiguration*>(data)->finish(ActionOutcome::acknowledged, false);
        },
        .failed = [](void* data, zwlr_output_configuration_v1*) {
            static_cast<DisplayConfiguration*>(data)->finish(ActionOutcome::rejected, false);
        },
        .cancelled = [](void* data, zwlr_output_configuration_v1*) {
            static_cast<DisplayConfiguration*>(data)->finish(ActionOutcome::cancelled, false);
        }
    };
    zwlr_output_configuration_v1_add_listener(configuration->native, &listener, configuration.get());
    for (const auto& setting : settings) {
        if (!setting.enabled) {
            zwlr_output_configuration_v1_disable_head(configuration->native, setting.head->native);
            continue;
        }
        auto* head = zwlr_output_configuration_v1_enable_head(configuration->native, setting.head->native);
        if (!head) throw std::runtime_error("cannot configure display head");
        configuration->heads.push_back(head);
        if (setting.mode) zwlr_output_configuration_head_v1_set_mode(head, setting.mode);
        else zwlr_output_configuration_head_v1_set_custom_mode(head, setting.width, setting.height, setting.refresh);
        zwlr_output_configuration_head_v1_set_position(head, setting.x, setting.y);
        zwlr_output_configuration_head_v1_set_transform(head, setting.transform);
        zwlr_output_configuration_head_v1_set_scale(head, wl_fixed_from_double(setting.scale));
    }
    if constexpr (apply) zwlr_output_configuration_v1_apply(configuration->native);
    else zwlr_output_configuration_v1_test(configuration->native);
    const auto id = configuration->result.id;
    displays.configurations.push_back(std::move(configuration));
    identifier(lua, id);
    return 1;
}
}

DisplayHeadSource::Mode::~Mode() { if (native) zwlr_output_mode_v1_destroy(native); }
DisplayHeadSource::DisplayHeadSource(Displays& displays) : owner(displays) {}
DisplayHeadSource::~DisplayHeadSource() { if (native) zwlr_output_head_v1_destroy(native); }

DisplayConfiguration::~DisplayConfiguration() {
    for (auto* head : heads) zwlr_output_configuration_head_v1_destroy(head);
    if (native) zwlr_output_configuration_v1_destroy(native);
}
void DisplayConfiguration::finish(ActionOutcome outcome, bool uncertain) {
    result.outcome = outcome;
    result.may_have_executed = apply && (uncertain || outcome == ActionOutcome::acknowledged);
    complete = true;
    for (auto* head : heads) zwlr_output_configuration_head_v1_destroy(head);
    heads.clear();
    if (native) zwlr_output_configuration_v1_destroy(std::exchange(native, nullptr));
}

Displays::Displays(Gui& owner) : gui(owner) {}
Displays::~Displays() {
    unavailable();
    if (power) zwlr_output_power_manager_v1_destroy(power);
    for (auto* ref : {&handle, &on_change, &on_result}) unref(gui.owner.lua, *ref);
}
void Displays::unavailable() {
    if (native) zwlr_output_manager_v1_destroy(std::exchange(native, nullptr));
    sources.clear();
    heads.clear();
    serial.reset();
    ++revision;
    pending = true;
    for (auto& configuration : configurations)
        if (!configuration->complete) configuration->finish(ActionOutcome::failed, true);
}

void bind_displays(Gui& gui, wl_registry* registry, std::uint32_t name, const char* interface, std::uint32_t version) {
    auto& displays = *gui.displays;
    if (!displays.native && !std::strcmp(interface, zwlr_output_manager_v1_interface.name) && version >= 2) {
        displays.native = static_cast<zwlr_output_manager_v1*>(wl_registry_bind(registry, name, &zwlr_output_manager_v1_interface, 2));
        if (!displays.native) throw std::runtime_error("cannot bind output manager");
        displays.name = name;
        zwlr_output_manager_v1_add_listener(displays.native, &manager_listener, &displays);
    }
    if (!displays.power && !std::strcmp(interface, zwlr_output_power_manager_v1_interface.name) && version >= 1) {
        displays.power = static_cast<zwlr_output_power_manager_v1*>(wl_registry_bind(registry, name, &zwlr_output_power_manager_v1_interface, 1));
        if (!displays.power) throw std::runtime_error("cannot bind output power manager");
        displays.power_name = name;
        for (auto& output : gui.outputs) {
            output->power_failed = false;
            attach_output_power(*output);
        }
    }
}
void remove_display_global(Gui& gui, std::uint32_t name) {
    auto& displays = *gui.displays;
    if (name == displays.name) {
        displays.unavailable();
        displays.name = 0;
    }
    if (name == displays.power_name) {
        for (auto& output : gui.outputs) {
            if (output->power) zwlr_output_power_v1_destroy(std::exchange(output->power, nullptr));
            output->powered.reset();
        }
        zwlr_output_power_manager_v1_destroy(std::exchange(displays.power, nullptr));
        displays.power_name = 0;
        gui.outputs_pending = true;
    }
}
void attach_output_power(Output& output) {
    auto* manager = output.gui->displays->power;
    if (!manager || output.power || output.power_failed) return;
    output.power = zwlr_output_power_manager_v1_get_output_power(manager, output.native);
    if (!output.power) throw std::runtime_error("cannot create output power control");
    zwlr_output_power_v1_add_listener(output.power, &power_listener, &output);
}

void prepare_displays(Displays& displays, WaitSet& wait) {
    if (displays.pending && displays.on_change >= 0) wait.include_deadline(Clock::time_point::min());
    for (const auto& configuration : displays.configurations) {
        if (!configuration->complete) wait.include_deadline(configuration->deadline);
        else if (displays.on_result >= 0) wait.include_deadline(Clock::time_point::min());
    }
}
int dispatch_displays(Displays& displays) {
    auto* lua = displays.gui.owner.lua;
    if (std::exchange(displays.pending, false) &&
        dispatch_callback(lua, displays, displays.on_change, displays.generation, [](lua_State*) { return 0; }) < 0) return -1;
    for (auto& configuration : displays.configurations)
        if (!configuration->complete && Clock::now() >= configuration->deadline) {
            configuration->finish(ActionOutcome::failed, true);
            configuration->result.error = "output configuration timed out";
        }
    for (std::size_t i = 0; i < displays.configurations.size() && displays.on_result >= 0;) {
        if (!displays.configurations[i]->complete) { ++i; continue; }
        auto configuration = std::move(displays.configurations[i]);
        displays.configurations.erase(displays.configurations.begin() + static_cast<std::ptrdiff_t>(i));
        if (dispatch_callback(lua, displays, displays.on_result, displays.generation, [&](lua_State* lua) {
            push_action_result(lua, configuration->result);
            return 1;
        }) < 0) return -1;
    }
    return 0;
}
void register_displays(lua_State* lua) {
    luaL_newmetatable(lua, metatable);
    const luaL_Reg methods[]{
        {"snapshot", guarded<snapshot>}, {"set_power", operation_call<set_power>},
        {"test", operation_call<configure<false>>}, {"apply", operation_call<configure<true>>},
        {"on_change", guarded<subscribe<&Displays::on_change>>}, {"on_result", guarded<subscribe<&Displays::on_result>>},
        {nullptr, nullptr}
    };
    luaL_setfuncs(lua, methods, 0);
    lua_pushvalue(lua, -1); lua_setfield(lua, -2, "__index");
    lua_pushliteral(lua, "hyprworks displays"); lua_setfield(lua, -2, "__metatable");
    lua_pop(lua, 1);
    lua_pushcfunction(lua, operation_call<open>); lua_setfield(lua, -2, "displays");
}
}
