#pragma once

#include "../native/dbus.hpp"
#include "gui.hpp"
#include <array>

namespace hyprworks::lua {
struct Gui;
struct Surface;
struct WaitSet;

struct Accessibility {
    struct Action {
        enum class Kind { activate, focus, value, text, selection } kind;
        std::string path, text;
        double value = 0;
        int begin = 0, end = 0;
        std::uint64_t edit = 0;
    };
    struct Notice {
        struct Control { double value; bool enabled; };
        std::string path, focus, text;
        std::vector<Control> controls;
        std::uint64_t change = 0;
        int cursor = -1, anchor = -1;
    };
    Gui& gui;
    sd_bus *session = nullptr, *bus = nullptr;
    sd_bus_slot* query = nullptr;
    sd_bus_slot* registry_watch = nullptr;
    sd_bus_slot* address_watch = nullptr;
    std::vector<sd_bus_slot*> exports;
    std::vector<Action> actions;
    std::array<Notice, regular_surface_limit + lock_surface_limit> notices;
    std::string address, registry, registry_path;
    std::exception_ptr failure;
    std::optional<dbus::Clock::time_point> retry;
    unsigned delay = 1;
    int application_id = 0;
    bool embedded = false, more = false;
    explicit Accessibility(Gui& gui);
    ~Accessibility();
    void stop();
    void connect();
    void prepare(WaitSet& wait);
    int dispatch();
};
}
