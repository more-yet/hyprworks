#pragma once

#include "context.hpp"
#include "../lua/handles.hpp"
#include "wait.hpp"
#include <array>

namespace hyprworks::lua {

struct OperationBinding;
struct TimerBinding;
struct ProcessBinding;
struct WatchBinding;
struct MimeBinding;
struct DesktopBinding;
struct SettingsWatches;
struct ShortcutBinding;
struct WorkspaceBinding;
struct TrayBinding;
struct MenuBinding;
struct NotificationBinding;
struct MediaBinding;
struct AudioBinding;
struct PowerBinding;
struct ConnectivityBinding;
struct PolkitBinding;
struct PinentryBinding;
struct KeyringBinding;
struct LogindBinding;
struct PowerProfilesBinding;
struct StorageBinding;
struct BrightnessBinding;
struct BusBinding;

struct FileWatches {
    std::vector<std::shared_ptr<WatchBinding>> slots;
    int fd = -1;
    std::size_t offset = 0;

    void start(WatchBinding& binding, std::string_view path, bool directory);
    void release(int descriptor) noexcept;
    void read(int queued = 0);
};

struct Reload {
    host::FileWatch watch;
    std::string directory;
    std::vector<std::string> files;
    std::optional<host::Clock::time_point> deadline;
    std::size_t offset = 0;
    bool rearm = false;

    explicit Reload(const std::string& entry);
    void track(std::string file);
    std::expected<void, std::string> preflight();
};

struct ExternalStrings {
    std::size_t bytes = 0;
    std::size_t gc_limit = 0;
    std::size_t file_mismatch = 0;
    host::Clock::time_point last_large;
};

struct InvocationState : RuntimeContext {
    InvocationState();
    ~InvocationState();
    bool stopping() noexcept;
    EventLoop loop = EventLoop::headless;
    int clock_fd = -1, on_clock_change = LUA_NOREF;
    std::size_t clock_offset = 0, timezone_offset = 0;
    bool clock_pending = false;
    host::FileWatch timezone_watch;
    WaitSet wait;
    ExternalStrings strings;
    std::array<std::shared_ptr<OperationBinding>, 8> operations;
    std::vector<std::shared_ptr<WorkspaceBinding>> workspaces;
    std::vector<std::shared_ptr<TimerBinding>> timers;
    std::vector<std::shared_ptr<ProcessBinding>> processes;
    FileWatches watches;
    std::vector<std::shared_ptr<BusBinding>> buses;
    std::unique_ptr<DesktopBinding> desktop;
    std::unique_ptr<SettingsWatches> settings;
    std::array<std::shared_ptr<MimeBinding>, 4> mime_jobs;
    std::unique_ptr<ShortcutBinding> shortcuts;
    std::unique_ptr<TrayBinding> tray;
    std::vector<std::shared_ptr<MenuBinding>> menus;
    std::unique_ptr<NotificationBinding> notifications;
    std::unique_ptr<MediaBinding> media;
    std::unique_ptr<AudioBinding> audio;
    std::unique_ptr<PowerBinding> power;
    std::unique_ptr<ConnectivityBinding> connectivity;
    std::unique_ptr<KeyringBinding> keyring;
    std::unique_ptr<LogindBinding> logind;
    std::unique_ptr<PowerProfilesBinding> power_profiles;
    std::unique_ptr<StorageBinding> storage;
    std::unique_ptr<BrightnessBinding> brightness;
    std::unique_ptr<PolkitBinding> polkit;
    std::unique_ptr<PinentryBinding> pinentry;
};

inline InvocationState& invocation(lua_State* lua) noexcept {
    return static_cast<InvocationState&>(context(lua));
}

bool reload_blocked(const InvocationState& state);

}
