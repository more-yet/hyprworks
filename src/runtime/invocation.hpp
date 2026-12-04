#pragma once

#include <hyprworks/lua.hpp>
#include <hyprworks/hyprland/workspaces.hpp>
#include <hyprworks/host.hpp>
#include <hyprworks/dbus.hpp>
#include <hyprworks/connectivity.hpp>
#include <hyprworks/keyring.hpp>
#include <hyprworks/logind.hpp>
#include <hyprworks/power_profiles.hpp>
#include <hyprworks/storage.hpp>
#include <hyprworks/brightness.hpp>
#include <hyprworks/desktop.hpp>
#include <hyprworks/hyprland/shortcuts.hpp>
#include <hyprworks/tray.hpp>
#include <hyprworks/dbusmenu.hpp>
#include <hyprworks/notifications.hpp>
#include <hyprworks/mpris.hpp>
#include <hyprworks/audio.hpp>
#include <hyprworks/upower.hpp>
#include <hyprworks/polkit.hpp>
#include <hyprworks/pinentry.hpp>

#include "../lua/binding.hpp"
#include <atomic>
#include <algorithm>
#include <array>

namespace hyprworks::lua {

void push_descriptor(lua_State* lua, const dbus::FileDescriptor& fd);
dbus::FileDescriptor& read_descriptor(lua_State* lua, int index);
void read_bus_value(lua_State* lua, int index, std::string_view signature, dbus::Value& value);
void push_bus_value(lua_State* lua, const dbus::Value& value);

namespace native = hyprworks::hyprland;
struct Gui;
struct WaitSet {
    using Clock = std::chrono::steady_clock;
    std::vector<pollfd> fds;
    std::optional<Clock::time_point> deadline;
    void include_deadline(std::optional<Clock::time_point> at) {
        if (at && (!deadline || at < deadline)) deadline = at;
    }
    std::size_t append(pollfd fd) {
        const auto index = fds.size();
        fds.push_back(fd);
        return index;
    }
};

template<class T>
auto& vacant_slot(std::vector<std::shared_ptr<T>>& active) {
    const auto slot = std::ranges::find(active, nullptr);
    if (slot != active.end()) return *slot;
    if (active.size() == T::limit) throw std::runtime_error("active handle limit reached (" + std::to_string(T::limit) + ")");
    if (active.empty()) active.reserve(T::limit);
    return active.emplace_back();
}

template<class T>
int release_userdata(lua_State* lua) {
    lua_pushnil(lua); lua_setmetatable(lua, 1);
    std::destroy_at(static_cast<std::shared_ptr<T>*>(lua_touserdata(lua, 1)));
    return 0;
}

template<class T>
int open_active(lua_State* lua, std::shared_ptr<T>& slot, const std::shared_ptr<T>& binding, const char* metatable,
                int* initial_callback = nullptr, int callback_index = 2) {
    if (!lua_checkstack(lua, 4)) throw std::runtime_error("cannot grow Lua stack");
    slot = binding;
    if (initial_callback) lua_pushvalue(lua, callback_index);
    const auto result = protected_call(lua, [&](lua_State* lua) {
        auto* handle = new (lua_newuserdatauv(lua, sizeof(std::shared_ptr<T>), 0)) std::shared_ptr<T>();
        luaL_setmetatable(lua, metatable);
        if (initial_callback) { lua_pushvalue(lua, 2); *initial_callback = luaL_ref(lua, LUA_REGISTRYINDEX); }
        lua_pushvalue(lua, -1); binding->handle = luaL_ref(lua, LUA_REGISTRYINDEX);
        *handle = binding;
        return 1;
    }, 1, 0, initial_callback ? 1 : 0);
    if (result < 0) {
        unref(lua, binding->handle);
        if (initial_callback) unref(lua, *initial_callback);
        slot.reset();
    }
    return result;
}

template<class T>
void untrack(lua_State* lua, std::vector<std::shared_ptr<T>>& active, T& binding) {
    unref(lua, binding.handle);
    for (auto& slot : active) if (slot.get() == &binding) { slot.reset(); break; }
    binding.closed = true;
}

template<class T>
int resume_handle(lua_State* lua, std::vector<std::shared_ptr<T>>& active, T& binding) {
    if (!binding.closed) return 0;
    auto& slot = vacant_slot(active);
    const auto& handle = *static_cast<std::shared_ptr<T>*>(lua_touserdata(lua, 1));
    lua_pushvalue(lua, 1);
    const auto generation = binding.generation;
    int ref;
    if (protected_call(lua, [&](lua_State* lua) { ref = luaL_ref(lua, LUA_REGISTRYINDEX); return 0; }, 0, 0, 1) < 0) return -1;
    if (slot || binding.generation != generation) {
        luaL_unref(lua, LUA_REGISTRYINDEX, ref);
        throw std::runtime_error("handle changed during restart");
    }
    slot = handle; binding.handle = ref; binding.closed = false;
    return 0;
}

struct TimerBinding {
    static constexpr std::size_t limit = 128;
    host::Timer timer;
    int handle = LUA_NOREF, callback = LUA_NOREF;
    std::uint64_t pending = 0, generation = 0;
    bool closed = false;
};

struct ProcessBinding {
    static constexpr std::size_t limit = 64;
    host::Process process;
    host::ProcessWait wait;
    std::size_t offset = 0;
    int handle = LUA_NOREF, on_exit = LUA_NOREF, on_output = LUA_NOREF, on_drain = LUA_NOREF;
    std::array<std::uint64_t, 2> delivered{};
    bool drain_pending = false;
    bool output_pending() const {
        return on_output >= 0 && (delivered[0] < process.output_offset(false) + process.output(false).size() ||
            delivered[1] < process.output_offset(true) + process.output(true).size());
    }
    std::uint64_t generation = 0;
    bool exit_pending = false, closed = false;
};

struct WatchBinding {
    static constexpr std::size_t limit = 64;
    host::FileWatch watch;
    std::size_t offset = 0;
    int handle = LUA_NOREF, callback = LUA_NOREF;
    host::FileUpdate pending;
    std::uint64_t generation = 0;
    bool closed = false;
};

struct MimeBinding {
    desktop::MimeJob job;
    int handle = LUA_NOREF, callback = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false;
    MimeBinding(std::span<const std::string_view> paths, int wake) : job(paths, wake) {}
};

struct DesktopBinding {
    desktop::DesktopEntries entries;
    desktop::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && !results.empty()); }
    void retain(desktop::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        if (update.result) results.push_back(std::move(*update.result));
    }
    std::vector<ActionResult> results;
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_change = LUA_NOREF, on_result = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, status_pending = false, change_pending = false;
};

namespace shortcuts = hyprworks::hyprland::shortcuts;
struct ShortcutBinding {
    shortcuts::ShortcutConnection connection;
    shortcuts::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || (on_event >= 0 && !events.empty()); }
    void retain(shortcuts::Update update) {
        status_pending |= update.status_changed;
        if (update.events.size() > 256 - events.size()) throw std::length_error("shortcut event queue exceeds 256 entries");
        for (auto& event : update.events) events.push_back(std::move(event));
    }
    std::string app_id, display;
    std::vector<shortcuts::Shortcut> shortcuts;
    std::vector<shortcuts::Event> events;
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_event = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, status_pending = false;
};

struct WorkspaceBinding {
    static constexpr std::size_t limit = 32;
    native::SessionTarget target;
    native::WorkspaceConnection connection;
    native::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && result); }
    void retain(native::DispatchResult update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        if (update.switch_result) result = std::move(update.switch_result);
    }
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_change = LUA_NOREF, on_result = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false;
    bool status_pending = false, change_pending = false;
    std::optional<native::SwitchResult> result;
};

struct TrayBinding {
    tray::TrayConnection connection;
    tray::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && result); }
    void retain(tray::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        if (update.result) result = std::move(update.result);
    }
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_change = LUA_NOREF, on_result = LUA_NOREF;
    bool closed = false, own_watcher = false, status_pending = false, change_pending = false;
    std::uint64_t generation = 0;
    std::optional<ActionResult> result;
};
struct MenuBinding {
    static constexpr std::size_t limit = 32;
    dbusmenu::MenuConnection connection;
    dbusmenu::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const {
        return status_pending || change_pending || (on_result >= 0 && result) || (on_activation >= 0 && !activations.empty());
    }
    void retain(dbusmenu::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        if (update.result) result = std::move(update.result);
        if (update.activations.size() > 128 - activations.size()) throw std::length_error("menu activation queue exceeds 128 entries");
        for (auto& activation : update.activations) activations.push_back(std::move(activation));
    }
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_change = LUA_NOREF, on_result = LUA_NOREF, on_activation = LUA_NOREF;
    bool closed = false, status_pending = false, change_pending = false;
    std::uint64_t generation = 0;
    std::optional<ActionResult> result;
    std::vector<dbusmenu::Activation> activations;
};

struct NotificationBinding {
    notifications::NotificationServer server;
    notifications::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || (on_event >= 0 && !events.empty()); }
    void retain(notifications::Update update) {
        status_pending |= update.status_changed;
        if (update.events.size() > 256 - events.size()) throw std::length_error("notification event queue exceeds 256 entries");
        for (auto& event : update.events) events.push_back(std::move(event));
    }
    notifications::Options options;
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_event = LUA_NOREF;
    bool closed = false, status_pending = false;
    std::uint64_t generation = 0;
    std::vector<notifications::Event> events;
};

struct MediaBinding {
    mpris::MediaConnection connection;
    mpris::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && result); }
    void retain(mpris::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        if (update.result) result = std::move(update.result);
    }
    int handle = LUA_NOREF, on_change = LUA_NOREF, on_status = LUA_NOREF, on_result = LUA_NOREF;
    bool closed = false, change_pending = false, status_pending = false;
    std::uint64_t generation = 0;
    std::optional<ActionResult> result;
};

struct AudioBinding {
    audio::AudioConnection connection;
    audio::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && result); }
    void retain(audio::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        if (update.result) result = std::move(update.result);
    }
    int handle = LUA_NOREF, on_change = LUA_NOREF, on_status = LUA_NOREF, on_result = LUA_NOREF;
    bool closed = false, change_pending = false, status_pending = false;
    std::uint64_t generation = 0;
    std::optional<ActionResult> result;
};

struct PowerBinding {
    upower::PowerConnection connection;
    upower::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending; }
    void retain(upower::Update update) { status_pending |= update.status_changed; change_pending |= update.snapshot_changed; }
    int handle = LUA_NOREF, on_change = LUA_NOREF, on_status = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, change_pending = false, status_pending = false;
};

struct ConnectivityBinding {
    connectivity::Connection connection;
    connectivity::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && !results.empty()); }
    void retain(connectivity::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        for (auto& result : update.results) results.push_back(std::move(result));
    }
    std::vector<connectivity::Result> results;
    int handle = LUA_NOREF, on_change = LUA_NOREF, on_status = LUA_NOREF, on_result = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, change_pending = false, status_pending = false;
};

struct PolkitBinding {
    polkit::Agent agent;
    polkit::Options options;
    polkit::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || (on_event >= 0 && !events.empty()); }
    void retain(polkit::Update update) {
        status_pending |= update.status_changed;
        if (update.events.size() > 32 - events.size()) throw std::length_error("Polkit event queue exceeds 32 entries");
        for (auto& event : update.events) events.push_back(std::move(event));
    }
    std::vector<polkit::Event> events;
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_event = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, status_pending = false;
};

struct PinentryBinding {
    pinentry::Connection connection;
    pinentry::WaitSet wait;
    std::size_t offset = 0;
    int handle = LUA_NOREF, on_status = LUA_NOREF, on_change = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, status_pending = false, change_pending = false;
    bool pending() const { return status_pending || change_pending; }
    void retain(pinentry::Update update) {
        status_pending |= update.status_changed;
        change_pending |= update.request_changed;
    }
};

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

struct LogindBinding {
    logind::Connection connection;
    logind::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && !results.empty()); }
    void retain(logind::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        for (auto& result : update.results) results.push_back(std::move(result));
    }
    std::vector<ActionResult> results;
    int handle = LUA_NOREF, on_change = LUA_NOREF, on_status = LUA_NOREF, on_result = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, change_pending = false, status_pending = false;
};

struct PowerProfilesBinding {
    power_profiles::Connection connection;
    power_profiles::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && !results.empty()); }
    void retain(power_profiles::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        for (auto& result : update.results) results.push_back(std::move(result));
    }
    std::vector<ActionResult> results;
    int handle = LUA_NOREF, on_change = LUA_NOREF, on_status = LUA_NOREF, on_result = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, change_pending = false, status_pending = false;
};

struct StorageBinding {
    storage::Connection connection;
    storage::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && !results.empty()); }
    void retain(storage::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        for (auto& result : update.results) results.push_back(std::move(result));
    }
    std::vector<storage::Result> results;
    int handle = LUA_NOREF, on_change = LUA_NOREF, on_status = LUA_NOREF, on_result = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, change_pending = false, status_pending = false;
};

struct BrightnessBinding {
    brightness::Connection connection;
    brightness::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || change_pending || (on_result >= 0 && !results.empty()); }
    void retain(brightness::Update update) {
        status_pending |= update.status_changed; change_pending |= update.snapshot_changed;
        for (auto& result : update.results) results.push_back(std::move(result));
    }
    std::vector<ActionResult> results;
    int handle = LUA_NOREF, on_change = LUA_NOREF, on_status = LUA_NOREF, on_result = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, change_pending = false, status_pending = false;
};

struct BusBinding {
    static constexpr std::size_t limit = 8;
    dbus::Connection connection;
    dbus::WaitSet wait;
    std::size_t offset = 0;
    bool pending() const { return status_pending || (on_event >= 0 && !events.empty()); }
    void retain(dbus::Update update);
    std::vector<dbus::Event> events;
    int handle = LUA_NOREF, on_event = LUA_NOREF, on_status = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false, status_pending = true;
};

struct InvocationState {
    InvocationState();
    ~InvocationState();
    lua_State* lua = nullptr;
    EventLoop loop = EventLoop::headless;
    std::atomic<unsigned> requests{0};
    std::string configuration_directory;
    int wake_fd = -1;
    int clock_fd = -1, on_clock_change = LUA_NOREF;
    std::size_t clock_offset = 0, timezone_offset = 0, reload_offset = 0;
    bool clock_pending = false;
    host::FileWatch timezone_watch;
    SignalSource* signals = nullptr;
    bool loaded = false;
    bool closing = false;
    int exit_code = 0;
    WaitSet wait;
    std::vector<std::shared_ptr<WorkspaceBinding>> workspaces;
    std::vector<std::shared_ptr<TimerBinding>> timers;
    std::vector<std::shared_ptr<ProcessBinding>> processes;
    std::vector<std::shared_ptr<WatchBinding>> watches;
    std::vector<std::shared_ptr<BusBinding>> buses;
    host::FileWatch reload_watch;
    std::optional<host::Clock::time_point> reload_at;
    std::optional<DesktopBinding> desktop;
    std::array<std::shared_ptr<MimeBinding>, 4> mime_jobs;
    std::optional<ShortcutBinding> shortcuts;
    std::optional<TrayBinding> tray;
    std::vector<std::shared_ptr<MenuBinding>> menus;
    std::optional<NotificationBinding> notifications;
    std::optional<MediaBinding> media;
    std::optional<AudioBinding> audio;
    std::optional<PowerBinding> power;
    std::optional<ConnectivityBinding> connectivity;
    std::optional<KeyringBinding> keyring;
    std::optional<LogindBinding> logind;
    std::optional<PowerProfilesBinding> power_profiles;
    std::optional<StorageBinding> storage;
    std::optional<BrightnessBinding> brightness;
    std::unique_ptr<Gui> gui;
    std::optional<PolkitBinding> polkit;
    std::optional<PinentryBinding> pinentry;
};

inline InvocationState& invocation(lua_State* lua) {
    return **static_cast<InvocationState**>(lua_getextraspace(lua));
}

template<class Binding, class Arguments, class Admit = std::nullptr_t>
int dispatch_callback(lua_State* lua, Binding& binding, const int& callback,
    std::uint64_t generation, Arguments arguments, Admit admit = nullptr) {
    auto& state = invocation(lua);
    if (callback < 0 || binding.closed || binding.generation != generation ||
        state.requests.load(std::memory_order_relaxed)) return 0;
    const int reference = callback;
    lua_pushcfunction(lua, traceback);
    lua_rawgeti(lua, LUA_REGISTRYINDEX, reference);
    bool delivered = false;
    const int result = protected_call(lua, [&](lua_State* lua) {
        lua_rawgeti(lua, LUA_REGISTRYINDEX, binding.handle);
        const int count = arguments(lua);
        if (binding.closed || binding.generation != generation || state.requests.load(std::memory_order_relaxed) ||
            !callback_matches(lua, callback, reference, count + 1)) return 0;
        if constexpr (!std::is_same_v<Admit, std::nullptr_t>)
            if (!admit()) return 0;
        lua_call(lua, count + 1, 0);
        delivered = true;
        return 0;
    }, 0, 1, 1);
    if (result < 0) return -1;
    lua_settop(lua, 0);
    return delivered ? 1 : 0;
}

template<class Binding, class... Options>
std::expected<void, std::string> restart_observer(Binding& binding, const Options&... options) {
    if (binding.result) return std::unexpected("a result awaits delivery");
    const auto before = binding.connection.status();
    const bool published = bool(binding.connection.snapshot());
    const auto result = binding.connection.start(options...);
    binding.closed = false;
    if (result || before != binding.connection.status()) {
        ++binding.generation;
        binding.status_pending = true;
    }
    binding.change_pending |= published && !binding.connection.snapshot();
    return result;
}

template<class Binding, class Push = std::nullptr_t>
int deliver_observer(lua_State* lua, Binding& binding, Push push_result = nullptr) {
    const auto generation = binding.generation;
    const bool status = std::exchange(binding.status_pending, false), change = std::exchange(binding.change_pending, false);
    const auto no_args = [](lua_State*) { return 0; };
    if (status && dispatch_callback(lua, binding, binding.on_status, generation, no_args) < 0) return -1;
    if (change && dispatch_callback(lua, binding, binding.on_change, generation, no_args) < 0) return -1;
    if constexpr (requires { binding.result; }) {
        if (binding.result && binding.on_result >= 0) {
            const auto result = binding.result;
            if (dispatch_callback(lua, binding, binding.on_result, generation, [&](lua_State* lua) {
                push_result(lua, *result); return 1;
            }, [&] {
                binding.result.reset(); return true;
            }) < 0) return -1;
        }
    }
    return 0;
}

template<class Binding, class Push>
int deliver_results(lua_State* lua, Binding& binding, Push push) {
    const auto generation = binding.generation;
    if (deliver_observer(lua, binding) < 0) return -1;
    for (std::size_t count = 0; count < 16 && !binding.results.empty(); ++count) {
        const auto result = binding.results.front();
        const int status = dispatch_callback(lua, binding, binding.on_result, generation, [&](lua_State* lua) {
            push(lua, result); return 1;
        }, [&] {
            binding.results.erase(binding.results.begin()); return true;
        });
        if (status <= 0) return status;
    }
    return 0;
}

template<class Binding, class Push>
int close_action_observer(lua_State* lua, Binding& binding, Push push_result) {
    auto result = binding.connection.stop();
    if (binding.result) result = std::exchange(binding.result, {});
    ++binding.generation;
    binding.closed = true;
    binding.status_pending = binding.change_pending = false;
    unref(lua, binding.on_status); unref(lua, binding.on_change); unref(lua, binding.on_result);
    return protected_call(lua, [&](lua_State* lua) {
        if (result) push_result(lua, *result); else lua_pushnil(lua);
        return 1;
    }, 1);
}

void wake(InvocationState& state) noexcept;
int read_signals(InvocationState& state) noexcept;

void register_workspaces(lua_State* lua);
int dispatch_workspaces(lua_State* lua, InvocationState& state);
void register_host(lua_State* lua);
int dispatch_utilities(lua_State* lua, InvocationState& state);
void read_clock_change(InvocationState& state);
void register_polkit(lua_State* lua);
void register_pinentry(lua_State* lua);
int dispatch_polkit(lua_State* lua, PolkitBinding& binding);
void register_dbus(lua_State* lua);
void push_bus_event(lua_State* lua, const dbus::Event& event);

void register_upower(lua_State* lua);
void register_connectivity(lua_State* lua);
int dispatch_connectivity(lua_State* lua, ConnectivityBinding& binding);
void register_keyring(lua_State* lua);
int dispatch_keyring(lua_State* lua, KeyringBinding& binding);
void register_logind(lua_State* lua);
void register_power_profiles(lua_State* lua);
void register_storage(lua_State* lua);
void push_storage_result(lua_State* lua, const storage::Result& result);
void register_brightness(lua_State* lua);

void register_audio(lua_State* lua);

void register_mpris(lua_State* lua);

void register_notifications(lua_State* lua);
void push_notification_event(lua_State* lua, const notifications::Event& event);

void register_tray(lua_State* lua);
int dispatch_menu(lua_State* lua, MenuBinding& binding);

void register_desktop(lua_State* lua);
int dispatch_mime(lua_State* lua, InvocationState& state);
void close_mime(lua_State* lua, MimeBinding& binding);

void register_shortcuts(lua_State* lua);
void push_shortcut_event(lua_State* lua, const shortcuts::Event& event);

}
