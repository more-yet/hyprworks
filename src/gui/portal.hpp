#pragma once

#include "windows.hpp"
#include "printing.hpp"
#include "screenshots.hpp"
#include "portal_clipboard.hpp"
#include "portal_remote.hpp"
#include "../native/launch.hpp"
#include <hyprworks/dbus.hpp>
#include <hyprworks/hyprland/shortcuts.hpp>
#include <hyprworks/logind.hpp>
#include "hyprland-input-capture-v1-client.h"
#include <pipewire/pipewire.h>
#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct lua_State;

namespace hyprworks::lua {

struct Gui;
struct WaitSet;
struct Image;
struct Portal;

struct PortalHandle {
    Portal* portal = nullptr;
    int handle = -2, on_change = -2;
    std::uint64_t generation = 0;
    bool closed = false, pending = true;
};

struct PortalSource {
    std::string id, title, window, app_id;
    std::uint32_t type = 0, output = 0;
    int x = 0, y = 0, width = 0, height = 0;
    bool operator==(const PortalSource&) const = default;
};

struct PortalStream {
    Portal& owner;
    std::uint32_t type;
    int x, y, width, height;
    Capture capture;
    std::shared_ptr<Image> image;
    pw_stream* stream = nullptr;
    spa_hook listener{};
    pw_stream_state state = PW_STREAM_STATE_UNCONNECTED;
    std::uint32_t format_width = 0, format_height = 0, sequence = 0;
    std::uint64_t serial = 0;
    std::size_t reserved = 0;
    std::optional<dbus::Clock::time_point> next_process;
    bool failed = false;
    PortalStream(Portal& owner, const PortalSource& source, bool cursor);
    ~PortalStream();
    void publish(std::shared_ptr<Image> image);
};

struct PortalSession {
    enum class Kind { screen, shortcuts, input, monitor, remote } kind = Kind::screen;
    enum class Phase { created, selected, choosing, starting, streaming } phase = Phase::created;
    std::string path, app, parent, request_path;
    std::uint64_t token = 0, request = 0;
    std::uint32_t types = 1, cursor = 1;
    std::uint32_t requested_persistence = 0, persistence = 0;
    std::optional<dbus::Value> restore_data;
    std::vector<std::string> restore_outputs;
    bool multiple = false;
    std::optional<dbus::Clock::time_point> deadline;
    std::vector<std::unique_ptr<PortalStream>> streams;
    struct Shortcuts {
        hyprland::shortcuts::ShortcutConnection connection;
        hyprland::shortcuts::WaitSet wait;
        std::vector<hyprland::shortcuts::Shortcut> bindings;
        dbus::Value value() const;
    };
    std::unique_ptr<Shortcuts> shortcuts;
    std::unique_ptr<struct PortalInput> input;
    bool clipboard_requested = false, clipboard_granted = false;
    std::unique_ptr<PortalClipboard> clipboard;
    std::optional<std::uint32_t> requested_devices;
    std::unique_ptr<PortalRemote> remote;
};

struct PortalInput {
    Portal& owner;
    std::string path;
    hyprland_input_capture_v1* native = nullptr;
    int fd = -1;
    std::uint64_t connect_request = 0;
    std::optional<std::uint32_t> activation;
    std::uint32_t capabilities = 0;
    bool enabled = false, connected = false;
    PortalInput(Portal& owner, std::string path, std::uint32_t capabilities);
    ~PortalInput();
};

struct PortalInhibitor {
    std::string path, app, reason;
    std::uint64_t token = 0, request = 0, action = 0;
    std::uint32_t flags = 0;
    bool acquired = false;
};

struct PortalNotification {
    struct Action {
        std::string id, label;
        dbus::Body parameter;
    };
    std::string app, id, title, body, priority;
    std::uint64_t token = 0;
    std::vector<Action> actions;
    std::optional<dbus::Value> icon;
    PortalNotification(const dbus::Event& event);
    dbus::Value snapshot() const;
};

struct PortalEmail {
    std::string path;
    std::uint64_t request = 0;
    hyprworks::native::LaunchJob launch;
    hyprworks::native::LaunchWait wait;
    std::size_t offset = 0;
};

struct PortalAppearance {
    std::uint32_t color_scheme = 0, contrast = 0, reduced_motion = 0;
    std::array<double, 3> accent{-1, -1, -1};
    dbus::Body values() const;
};

struct PortalLockdown {
    bool printing, save_to_disk, application_handlers, location, camera, microphone, sound_output;
    std::array<bool, 7> values() const;
};

struct PortalChoice {
    struct Option { std::string id, label; };
    std::string id, label, initial;
    std::vector<Option> options;
    bool accepts(std::string_view value) const;
};

struct PortalFilter {
    std::string name;
    std::vector<std::pair<std::uint32_t, std::string>> rules;
    dbus::Value value() const;
    bool operator==(const PortalFilter&) const = default;
};

struct PortalAccount {
    int wake_fd = -1;
    std::atomic<bool> done{false};
    bool failed = true;
    std::string id, name;
    static std::shared_ptr<PortalAccount> start(int wake_fd);
    ~PortalAccount();
};

struct PortalFiles {
    enum class Mode { open, save, save_multiple } mode = Mode::open;
    bool multiple = false, directory = false;
    std::string accept_label, current_name, current_folder, current_file;
    std::vector<std::string> names;
    std::vector<PortalFilter> filters;
    std::optional<PortalFilter> current_filter;
    PortalFiles(const dbus::Event& event, std::size_t& bytes);
    void snapshot(dbus::Body& fields) const;
    void results(const dbus::Value& input, dbus::Body& fields) const;
};

struct PortalDialog {
    enum class Kind { application, access, files, account, launcher, print, screenshot, color,
        background, wallpaper, usb, launcher_token } kind = Kind::application;
    std::uint64_t token = 0, revision = 1, request = 0;
    std::string path, app, parent, title, subtitle, body;
    std::string last_choice, content_type, uri, filename, activation_token;
    std::string deny_label, grant_label, icon;
    bool modal = true;
    std::vector<std::string> applications;
    std::vector<PortalChoice> choices;
    std::optional<PortalFiles> files;
    std::shared_ptr<PortalAccount> account_lookup;
    dbus::Value details{"a{sv}", dbus::Body{}};
    dbus::Value launcher_icon{"v", dbus::Body{}};
    bool editable_name = true;
    struct UsbDevice { std::string id; bool writable; };
    std::vector<UsbDevice> usb_devices;
    struct Print {
        enum class Phase { loading, choosing, printing } phase = Phase::loading;
        dbus::Value settings{"a{sv}", dbus::Body{}}, page{"a{sv}", dbus::Body{}};
        std::optional<PrintJob::Document> document;
        std::vector<Printer> printers;
    };
    std::optional<Print> print;
    explicit PortalDialog(const dbus::Event& event);
    dbus::Value snapshot() const;
    dbus::Value results(const dbus::Value& input) const;
};

struct Portal {
    Gui& gui;
    std::shared_ptr<PortalHandle> handle = std::make_shared<PortalHandle>();
    dbus::Connection bus;
    dbus::WaitSet bus_wait;
    std::size_t bus_offset = 0, stream_bytes = 0;
    std::string frontend;
    std::uint64_t frontend_query = 0, next_token = 0, revision = 0;
    std::uint32_t types = 0, available_devices = 0;
    struct Zone {
        int x, y, width, height;
        bool operator==(const Zone&) const = default;
    };
    std::vector<Zone> zones;
    std::uint32_t zone_set = 1;
    int fps = 30;
    bool changed = true, name_requested = false, pipewire_failed = false;
    std::vector<PortalSource> sources;
    std::vector<PortalSession> sessions;
    std::vector<PortalDialog> dialogs;
    logind::Connection login;
    logind::WaitSet login_wait;
    std::size_t login_offset = 0;
    std::vector<PortalInhibitor> inhibitors;
    std::vector<PortalNotification> notifications;
    struct Activation { std::uint64_t call, id; };
    std::vector<Activation> activations;
    std::vector<ActionResult> results;
    struct Failure { std::uint64_t id; std::string error; };
    std::vector<Failure> failures;
    std::vector<std::unique_ptr<PortalEmail>> emails;
    std::vector<std::unique_ptr<PrintJob>> print_jobs;
    ScreenshotStore screenshots;
    struct PrintToken {
        std::uint32_t id;
        std::string app;
        PrintJob::Options options;
        dbus::Clock::time_point deadline;
    };
    std::vector<PrintToken> print_tokens;
    std::uint32_t next_print_token = 0;
    std::uint32_t next_clipboard_serial = 0;
    bool monitor_dirty = false, screen_locked = false;
    std::uint32_t session_state = 1;
    PortalAppearance appearance;
    PortalLockdown restrictions;
    unsigned appearance_changed = 0;
    std::uint64_t background_revision = 0;
    WindowCatalog::Phase background_phase = WindowCatalog::Phase::stopped;
    pw_loop* loop = nullptr;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    spa_hook core_listener{};
    Portal(Gui& gui, int fps, std::string screenshot_directory, PortalAppearance appearance, PortalLockdown restrictions);
    ~Portal();
    void stop();
    bool stopped() const;
    void connect_pipewire();
    void close_session(std::size_t index, std::uint32_t response = 2, std::string_view error = {});
    std::expected<void, std::string> close_dialog(std::size_t index, std::uint32_t response = 2,
        dbus::Value results = {"a{sv}", dbus::Body{}});
    void refresh_sources();
    dbus::Body snapshot() const;
    void method(const dbus::Event& event);
    void choose(std::uint64_t token, std::uint64_t revision, const std::vector<std::string>& sources, std::uint32_t persistence);
    void dismiss(std::uint64_t token);
    void set_appearance(const PortalAppearance& next);
    void set_lockdown(const PortalLockdown& next);
    void settings_method(const dbus::Event& event);
    void screencast_method(const dbus::Event& event);
    PortalSession& create_session(const std::string& path, const std::string& app, PortalSession::Kind kind);
    void shortcuts_method(const dbus::Event& event);
    void input_method(const dbus::Event& event);
    void refresh_zones();
    void inhibit_method(const dbus::Event& event);
    void close_inhibitor(std::size_t index);
    void notification_method(const dbus::Event& event);
    std::uint64_t notification_action(std::uint64_t token, std::size_t action, std::string activation_token);
    void email_method(const dbus::Event& event);
    void close_email(PortalEmail& email);
    void print_method(const dbus::Event& event);
    void print_decision(PortalDialog& dialog, const dbus::Value& results);
    void dialog_method(const dbus::Event& event);
    void clipboard_method(const dbus::Event& event);
    void remote_method(const dbus::Event& event);
    void respond(std::uint64_t token, std::uint64_t revision, std::uint32_t code, const dbus::Value& results);
};

void register_portal(lua_State* lua);
void prepare_portal(Portal& portal, WaitSet& wait);
void read_portal(Portal& portal, const WaitSet& wait);
int dispatch_portal(Portal& portal);

}
