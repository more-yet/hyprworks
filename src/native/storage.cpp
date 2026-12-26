#include <hyprworks/storage.hpp>
#include "dbus.hpp"
#include <algorithm>
#include <map>
#include <set>

namespace hyprworks::storage {
namespace {
using dbus::check;
using dbus::require;
using namespace std::chrono_literals;
constexpr char service[] = "org.freedesktop.UDisks2";
constexpr char root[] = "/org/freedesktop/UDisks2";
constexpr char filesystem_interface[] = "org.freedesktop.UDisks2.Filesystem";
constexpr char encrypted_interface[] = "org.freedesktop.UDisks2.Encrypted";
constexpr char drive_interface[] = "org.freedesktop.UDisks2.Drive";
constexpr char job_interface[] = "org.freedesktop.UDisks2.Job";
constexpr std::size_t operation_limit = 16;

template<class F> auto attempt(F operation) -> std::expected<std::invoke_result_t<F>, std::string> {
    try {
        if constexpr (std::is_void_v<std::invoke_result_t<F>>) { operation(); return {}; }
        else return operation();
    } catch (const std::exception& error) { return std::unexpected(error.what()); }
}
void valid_text(std::string_view value) {
    if (value.size() > 4096 || value.contains('\0')) throw std::runtime_error("storage argument exceeds limit or contains NUL");
}
std::string byte_path(sd_bus_message* message, std::size_t& bytes) {
    const void* raw = nullptr;
    std::size_t size = 0;
    require(sd_bus_message_read_array(message, 'y', &raw, &size));
    if (!size || size > 4096 || bytes + size > 1024 * 1024) throw std::runtime_error("invalid storage path size");
    const auto* value = static_cast<const char*>(raw);
    if (value[size - 1] || std::memchr(value, 0, size - 1)) throw std::runtime_error("invalid storage byte path");
    bytes += size;
    return {value, size - 1};
}
std::optional<std::string> reference(sd_bus_message* message, std::size_t& bytes) {
    auto path = dbus::text(message, 'o', bytes);
    return path == "/" ? std::nullopt : std::optional(std::move(path));
}
void option(sd_bus_message* message, const char* name, const std::string& value) {
    check(sd_bus_message_open_container(message, 'e', "sv"));
    check(sd_bus_message_append(message, "s", name));
    check(sd_bus_message_open_container(message, 'v', "s"));
    check(sd_bus_message_append(message, "s", value.c_str()));
    check(sd_bus_message_close_container(message));
    check(sd_bus_message_close_container(message));
}
}

struct Connection::State {
    struct Action {
        State& state;
        sd_bus_slot* slot = nullptr;
        Result result;
        char output = 0;
        bool complete = false;
        explicit Action(State& owner) : state(owner) {}
        ~Action() { sd_bus_slot_unref(slot); }
    };
    sd_bus* bus = nullptr;
    sd_bus_slot *owner_watch = nullptr, *signals = nullptr, *query = nullptr;
    dbus::Status status;
    Snapshot data;
    std::shared_ptr<const Snapshot> published;
    std::map<std::string, std::uint64_t> identities;
    std::vector<std::unique_ptr<Action>> actions;
    std::vector<Result> cancelled;
    std::exception_ptr failure;
    std::optional<Clock::time_point> refresh_at;
    std::uint64_t generation = 0, next_id = 0, epoch = 0, read_epoch = 0;
    unsigned installed = 0, retries = 0;
    bool more = false, changed = false;

    std::uint64_t allocate() {
        if (next_id == UINT64_MAX) throw std::runtime_error("storage identities exhausted");
        return ++next_id;
    }
    void invalidate() {
        ++epoch;
        if (data.owner.empty()) return;
        if (!refresh_at) refresh_at = Clock::now() + 25ms;
        data.phase = Phase::synchronizing;
        changed = true;
    }
    void reset(std::string owner) {
        query = sd_bus_slot_unref(query);
        for (auto& action : actions) if (!action->complete) {
            action->slot = sd_bus_slot_unref(action->slot);
            action->result.outcome = ActionOutcome::failed;
            action->result.may_have_executed = true;
            action->result.error = "UDisks2 owner changed";
            action->complete = true;
        }
        const auto revision = data.revision;
        data = {};
        data.revision = revision;
        data.owner = std::move(owner);
        data.phase = data.owner.empty() ? Phase::unavailable : Phase::synchronizing;
        identities.clear();
        refresh_at.reset();
        retries = 0;
        ++epoch;
        if (!data.owner.empty()) refresh_at = Clock::now();
        changed = true;
    }
    void fail_read(std::string error, bool retry) {
        query = sd_bus_slot_unref(query);
        refresh_at.reset();
        data.phase = Phase::failed;
        data.error = std::move(error);
        if (retry && retries < 3) refresh_at = Clock::now() + std::chrono::seconds(1u << retries++);
        changed = true;
    }
    static int owner_changed(sd_bus_message* message, void* userdata, sd_bus_error*) noexcept {
        auto& state = *static_cast<State*>(userdata);
        try {
            const char *name, *old, *owner;
            require(sd_bus_message_read(message, "sss", &name, &old, &owner));
            if (std::string_view(name) == service) state.reset(owner);
        } catch (...) { state.failure = std::current_exception(); }
        return 0;
    }
    static int signal(sd_bus_message* message, void* userdata, sd_bus_error*) noexcept {
        auto& state = *static_cast<State*>(userdata);
        try {
            const char* sender = sd_bus_message_get_sender(message);
            if (!sender || state.data.owner.empty() || state.data.owner != sender) return 0;
            if (sd_bus_message_is_signal(message, "org.freedesktop.DBus.ObjectManager", "InterfacesRemoved")) {
                const char* path;
                require(sd_bus_message_read(message, "o", &path));
                state.identities.erase(path);
            }
            state.invalidate();
        } catch (...) { state.failure = std::current_exception(); }
        return 0;
    }
    static int match_installed(sd_bus_message* message, void* userdata, sd_bus_error*) noexcept {
        auto& state = *static_cast<State*>(userdata);
        try {
            if (const auto* error = sd_bus_message_get_error(message)) throw std::runtime_error(error->message ? error->message : error->name);
            if (++state.installed == 2) state.refresh_at = Clock::now();
        } catch (...) { state.failure = std::current_exception(); }
        return 0;
    }
    static int owner_reply(sd_bus_message* message, void* userdata, sd_bus_error*) noexcept {
        auto& state = *static_cast<State*>(userdata);
        state.query = sd_bus_slot_unref(state.query);
        try {
            if (const auto* error = sd_bus_message_get_error(message)) {
                if (sd_bus_error_has_name(error, SD_BUS_ERROR_NAME_HAS_NO_OWNER)) state.reset({});
                else state.fail_read(error->message ? error->message : error->name, true);
            } else {
                const char* owner;
                require(sd_bus_message_read(message, "s", &owner));
                state.reset(owner);
            }
        } catch (...) { state.failure = std::current_exception(); }
        return 0;
    }
    Snapshot parse(sd_bus_message* message) {
        Snapshot next;
        next.phase = Phase::ready; next.owner = data.owner; next.revision = data.revision;
        std::size_t bytes = 0, count = 0;
        std::set<std::string> paths;
        std::map<std::string, std::uint64_t> current_ids;
        require(sd_bus_message_enter_container(message, 'a', "{oa{sa{sv}}}"));
        while (check(sd_bus_message_enter_container(message, 'e', "oa{sa{sv}}"))) {
            if (++count > 1024) throw std::runtime_error("storage object limit reached");
            const auto path = dbus::text(message, 'o', bytes);
            if (!path.starts_with(std::string(root) + "/") || !paths.insert(path).second)
                throw std::runtime_error("invalid or duplicate storage object");
            const auto identity = identities.find(path);
            const auto id = identity == identities.end() ? allocate() : identity->second;
            current_ids.emplace(path, id);
            Drive drive; drive.path = path; drive.id = id;
            Block block; block.path = path; block.id = id;
            Job job; job.path = path; job.id = id;
            bool has_drive = false, has_block = false, has_job = false, progress_valid = false;
            double progress = 0;
            std::set<std::string> interfaces;
            require(sd_bus_message_enter_container(message, 'a', "{sa{sv}}"));
            while (check(sd_bus_message_enter_container(message, 'e', "sa{sv}"))) {
                const auto interface = dbus::text(message, 's', bytes);
                if (interfaces.size() >= 32 || !interfaces.insert(interface).second)
                    throw std::runtime_error("invalid storage interfaces");
                if (interface == drive_interface) {
                    has_drive = true;
                    dbus::read_properties(message, [&](std::string_view key) {
                        if (key == "Vendor") drive.vendor = dbus::text(message, 's', bytes);
                        else if (key == "Model") drive.model = dbus::text(message, 's', bytes);
                        else if (key == "Serial") drive.serial = dbus::text(message, 's', bytes);
                        else if (key == "ConnectionBus") drive.connection_bus = dbus::text(message, 's', bytes);
                        else if (key == "Removable") drive.removable = dbus::boolean(message);
                        else if (key == "MediaAvailable") drive.media_available = dbus::boolean(message);
                        else if (key == "Ejectable") drive.ejectable = dbus::boolean(message);
                        else if (key == "CanPowerOff") drive.can_power_off = dbus::boolean(message);
                    });
                } else if (interface == "org.freedesktop.UDisks2.Block") {
                    has_block = true;
                    dbus::read_properties(message, [&](std::string_view key) {
                        if (key == "PreferredDevice") block.device = byte_path(message, bytes);
                        else if (key == "Size") require(sd_bus_message_read(message, "t", &block.size));
                        else if (key == "IdLabel") block.label = dbus::text(message, 's', bytes);
                        else if (key == "IdUUID") block.uuid = dbus::text(message, 's', bytes);
                        else if (key == "IdType") block.type = dbus::text(message, 's', bytes);
                        else if (key == "IdUsage") block.usage = dbus::text(message, 's', bytes);
                        else if (key == "HintName") block.hint_name = dbus::text(message, 's', bytes);
                        else if (key == "HintIconName") block.hint_icon = dbus::text(message, 's', bytes);
                        else if (key == "Drive") block.drive = reference(message, bytes);
                        else if (key == "CryptoBackingDevice") block.crypto_backing = reference(message, bytes);
                        else if (key == "ReadOnly") block.read_only = dbus::boolean(message);
                        else if (key == "HintIgnore") block.hint_ignore = dbus::boolean(message);
                        else if (key == "HintSystem") block.hint_system = dbus::boolean(message);
                        else if (key == "HintAuto") block.hint_auto = dbus::boolean(message);
                    });
                } else if (interface == filesystem_interface) {
                    block.filesystem.emplace();
                    dbus::read_properties(message, [&](std::string_view key) {
                        if (key != "MountPoints") return;
                        require(sd_bus_message_enter_container(message, 'a', "ay"));
                        while (!check(sd_bus_message_at_end(message, false))) {
                            if (block.filesystem->mount_points.size() == 128) throw std::runtime_error("mount point limit reached");
                            block.filesystem->mount_points.push_back(byte_path(message, bytes));
                        }
                        check(sd_bus_message_exit_container(message));
                    });
                } else if (interface == encrypted_interface) {
                    block.encrypted = true;
                    dbus::read_properties(message, [&](std::string_view key) {
                        if (key == "CleartextDevice") block.cleartext = reference(message, bytes);
                    });
                } else if (interface == job_interface) {
                    has_job = true;
                    dbus::read_properties(message, [&](std::string_view key) {
                        if (key == "Operation") job.operation = dbus::text(message, 's', bytes);
                        else if (key == "Cancelable") job.cancelable = dbus::boolean(message);
                        else if (key == "StartedByUID") require(sd_bus_message_read(message, "u", &job.started_by_uid));
                        else if (key == "ProgressValid") progress_valid = dbus::boolean(message);
                        else if (key == "Progress") progress = dbus::finite_number(message);
                        else if (key == "Objects") {
                            require(sd_bus_message_enter_container(message, 'a', "o"));
                            while (!check(sd_bus_message_at_end(message, false))) {
                                if (job.objects.size() == 128) throw std::runtime_error("job object limit reached");
                                job.objects.push_back(dbus::text(message, 'o', bytes));
                            }
                            check(sd_bus_message_exit_container(message));
                        }
                    });
                } else require(sd_bus_message_skip(message, "a{sv}"));
                check(sd_bus_message_exit_container(message));
            }
            check(sd_bus_message_exit_container(message));
            check(sd_bus_message_exit_container(message));
            if (has_drive) next.drives.push_back(std::move(drive));
            if (has_block) next.blocks.push_back(std::move(block));
            if (has_job) {
                if (progress_valid) {
                    if (progress < 0 || progress > 1) throw std::runtime_error("invalid storage job progress");
                    job.progress = progress;
                }
                next.jobs.push_back(std::move(job));
            }
        }
        check(sd_bus_message_exit_container(message));
        require(sd_bus_message_at_end(message, true));
        identities = std::move(current_ids);
        std::ranges::sort(next.drives, {}, &Drive::id);
        std::ranges::sort(next.blocks, {}, &Block::id);
        std::ranges::sort(next.jobs, {}, &Job::id);
        return next;
    }
    static int read_reply(sd_bus_message* message, void* userdata, sd_bus_error*) noexcept {
        auto& state = *static_cast<State*>(userdata);
        state.query = sd_bus_slot_unref(state.query);
        try {
            if (state.read_epoch != state.epoch) {
                if (!state.refresh_at) state.refresh_at = Clock::now() + 25ms;
                return 0;
            }
            if (const auto* error = sd_bus_message_get_error(message))
                state.fail_read(error->message ? error->message : error->name, true);
            else {
                state.data = state.parse(message);
                state.retries = 0;
                state.changed = true;
            }
        } catch (const std::exception& error) { state.fail_read(error.what(), false); }
        catch (...) { state.failure = std::current_exception(); }
        return 0;
    }
    static int action_reply(sd_bus_message* message, void* userdata, sd_bus_error*) noexcept {
        auto& action = *static_cast<Action*>(userdata);
        action.slot = sd_bus_slot_unref(action.slot);
        try {
            static_cast<ActionResult&>(action.result) = dbus::action_reply(action.result.id, message);
            if (action.result.outcome == ActionOutcome::acknowledged) {
                std::size_t bytes = 0;
                if (action.output) action.result.value = dbus::text(message, action.output, bytes);
                require(sd_bus_message_at_end(message, true));
                action.state.invalidate();
            }
            action.complete = true;
        } catch (...) { action.state.failure = std::current_exception(); }
        return 0;
    }
    void advance() {
        if (installed != 2 || query || !refresh_at || Clock::now() < *refresh_at) return;
        refresh_at.reset();
        if (data.owner.empty()) {
            auto message = dbus::method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner");
            check(sd_bus_message_append(message.get(), "s", service));
            check(sd_bus_call_async(bus, &query, message.get(), owner_reply, this, UINT64_MAX));
        } else {
            auto message = dbus::method(bus, data.owner.c_str(), root, "org.freedesktop.DBus.ObjectManager", "GetManagedObjects");
            read_epoch = epoch;
            check(sd_bus_call_async(bus, &query, message.get(), read_reply, this, UINT64_MAX));
        }
    }
    template<class T> const T& object(const std::vector<T>& values, std::uint64_t id) {
        if (data.phase != Phase::ready) throw std::runtime_error("storage is not ready");
        const auto found = std::ranges::find(values, id, &T::id);
        if (found == values.end()) throw std::runtime_error("storage object is stale");
        const auto live = identities.find(found->path);
        if (live == identities.end() || live->second != id) throw std::runtime_error("storage object is stale");
        return *found;
    }
    std::uint64_t submit(const std::string& path, const char* interface, const char* method,
        bool interactive, char output = 0, std::optional<std::string_view> argument = {}, const MountOptions* mount = nullptr) {
        if (actions.size() == operation_limit) throw std::runtime_error("storage operation limit reached (16)");
        actions.reserve(operation_limit);
        cancelled.reserve(operation_limit);
        auto action = std::make_unique<Action>(*this);
        action->result.id = allocate();
        action->output = output;
        auto message = dbus::method(bus, data.owner.c_str(), path.c_str(), interface, method);
        check(sd_bus_message_set_allow_interactive_authorization(message.get(), interactive));
        if (argument) {
            valid_text(*argument);
            if (interface == encrypted_interface) check(sd_bus_message_sensitive(message.get()));
            std::string copy(*argument);
            const int result = sd_bus_message_append(message.get(), "s", copy.c_str());
            if (interface == encrypted_interface) explicit_bzero(copy.data(), copy.size());
            check(result);
        }
        check(sd_bus_message_open_container(message.get(), 'a', "{sv}"));
        check(sd_bus_message_open_container(message.get(), 'e', "sv"));
        check(sd_bus_message_append(message.get(), "s", "auth.no_user_interaction"));
        check(sd_bus_message_open_container(message.get(), 'v', "b"));
        check(sd_bus_message_append(message.get(), "b", !interactive));
        check(sd_bus_message_close_container(message.get()));
        check(sd_bus_message_close_container(message.get()));
        if (mount) {
            valid_text(mount->filesystem); valid_text(mount->options);
            if (!mount->filesystem.empty()) option(message.get(), "fstype", mount->filesystem);
            if (!mount->options.empty()) option(message.get(), "options", mount->options);
        }
        check(sd_bus_message_close_container(message.get()));
        check(sd_bus_call_async(bus, &action->slot, message.get(), action_reply, action.get(), UINT64_MAX));
        const auto id = action->result.id;
        actions.push_back(std::move(action));
        return id;
    }
};

Connection::Connection() : state_(std::make_unique<State>()) {}
Connection::~Connection() { stop(); }
const dbus::Status& Connection::status() const noexcept { return state_->status; }
std::shared_ptr<const Snapshot> Connection::snapshot() const noexcept { return state_->published; }

std::vector<Result> Connection::stop() noexcept {
    auto& state = *state_;
    auto results = std::move(state.cancelled);
    state.cancelled.clear();
    for (auto& action : state.actions) {
        if (!action->complete) {
            action->result.outcome = ActionOutcome::cancelled;
            action->result.may_have_executed = true;
        }
        results.push_back(std::move(action->result));
    }
    state.actions.clear();
    state.query = sd_bus_slot_unref(state.query);
    state.signals = sd_bus_slot_unref(state.signals);
    state.owner_watch = sd_bus_slot_unref(state.owner_watch);
    state.bus = sd_bus_close_unref(state.bus);
    state.status = {}; state.data = {}; state.published.reset(); state.identities.clear();
    state.refresh_at.reset(); state.failure = {};
    state.more = state.changed = false; state.installed = state.retries = 0;
    ++state.generation; ++state.epoch;
    return results;
}
std::expected<void, std::string> Connection::start(const Options& options) {
    auto& state = *state_;
    if (!state.actions.empty()) return std::unexpected("storage operations await completion");
    stop();
    const auto result = attempt([&] {
        dbus::open(state.bus, options.address, true);
        state.status.phase = dbus::Phase::connecting;
        check(sd_bus_add_match_async(state.bus, &state.owner_watch,
            "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.freedesktop.UDisks2'",
            State::owner_changed, State::match_installed, &state));
        check(sd_bus_add_match_async(state.bus, &state.signals,
            "type='signal',sender='org.freedesktop.UDisks2',path_namespace='/org/freedesktop/UDisks2'",
            State::signal, State::match_installed, &state));
        state.changed = true;
    });
    if (!result) { stop(); state.status = {dbus::Phase::failed, result.error()}; }
    return result;
}
void Connection::refresh() {
    auto& state = *state_;
    if (!state.bus) return;
    ++state.epoch; state.retries = 0; state.refresh_at = Clock::now();
    if (!state.data.owner.empty()) { state.data.phase = Phase::synchronizing; state.data.error.clear(); state.changed = true; }
}
WaitSet Connection::prepare_wait() {
    auto& state = *state_;
    WaitSet wait;
    wait.generation = ++state.generation;
    if (!state.bus) return wait;
    dbus::prepare(state.bus, wait.fd, wait.deadline);
    const auto due = [&](auto at) { if (at && (!wait.deadline || *at < *wait.deadline)) wait.deadline = at; };
    if (!state.query) due(state.refresh_at);
    if (state.more || state.changed || std::ranges::any_of(state.actions, [](const auto& action) { return action->complete; }))
        wait.deadline = Clock::time_point::min();
    return wait;
}
Update Connection::dispatch(const WaitSet& ready) {
    auto& state = *state_;
    if (!state.bus || ready.generation != state.generation) return {};
    ++state.generation;
    const auto before = state.status;
    const auto revision = state.published ? state.published->revision : 0;
    Update update;
    try {
        state.more = dbus::process(state.bus, state.failure);
        if (state.installed == 2 && check(sd_bus_is_ready(state.bus)))
            state.status = {dbus::Phase::ready, {}};
        state.advance();
        if (state.changed) {
            if (!state.published || *state.published != state.data) {
                if (state.data.revision == UINT64_MAX) throw std::runtime_error("storage revisions exhausted");
                ++state.data.revision;
                state.published = std::make_shared<const Snapshot>(state.data);
            }
            state.changed = false;
        }
        update.results.reserve(state.actions.size());
        std::erase_if(state.actions, [&](auto& action) {
            if (!action->complete) return false;
            update.results.push_back(std::move(action->result));
            return true;
        });
    } catch (const std::exception& error) {
        update.results = stop();
        for (auto& result : update.results) if (result.outcome == ActionOutcome::cancelled) {
            result.outcome = ActionOutcome::failed;
            result.error = error.what();
        }
        state.status = {dbus::Phase::failed, error.what()};
    }
    update.status_changed = before != state.status;
    update.snapshot_changed = revision != (state.published ? state.published->revision : 0);
    return update;
}
std::expected<std::uint64_t, std::string> Connection::mount(std::uint64_t id, const MountOptions& options) {
    return attempt([&] {
        const auto& block = state_->object(state_->data.blocks, id);
        if (!block.filesystem) throw std::runtime_error("block has no filesystem");
        return state_->submit(block.path, filesystem_interface, "Mount", options.interactive, 's', {}, &options);
    });
}
std::expected<std::uint64_t, std::string> Connection::unmount(std::uint64_t id, bool interactive) {
    return attempt([&] {
        const auto& block = state_->object(state_->data.blocks, id);
        if (!block.filesystem) throw std::runtime_error("block has no filesystem");
        return state_->submit(block.path, filesystem_interface, "Unmount", interactive);
    });
}
std::expected<std::uint64_t, std::string> Connection::set_label(std::uint64_t id, std::string_view label, bool interactive) {
    return attempt([&] {
        const auto& block = state_->object(state_->data.blocks, id);
        if (!block.filesystem) throw std::runtime_error("block has no filesystem");
        return state_->submit(block.path, filesystem_interface, "SetLabel", interactive, 0, label);
    });
}
std::expected<std::uint64_t, std::string> Connection::unlock(std::uint64_t id, std::string_view passphrase, bool interactive) {
    return attempt([&] {
        const auto& block = state_->object(state_->data.blocks, id);
        if (!block.encrypted) throw std::runtime_error("block is not encrypted");
        return state_->submit(block.path, encrypted_interface, "Unlock", interactive, 'o', passphrase);
    });
}
std::expected<std::uint64_t, std::string> Connection::lock(std::uint64_t id, bool interactive) {
    return attempt([&] {
        const auto& block = state_->object(state_->data.blocks, id);
        if (!block.encrypted) throw std::runtime_error("block is not encrypted");
        return state_->submit(block.path, encrypted_interface, "Lock", interactive);
    });
}
std::expected<std::uint64_t, std::string> Connection::eject(std::uint64_t id, bool interactive) {
    return attempt([&] {
        const auto& drive = state_->object(state_->data.drives, id);
        if (!drive.ejectable) throw std::runtime_error("drive is not ejectable");
        return state_->submit(drive.path, drive_interface, "Eject", interactive);
    });
}
std::expected<std::uint64_t, std::string> Connection::power_off(std::uint64_t id, bool interactive) {
    return attempt([&] {
        const auto& drive = state_->object(state_->data.drives, id);
        if (!drive.can_power_off) throw std::runtime_error("drive cannot power off");
        return state_->submit(drive.path, drive_interface, "PowerOff", interactive);
    });
}
std::expected<std::uint64_t, std::string> Connection::cancel_job(std::uint64_t id, bool interactive) {
    return attempt([&] {
        const auto& job = state_->object(state_->data.jobs, id);
        if (!job.cancelable) throw std::runtime_error("storage job is not cancelable");
        return state_->submit(job.path, job_interface, "Cancel", interactive);
    });
}
std::expected<void, std::string> Connection::cancel(std::uint64_t id) {
    return attempt([&] {
        const auto found = std::ranges::find_if(state_->actions, [&](const auto& action) { return action->result.id == id; });
        if (found == state_->actions.end() || (*found)->complete) throw std::runtime_error("storage operation is stale");
        auto& action = **found;
        action.slot = sd_bus_slot_unref(action.slot);
        action.result.outcome = ActionOutcome::cancelled;
        action.result.may_have_executed = true;
        action.complete = true;
    });
}
}
