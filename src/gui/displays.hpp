#pragma once

#include "wlr-output-management-unstable-v1-client.h"
#include "wlr-output-power-management-unstable-v1-client.h"
#include <hyprworks/action.hpp>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct lua_State;

namespace hyprworks::lua {
struct Gui;
struct Output;
struct WaitSet;
struct Displays;

struct DisplayMode {
    std::uint64_t id = 0;
    int width = 0, height = 0;
    std::optional<int> refresh_mhz;
    bool preferred = false;
};

struct DisplayHead {
    std::uint64_t id = 0;
    std::string name, description, make, model, serial_number;
    std::optional<std::pair<int, int>> physical_size;
    bool enabled = false;
    int x = 0, y = 0, transform = 0;
    double scale = 1;
    std::optional<std::uint64_t> current_mode;
    std::vector<DisplayMode> modes;
};

struct DisplayHeadSource {
    struct Mode {
        zwlr_output_mode_v1* native = nullptr;
        DisplayMode state;
        ~Mode();
    };
    Displays& owner;
    zwlr_output_head_v1* native = nullptr;
    DisplayHead state;
    std::vector<std::unique_ptr<Mode>> modes;
    explicit DisplayHeadSource(Displays& displays);
    ~DisplayHeadSource();
};

struct DisplayConfiguration {
    zwlr_output_configuration_v1* native = nullptr;
    std::vector<zwlr_output_configuration_head_v1*> heads;
    ActionResult result;
    std::chrono::steady_clock::time_point deadline;
    bool complete = false, apply = false;
    void finish(ActionOutcome outcome, bool uncertain);
    ~DisplayConfiguration();
};

struct Displays {
    Gui& gui;
    zwlr_output_manager_v1* native = nullptr;
    zwlr_output_power_manager_v1* power = nullptr;
    std::uint32_t name = 0, power_name = 0;
    std::uint64_t next_id = 0, revision = 0, generation = 0;
    std::optional<std::uint32_t> serial;
    std::vector<std::unique_ptr<DisplayHeadSource>> sources;
    std::vector<DisplayHead> heads;
    std::vector<std::unique_ptr<DisplayConfiguration>> configurations;
    int handle = -2, on_change = -2, on_result = -2;
    bool pending = true, closed = false;
    explicit Displays(Gui& owner);
    ~Displays();
    void unavailable();
};

void bind_displays(Gui& gui, wl_registry* registry, std::uint32_t name, const char* interface, std::uint32_t version);
void remove_display_global(Gui& gui, std::uint32_t name);
void attach_output_power(Output& output);
void prepare_displays(Displays& displays, WaitSet& wait);
int dispatch_displays(Displays& displays);
void register_displays(lua_State* lua);
}
