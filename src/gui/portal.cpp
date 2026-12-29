#include "../lua/dispatch.hpp"
#include "gui.hpp"
#include "portal.hpp"
#include "portal_dbus.hpp"
#include "portal_stream.hpp"
#include "session_lock.hpp"
#include <glib.h>
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <sys/random.h>
#include <unistd.h>

namespace hyprworks::lua {
using namespace portal_dbus;
namespace {

constexpr char frontend_name[] = "org.freedesktop.portal.Desktop";
constexpr char screencast[] = "org.freedesktop.impl.portal.ScreenCast";
constexpr char settings[] = "org.freedesktop.impl.portal.Settings";
constexpr char global_shortcuts[] = "org.freedesktop.impl.portal.GlobalShortcuts";
constexpr char input_capture[] = "org.freedesktop.impl.portal.InputCapture";
constexpr char inhibit[] = "org.freedesktop.impl.portal.Inhibit";
constexpr char remote_desktop[] = "org.freedesktop.impl.portal.RemoteDesktop";
constexpr char lockdown[] = "org.freedesktop.impl.portal.Lockdown";
constexpr char notification[] = "org.freedesktop.impl.portal.Notification";
constexpr char email[] = "org.freedesktop.impl.portal.Email";
constexpr std::string_view appearance_namespace = "org.freedesktop.appearance";
constexpr std::array appearance_keys{"color-scheme", "accent-color", "contrast", "reduced-motion"};
constexpr char session_interface[] = "org.freedesktop.impl.portal.Session";

Body response(std::uint32_t code) { return {number(code), dictionary({})}; }

std::optional<Value> restore_data(const Value& options, const std::string& app, std::optional<std::uint64_t> devices) {
    const auto* value = option(options, "restore_data", "(suv)");
    if (!value) return {};
    const auto& fields = items(*value);
    if (string(fields[0]) != "hyprworks" || integer(fields[1]) != 1) return {};
    const auto& data = items(fields[2]).front();
    if (data.signature != "a{sv}") return {};
    const auto* stored_app = option(data, "app_id", "s");
    if (!stored_app || string(*stored_app) != app) return {};
    const auto* outputs = option(data, "outputs", "as");
    if (!outputs || items(*outputs).size() > 4) return {};
    for (const auto& output : items(*outputs))
        if (string(output).empty() || string(output).size() > 255) return {};
    if (devices) {
        const auto* saved = option(data, "devices", "u");
        if (!saved || !integer(*saved) || (integer(*saved) & ~*devices)) return {};
    } else if (items(*outputs).empty()) return {};
    return data;
}

bool valid_barrier(const std::vector<Portal::Zone>& zones, const std::array<int, 4>& line) {
    const auto [x1, y1, x2, y2] = line;
    if ((x1 == x2) == (y1 == y2)) return false;
    const bool vertical = x1 == x2;
    const std::int64_t edge = vertical ? x1 : y1;
    const auto first = std::int64_t(vertical ? std::min(y1, y2) : std::min(x1, x2));
    const auto last = std::int64_t(vertical ? std::max(y1, y2) : std::max(x1, x2)) + 1;
    std::vector<std::int64_t> points{first, last};
    for (const auto& zone : zones) {
        const auto start = std::int64_t(vertical ? zone.y : zone.x);
        const auto end = start + (vertical ? zone.height : zone.width);
        if (start > first && start < last) points.push_back(start);
        if (end > first && end < last) points.push_back(end);
    }
    std::ranges::sort(points);
    for (std::size_t i = 1; i < points.size(); ++i) {
        if (points[i] == points[i - 1]) continue;
        bool before = false, after = false;
        for (const auto& zone : zones) {
            const auto start = std::int64_t(vertical ? zone.y : zone.x);
            const auto end = start + (vertical ? zone.height : zone.width);
            if (points[i - 1] < start || points[i - 1] >= end) continue;
            const auto low = std::int64_t(vertical ? zone.x : zone.y);
            const auto high = low + (vertical ? zone.width : zone.height);
            if (low < edge && high > edge) return false;
            before |= high == edge;
            after |= low == edge;
        }
        if (before == after) return false;
    }
    return true;
}

const hyprland_input_capture_v1_listener input_capture_listener{
    .eis_fd = [](void* data, hyprland_input_capture_v1*, int fd) {
        auto& input = *static_cast<PortalInput*>(data);
        if (input.fd >= 0 || input.connected) { close(fd); return; }
        input.fd = fd;
    },
    .disabled = [](void* data, hyprland_input_capture_v1*) {
        auto& input = *static_cast<PortalInput*>(data);
        protocol(input.owner.gui, [&] {
            input.enabled = false;
            input.activation.reset();
            for (auto& session : input.owner.sessions) if (session.path == input.path) session.clipboard.reset();
            require(input.owner.bus.emit(path, input_capture, "Disabled",
                {text(input.path, "o"), dictionary({})}, input.owner.frontend));
        });
    },
    .activated = [](void* data, hyprland_input_capture_v1*, std::uint32_t activation, wl_fixed_t x, wl_fixed_t y, std::uint32_t barrier) {
        auto& input = *static_cast<PortalInput*>(data);
        protocol(input.owner.gui, [&] {
            input.activation = activation;
            for (auto& session : input.owner.sessions)
                if (session.path == input.path && session.clipboard_granted)
                    session.clipboard = std::make_unique<PortalClipboard>(input.owner, input.path);
            require(input.owner.bus.emit(path, input_capture, "Activated", {text(input.path, "o"),
                dictionary({{"activation_id", number(activation)}, {"barrier_id", number(barrier)},
                    {"cursor_position", {"(dd)", Body{{"d", wl_fixed_to_double(x)}, {"d", wl_fixed_to_double(y)}}}}})},
                input.owner.frontend));
        });
    },
    .deactivated = [](void* data, hyprland_input_capture_v1*, std::uint32_t activation) {
        auto& input = *static_cast<PortalInput*>(data);
        protocol(input.owner.gui, [&] {
            input.activation.reset();
            for (auto& session : input.owner.sessions) if (session.path == input.path) session.clipboard.reset();
            require(input.owner.bus.emit(path, input_capture, "Deactivated", {text(input.path, "o"),
                dictionary({{"activation_id", number(activation)}})}, input.owner.frontend));
        });
    },
};

}

Body PortalAppearance::values() const {
    return {number(color_scheme), {"(ddd)", Body{{"d", accent[0]}, {"d", accent[1]}, {"d", accent[2]}}},
        number(contrast), number(reduced_motion)};
}

PortalInput::PortalInput(Portal& owner, std::string path) : owner(owner), path(std::move(path)) {
    if (!owner.gui.input_capture_manager) throw std::runtime_error("compositor input capture is unavailable");
    native = hyprland_input_capture_manager_v1_create_session(owner.gui.input_capture_manager, this->path.c_str());
    if (!native) throw std::runtime_error("cannot create input capture session");
    hyprland_input_capture_v1_add_listener(native, &input_capture_listener, this);
}

PortalInput::~PortalInput() {
    if (connect_request) (void)owner.bus.error(connect_request, "org.freedesktop.portal.Error.Failed", "Input capture session closed");
    if (fd >= 0) close(fd);
    hyprland_input_capture_v1_destroy(native);
}

Portal::Portal(Gui& gui, int fps, std::string directory, PortalAppearance appearance, PortalLockdown restrictions)
    : gui(gui), fps(fps), screenshots(std::move(directory)), appearance(appearance), restrictions(restrictions) {
    sessions.reserve(8);
    dialogs.reserve(16);
    inhibitors.reserve(16);
    notifications.reserve(32); activations.reserve(16); results.reserve(16); failures.reserve(32);
    ssize_t count;
    do { count = getrandom(&next_token, sizeof(next_token), 0); } while (count < 0 && errno == EINTR);
    if (count != sizeof(next_token)) throw std::runtime_error("cannot allocate portal identity namespace");
    next_token >>= 1;
    require(bus.start(false));
    require(bus.export_interface(path, screencast,
        {{"CreateSession", "oosa{sv}", "ua{sv}"}, {"SelectSources", "oosa{sv}", "ua{sv}"},
         {"Start", "oossa{sv}", "ua{sv}"}}, {},
        {{"version", number(6), true}, {"AvailableSourceTypes", number(0), false},
         {"AvailableCursorModes", number(3), true}}));
    require(bus.export_interface(path, settings,
        {{"Read", "ss", "v"}, {"ReadAll", "as", "a{sa{sv}}"}}, {{"SettingChanged", "ssv"}},
        {{"version", number(1), true}}));
    require(bus.export_interface(path, app_chooser,
        {{"ChooseApplication", "ossasa{sv}", "ua{sv}"}, {"UpdateChoices", "oas", ""}}, {},
        {{"version", number(2), true}}));
    require(bus.export_interface(path, access_dialog, {{"AccessDialog", "osssssa{sv}", "ua{sv}"}}, {}, {}));
    require(bus.export_interface(path, file_chooser,
        {{"OpenFile", "osssa{sv}", "ua{sv}"}, {"SaveFile", "osssa{sv}", "ua{sv}"}, {"SaveFiles", "osssa{sv}", "ua{sv}"}},
        {}, {{"version", number(4), true}}));
    require(bus.export_interface(path, global_shortcuts,
        {{"CreateSession", "oosa{sv}", "ua{sv}"}, {"BindShortcuts", "ooa(sa{sv})sa{sv}", "ua{sv}"},
         {"ListShortcuts", "oo", "ua{sv}"}},
        {{"Activated", "osta{sv}"}, {"Deactivated", "osta{sv}"}, {"ShortcutsChanged", "oa(sa{sv})"}},
        {{"version", number(1), true}}));
    require(bus.export_interface(path, input_capture,
        {{"CreateSession2", "osa{sv}", "a{sv}"},
         {"Start", "oossa{sv}", "ua{sv}"}, {"GetZones", "oosa{sv}", "ua{sv}"},
         {"SetPointerBarriers", "oosa{sv}aa{sv}u", "ua{sv}"}, {"Enable", "osa{sv}", "ua{sv}"},
         {"Disable", "osa{sv}", "ua{sv}"}, {"Release", "osa{sv}", "ua{sv}"}, {"ConnectToEIS", "osa{sv}", "h"}},
        {{"Activated", "oa{sv}"}, {"Deactivated", "oa{sv}"}, {"Disabled", "oa{sv}"}, {"ZonesChanged", "oa{sv}"}},
        {{"version", number(2), true}, {"SupportedCapabilities", number(gui.input_capture_manager ? 3 : 0), false}}));
    require(bus.export_interface(path, inhibit,
        {{"Inhibit", "ossua{sv}", ""}, {"CreateMonitor", "ooss", "u"}, {"QueryEndResponse", "o", ""}},
        {{"StateChanged", "oa{sv}"}}, {}));
    (void)login.start();
    require(bus.export_interface(path, account, {{"GetUserInformation", "ossa{sv}", "ua{sv}"}}, {},
        {{"version", number(1), true}}));
    require(bus.export_interface(path, launcher,
        {{"PrepareInstall", "osssva{sv}", "ua{sv}"}, {"RequestInstallToken", "sa{sv}", "u"}}, {},
        {{"version", number(1), true}, {"SupportedLauncherTypes", number(3), true}}));
    require(bus.export_interface(path, background,
        {{"GetAppState", "", "a{sv}"}, {"NotifyBackground", "oss", "ua{sv}"}},
        {{"RunningApplicationsChanged", ""}}, {}));
    require(bus.export_interface(path, wallpaper, {{"SetWallpaperURI", "osssa{sv}", "u"}}, {}, {}));
    require(bus.export_interface(path, usb, {{"AcquireDevices", "ossa(sa{sv}a{sv})a{sv}", "ua{sv}"}}, {},
        {{"version", number(1), true}}));
    require(bus.export_interface(path, clipboard,
        {{"RequestClipboard", "oa{sv}", ""}, {"SetSelection", "oa{sv}", ""}, {"SelectionWrite", "ou", "h"},
         {"SelectionWriteDone", "oub", ""}, {"SelectionRead", "os", "h"}},
        {{"SelectionOwnerChanged", "oa{sv}"}, {"SelectionTransfer", "osu"}},
        {{"version", number(1), true}}));
    require(bus.export_interface(path, remote_desktop,
        {{"CreateSession", "oosa{sv}", "ua{sv}"}, {"SelectDevices", "oosa{sv}", "ua{sv}"},
         {"Start", "oossa{sv}", "ua{sv}"}, {"ConnectToEIS", "osa{sv}", "h"}}, {},
        {{"version", number(2), true}, {"AvailableDeviceTypes", number(0), false}}));
    std::vector<dbus::Property> properties;
    for (std::size_t i = 0; i < lockdown_keys.size(); ++i)
        properties.push_back({lockdown_keys[i], {"b", restrictions[i]}, false});
    require(bus.export_interface(path, lockdown, {}, {}, properties));
    require(bus.export_interface(path, notification,
        {{"AddNotification", "ssa{sv}", ""}, {"RemoveNotification", "ss", ""}}, {{"ActionInvoked", "sssav"}},
        {{"version", number(1), true}}));
    require(bus.export_interface(path, email, {{"ComposeEmail", "ossa{sv}", "ua{sv}"}}, {},
        {{"version", number(4), true}}));
    require(bus.export_interface(path, printing,
        {{"PreparePrint", "osssa{sv}a{sv}a{sv}", "ua{sv}"}, {"Print", "osssha{sv}", "ua{sv}"}}, {},
        {{"version", number(3), true}}));
    require(bus.export_interface(path, screenshot,
        {{"Screenshot", "ossa{sv}", "ua{sv}"}, {"PickColor", "ossa{sv}", "ua{sv}"}}, {},
        {{"version", number(3), true}, {"AvailableTargets", number(0), false}}));
    require(bus.subscribe(std::string("type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='") + frontend_name + "'"));
    frontend_query = require(bus.call({"org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "GetNameOwner", {text(frontend_name)}}));
    start_windows(gui);
    emails.reserve(4);
    print_jobs.reserve(4); print_tokens.reserve(16);
    handle->portal = this;
}

Portal::~Portal() {
    stop();
    print_jobs.clear();
}

void Portal::stop() {
    if (handle->closed) return;
    handle->closed = true;
    handle->portal = nullptr;
    ++handle->generation;
    unref(gui.owner.lua, handle->on_change); unref(gui.owner.lua, handle->handle);
    while (!sessions.empty()) close_session(0, 1);
    pipewire.reset();
    while (!dialogs.empty()) (void)close_dialog(0, 1);
    while (!inhibitors.empty()) close_inhibitor(0);
    for (auto& item : emails) close_email(*item);
    emails.clear();
    for (auto& job : print_jobs) job->cancel();
    for (auto& job : screenshots.jobs) job->cancelled = true;
    notifications.clear(); activations.clear(); results.clear(); print_tokens.clear();
    login.stop();
    bus.stop();
}

bool Portal::stopped() const {
    return std::ranges::all_of(print_jobs, [](const auto& job) { return job->done.load(std::memory_order_acquire); }) &&
        std::ranges::all_of(screenshots.jobs, [](const auto& job) { return job->done.load(std::memory_order_acquire); });
}

void Portal::input_capture_changed(bool available) {
    if (!available) {
        for (std::size_t i = sessions.size(); i-- > 0;)
            if (sessions[i].kind == PortalSession::Kind::input) close_session(i);
    }
    if (!handle->closed && !bus.set_property(path, input_capture, "SupportedCapabilities", number(available ? 3 : 0)))
        gui.error = "cannot publish input capture capabilities";
}

void Portal::global_removed(std::uint32_t name) {
    if (name == gui.input_capture_manager_name) input_capture_changed(false);
    for (auto& session : sessions) {
        if (session.remote && (name == gui.virtual_keyboard_name || name == gui.virtual_pointer_name || name == session.remote->seat))
            session.remote->failed = true;
        if (session.clipboard && (name == gui.data_control_name || name == session.clipboard->seat))
            session.clipboard->failed = true;
    }
}

void Portal::close_email(PortalEmail& email) {
    email.launch.cancel();
    if (!email.request) return;
    (void)bus.reply(email.request, response(1)); email.request = 0;
    (void)bus.unexport(email.path, request_interface);
}

void Portal::close_inhibitor(std::size_t index) {
    const auto& inhibitor = inhibitors[index];
    if (inhibitor.action) {
        if (inhibitor.acquired) (void)login.release(inhibitor.action);
        else (void)login.cancel(inhibitor.action);
    }
    if (inhibitor.request) (void)bus.error(inhibitor.request, "org.freedesktop.portal.Error.Cancelled", "Inhibitor closed");
    (void)bus.unexport(inhibitor.path, request_interface);
    inhibitors.erase(inhibitors.begin() + static_cast<std::ptrdiff_t>(index));
    changed = true;
}

void Portal::close_session(std::size_t index, std::uint32_t code, std::string_view error) {
    auto& session = sessions[index];
    if (!error.empty()) {
        if (failures.size() == 32) failures.erase(failures.begin());
        failures.push_back({session.token, std::string(error)});
    }
    if (session.request) (void)bus.reply(session.request, response(code));
    if (!session.request_path.empty()) (void)bus.unexport(session.request_path, request_interface);
    (void)bus.emit(session.path, session_interface, "Closed", {}, frontend);
    (void)bus.unexport(session.path, session_interface);
    sessions.erase(sessions.begin() + static_cast<std::ptrdiff_t>(index));
    changed = true;
}

void Portal::refresh_sources() {
    const auto devices = gui.seats.empty() ? 0U : (gui.virtual_keyboard ? 1U : 0U) | (gui.virtual_pointer ? 2U : 0U);
    if (devices != available_devices) {
        require(bus.set_property(path, remote_desktop, "AvailableDeviceTypes", number(devices)));
        available_devices = devices;
    }
    const bool outputs = gui.capture_manager && gui.output_capture_manager;
    const bool windows = gui.capture_manager && gui.windows->capture_sources;
    const auto available = (outputs ? 1U : 0U) | (windows ? 2U : 0U);
    if (available == types && !gui.outputs_pending && !gui.windows->change_pending && !gui.windows->targets_changed) return;
    gui.windows->targets_changed = false;
    std::vector<PortalSource> next;
    std::size_t text_bytes = 0;
    const auto add = [&](PortalSource source) {
        const auto bytes = source.id.size() + source.title.size() + source.app_id.size();
        if (next.size() == 512 || bytes > 2 * 1024 * 1024 - text_bytes) return;
        text_bytes += bytes;
        next.push_back(std::move(source));
    };
    if (outputs) {
        for (const auto& output : gui.outputs) if (output->ready)
            add({"output:" + std::to_string(output->id), output->state.description.empty() ? output->state.name : output->state.description,
                {}, {}, 1, output->id, output->state.x, output->state.y, output->state.width, output->state.height});
    }
    if (windows && gui.windows->records) {
        for (const auto& window : *gui.windows->records) {
            if (next.size() == 512) break;
            if (!window.mapped) continue;
            if (std::ranges::none_of(gui.windows->targets, [&](const auto& target) { return target->id == window.capture_id; })) continue;
            add({"window:" + window.id, window.title, window.id, window.app_class, 2, 0, 0, 0, window.width, window.height});
        }
    }
    if (available != types) {
        require(bus.set_property(path, screencast, "AvailableSourceTypes", number(available)));
        require(bus.set_property(path, screenshot, "AvailableTargets", number(((available & 1) ? 5U : 0U) | ((available & 2) ? 10U : 0U))));
        types = available;
    }
    if (next == sources) return;
    if (revision == UINT64_MAX) throw std::runtime_error("portal source revisions exhausted");
    ++revision; sources = std::move(next); changed = true;
}

Value Portal::session_snapshot() const {
    Body records;
    records.reserve(sessions.size());
    for (const auto& session : sessions) {
        static const char* phases[] = {"created", "selected", "choosing", "starting", "streaming"};
        static const char* kinds[] = {"screen", "shortcuts", "input", "monitor", "remote"};
        records.push_back(dictionary({{"id", number(session.token, "t")}, {"app_id", text(session.app)},
            {"kind", text(kinds[static_cast<unsigned>(session.kind)])},
            {"revision", number(1, "t")}, {"capabilities", number(session.types)},
            {"session_path", text(session.path)}, {"request_path", text(session.request_path)},
            {"parent_window", text(session.parent)}, {"phase", text(phases[static_cast<unsigned>(session.phase)])},
            {"types", number(session.types)}, {"multiple", {"b", session.multiple}},
            {"clipboard_requested", {"b", session.clipboard_requested}},
            {"persist_mode", number(session.requested_persistence)}}));
        if (session.restore_data) add_field(std::get<Body>(records.back().data), "restore_data", *session.restore_data);
        if (session.requested_devices) add_field(std::get<Body>(records.back().data), "devices", number(*session.requested_devices));
    }
    return {"aa{sv}", std::move(records)};
}

Value Portal::request_snapshot() const {
    Body pending;
    pending.reserve(dialogs.size() + inhibitors.size() + notifications.size());
    for (const auto& dialog : dialogs) pending.push_back(dialog.snapshot());
    for (const auto& inhibitor : inhibitors) pending.push_back(dictionary({
        {"id", number(inhibitor.token, "t")}, {"kind", text("inhibitor")}, {"app_id", text(inhibitor.app)},
        {"request_path", text(inhibitor.path)}, {"reason", text(inhibitor.reason)},
        {"flags", number(inhibitor.flags)}, {"acquired", {"b", inhibitor.acquired}}}));
    for (const auto& notification : notifications) pending.push_back(notification.snapshot());
    return {"aa{sv}", std::move(pending)};
}

void Portal::method(const dbus::Event& event) {
    if (frontend.empty() || event.sender != frontend) throw std::runtime_error("caller does not own the desktop portal name");
    if (event.interface == settings) settings_method(event);
    else if (event.interface == global_shortcuts) shortcuts_method(event);
    else if (event.interface == input_capture) input_method(event);
    else if (event.interface == clipboard) clipboard_method(event);
    else if (event.interface == remote_desktop) remote_method(event);
    else if (event.interface == inhibit) inhibit_method(event);
    else if (event.interface == notification) notification_method(event);
    else if (event.interface == email) email_method(event);
    else if (event.interface == printing) print_method(event);
    else if (event.interface == app_chooser || event.interface == access_dialog || event.interface == file_chooser ||
        event.interface == account || event.interface == launcher || event.interface == screenshot ||
        event.interface == background || event.interface == wallpaper || event.interface == usb) dialog_method(event);
    else if (event.interface == request_interface || event.interface == session_interface) {
        const bool request = event.interface == request_interface;
        for (std::size_t i = 0; i < sessions.size(); ++i) {
            if ((request ? sessions[i].request_path : sessions[i].path) == event.path) {
                require(bus.reply(event.id, {}));
                close_session(i, 1);
                return;
            }
        }
        for (std::size_t i = 0; i < dialogs.size(); ++i) {
            if (dialogs[i].path == event.path) {
                require(bus.reply(event.id, {}));
                (void)close_dialog(i, 1);
                return;
            }
        }
        for (std::size_t i = 0; i < inhibitors.size(); ++i) if (inhibitors[i].path == event.path) {
            require(bus.reply(event.id, {})); close_inhibitor(i); return;
        }
        for (auto& email : emails) if (email->request && email->path == event.path) {
            require(bus.reply(event.id, {})); close_email(*email); return;
        }
        throw std::runtime_error("portal handle is closed");
    } else if (event.interface == screencast) screencast_method(event);
    else throw std::runtime_error("unsupported portal interface");
}

void Portal::set_appearance(const PortalAppearance& next) {
    const std::array changes{next.color_scheme != appearance.color_scheme, next.accent != appearance.accent,
        next.contrast != appearance.contrast, next.reduced_motion != appearance.reduced_motion};
    appearance = next;
    for (unsigned i = 0; i < changes.size(); ++i)
        if (changes[i]) appearance_changed |= 1U << i;
    changed |= appearance_changed != 0;
}

void Portal::set_lockdown(const PortalLockdown& next) {
    for (std::size_t i = 0; i < lockdown_keys.size(); ++i) {
        if (restrictions[i] == next[i]) continue;
        require(bus.set_property(path, lockdown, lockdown_keys[i], {"b", next[i]}));
        restrictions[i] = next[i];
        changed = true;
    }
}

void Portal::dismiss(std::uint64_t token) {
    const auto notification = std::ranges::find(notifications, token, &PortalNotification::token);
    if (notification != notifications.end()) {
        notifications.erase(notification); changed = true; return;
    }
    const auto inhibitor = std::ranges::find(inhibitors, token, &PortalInhibitor::token);
    if (inhibitor != inhibitors.end()) {
        close_inhibitor(static_cast<std::size_t>(inhibitor - inhibitors.begin()));
        return;
    }
    const auto dialog = std::ranges::find(dialogs, token, &PortalDialog::token);
    if (dialog != dialogs.end()) {
        require(close_dialog(static_cast<std::size_t>(dialog - dialogs.begin()), 1));
        return;
    }
    const auto found = std::ranges::find(sessions, token, &PortalSession::token);
    if (found == sessions.end()) throw std::runtime_error("portal request is no longer active");
    close_session(static_cast<std::size_t>(found - sessions.begin()), 1);
}

void Portal::choose(std::uint64_t token, std::uint64_t source_revision, const std::vector<std::string>& selected, std::uint32_t persistence) {
    const auto found = std::ranges::find(sessions, token, &PortalSession::token);
    if (found == sessions.end()) throw std::runtime_error("portal request is no longer active");
    if (found->kind != PortalSession::Kind::screen)
        throw std::runtime_error("choose requires a screen-sharing session; use respond for remote desktop");
    start_streams(*found, source_revision, selected, persistence);
}

void Portal::start_streams(PortalSession& session, std::uint64_t source_revision,
                           const std::vector<std::string>& selected, std::uint32_t persistence) {
    if (session.phase != PortalSession::Phase::choosing || source_revision != revision)
        throw std::runtime_error("selection is stale; refresh the source list");
    if ((selected.empty() && session.kind == PortalSession::Kind::screen) || selected.size() > (session.multiple ? 4U : 1U))
        throw std::runtime_error("select one source, or up to four when multiple sources are allowed");
    if (persistence > session.requested_persistence) throw std::runtime_error("persistence exceeds the application's request");
    std::vector<const PortalSource*> chosen;
    std::vector<std::string> restore_outputs;
    for (const auto& choice : selected) {
        const auto source = std::ranges::find(sources, choice, &PortalSource::id);
        if (source == sources.end() || !(session.types & source->type)) throw std::runtime_error("source is unavailable");
        if (session.kind == PortalSession::Kind::remote && source->type != 1)
            throw std::runtime_error("remote desktop sharing requires monitor sources");
        if (!std::ranges::contains(chosen, &*source)) chosen.push_back(&*source);
    }
    if (persistence) for (const auto* source : chosen) {
        if (source->type != 1) throw std::runtime_error("persistent screen sharing requires monitor sources");
        const auto output = std::ranges::find_if(gui.outputs, [&](const auto& value) { return value->id == source->output; });
        if (output == gui.outputs.end() || (*output)->state.name.empty()) throw std::runtime_error("monitor identity is unavailable");
        restore_outputs.push_back((*output)->state.name);
    }
    if (!chosen.empty()) connect_pipewire();
    std::vector<std::unique_ptr<PortalStream>> streams;
    for (const auto* source : chosen)
        streams.push_back(std::make_unique<PortalStream>(*this, *source, session.cursor == 2));
    session.streams = std::move(streams); session.phase = PortalSession::Phase::starting;
    session.persistence = persistence; session.restore_outputs = std::move(restore_outputs);
    changed = true;
}

void Portal::finish_start(PortalSession& session) {
    session.request = 0;
    require(bus.unexport(session.request_path, request_interface));
    session.request_path.clear();
    session.phase = PortalSession::Phase::streaming;
    changed = true;
}

void Portal::settings_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    const auto values = appearance.values();
    if (event.member == "Read") {
        for (std::size_t i = 0; i < appearance_keys.size(); ++i)
            if (string(args[0]) == appearance_namespace && string(args[1]) == appearance_keys[i]) {
                require(bus.reply(event.id, {{"v", Body{values[i]}}})); return;
            }
        require(bus.error(event.id, "org.freedesktop.portal.Error.NotFound", "Requested setting not found"));
        return;
    }
    const auto& patterns = items(args[0]);
    const bool matches = patterns.empty() || std::ranges::any_of(patterns, [](const auto& value) {
        const std::string_view pattern = string(value);
        return pattern.empty() || pattern == appearance_namespace ||
            (pattern.ends_with('*') && appearance_namespace.starts_with(pattern.substr(0, pattern.size() - 1)));
    });
    Body namespaces;
    if (matches) {
        Body entries;
        for (std::size_t i = 0; i < appearance_keys.size(); ++i)
            entries.push_back({"{sv}", Body{text(appearance_keys[i]), {"v", Body{values[i]}}}});
        namespaces.push_back({"{sa{sv}}", Body{text(std::string(appearance_namespace)), {"a{sv}", std::move(entries)}}});
    }
    require(bus.reply(event.id, {{"a{sa{sv}}", std::move(namespaces)}}));
}

void Portal::respond(std::uint64_t token, std::uint64_t decision_revision, std::uint32_t code, const Value& input) {
    const auto session = std::ranges::find(sessions, token, &PortalSession::token);
    if (session == sessions.end()) return respond_dialog(token, decision_revision, code, input);
    if (session->kind != PortalSession::Kind::remote && session->kind != PortalSession::Kind::input)
        throw std::runtime_error("session does not accept a portal response");
    if (session->phase != PortalSession::Phase::choosing || decision_revision != 1)
        throw std::runtime_error("portal session decision is stale");
    if (code) return close_session(static_cast<std::size_t>(session - sessions.begin()), code);

    const auto* clipboard = option(input, "clipboard_enabled", "b");
    const bool enabled = clipboard && std::get<bool>(clipboard->data);
    if (enabled && (!session->clipboard_requested || !gui.data_control))
        throw std::runtime_error("clipboard access was not requested or is unavailable");
    if (session->kind == PortalSession::Kind::input) {
        auto capture = std::make_unique<PortalInput>(*this, session->path);
        require(bus.reply(session->request, {number(0), dictionary({{"capabilities", number(session->types)},
            {"clipboard_enabled", {"b", enabled}}})}));
        session->clipboard_granted = enabled;
        session->input = std::move(capture);
        finish_start(*session);
        return;
    }

    if (screen_locked || (gui.session_lock && gui.session_lock->active()))
        throw std::runtime_error("remote desktop is unavailable while the session is locked");
    const auto* devices = option(input, "devices", "u");
    if (!devices || !integer(*devices) || (integer(*devices) & ~*session->requested_devices))
        throw std::runtime_error("remote desktop decision must select requested devices");
    std::vector<std::string> selected;
    if (const auto* sources = option(input, "sources", "as"))
        for (const auto& source : items(*sources)) selected.push_back(string(source));
    const auto* source_revision = option(input, "source_revision", "t");
    if (!selected.empty() && !source_revision) throw std::runtime_error("remote desktop selection requires a source revision");
    const auto* persistence = option(input, "persist_mode", "u");
    auto remote = std::make_unique<PortalRemote>(*this, static_cast<std::uint32_t>(integer(*devices)));
    start_streams(*session, source_revision ? integer(*source_revision) : revision, selected,
        persistence ? static_cast<std::uint32_t>(integer(*persistence)) : 0);
    session->remote = std::move(remote);
    session->clipboard_granted = enabled;
}

PortalSession& Portal::create_session(const std::string& session_path, const std::string& app, PortalSession::Kind kind) {
    if (!session_path.starts_with("/org/freedesktop/portal/desktop/session/") ||
        session_path.size() > 1024 || app.size() > 255)
        throw std::runtime_error("invalid portal session identity");
    if (sessions.size() >= 8 || next_token == UINT64_MAX) throw std::runtime_error("portal session capacity reached");
    PortalSession session;
    session.kind = kind; session.path = session_path; session.app = app; session.token = ++next_token;
    require(bus.export_interface(session_path, session_interface, {{"Close", "", ""}}, {{"Closed", ""}},
        {{"version", number(1), true}}));
    sessions.push_back(std::move(session)); changed = true;
    return sessions.back();
}

Value PortalSession::Shortcuts::value() const {
    Body values;
    for (const auto& shortcut : bindings)
        values.push_back({"(sa{sv})", Body{text(shortcut.id), dictionary({
            {"description", text(shortcut.description)}, {"trigger_description", text(shortcut.trigger_description)}})}});
    return {"a(sa{sv})", std::move(values)};
}

void Portal::refresh_zones() {
    std::vector<Zone> next;
    for (const auto& output : gui.outputs) {
        if (!output->ready || !output->state.logical) continue;
        const auto& state = output->state;
        next.push_back({state.x, state.y, state.width, state.height});
    }
    if (next == zones) return;
    if (zone_set == UINT32_MAX) throw std::runtime_error("input capture zone generations exhausted");
    const auto old_set = zone_set++;
    zones = std::move(next);
    for (auto& session : sessions) if (session.input) {
        auto& input = *session.input;
        hyprland_input_capture_v1_disable(input.native); input.enabled = false;
        input.activation.reset(); session.clipboard.reset();
        hyprland_input_capture_v1_clear_barriers(input.native);
        require(bus.emit(path, input_capture, "ZonesChanged",
            {text(session.path, "o"), dictionary({{"zone_set", number(old_set)}})}, frontend));
    }
}

void Portal::inhibit_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    if (event.member == "CreateMonitor") {
        auto& session = create_session(string(args[1]), string(args[2]), PortalSession::Kind::monitor);
        const auto replied = bus.reply(event.id, {number(0)});
        if (!replied) { close_session(sessions.size() - 1); require(replied); }
        session.phase = PortalSession::Phase::streaming; monitor_dirty = true;
        return;
    }
    if (event.member == "QueryEndResponse") {
        const auto found = std::ranges::find(sessions, string(args[0]), &PortalSession::path);
        if (found == sessions.end() || found->kind != PortalSession::Kind::monitor)
            throw std::runtime_error("unknown session monitor");
        require(bus.reply(event.id, {}));
        return;
    }
    if (inhibitors.size() == 16 || next_token == UINT64_MAX) throw std::runtime_error("portal inhibitor capacity reached");
    std::size_t bytes = 0;
    PortalInhibitor inhibitor;
    inhibitor.path = dialog_text(args[0], bytes, 1024);
    inhibitor.app = dialog_text(args[1], bytes, 255);
    if (!inhibitor.path.starts_with("/org/freedesktop/portal/desktop/request/"))
        throw std::runtime_error("invalid inhibitor request identity");
    inhibitor.flags = static_cast<std::uint32_t>(integer(args[3]));
    if (!inhibitor.flags || (inhibitor.flags & ~15U)) throw std::runtime_error("invalid inhibition flags");
    inhibitor.reason = dialog_option(args[4], "reason", bytes);
    inhibitor.token = ++next_token; inhibitor.request = event.id;
    std::string what;
    if (inhibitor.flags & 4) what = "sleep";
    if (inhibitor.flags & 8) what += what.empty() ? "idle" : ":idle";
    require(bus.export_interface(inhibitor.path, request_interface, {{"Close", "", ""}}, {}, {}));
    try {
        if (!what.empty()) inhibitor.action = require(login.inhibit(what, inhibitor.app.empty() ? "Portal application" : inhibitor.app,
            inhibitor.reason.empty() ? "Application requested inhibition" : inhibitor.reason, "block"));
        else {
            require(bus.reply(event.id, {})); inhibitor.request = 0; inhibitor.acquired = true;
        }
    } catch (...) { (void)bus.unexport(inhibitor.path, request_interface); throw; }
    inhibitors.push_back(std::move(inhibitor)); changed = true;
}

void Portal::notification_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    const auto found = std::ranges::find_if(notifications, [&](const auto& old) {
        return old.app == string(args[0]) && old.id == string(args[1]);
    });
    if (event.member == "RemoveNotification") {
        require(bus.reply(event.id, {}));
        if (found != notifications.end()) { notifications.erase(found); changed = true; }
        return;
    }
    if ((found == notifications.end() && notifications.size() == 32) || next_token == UINT64_MAX)
        throw std::runtime_error("portal notification capacity reached");
    PortalNotification next(event);
    next.token = ++next_token;
    require(bus.reply(event.id, {}));
    if (found == notifications.end()) notifications.push_back(std::move(next));
    else *found = std::move(next);
    changed = true;
}

std::uint64_t Portal::notification_action(std::uint64_t notification_token, std::size_t index, std::string token) {
    const auto found = std::ranges::find(notifications, notification_token, &PortalNotification::token);
    if (found == notifications.end() || index >= found->actions.size())
        throw std::runtime_error("notification action is stale");
    if (token.size() > 4096 || token.contains('\0') ||
        !g_utf8_validate(token.data(), static_cast<gssize>(token.size()), nullptr))
        throw std::runtime_error("invalid activation token");
    if (activations.size() + results.size() >= 16 || next_token == UINT64_MAX)
        throw std::runtime_error("notification activation limit reached; consume completed results");
    const auto id = ++next_token;
    auto platform = dictionary({});
    if (!token.empty()) add_field(std::get<Body>(platform.data), "activation-token", text(token));
    const auto& action = found->actions[index];
    if (action.id.starts_with("app.")) {
        std::string app_path = "/" + found->app;
        for (auto& character : app_path) {
            if (character == '.') character = '/';
            else if (character == '-') character = '_';
        }
        const auto call = require(bus.call({found->app, app_path, "org.freedesktop.Application", "ActivateAction",
            {text(action.id.substr(4)), {"av", action.parameter}, std::move(platform)}}));
        activations.push_back({call, id});
    } else {
        auto parameters = action.parameter;
        parameters.push_back({"v", Body{std::move(platform)}});
        require(bus.emit(path, notification, "ActionInvoked",
            {text(found->app), text(found->id), text(action.id), {"av", std::move(parameters)}}, frontend));
        results.push_back({id, ActionOutcome::acknowledged, false, {}});
    }
    changed = true;
    return id;
}

void Portal::email_method(const dbus::Event& event) {
    if (emails.size() == 4) throw std::runtime_error("mail launch capacity reached");
    auto pending = std::make_unique<PortalEmail>();
    std::size_t bytes = 0;
    pending->path = dialog_text(event.arguments[0], bytes, 1024);
    if (!pending->path.starts_with("/org/freedesktop/portal/desktop/request/"))
        throw std::runtime_error("invalid mail request identity");
    const auto& options = event.arguments.back();
    const auto* attachments = option(options, "attachments", "as");
    const auto* attachment_fds = option(options, "attachment_fds", "ah");
    if ((attachments && !items(*attachments).empty()) || (attachment_fds && !items(*attachment_fds).empty())) {
        require(bus.error(event.id, "org.freedesktop.portal.Error.NotSupported", "Email attachments are not supported"));
        return;
    }
    std::string uri = "mailto:";
    const auto escape = [](const std::string& value) {
        std::unique_ptr<char, decltype(&g_free)> encoded(g_uri_escape_string(value.c_str(), nullptr, false), g_free);
        if (!encoded) throw std::runtime_error("cannot encode mail parameter");
        return std::string(encoded.get());
    };
    const auto address = dialog_option(options, "address", bytes);
    if (!address.empty()) uri += escape(address);
    if (const auto* values = option(options, "addresses", "as")) {
        if (items(*values).size() > 64) throw std::runtime_error("mail recipient limit reached");
        for (const auto& value : items(*values)) {
            if (uri.size() > 7) uri += ',';
            uri += escape(dialog_text(value, bytes));
        }
    }
    uri += "?subject=" + escape(dialog_option(options, "subject", bytes));
    uri += "&body=" + escape(dialog_option(options, "body", bytes));
    for (const auto* name : {"cc", "bcc"}) {
        const auto* values = option(options, name, "as");
        if (!values) continue;
        if (items(*values).size() > 64) throw std::runtime_error("mail parameter list limit reached");
        for (const auto& value : items(*values)) {
            uri += "&" + std::string(name) + "=" + escape(dialog_text(value, bytes));
        }
    }
    const auto token = dialog_option(options, "activation_token", bytes);
    require(bus.export_interface(pending->path, request_interface, {{"Close", "", ""}}, {}, {}));
    const auto launched = pending->launch.start({hyprworks::native::LaunchKind::uri, uri, {}, {}, token});
    if (!launched) {
        (void)bus.unexport(pending->path, request_interface);
        require(launched);
    }
    pending->request = event.id;
    emails.push_back(std::move(pending));
}

void Portal::input_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    if (event.member == "CreateSession2") {
        if (!gui.input_capture_manager) throw std::runtime_error("compositor input capture is unavailable");
        create_session(string(args[0]), string(args[1]), PortalSession::Kind::input);
        const auto replied = bus.reply(event.id, {dictionary({})});
        if (!replied) { close_session(sessions.size() - 1); require(replied); }
        return;
    }
    if (event.member == "Start") {
        if (!gui.input_capture_manager) throw std::runtime_error("compositor input capture is unavailable");
        std::size_t bytes = 0;
        const auto& request_path = dialog_text(args[0], bytes, 1024);
        if (!request_path.starts_with("/org/freedesktop/portal/desktop/request/"))
            throw std::runtime_error("invalid input capture request identity");
        auto parent = dialog_text(args[3], bytes, 4096);
        const auto* capabilities = option(args[4], "capabilities", "u");
        if (!capabilities || !(integer(*capabilities) & 3)) throw std::runtime_error("input capture requires supported capabilities");
        const auto found = std::ranges::find(sessions, string(args[1]), &PortalSession::path);
        if (found == sessions.end() || found->kind != PortalSession::Kind::input || found->app != string(args[2]) ||
            found->phase != PortalSession::Phase::created) throw std::runtime_error("input capture session is not ready to start");
        require(bus.export_interface(request_path, request_interface, {{"Close", "", ""}}, {}, {}));
        found->request_path = request_path; found->request = event.id; found->parent = std::move(parent);
        found->types = static_cast<std::uint32_t>(integer(*capabilities)) & 3;
        found->phase = PortalSession::Phase::choosing; changed = true;
        return;
    }
    const bool request = event.member == "GetZones" || event.member == "SetPointerBarriers";
    const auto found = std::ranges::find(sessions, string(args[request ? 1 : 0]), &PortalSession::path);
    if (found == sessions.end() || !found->input || found->app != string(args[request ? 2 : 1]))
        throw std::runtime_error("unknown input capture session");
    auto& input = *found->input;
    if (event.member == "GetZones") {
        Body values;
        for (const auto& zone : zones) values.push_back({"(uuii)", Body{
            number(static_cast<std::uint32_t>(zone.width)), number(static_cast<std::uint32_t>(zone.height)),
            {"i", std::int64_t(zone.x)}, {"i", std::int64_t(zone.y)}}});
        require(bus.reply(event.id, {number(0), dictionary({{"zones", {"a(uuii)", std::move(values)}}, {"zone_set", number(zone_set)}})}));
        return;
    }
    if (event.member == "SetPointerBarriers") {
        if (input.enabled || input.activation) throw std::runtime_error("disable input capture before replacing barriers");
        const auto& offered = items(args[4]);
        if (offered.size() > 64) throw std::runtime_error("pointer barrier limit reached");
        struct Barrier { std::uint32_t id; std::array<int, 4> line; };
        std::vector<Barrier> accepted;
        Body failed;
        for (const auto& value : offered) {
            const auto* id = option(value, "barrier_id", "u");
            const auto* position = option(value, "position", "(iiii)");
            if (!id || !integer(*id) || !position) throw std::runtime_error("barrier requires an identity and position");
            Barrier barrier{static_cast<std::uint32_t>(integer(*id)), {}};
            for (std::size_t i = 0; i < barrier.line.size(); ++i)
                barrier.line[i] = static_cast<int>(std::get<std::int64_t>(items(*position)[i].data));
            if (std::ranges::find(accepted, barrier.id, &Barrier::id) != accepted.end())
                throw std::runtime_error("duplicate pointer barrier identity");
            if (integer(args[5]) != zone_set || !valid_barrier(zones, barrier.line)) failed.push_back(*id);
            else accepted.push_back(barrier);
        }
        require(bus.reply(event.id, {number(0), dictionary({{"failed_barriers", {"au", std::move(failed)}}})}));
        hyprland_input_capture_v1_clear_barriers(input.native);
        for (const auto& barrier : accepted) {
            const auto [x1, y1, x2, y2] = barrier.line;
            hyprland_input_capture_v1_add_barrier(input.native, zone_set, barrier.id,
                static_cast<std::uint32_t>(x1), static_cast<std::uint32_t>(y1),
                static_cast<std::uint32_t>(x2), static_cast<std::uint32_t>(y2));
        }
        return;
    }
    if (event.member == "ConnectToEIS") {
        if (input.connected || input.connect_request) throw std::runtime_error("input capture transport already connected");
        input.connect_request = event.id;
        return;
    }
    if (event.member == "Enable") {
        if (!input.connected) throw std::runtime_error("connect the input transport before enabling capture");
        if (!input.enabled) hyprland_input_capture_v1_enable(input.native);
        input.enabled = true;
    } else if (event.member == "Disable") {
        hyprland_input_capture_v1_disable(input.native); input.enabled = false;
        found->clipboard.reset();
    } else if (event.member == "Release") {
        const auto* id = option(args[2], "activation_id", "u");
        if (!id || !input.activation || integer(*id) != *input.activation)
            throw std::runtime_error("input capture activation is stale");
        double x = -1, y = -1;
        if (const auto* position = option(args[2], "cursor_position", "(dd)")) {
            x = std::get<double>(items(*position)[0].data); y = std::get<double>(items(*position)[1].data);
            if (!std::isfinite(x) || !std::isfinite(y) || x < -8388608 || x >= 8388608 || y < -8388608 || y >= 8388608 ||
                std::ranges::none_of(zones, [&](const auto& zone) {
                    return x >= zone.x && y >= zone.y && x < double(zone.x) + zone.width && y < double(zone.y) + zone.height;
                })) throw std::runtime_error("cursor position is outside the capture zones");
        }
        hyprland_input_capture_v1_release(input.native, *input.activation, wl_fixed_from_double(x), wl_fixed_from_double(y));
        input.activation.reset();
        found->clipboard.reset();
    }
    require(bus.reply(event.id, response(0)));
}

void Portal::shortcuts_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    if (event.member == "CreateSession") {
        create_session(string(args[1]), string(args[2]), PortalSession::Kind::shortcuts);
        const auto replied = bus.reply(event.id, response(0));
        if (!replied) { close_session(sessions.size() - 1); require(replied); }
        return;
    }
    const auto found = std::ranges::find(sessions, string(args[1]), &PortalSession::path);
    if (found == sessions.end() || found->kind != PortalSession::Kind::shortcuts)
        throw std::runtime_error("unknown shortcuts session");
    auto& session = *found;
    if (event.member == "ListShortcuts") {
        require(bus.reply(event.id, {number(0), dictionary({{"shortcuts", session.shortcuts ?
            session.shortcuts->value() : Value{"a(sa{sv})", Body{}}}})}));
        return;
    }
    if (session.phase != PortalSession::Phase::created) throw std::runtime_error("shortcuts already bound");
    const auto& offered = items(args[2]);
    if (offered.empty() || offered.size() > 128) throw std::runtime_error("expected 1..128 shortcuts");
    auto shortcuts = std::make_unique<PortalSession::Shortcuts>();
    std::size_t bytes = 0;
    for (const auto& entry : offered) {
        const auto& fields = items(entry);
        const auto& id = dialog_text(fields[0], bytes, 255);
        if (id.empty() || std::ranges::find(shortcuts->bindings, id, &hyprland::shortcuts::Shortcut::id) != shortcuts->bindings.end())
            throw std::runtime_error("invalid or duplicate shortcut identity");
        auto description = dialog_option(fields[1], "description", bytes);
        shortcuts->bindings.push_back({id, std::move(description), session.app + ":" + id});
    }
    const auto& request_path = dialog_text(args[0], bytes, 1024);
    if (!request_path.starts_with("/org/freedesktop/portal/desktop/request/"))
        throw std::runtime_error("invalid portal request identity");
    auto parent = dialog_text(args[3], bytes, 4096);
    require(shortcuts->connection.attach(gui.display, session.app, shortcuts->bindings, [fd = gui.owner.wake_fd]() noexcept { signal_event(fd); }));
    require(bus.export_interface(request_path, request_interface, {{"Close", "", ""}}, {}, {}));
    session.request_path = request_path; session.parent = std::move(parent); session.request = event.id;
    session.shortcuts = std::move(shortcuts); session.phase = PortalSession::Phase::starting;
    changed = true;
}

void Portal::request_selection(PortalSession& session, const dbus::Event& event) {
    const auto& args = event.arguments;
    const auto& request_path = string(args[0]);
    if (!request_path.starts_with("/org/freedesktop/portal/desktop/request/") || request_path.size() > 1024)
        throw std::runtime_error("invalid portal request identity");
    if (string(args[3]).size() > 1024) throw std::runtime_error("parent window identifier exceeds limit");
    std::string parent = string(args[3]), request_object = request_path;
    require(bus.export_interface(request_path, request_interface, {{"Close", "", ""}}, {}, {}));
    session.parent = std::move(parent);
    session.request_path = std::move(request_object);
    session.request = event.id;
    session.phase = PortalSession::Phase::choosing;
    changed = true;
}

void Portal::screencast_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    const auto& session_path = string(args[1]);
    const auto& app = string(args[2]);
    if (event.member == "CreateSession") {
        create_session(session_path, app, PortalSession::Kind::screen);
        const auto replied = bus.reply(event.id, response(0));
        if (!replied) { close_session(sessions.size() - 1); require(replied); }
        return;
    }
    const auto found = std::ranges::find(sessions, session_path, &PortalSession::path);
    if (found == sessions.end() || found->app != app ||
        (found->kind != PortalSession::Kind::screen && found->kind != PortalSession::Kind::remote))
        throw std::runtime_error("unknown screen-sharing session");
    auto& session = *found;
    if (event.member == "SelectSources") {
        if (session.phase != PortalSession::Phase::created) throw std::runtime_error("sources already selected");
        std::uint32_t source_types = 1, cursor_mode = 1;
        bool multiple = false;
        if (const auto* value = option(args[3], "types", "u")) source_types = static_cast<std::uint32_t>(integer(*value));
        if (const auto* value = option(args[3], "cursor_mode", "u")) cursor_mode = static_cast<std::uint32_t>(integer(*value));
        if (const auto* value = option(args[3], "multiple", "b")) multiple = std::get<bool>(value->data);
        std::uint32_t persistence = 0;
        if (const auto* value = option(args[3], "persist_mode", "u")) persistence = static_cast<std::uint32_t>(integer(*value));
        if (persistence > 2) throw std::runtime_error("invalid screen-sharing persistence");
        if (!source_types || (source_types & ~types) || (cursor_mode != 1 && cursor_mode != 2)) {
            require(bus.reply(event.id, response(2)));
            close_session(static_cast<std::size_t>(found - sessions.begin())); return;
        }
        std::optional<Value> restored;
        if (session.kind == PortalSession::Kind::screen) restored = restore_data(args[3], app, {});
        require(bus.reply(event.id, response(0)));
        session.types = source_types; session.cursor = cursor_mode; session.multiple = multiple;
        if (session.kind == PortalSession::Kind::screen) {
            session.requested_persistence = persistence; session.restore_data = std::move(restored);
        }
        session.phase = PortalSession::Phase::selected; changed = true; return;
    }
    if (session.kind != PortalSession::Kind::screen || session.phase != PortalSession::Phase::selected)
        throw std::runtime_error("session must be started through its owning portal interface");
    request_selection(session, event);
}

void Portal::remote_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    const bool setup = event.member == "CreateSession" || event.member == "SelectDevices" || event.member == "Start";
    const auto& session_path = string(args[setup ? 1 : 0]);
    if (event.member == "CreateSession") {
        auto& session = create_session(session_path, string(args[2]), PortalSession::Kind::remote);
        session.types = 0;
        const auto replied = bus.reply(event.id, response(0));
        if (!replied) { close_session(sessions.size() - 1); require(replied); }
        return;
    }
    const auto found = std::ranges::find(sessions, session_path, &PortalSession::path);
    if (found == sessions.end() || found->kind != PortalSession::Kind::remote ||
        (setup && found->app != string(args[2])))
        throw std::runtime_error("unknown remote desktop session");
    auto& session = *found;
    if (event.member == "SelectDevices") {
        if (session.requested_devices || (session.phase != PortalSession::Phase::created && session.phase != PortalSession::Phase::selected))
            throw std::runtime_error("remote desktop devices already selected");
        const auto* requested = option(args[3], "types", "u");
        const auto devices = requested ? integer(*requested) : available_devices;
        if (!devices || (devices & ~available_devices)) throw std::runtime_error("requested remote devices are unavailable");
        const auto* persistence = option(args[3], "persist_mode", "u");
        const auto mode = persistence ? integer(*persistence) : 0;
        if (mode > 2) throw std::runtime_error("invalid remote desktop persistence");
        auto restored = restore_data(args[3], session.app, devices);
        require(bus.reply(event.id, response(0)));
        session.requested_devices = static_cast<std::uint32_t>(devices);
        session.requested_persistence = static_cast<std::uint32_t>(mode);
        session.restore_data = std::move(restored); changed = true;
        return;
    }
    if (event.member == "Start") {
        if (!session.requested_devices || (session.phase != PortalSession::Phase::created && session.phase != PortalSession::Phase::selected))
            throw std::runtime_error("remote desktop session is not ready to start");
        request_selection(session, event);
        return;
    }
    if (!session.remote || session.remote->failed || session.phase != PortalSession::Phase::streaming ||
        session.remote->zone_set != zone_set || screen_locked || (gui.session_lock && gui.session_lock->active()))
        throw std::runtime_error("remote desktop session is inactive");
    auto& remote = *session.remote;
    if (string(args[1]) != session.app) throw std::runtime_error("remote desktop application identity differs");
    const int fd = remote.connect();
    const auto descriptor = dbus::FileDescriptor::duplicate(fd);
    close(fd);
    if (!descriptor) { remote.failed = true; throw std::runtime_error(descriptor.error()); }
    const auto replied = bus.reply(event.id, {{"h", *descriptor}});
    if (!replied) remote.failed = true;
    require(replied);
}

void prepare_portal(Portal& portal, WaitSet& wait) {
    if (portal.handle->closed) {
        if (portal.stopped()) wait.include_deadline(Clock::time_point::min());
        return;
    }
    for (auto& email : portal.emails) {
        if (!email->request) { wait.include_deadline(Clock::time_point::min()); continue; }
        email->wait = email->launch.prepare_wait();
        email->offset = wait.fds.size();
        for (const auto& fd : email->wait.fds) wait.append(fd);
    }
    wait.include_deadline(portal.screenshots.deadline());
    portal.bus_wait = portal.bus.prepare_wait();
    portal.bus_offset = wait.append(portal.bus_wait.fd);
    wait.include_deadline(portal.bus_wait.deadline);
    portal.login_wait = portal.login.prepare_wait();
    portal.login_offset = wait.append(portal.login_wait.fd);
    wait.include_deadline(portal.login_wait.deadline);
    bool has_streams = false;
    for (auto& session : portal.sessions) {
        if (session.clipboard) session.clipboard->prepare(wait);
        if (session.remote) session.remote->prepare(wait);
        if (session.shortcuts) {
            session.shortcuts->wait = session.shortcuts->connection.prepare_wait();
            wait.include_deadline(session.shortcuts->wait.deadline);
        }
        has_streams |= !session.streams.empty();
        for (const auto& stream : session.streams) wait.include_deadline(stream->next_process);
    }
    if (has_streams) wait.append({pw_loop_get_fd(portal.pipewire->loop), POLLIN, 0});
    else portal.pipewire.reset();
    if (portal.changed || portal.gui.windows->targets_changed) wait.include_deadline(Clock::time_point::min());
}

void read_portal(Portal& portal, const WaitSet& wait) {
    if (portal.handle->closed) return;
    std::erase_if(portal.emails, [&](const auto& email) {
        if (!email->request) return true;
        for (std::size_t i = 0; i < email->wait.fds.size(); ++i)
            email->wait.fds[i].revents = wait.fds[email->offset + i].revents;
        const auto result = email->launch.dispatch(email->wait);
        if (!result) return false;
        (void)portal.bus.reply(email->request, response(result->outcome == ActionOutcome::acknowledged ? 0U : 2U));
        (void)portal.bus.unexport(email->path, request_interface);
        return true;
    });
    portal.login_wait.fd.revents = wait.fds[portal.login_offset].revents;
    const auto login_update = portal.login.dispatch(portal.login_wait);
    for (const auto& result : login_update.results) {
        const auto found = std::ranges::find(portal.inhibitors, result.id, &PortalInhibitor::action);
        if (found == portal.inhibitors.end()) {
            if (result.outcome == ActionOutcome::acknowledged) (void)portal.login.release(result.id);
            continue;
        }
        if (result.outcome != ActionOutcome::acknowledged) {
            (void)portal.bus.error(found->request, "org.freedesktop.portal.Error.Failed", result.error);
            found->request = 0;
            portal.close_inhibitor(static_cast<std::size_t>(found - portal.inhibitors.begin()));
        } else {
            found->acquired = true;
            const auto replied = portal.bus.reply(found->request, {});
            found->request = 0;
            if (!replied) portal.close_inhibitor(static_cast<std::size_t>(found - portal.inhibitors.begin()));
            portal.changed = true;
        }
    }
    if (login_update.snapshot_changed || login_update.status_changed) {
        const auto snapshot = portal.login.snapshot();
        for (std::size_t i = portal.inhibitors.size(); i-- > 0;) {
            const auto& inhibitor = portal.inhibitors[i];
            if (inhibitor.action && inhibitor.acquired && (!snapshot ||
                std::ranges::find(snapshot->inhibitors, inhibitor.action, &logind::Inhibitor::id) == snapshot->inhibitors.end()))
                portal.close_inhibitor(i);
        }
        bool locked = false;
        std::uint32_t state = 1;
        if (snapshot) {
            const auto& login = *snapshot;
            state = login.preparing_shutdown ? 3U : 1U;
            if (login.current) {
                const auto current = std::ranges::find(login.sessions, *login.current, &logind::Session::id);
                if (current != login.sessions.end()) locked = current->locked;
            }
        }
        portal.monitor_dirty |= portal.screen_locked != locked || portal.session_state != state;
        portal.screen_locked = locked; portal.session_state = state;
    }
    portal.bus_wait.fd.revents = wait.fds[portal.bus_offset].revents;
    const auto update = portal.bus.dispatch(portal.bus_wait);
    if (portal.bus.status().phase == dbus::Phase::failed) throw std::runtime_error(portal.bus.status().error);
    if (portal.pipewire && pw_loop_iterate(portal.pipewire->loop, 0) < 0) portal.pipewire->failed = true;
    portal.refresh_sources();
    if (portal.gui.outputs_pending || portal.zones.empty()) portal.refresh_zones();
    for (std::size_t i = portal.sessions.size(); i-- > 0;) {
        auto& session = portal.sessions[i];
        if (!session.shortcuts) continue;
        const auto update = session.shortcuts->connection.dispatch(session.shortcuts->wait);
        const auto& status = session.shortcuts->connection.status();
        if (status.phase == hyprland::shortcuts::Phase::failed) {
            portal.close_session(i, 2, status.error); continue;
        }
        if (status.phase == hyprland::shortcuts::Phase::ready && session.request) {
            if (!portal.bus.reply(session.request, {number(0), dictionary({{"shortcuts", session.shortcuts->value()}})})) {
                portal.close_session(i); continue;
            }
            portal.finish_start(session);
        }
        for (const auto& shortcut : update.events) {
            const auto timestamp = shortcut.seconds * 1000 + shortcut.nanoseconds / 1000000;
            require(portal.bus.emit(path, global_shortcuts, shortcut.pressed ? "Activated" : "Deactivated",
                {text(session.path, "o"), text(shortcut.id), number(timestamp, "t"), dictionary({})}, portal.frontend));
        }
    }
    for (const auto& event : update.events) {
        switch (event.kind) {
            case dbus::EventKind::name_acquired:
                portal.changed = true;
                break;
            case dbus::EventKind::name_failed:
            case dbus::EventKind::name_lost:
                throw std::runtime_error("portal backend name is unavailable");
            case dbus::EventKind::reply: {
                const auto activation = std::ranges::find(portal.activations, event.id, &Portal::Activation::call);
                if (activation != portal.activations.end()) {
                    portal.results.push_back({activation->id, event.error.empty() ? ActionOutcome::acknowledged : ActionOutcome::failed,
                        !event.error.empty(), event.error});
                    portal.activations.erase(activation); portal.changed = true; break;
                }
                if (portal.frontend_query && event.id == portal.frontend_query) {
                    portal.frontend_query = 0;
                    if (event.error.empty()) {
                        if (event.arguments.size() != 1 || event.arguments[0].signature != "s")
                            throw std::runtime_error("invalid portal owner reply");
                        portal.frontend = string(event.arguments[0]);
                    } else if (event.error_name != "org.freedesktop.DBus.Error.NameHasNoOwner")
                        throw std::runtime_error(event.error);
                }
                break;
            }
            case dbus::EventKind::signal:
                if (event.sender != "org.freedesktop.DBus" || event.interface != "org.freedesktop.DBus" ||
                    event.member != "NameOwnerChanged") break;
                if (string(event.arguments[0]) == frontend_name) {
                    if (portal.frontend_query) (void)portal.bus.cancel(std::exchange(portal.frontend_query, 0));
                    while (!portal.sessions.empty()) portal.close_session(0);
                    while (!portal.dialogs.empty()) (void)portal.close_dialog(0);
                    while (!portal.inhibitors.empty()) portal.close_inhibitor(0);
                    portal.notifications.clear(); portal.changed = true;
                    for (auto& email : portal.emails) portal.close_email(*email);
                    portal.print_tokens.clear();
                    for (const auto& activation : portal.activations) {
                        (void)portal.bus.cancel(activation.call);
                        portal.results.push_back({activation.id, ActionOutcome::cancelled, true, "Portal frontend changed"});
                    }
                    portal.activations.clear();
                    portal.frontend = string(event.arguments[2]);
                }
                break;
            case dbus::EventKind::retired:
                for (auto& email : portal.emails) if (email->request == event.id) portal.close_email(*email);
                for (std::size_t i = portal.sessions.size(); i-- > 0;)
                    if (portal.sessions[i].request == event.id ||
                        (portal.sessions[i].input && portal.sessions[i].input->connect_request == event.id)) portal.close_session(i);
                for (std::size_t i = portal.dialogs.size(); i-- > 0;)
                    if (portal.dialogs[i].request == event.id) (void)portal.close_dialog(i);
                for (std::size_t i = portal.inhibitors.size(); i-- > 0;)
                    if (portal.inhibitors[i].request == event.id) portal.close_inhibitor(i);
                break;
            case dbus::EventKind::method:
                try { portal.method(event); }
                catch (const std::exception& error) { (void)portal.bus.error(event.id, "org.freedesktop.DBus.Error.Failed", error.what()); }
                break;
            default: break;
        }
    }
}

int dispatch_portal(Portal& portal) {
    if (portal.handle->closed) return 0;
    if (portal.pipewire && portal.pipewire->failed) {
        for (std::size_t i = portal.sessions.size(); i-- > 0;)
            if (!portal.sessions[i].streams.empty()) portal.close_session(i, 2, "PipeWire connection failed");
        portal.pipewire.reset();
    }
    portal.complete_dialog_jobs();
    if (std::exchange(portal.monitor_dirty, false)) for (const auto& session : portal.sessions)
        if (session.kind == PortalSession::Kind::monitor)
            require(portal.bus.emit(path, inhibit, "StateChanged", {text(session.path, "o"),
                dictionary({{"screensaver-active", {"b", portal.screen_locked}}, {"session-state", number(portal.session_state)}})},
                portal.frontend));
    if (portal.appearance_changed) {
        const auto values = portal.appearance.values();
        for (unsigned i = 0; i < appearance_keys.size(); ++i) {
            if (!(portal.appearance_changed & (1U << i))) continue;
            require(portal.bus.emit(path, settings, "SettingChanged",
                {text(std::string(appearance_namespace)), text(appearance_keys[i]), {"v", Body{values[i]}}}));
            portal.appearance_changed &= ~(1U << i);
        }
    }
    const auto phase = portal.gui.windows->phase;
    if (!portal.name_requested && phase != WindowCatalog::Phase::connecting && phase != WindowCatalog::Phase::synchronizing) {
        require(portal.bus.request_name(Portal::backend));
        portal.name_requested = true;
    }
    for (std::size_t i = portal.sessions.size(); i-- > 0;) {
        auto& session = portal.sessions[i];
        if (session.remote) {
            if (session.remote->zone_set != portal.zone_set || portal.screen_locked ||
                (portal.gui.session_lock && portal.gui.session_lock->active())) session.remote->failed = true;
            session.remote->dispatch();
            if (session.remote->failed) { portal.close_session(i, 2, "Remote desktop transport or output layout changed"); continue; }
        }
        if (session.clipboard) {
            if (session.clipboard->failed) { portal.close_session(i, 2, "Portal clipboard closed"); continue; }
            session.clipboard->dispatch();
        }
        if (session.input && session.input->connect_request && session.input->fd >= 0) {
            auto& input = *session.input;
            const auto descriptor = require(dbus::FileDescriptor::duplicate(input.fd));
            if (!portal.bus.reply(input.connect_request, {{"h", descriptor}})) { portal.close_session(i); continue; }
            close(std::exchange(input.fd, -1)); input.connected = true; input.connect_request = 0;
        }
        if (session.kind != PortalSession::Kind::screen && session.kind != PortalSession::Kind::remote) continue;
        bool ready = session.kind == PortalSession::Kind::remote || !session.streams.empty();
        try {
            for (auto& stream : session.streams) ready &= stream->advance();
        } catch (const std::exception& error) {
            portal.close_session(i, 2, error.what());
            continue;
        }
        if (ready && session.phase == PortalSession::Phase::starting) {
            Body streams;
            for (const auto& stream : session.streams) streams.push_back(stream->description(bool(session.remote)));
            auto results = dictionary({{"streams", {"a(ua{sv})", std::move(streams)}}, {"persist_mode", number(session.persistence)}});
            if (session.remote) {
                add_field(std::get<Body>(results.data), "devices", number(session.remote->devices));
                add_field(std::get<Body>(results.data), "clipboard_enabled", {"b", session.clipboard_granted});
                if (session.clipboard_granted) {
                    try { session.clipboard = std::make_unique<PortalClipboard>(portal, session.path); }
                    catch (const std::exception& error) { portal.close_session(i, 2, error.what()); continue; }
                }
            }
            if (session.persistence) {
                Body outputs;
                for (const auto& name : session.restore_outputs) outputs.push_back(text(name));
                auto restored = dictionary({{"app_id", text(session.app)}, {"outputs", {"as", std::move(outputs)}}});
                if (session.remote) add_field(std::get<Body>(restored.data), "devices", number(session.remote->devices));
                add_field(std::get<Body>(results.data), "restore_data", {"(suv)", Body{text("hyprworks"), number(1), {"v", Body{std::move(restored)}}}});
            }
            if (!portal.bus.reply(session.request, {number(0), std::move(results)})) {
                portal.close_session(i); continue;
            }
            portal.finish_start(session);
        }
    }
    if (portal.background_revision != portal.gui.windows->revision || portal.background_phase != portal.gui.windows->phase) {
        require(portal.bus.emit(path, background, "RunningApplicationsChanged", {}));
        portal.background_revision = portal.gui.windows->revision;
        portal.background_phase = portal.gui.windows->phase;
    }
    if (!std::exchange(portal.changed, false)) return 0;
    auto handle = portal.handle;
    return dispatch_callback(portal.gui.owner.lua, *handle, handle->on_change, handle->generation);
}

}
