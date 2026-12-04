#include <hyprworks/desktop.hpp>
#include <gio/gdesktopappinfo.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <exception>
#include <limits>
#include <stdexcept>
#include <utility>

namespace hyprworks::desktop {
namespace {

using App = std::unique_ptr<GAppInfo, decltype(&g_object_unref)>;
using Text = std::unique_ptr<char, decltype(&g_free)>;

struct ContextScope {
    GMainContext* context;
    explicit ContextScope(GMainContext* value) : context(value) { g_main_context_push_thread_default(context); }
    ~ContextScope() { g_main_context_pop_thread_default(context); }
};

std::string copy_text(const char* value, std::size_t& bytes) {
    if (!value) return {};
    const auto length = strnlen(value, 65537);
    if (length > 65536 || (bytes += length) > 16 * 1024 * 1024) throw std::runtime_error("desktop metadata budget exceeded");
    return {value, length};
}

std::vector<std::string> copy_list(const char* const* values, std::size_t& bytes) {
    std::vector<std::string> result;
    if (!values) return result;
    for (std::size_t i = 0; values[i]; ++i) {
        if (i == 256) throw std::runtime_error("desktop metadata list limit exceeded");
        result.push_back(copy_text(values[i], bytes));
    }
    return result;
}

}

struct DesktopEntries::State {
    enum class Cancellation { none, requested, timeout };
    struct Launch {
        std::uint64_t id = 0, owner = 0;
        App app{nullptr, g_object_unref};
        std::string action;
        std::vector<std::string> uris;
        std::unique_ptr<GList, decltype(&g_list_free)> arguments{nullptr, g_list_free};
        std::unique_ptr<GCancellable, decltype(&g_object_unref)> cancel{g_cancellable_new(), g_object_unref};
        std::unique_ptr<GDBusConnection, decltype(&g_object_unref)> bus{nullptr, g_object_unref};
        GError* error = nullptr;
        std::optional<Clock::time_point> deadline;
        Cancellation cancellation = Cancellation::none;
        bool submitted = false, done = false, success = false;
        ~Launch() { if (error) g_error_free(error); }
    };

    GMainContext* context = g_main_context_new();
    GAppInfoMonitor* monitor = nullptr;
    gulong monitor_handler = 0;
    std::array<GPollFD, 16> polls{};
    int priority = 0, poll_count = 0;
    std::vector<App> apps;
    std::shared_ptr<const Snapshot> snapshot;
    Status status;
    bool status_pending = false, change_pending = false;
    std::optional<Clock::time_point> refresh_at;
    std::unique_ptr<Launch> launch;
    std::optional<ActionResult> result;
    std::uint64_t generation = 0, owner = 0, revision = 0, next_action = 0;

    ~State() {
        release_monitor();
        g_main_context_unref(context);
    }

    void release_monitor() noexcept {
        if (monitor) {
            g_signal_handler_disconnect(monitor, monitor_handler);
            g_clear_object(&monitor);
        }
        apps.clear();
        refresh_at.reset();
    }

    void scan() {
        const auto free_apps = [](GList* list) { g_list_free_full(list, g_object_unref); };
        const std::unique_ptr<GList, decltype(free_apps)> all(g_app_info_get_all(), free_apps);
        std::vector<App> next_apps;
        std::size_t count = 0, bytes = 0;
        for (auto* item = all.get(); item; item = item->next) {
            if (++count > 8192) throw std::runtime_error("desktop entry limit exceeded (8192)");
            auto* app = G_APP_INFO(item->data);
            const auto* id = g_app_info_get_id(app);
            if (!id || !*id) continue;
            if (strnlen(id, 65537) > 65536) throw std::runtime_error("desktop metadata budget exceeded");
            App retained(G_APP_INFO(g_object_ref(app)), g_object_unref);
            next_apps.push_back(std::move(retained));
        }
        std::ranges::sort(next_apps, {}, [](const App& app) { return std::string_view(g_app_info_get_id(app.get())); });
        Snapshot next;
        next.entries.reserve(next_apps.size());
        for (const auto& info : next_apps) {
            auto* app = info.get();
            Entry entry;
            entry.id = copy_text(g_app_info_get_id(app), bytes);
            entry.name = copy_text(g_app_info_get_display_name(app), bytes);
            entry.comment = copy_text(g_app_info_get_description(app), bytes);
            entry.executable = copy_text(g_app_info_get_executable(app), bytes);
            if (auto* icon = g_app_info_get_icon(app)) {
                if (G_IS_THEMED_ICON(icon)) {
                    const auto* names = g_themed_icon_get_names(G_THEMED_ICON(icon));
                    entry.icon = copy_text(names ? names[0] : nullptr, bytes);
                } else if (G_IS_FILE_ICON(icon)) {
                    const Text path(g_file_get_path(g_file_icon_get_file(G_FILE_ICON(icon))), g_free);
                    entry.icon = copy_text(path.get(), bytes);
                }
            }
            entry.mime_types = copy_list(g_app_info_get_supported_types(app), bytes);
            entry.visible = g_app_info_should_show(app);
            entry.supports_files = g_app_info_supports_files(app);
            entry.supports_uris = g_app_info_supports_uris(app);
            if (G_IS_DESKTOP_APP_INFO(app)) {
                auto* desktop = G_DESKTOP_APP_INFO(app);
                entry.generic_name = copy_text(g_desktop_app_info_get_generic_name(desktop), bytes);
                entry.filename = copy_text(g_desktop_app_info_get_filename(desktop), bytes);
                entry.startup_wm_class = copy_text(g_desktop_app_info_get_startup_wm_class(desktop), bytes);
                entry.keywords = copy_list(g_desktop_app_info_get_keywords(desktop), bytes);
                entry.terminal = g_desktop_app_info_get_boolean(desktop, "Terminal");
                const auto categories = copy_text(g_desktop_app_info_get_categories(desktop), bytes);
                std::size_t start = 0;
                while (start < categories.size()) {
                    auto end = categories.find(';', start);
                    if (end == std::string::npos) end = categories.size();
                    if (end != start) {
                        if (entry.categories.size() == 256) throw std::runtime_error("desktop category limit exceeded");
                        entry.categories.push_back(categories.substr(start, end - start));
                    }
                    start = end + 1;
                }
                const auto actions = copy_list(g_desktop_app_info_list_actions(desktop), bytes);
                for (const auto& action : actions) {
                    const Text name(g_desktop_app_info_get_action_name(desktop, action.c_str()), g_free);
                    entry.actions.push_back({action, copy_text(name.get(), bytes)});
                }
            }
            next.entries.push_back(std::move(entry));
        }
        if (!snapshot || snapshot->entries != next.entries) {
            next.revision = revision + 1;
            snapshot = std::make_shared<const Snapshot>(std::move(next));
            ++revision;
            change_pending = true;
        }
        apps = std::move(next_apps);
        refresh_at.reset();
    }

    void fail(const std::string& error) {
        release_monitor();
        status = {Phase::failed, error};
        status_pending = true;
    }

    static void uris_launched(GObject* object, GAsyncResult* result, void* data) noexcept {
        const std::unique_ptr<std::shared_ptr<State>> retained(static_cast<std::shared_ptr<State>*>(data));
        auto& launch = *(*retained)->launch;
        launch.success = g_app_info_launch_uris_finish(G_APP_INFO(object), result, &launch.error);
        launch.done = true;
    }

    static void action_flushed(GObject* object, GAsyncResult* result, void* data) noexcept {
        const std::unique_ptr<std::shared_ptr<State>> retained(static_cast<std::shared_ptr<State>*>(data));
        auto& launch = *(*retained)->launch;
        launch.success = g_dbus_connection_flush_finish(G_DBUS_CONNECTION(object), result, &launch.error);
        launch.done = true;
    }

    static void action_submitted(GObject*, GAsyncResult* result, void* data) noexcept {
        std::unique_ptr<std::shared_ptr<State>> retained(static_cast<std::shared_ptr<State>*>(data));
        auto& launch = *(*retained)->launch;
        launch.success = g_task_propagate_boolean(G_TASK(result), &launch.error);
        if (launch.success && launch.bus) {
            g_dbus_connection_flush(launch.bus.get(), launch.cancel.get(), action_flushed, retained.release());
        } else {
            launch.done = true;
        }
    }

    static void action_bus_ready(GObject*, GAsyncResult* result, void* data) noexcept {
        std::unique_ptr<std::shared_ptr<State>> retained(static_cast<std::shared_ptr<State>*>(data));
        auto& launch = *(*retained)->launch;
        launch.bus.reset(g_bus_get_finish(result, nullptr));
        if (g_cancellable_is_cancelled(launch.cancel.get())) {
            launch.done = true;
            return;
        }
        auto* task = g_task_new(launch.app.get(), launch.cancel.get(), action_submitted, retained.release());
        g_task_set_task_data(task, &launch, nullptr);
        g_task_set_return_on_cancel(task, false);
        launch.submitted = true;
        g_task_run_in_thread(task, [](GTask* task, void*, void* data, GCancellable* cancel) {
            auto& launch = *static_cast<Launch*>(data);
            if (g_task_return_error_if_cancelled(task)) return;
            g_desktop_app_info_launch_action(G_DESKTOP_APP_INFO(launch.app.get()), launch.action.c_str(), nullptr);
            g_task_return_boolean(task, !g_cancellable_is_cancelled(cancel));
        });
        g_object_unref(task);
    }

    void complete() {
        if (!launch || !launch->done) return;
        if (launch->owner == owner) {
            ActionResult completed{launch->id, ActionOutcome::acknowledged, launch->submitted, {}};
            if (launch->cancellation == Cancellation::requested) {
                completed.outcome = ActionOutcome::cancelled;
            } else if (launch->cancellation == Cancellation::timeout) {
                completed.outcome = ActionOutcome::failed;
                completed.error = "desktop launch timed out";
            } else if (!launch->success) {
                completed.outcome = ActionOutcome::failed;
                const auto* message = launch->error ? launch->error->message : "desktop launch failed";
                completed.error.assign(message, strnlen(message, 65536));
            }
            result = std::move(completed);
        }
        launch.reset();
    }
};

DesktopEntries::DesktopEntries() : state_(std::make_shared<State>()) {}
DesktopEntries::~DesktopEntries() {
    stop();
    const ContextScope scope(state_->context);
    while (state_->launch && !state_->launch->done)
        g_main_context_iteration(state_->context, true);
    state_->launch.reset();
}

std::expected<void, std::string> DesktopEntries::start() {
    auto& state = *state_;
    if (state.launch) return std::unexpected("a desktop launch is still draining");
    if (state.result) return std::unexpected("a desktop launch result awaits delivery");
    stop();
    try {
        const ContextScope scope(state.context);
        state.monitor = g_app_info_monitor_get();
        state.monitor_handler = g_signal_connect(state.monitor, "changed", G_CALLBACK(+[](GAppInfoMonitor*, void* data) {
            auto& state = *static_cast<State*>(data);
            if (!state.refresh_at) state.refresh_at = Clock::now() + std::chrono::milliseconds(50);
        }), &state);
        state.scan();
    } catch (const std::exception& error) {
        state.fail(error.what());
        return std::unexpected(state.status.error);
    }
    state.status = {Phase::ready, {}};
    state.status_pending = true;
    return {};
}

std::optional<ActionResult> DesktopEntries::stop() noexcept {
    auto& state = *state_;
    auto result = std::exchange(state.result, {});
    if (state.launch && state.launch->owner == state.owner) {
        if (!result) result = ActionResult{state.launch->id, ActionOutcome::cancelled, state.launch->submitted, {}};
        g_cancellable_cancel(state.launch->cancel.get());
        state.launch->deadline.reset();
    }
    ++state.owner;
    ++state.generation;
    state.release_monitor();
    state.status = {};
    state.status_pending = true;
    state.change_pending = false;
    return result;
}

bool DesktopEntries::draining() const noexcept { return bool(state_->launch); }
void DesktopEntries::refresh() { if (state_->monitor) state_->refresh_at = Clock::time_point::min(); }
const Status& DesktopEntries::status() const noexcept { return state_->status; }
std::shared_ptr<const Snapshot> DesktopEntries::snapshot() const noexcept { return state_->snapshot; }

WaitSet DesktopEntries::prepare_wait() {
    auto& state = *state_;
    WaitSet wait;
    wait.generation = ++state.generation;
    wait.deadline = state.refresh_at;
    if (state.launch && state.launch->deadline && (!wait.deadline || *state.launch->deadline < *wait.deadline))
        wait.deadline = state.launch->deadline;
    const ContextScope scope(state.context);
    const bool ready = g_main_context_prepare(state.context, &state.priority);
    int timeout = -1;
    state.poll_count = g_main_context_query(state.context, state.priority, &timeout, state.polls.data(), static_cast<int>(state.polls.size()));
    if (state.poll_count > static_cast<int>(state.polls.size())) throw std::runtime_error("desktop GLib descriptor limit exceeded (16)");
    wait.fds.reserve(static_cast<std::size_t>(state.poll_count));
    for (int i = 0; i < state.poll_count; ++i) {
        const auto& fd = state.polls[static_cast<std::size_t>(i)];
        wait.fds.push_back({fd.fd, static_cast<short>(fd.events), 0});
    }
    if (timeout >= 0) {
        const auto at = Clock::now() + std::chrono::milliseconds(timeout);
        if (!wait.deadline || at < *wait.deadline) wait.deadline = at;
    }
    if (ready || state.status_pending || state.change_pending || state.result || (state.launch && state.launch->done))
        wait.deadline = Clock::time_point::min();
    return wait;
}

Update DesktopEntries::dispatch(const WaitSet& ready) {
    auto& state = *state_;
    if (ready.generation != state.generation || ready.fds.size() != static_cast<std::size_t>(state.poll_count)) return {};
    for (std::size_t i = 0; i < ready.fds.size(); ++i)
        if (ready.fds[i].fd != state.polls[i].fd) return {};
    ++state.generation;
    try {
        const ContextScope scope(state.context);
        for (std::size_t i = 0; i < ready.fds.size(); ++i)
            state.polls[i].revents = static_cast<gushort>(ready.fds[i].revents);
        if (g_main_context_check(state.context, state.priority, state.polls.data(), state.poll_count))
            g_main_context_dispatch(state.context);
        if (state.launch && !state.launch->done && state.launch->deadline && Clock::now() >= *state.launch->deadline) {
            state.launch->cancellation = State::Cancellation::timeout;
            state.launch->deadline.reset();
            g_cancellable_cancel(state.launch->cancel.get());
        }
        state.complete();
        if (state.refresh_at && Clock::now() >= *state.refresh_at) state.scan();
    } catch (const std::exception& error) {
        state.fail(error.what());
    }
    return {std::exchange(state.status_pending, false), std::exchange(state.change_pending, false), std::exchange(state.result, {})};
}

std::expected<std::uint64_t, std::string> DesktopEntries::launch(std::string_view id, std::span<const std::string_view> uris, std::string_view action) {
    auto& state = *state_;
    if (state.status.phase != Phase::ready) return std::unexpected("desktop entries are not ready");
    if (state.launch || state.result) return std::unexpected("a desktop launch or result is pending");
    if (state.next_action == std::numeric_limits<std::uint64_t>::max()) return std::unexpected("desktop action IDs exhausted");
    const auto found = std::ranges::lower_bound(state.snapshot->entries, id, {}, &Entry::id);
    if (found == state.snapshot->entries.end() || found->id != id) return std::unexpected("unknown desktop entry");
    if (!action.empty()) {
        if (!uris.empty()) return std::unexpected("desktop actions do not accept URIs");
        if (std::ranges::find(found->actions, action, &Action::id) == found->actions.end())
            return std::unexpected("unknown desktop action");
    }
    if (uris.size() > 256) return std::unexpected("desktop launch exceeds 256 URIs");
    std::size_t bytes = 0;
    for (const auto uri : uris) {
        if (uri.size() > 65536 || uri.contains('\0') || (bytes += uri.size()) > 1024 * 1024)
            return std::unexpected("invalid desktop launch URI or URI budget exceeded");
    }
    auto launch = std::make_unique<State::Launch>();
    launch->id = state.next_action + 1;
    launch->owner = state.owner;
    launch->app.reset(G_APP_INFO(g_object_ref(state.apps[static_cast<std::size_t>(found - state.snapshot->entries.begin())].get())));
    launch->action = action;
    launch->uris.reserve(uris.size());
    for (const auto uri : uris) launch->uris.emplace_back(uri);
    for (auto it = launch->uris.rbegin(); it != launch->uris.rend(); ++it)
        launch->arguments.reset(g_list_prepend(launch->arguments.release(), it->data()));
    auto retained = std::make_unique<std::shared_ptr<State>>(state_);
    const ContextScope scope(state.context);
    state.launch = std::move(launch);
    state.launch->deadline = Clock::now() + std::chrono::seconds(5);
    ++state.next_action;
    ++state.generation;
    if (action.empty()) {
        state.launch->submitted = true;
        g_app_info_launch_uris_async(state.launch->app.get(), state.launch->arguments.get(), nullptr,
            state.launch->cancel.get(), State::uris_launched, retained.release());
    } else {
        g_bus_get(G_BUS_TYPE_SESSION, state.launch->cancel.get(), State::action_bus_ready, retained.release());
    }
    return state.next_action;
}

std::expected<void, std::string> DesktopEntries::cancel(std::uint64_t action) {
    auto& state = *state_;
    if (!state.launch || state.launch->owner != state.owner || state.launch->id != action || state.launch->done)
        return std::unexpected("unknown desktop launch");
    if (state.launch->cancellation == State::Cancellation::none)
        state.launch->cancellation = State::Cancellation::requested;
    state.launch->deadline.reset();
    g_cancellable_cancel(state.launch->cancel.get());
    ++state.generation;
    return {};
}

}
