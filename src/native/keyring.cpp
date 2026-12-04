#include <hyprworks/keyring.hpp>
#include <libsecret/secret.h>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <sys/eventfd.h>
#include <unistd.h>

namespace hyprworks::keyring {
namespace {

constexpr std::size_t max_secret_bytes = 1024 * 1024;
std::atomic<unsigned> active_contexts{0};

struct AsyncLifetime {
    GMainContext* context = nullptr;
    unsigned pending = 0;

    void retain(GObject* object) {
        static const auto key = g_quark_from_static_string("hyprworks-keyring-async-lifetime");
        if (g_object_get_qdata(object, key)) return;
        ++pending;
        g_object_set_qdata_full(object, key, this, [](void* data) {
            auto& lifetime = *static_cast<AsyncLifetime*>(data);
            auto* source = g_idle_source_new();
            g_source_set_priority(source, G_PRIORITY_DEFAULT);
            g_source_set_callback(source, [](void* data) -> gboolean {
                --static_cast<AsyncLifetime*>(data)->pending;
                return G_SOURCE_REMOVE;
            }, data, nullptr);
            g_source_attach(source, lifetime.context);
            g_source_unref(source);
        });
    }
};

struct KeyringService {
    SecretService parent;
    AsyncLifetime* lifetime;
};

using KeyringServiceClass = SecretServiceClass;

G_DEFINE_TYPE(KeyringService, keyring_service, SECRET_TYPE_SERVICE)

struct PromptCall {
    SecretPrompt* prompt;
    AsyncLifetime* lifetime;
    GVariantType* expected;
    guint subscription = 0;
    bool seen = false, dismissed = false, finished = false, returned = false;
    GVariant* value = nullptr;
    GError* error = nullptr;

    ~PromptCall() {
        g_object_unref(prompt);
        if (expected) g_variant_type_free(expected);
        if (value) g_variant_unref(value);
        if (error) g_error_free(error);
    }
};

void finish_prompt(GTask* task) {
    auto& call = *static_cast<PromptCall*>(g_task_get_task_data(task));
    if (call.returned || !call.finished || (!call.seen && call.value && !call.error)) return;
    call.returned = true;
    g_object_ref(task);
    g_dbus_connection_signal_unsubscribe(g_dbus_proxy_get_connection(G_DBUS_PROXY(call.prompt)),
        std::exchange(call.subscription, 0));
    if ((call.seen && call.dismissed) || (!call.value && !call.error)) {
        g_clear_error(&call.error);
        call.error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "keyring prompt dismissed");
        if (auto* cancellable = g_task_get_cancellable(task)) g_cancellable_cancel(cancellable);
    } else if (!call.error && call.expected && !g_variant_is_of_type(call.value, call.expected)) {
        call.error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "invalid keyring prompt result");
    }
    if (call.error) g_task_return_error(task, std::exchange(call.error, nullptr));
    else g_task_return_pointer(task, std::exchange(call.value, nullptr), reinterpret_cast<GDestroyNotify>(g_variant_unref));
    g_object_unref(task);
}

void prompt_async(SecretService* service, SecretPrompt* prompt, const GVariantType* expected,
    GCancellable* cancellable, GAsyncReadyCallback callback, void* data) {
    auto& lifetime = *reinterpret_cast<KeyringService*>(service)->lifetime;
    auto* task = g_task_new(service, cancellable, callback, data);
    lifetime.retain(G_OBJECT(task));
    g_task_set_check_cancellable(task, false);
    auto* call = new PromptCall{SECRET_PROMPT(g_object_ref(prompt)), &lifetime,
        expected ? g_variant_type_copy(expected) : nullptr};
    g_task_set_task_data(task, call, [](void* data) { delete static_cast<PromptCall*>(data); });
    auto* proxy = G_DBUS_PROXY(prompt);
    call->subscription = g_dbus_connection_signal_subscribe(g_dbus_proxy_get_connection(proxy),
        g_dbus_proxy_get_name(proxy), "org.freedesktop.Secret.Prompt", "Completed",
        g_dbus_proxy_get_object_path(proxy), nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant* parameters, void* data) {
            auto* task = G_TASK(data);
            auto& call = *static_cast<PromptCall*>(g_task_get_task_data(task));
            if (call.seen) return;
            call.seen = true;
            gboolean dismissed = true;
            if (g_variant_is_of_type(parameters, G_VARIANT_TYPE("(bv)")))
                g_variant_get_child(parameters, 0, "b", &dismissed);
            call.dismissed = dismissed;
            finish_prompt(task);
        }, g_object_ref(task), g_object_unref);
    secret_prompt_perform(prompt, nullptr, nullptr, cancellable,
        [](GObject* object, GAsyncResult* result, void* data) {
            auto* task = G_TASK(data);
            auto& call = *static_cast<PromptCall*>(g_task_get_task_data(task));
            call.lifetime->retain(G_OBJECT(result));
            call.value = secret_prompt_perform_finish(SECRET_PROMPT(object), result, &call.error);
            call.finished = true;
            finish_prompt(task);
            g_object_unref(task);
        }, task);
}

GObject* service_constructor(GType type, guint count, GObjectConstructParam* properties) {
    auto* proxy_class = G_OBJECT_CLASS(g_type_class_peek(G_TYPE_DBUS_PROXY));
    return proxy_class->constructor(type, count, properties);
}

void keyring_service_class_init(KeyringServiceClass* klass) {
    G_OBJECT_CLASS(klass)->constructor = service_constructor;
    klass->prompt_async = prompt_async;
    klass->prompt_finish = [](SecretService*, GAsyncResult* result, GError** error) {
        return static_cast<GVariant*>(g_task_propagate_pointer(G_TASK(result), error));
    };
}

void keyring_service_init(KeyringService* service) { service->lifetime = nullptr; }

bool valid_text(std::string_view text, std::size_t limit) {
    return text.size() <= limit && !text.contains('\0') &&
        (text.empty() || g_utf8_validate(text.data(), static_cast<gssize>(text.size()), nullptr));
}

std::expected<void, std::string> validate(std::span<const Attribute> attributes, const Options& options) {
    if (attributes.empty() || attributes.size() > 32)
        return std::unexpected("keyring requires between 1 and 32 attributes");
    std::size_t bytes = 0;
    for (std::size_t i = 0; i < attributes.size(); ++i) {
        const auto& attribute = attributes[i];
        bytes += attribute.name.size() + attribute.value.size();
        if (attribute.name.empty() || !valid_text(attribute.name, 256) ||
            !valid_text(attribute.value, 4096) || bytes > 16384)
            return std::unexpected("invalid keyring attributes or attribute budget exceeded");
        for (std::size_t j = 0; j < i; ++j)
            if (attributes[j].name == attribute.name) return std::unexpected("duplicate keyring attribute");
    }
    if (options.timeout < std::chrono::milliseconds(1) || options.timeout > std::chrono::minutes(2))
        return std::unexpected("keyring timeout must be between 1 and 120000 milliseconds");
    return {};
}

}

Secret::Secret(_SecretValue* value) noexcept : value_(value) {}
Secret::~Secret() { if (value_) secret_value_unref(value_); }
Secret::Secret(Secret&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
Secret& Secret::operator=(Secret&& other) noexcept {
    if (this != &other) {
        if (value_) secret_value_unref(value_);
        value_ = std::exchange(other.value_, nullptr);
    }
    return *this;
}
std::span<const std::byte> Secret::bytes() const noexcept {
    if (!value_) return {};
    gsize length = 0;
    const auto* value = secret_value_get(value_, &length);
    return {reinterpret_cast<const std::byte*>(value), length};
}
std::string_view Secret::content_type() const noexcept {
    if (!value_) return {};
    const auto* type = secret_value_get_content_type(value_);
    return type ? std::string_view(type) : std::string_view{};
}

struct Connection::State {
    enum class Kind { lookup, store, remove };
    enum class Stage { queued, lookup_pending, store_pending, search_ready, search_pending, delete_ready, delete_pending, complete };
    struct Operation {
        Kind kind;
        Stage stage = Stage::queued;
        std::uint64_t id;
        GHashTable* attributes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
        GCancellable* cancellable = g_cancellable_new();
        SecretItem* item = nullptr;
        std::string label, collection;
        std::optional<Secret> value;
        std::optional<Clock::time_point> deadline;
        unsigned removed = 0;
        bool unlock = false, submitted = false, terminal = false, cancel_requested = false;

        Operation(Kind kind, std::uint64_t id, std::span<const Attribute> values, const Options& options)
            : kind(kind), id(id), deadline(Clock::now() + options.timeout) {
            for (const auto& attribute : values)
                g_hash_table_insert(attributes, g_strndup(attribute.name.data(), attribute.name.size()),
                    g_strndup(attribute.value.empty() ? "" : attribute.value.data(), attribute.value.size()));
        }
        ~Operation() {
            g_clear_object(&item);
            g_hash_table_unref(attributes);
            g_object_unref(cancellable);
        }
    };

    std::mutex mutex;
    GMainContext* context = nullptr;
    AsyncLifetime lifetime;
    GCancellable* opening_cancel = nullptr;
    GDBusConnection* bus = nullptr;
    SecretService* service = nullptr;
    guint owner_watch = 0;
    gulong closed_handler = 0;
    std::string owner;
    int fd = -1;
    Status status{Phase::connecting, {}};
    std::unique_ptr<Operation> operation;
    std::optional<Result> result;
    std::optional<Clock::time_point> opening_deadline = Clock::now() + std::chrono::seconds(10);
    bool opening = true, opening_cancel_requested = false, stopping = false, done = false;
    bool watch_live = false, bus_closing = false, bus_closed = false, close_finished = false;

    State() {
        if (active_contexts.fetch_add(1) >= 8) {
            active_contexts.fetch_sub(1);
            throw std::runtime_error("keyring context limit reached (8), including draining connections");
        }
        fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (fd < 0) {
            active_contexts.fetch_sub(1);
            throw std::system_error(errno, std::generic_category(), "keyring event descriptor");
        }
        context = g_main_context_new();
        lifetime.context = context;
        opening_cancel = g_cancellable_new();
    }
    ~State() {
        g_clear_object(&opening_cancel);
        g_main_context_unref(context);
        ::close(fd);
        active_contexts.fetch_sub(1);
    }

    void notify() noexcept {
        const std::uint64_t value = 1;
        while (::write(fd, &value, sizeof(value)) < 0 && errno == EINTR) {}
    }

    void cancel_operation(ActionOutcome outcome, const char* error) {
        if (!operation || operation->terminal) return;
        Result completed;
        completed.id = operation->id;
        completed.outcome = outcome;
        completed.may_have_executed = operation->submitted;
        completed.error = error;
        result = std::move(completed);
        operation->terminal = true;
        operation->deadline.reset();
        operation->cancel_requested = true;
        notify();
        g_main_context_wakeup(context);
    }

    void fail(const char* error) {
        std::lock_guard lock(mutex);
        if (stopping) return;
        status = {Phase::failed, error};
        opening_cancel_requested = true;
        cancel_operation(ActionOutcome::failed, error);
        notify();
    }

    bool opening_live() {
        std::lock_guard lock(mutex);
        if (opening_deadline && Clock::now() >= *opening_deadline) {
            status = {Phase::failed, "keyring connection timed out"};
            opening_cancel_requested = true;
        }
        return opening && status.phase == Phase::connecting && !stopping && !opening_cancel_requested;
    }

    void finish_open(bool success, const char* error = "Secret Service is unavailable") {
        std::lock_guard lock(mutex);
        opening = false;
        if (opening_deadline && Clock::now() >= *opening_deadline)
            status = {Phase::failed, "keyring connection timed out"};
        opening_deadline.reset();
        if (!stopping && status.phase == Phase::connecting)
            status = success ? Status{Phase::ready, {}} : Status{Phase::failed, error};
        notify();
    }

    static void session_ready(GObject* object, GAsyncResult* result, void* data) {
        auto& state = *static_cast<State*>(data);
        state.lifetime.retain(G_OBJECT(result));
        const bool success = secret_service_ensure_session_finish(SECRET_SERVICE(object), result, nullptr);
        state.finish_open(success);
    }

    static void service_ready(GObject* object, GAsyncResult* result, void* data) {
        auto& state = *static_cast<State*>(data);
        state.lifetime.retain(G_OBJECT(result));
        state.service = SECRET_SERVICE(g_async_initable_new_finish(G_ASYNC_INITABLE(object), result, nullptr));
        if (!state.service || !state.opening_live()) {
            state.finish_open(false);
            return;
        }
        auto* proxy = G_DBUS_PROXY(state.service);
        if (g_dbus_proxy_get_connection(proxy) != state.bus ||
            g_strcmp0(g_dbus_proxy_get_name(proxy), state.owner.c_str()) ||
            g_strcmp0(g_dbus_proxy_get_object_path(proxy), "/org/freedesktop/secrets") ||
            g_strcmp0(g_dbus_proxy_get_interface_name(proxy), "org.freedesktop.Secret.Service")) {
            state.finish_open(false, "cannot bind Secret Service to its unique owner");
            return;
        }
        reinterpret_cast<KeyringService*>(state.service)->lifetime = &state.lifetime;
        secret_service_ensure_session(state.service, state.opening_cancel, session_ready, &state);
    }

    static void name_appeared(GDBusConnection* bus, const char*, const char* owner, void* data) {
        auto& state = *static_cast<State*>(data);
        if (!state.owner.empty()) {
            if (state.owner != owner) state.fail("Secret Service owner changed");
            return;
        }
        if (!state.opening_live()) {
            state.finish_open(false);
            return;
        }
        if (!g_dbus_is_unique_name(owner)) {
            state.finish_open(false, "invalid Secret Service owner");
            return;
        }
        state.owner = owner;
        g_async_initable_new_async(keyring_service_get_type(), G_PRIORITY_DEFAULT, state.opening_cancel,
            service_ready, &state, "g-connection", bus, "g-bus-type", G_BUS_TYPE_NONE,
            "g-name", owner, "g-object-path", "/org/freedesktop/secrets",
            "g-interface-name", "org.freedesktop.Secret.Service", "g-flags", G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START,
            "flags", SECRET_SERVICE_NONE, nullptr);
    }

    static void name_vanished(GDBusConnection*, const char*, void* data) {
        auto& state = *static_cast<State*>(data);
        if (state.owner.empty()) state.finish_open(false);
        else state.fail("Secret Service owner changed");
    }

    static void bus_ready(GObject*, GAsyncResult* result, void* data) {
        auto& state = *static_cast<State*>(data);
        state.lifetime.retain(G_OBJECT(result));
        state.bus = g_dbus_connection_new_for_address_finish(result, nullptr);
        if (!state.bus || !state.opening_live()) {
            state.finish_open(false);
            return;
        }
        g_dbus_connection_set_exit_on_close(state.bus, false);
        state.closed_handler = g_signal_connect(state.bus, "closed", G_CALLBACK(+[](GDBusConnection*, gboolean, GError*, void* data) {
            auto& state = *static_cast<State*>(data);
            state.bus_closed = true;
            state.fail("Secret Service connection closed");
        }), &state);
        state.watch_live = true;
        state.owner_watch = g_bus_watch_name_on_connection(state.bus, "org.freedesktop.secrets",
            G_BUS_NAME_WATCHER_FLAGS_AUTO_START, name_appeared, name_vanished, &state, [](void* data) {
                auto& state = *static_cast<State*>(data);
                state.watch_live = false;
                g_main_context_wakeup(state.context);
            });
    }

    bool operation_live() {
        std::lock_guard lock(mutex);
        if (operation->deadline && Clock::now() >= *operation->deadline)
            cancel_operation(ActionOutcome::failed, "keyring operation timed out");
        return !operation->terminal && !stopping && status.phase == Phase::ready;
    }

    void finish_operation(Result completed) {
        std::lock_guard lock(mutex);
        if (operation->deadline && Clock::now() >= *operation->deadline)
            cancel_operation(ActionOutcome::failed, "keyring operation timed out");
        completed.id = operation->id;
        completed.may_have_executed = operation->submitted;
        if (!operation->terminal && !stopping) result = std::move(completed);
        operation->terminal = true;
        operation->deadline.reset();
        operation->stage = Stage::complete;
        notify();
    }

    static void set_error(Result& completed, GError* error) {
        completed.outcome = ActionOutcome::failed;
        completed.error = "Secret Service operation failed";
        completed.found.reset();
        if (g_error_matches(error, SECRET_ERROR, SECRET_ERROR_IS_LOCKED)) {
            completed.outcome = ActionOutcome::rejected;
            completed.locked = true;
            completed.error = "keyring item is locked";
        } else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            completed.outcome = ActionOutcome::cancelled;
            completed.error.clear();
        }
    }

    static void completed(GObject* object, GAsyncResult* result, void* data) {
        auto& state = *static_cast<State*>(data);
        state.lifetime.retain(G_OBJECT(result));
        auto& operation = *state.operation;
        Result completed;
        completed.outcome = ActionOutcome::acknowledged;
        GError* error = nullptr;
        if (operation.kind == Kind::lookup) {
            const auto free_items = [](GList* items) { g_list_free_full(items, g_object_unref); };
            const std::unique_ptr<GList, decltype(free_items)> items(
                secret_service_search_finish(SECRET_SERVICE(object), result, &error), free_items);
            if (!error && state.operation_live()) {
                completed.found = bool(items);
                if (items) {
                    auto* item = SECRET_ITEM(items->data);
                    completed.locked = bool(secret_item_get_locked(item));
                    if (*completed.locked) {
                        completed.outcome = ActionOutcome::rejected;
                        completed.error = "keyring item is locked";
                    } else {
                        auto* value = secret_item_get_secret(item);
                        if (value) {
                            Secret secret(value);
                            if (secret.bytes().size() > max_secret_bytes || !valid_text(secret.content_type(), 256)) {
                                completed.outcome = ActionOutcome::failed;
                                completed.error = "keyring secret or content type exceeds its limit";
                            } else {
                                completed.secret = std::move(secret);
                            }
                        } else {
                            completed.outcome = ActionOutcome::failed;
                            completed.error = "Secret Service returned no value for an existing item";
                        }
                    }
                }
            }
        } else {
            if (!secret_service_store_finish(SECRET_SERVICE(object), result, &error) && !error) {
                completed.outcome = ActionOutcome::rejected;
                completed.error = "keyring store was not accepted";
            }
        }
        if (error) {
            set_error(completed, error);
            g_error_free(error);
        }
        state.finish_operation(std::move(completed));
    }

    static void remove_searched(GObject* object, GAsyncResult* result, void* data) {
        auto& state = *static_cast<State*>(data);
        state.lifetime.retain(G_OBJECT(result));
        GError* error = nullptr;
        const auto free_items = [](GList* items) { g_list_free_full(items, g_object_unref); };
        const std::unique_ptr<GList, decltype(free_items)> items(
            secret_service_search_finish(SECRET_SERVICE(object), result, &error), free_items);
        Result completed;
        completed.outcome = ActionOutcome::acknowledged;
        if (error) {
            set_error(completed, error);
            g_error_free(error);
        } else if (state.operation_live()) {
            if (items && !secret_item_get_locked(SECRET_ITEM(items->data))) {
                if (state.operation->removed < 32) {
                    state.operation->item = SECRET_ITEM(g_object_ref(items->data));
                    state.operation->stage = Stage::delete_ready;
                    return;
                }
                completed.outcome = ActionOutcome::failed;
                completed.error = "keyring removal limit exceeded (32)";
            } else {
                completed.found = state.operation->removed != 0;
                if (items) completed.locked = true;
            }
        }
        state.finish_operation(std::move(completed));
    }

    static void removed(GObject* object, GAsyncResult* result, void* data) {
        auto& state = *static_cast<State*>(data);
        state.lifetime.retain(G_OBJECT(result));
        GError* error = nullptr;
        const bool success = secret_item_delete_finish(SECRET_ITEM(object), result, &error);
        g_clear_object(&state.operation->item);
        if (success && state.operation_live()) {
            ++state.operation->removed;
            state.operation->stage = Stage::search_ready;
            return;
        }
        Result completed;
        set_error(completed, error);
        if (error) g_error_free(error);
        state.finish_operation(std::move(completed));
    }

    void run() {
        g_main_context_push_thread_default(context);
        const auto* address = g_getenv("DBUS_SESSION_BUS_ADDRESS");
        if (!address || !*address || strnlen(address, 65537) > 65536) {
            finish_open(false, "session bus address is unavailable");
        } else {
            g_dbus_connection_new_for_address(address,
                static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                    G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
                nullptr, opening_cancel, bus_ready, this);
        }
        for (;;) {
            GCancellable* cancel_opening = nullptr;
            GCancellable* cancel_request = nullptr;
            Operation* request = nullptr;
            Stage issue = Stage::complete;
            bool shutting_down = false, finished = false;
            std::unique_ptr<Operation> released;
            {
                std::lock_guard lock(mutex);
                shutting_down = stopping || status.phase == Phase::failed;
                if ((opening_cancel_requested || shutting_down) && !g_cancellable_is_cancelled(opening_cancel))
                    cancel_opening = G_CANCELLABLE(g_object_ref(opening_cancel));
                if (operation) {
                    if (operation->deadline && Clock::now() >= *operation->deadline)
                        cancel_operation(ActionOutcome::failed, "keyring operation timed out");
                    if (operation->cancel_requested && !g_cancellable_is_cancelled(operation->cancellable))
                        cancel_request = G_CANCELLABLE(g_object_ref(operation->cancellable));
                    const bool ready = operation->stage == Stage::queued || operation->stage == Stage::search_ready ||
                        operation->stage == Stage::delete_ready;
                    if (ready && (shutting_down || operation->terminal)) operation->stage = Stage::complete;
                    else if (ready && status.phase == Phase::ready) {
                        request = operation.get();
                        if (operation->stage == Stage::delete_ready) issue = Stage::delete_pending;
                        else if (operation->stage == Stage::search_ready || operation->kind == Kind::remove)
                            issue = Stage::search_pending;
                        else issue = operation->kind == Kind::lookup ? Stage::lookup_pending : Stage::store_pending;
                        operation->stage = issue;
                        operation->submitted |= issue != Stage::search_pending;
                    }
                    if (operation->stage == Stage::complete && !lifetime.pending) {
                        released = std::move(operation);
                        notify();
                    }
                }
                finished = !opening && !operation && shutting_down;
            }
            released.reset();
            if (cancel_opening) { g_cancellable_cancel(cancel_opening); g_object_unref(cancel_opening); }
            if (cancel_request) { g_cancellable_cancel(cancel_request); g_object_unref(cancel_request); }
            if (request) {
                if (issue == Stage::lookup_pending) {
                    const auto flags = static_cast<SecretSearchFlags>(SECRET_SEARCH_LOAD_SECRETS |
                        (request->unlock ? SECRET_SEARCH_UNLOCK : 0));
                    secret_service_search(service, nullptr, request->attributes, flags, request->cancellable, completed, this);
                } else if (issue == Stage::store_pending) {
                    secret_service_store(service, nullptr, request->attributes, request->collection.c_str(),
                        request->label.c_str(), request->value->value_, request->cancellable, completed, this);
                    request->value.reset();
                } else if (issue == Stage::search_pending) {
                    secret_service_search(service, nullptr, request->attributes, SECRET_SEARCH_NONE,
                        request->cancellable, remove_searched, this);
                } else if (issue == Stage::delete_pending) {
                    secret_item_delete(request->item, request->cancellable, removed, this);
                }
            }
            if (shutting_down && bus && !bus_closing) {
                bus_closing = true;
                g_dbus_connection_close(bus, nullptr, [](GObject* object, GAsyncResult* result, void* data) {
                    auto& state = *static_cast<State*>(data);
                    state.lifetime.retain(G_OBJECT(result));
                    g_dbus_connection_close_finish(G_DBUS_CONNECTION(object), result, nullptr);
                    state.bus_closed = g_dbus_connection_is_closed(G_DBUS_CONNECTION(object));
                    state.close_finished = true;
                }, this);
            }
            if (finished && (!bus || (close_finished && bus_closed)) && !lifetime.pending) break;
            g_main_context_iteration(context, true);
        }
        if (owner_watch) g_bus_unwatch_name(std::exchange(owner_watch, 0));
        if (service) {
            lifetime.retain(G_OBJECT(service));
            g_clear_object(&service);
        }
        if (bus) {
            if (closed_handler) g_signal_handler_disconnect(bus, std::exchange(closed_handler, 0));
            lifetime.retain(G_OBJECT(bus));
            g_clear_object(&bus);
        }
        g_clear_object(&opening_cancel);
        while (watch_live || lifetime.pending) g_main_context_iteration(context, true);
        bool drained = false;
        auto* barrier = g_idle_source_new();
        g_source_set_priority(barrier, G_PRIORITY_LOW);
        g_source_set_callback(barrier, [](void* data) -> gboolean {
            *static_cast<bool*>(data) = true;
            return G_SOURCE_REMOVE;
        }, &drained, nullptr);
        g_source_attach(barrier, context);
        g_source_unref(barrier);
        while (!drained) g_main_context_iteration(context, true);
        g_main_context_pop_thread_default(context);
        {
            std::lock_guard lock(mutex);
            done = true;
            notify();
        }
    }

    std::expected<void, std::string> admit(std::uint64_t next_id) const {
        if (stopping || status.phase != Phase::ready) return std::unexpected("keyring is not ready");
        if (operation || result) return std::unexpected("a keyring operation or result is pending");
        if (next_id == std::numeric_limits<std::uint64_t>::max()) return std::unexpected("keyring request IDs exhausted");
        return {};
    }
};

Connection::Connection() = default;
Connection::~Connection() { stop(); }

std::expected<void, std::string> Connection::start() {
    if (state_) {
        std::lock_guard lock(state_->mutex);
        if (state_->operation || state_->opening || (state_->stopping && !state_->done))
            return std::unexpected("a keyring operation is still draining");
        if (state_->result) return std::unexpected("a keyring result awaits delivery");
    }
    stop();
    state_.reset();
    try {
        auto state = std::make_shared<State>();
        std::thread([state] { state->run(); }).detach();
        state_ = std::move(state);
        status_ = {Phase::connecting, {}};
        ++generation_;
        return {};
    } catch (const std::exception&) {
        status_ = {Phase::failed, "cannot start keyring async context (limit 8, including draining connections)"};
        return std::unexpected(status_.error);
    }
}

std::optional<Result> Connection::stop() noexcept {
    ++generation_;
    status_ = {};
    if (!state_) return {};
    std::lock_guard lock(state_->mutex);
    state_->stopping = true;
    state_->opening_deadline.reset();
    state_->opening_cancel_requested = true;
    state_->cancel_operation(ActionOutcome::cancelled, "");
    auto result = std::exchange(state_->result, {});
    if (result) result->secret.reset();
    g_main_context_wakeup(state_->context);
    return result;
}

bool Connection::draining() const noexcept {
    if (!state_) return false;
    std::lock_guard lock(state_->mutex);
    return state_->stopping && !state_->done;
}

const Status& Connection::status() const noexcept { return status_; }

WaitSet Connection::prepare_wait() {
    WaitSet wait;
    wait.generation = ++generation_;
    if (!state_ || status_.phase == Phase::stopped) return wait;
    std::lock_guard lock(state_->mutex);
    wait.fd.fd = state_->fd;
    wait.deadline = state_->opening_deadline;
    if (state_->operation && state_->operation->deadline &&
        (!wait.deadline || state_->operation->deadline < wait.deadline))
        wait.deadline = state_->operation->deadline;
    if (state_->result || status_ != state_->status) wait.deadline = Clock::time_point::min();
    return wait;
}

Update Connection::dispatch(const WaitSet& ready) {
    if (!state_ || ready.generation != generation_ || ready.fd.fd != state_->fd ||
        status_.phase == Phase::stopped) return {};
    ++generation_;
    std::lock_guard lock(state_->mutex);
    std::uint64_t value;
    while (::read(state_->fd, &value, sizeof(value)) < 0 && errno == EINTR) {}
    const auto now = Clock::now();
    if (state_->opening_deadline && now >= *state_->opening_deadline) {
        state_->opening_deadline.reset();
        state_->status = {Phase::failed, "keyring connection timed out"};
        state_->opening_cancel_requested = true;
        g_main_context_wakeup(state_->context);
    }
    if (state_->operation && state_->operation->deadline && now >= *state_->operation->deadline)
        state_->cancel_operation(ActionOutcome::failed, "keyring operation timed out");
    Update update;
    update.status_changed = status_ != state_->status;
    status_ = state_->status;
    update.result = std::exchange(state_->result, {});
    return update;
}

std::expected<std::uint64_t, std::string> Connection::lookup(std::span<const Attribute> attributes, bool unlock, const Options& options) {
    if (const auto valid = validate(attributes, options); !valid) return std::unexpected(valid.error());
    if (!state_ || status_.phase != Phase::ready) return std::unexpected("keyring is not ready");
    std::lock_guard lock(state_->mutex);
    if (const auto admitted = state_->admit(next_id_); !admitted) return std::unexpected(admitted.error());
    auto operation = std::make_unique<State::Operation>(State::Kind::lookup, next_id_ + 1, attributes, options);
    operation->unlock = unlock;
    state_->operation = std::move(operation);
    ++generation_;
    g_main_context_wakeup(state_->context);
    return ++next_id_;
}

std::expected<std::uint64_t, std::string> Connection::store(std::span<const Attribute> attributes,
    std::span<const std::byte> secret, std::string_view label, std::string_view content_type,
    std::string_view collection, const Options& options) {
    if (const auto valid = validate(attributes, options); !valid) return std::unexpected(valid.error());
    if (secret.size() > max_secret_bytes) return std::unexpected("keyring secret exceeds 1048576 bytes");
    if (!valid_text(label, 4096) || content_type.empty() || !valid_text(content_type, 256) ||
        collection.empty() || !valid_text(collection, 1024))
        return std::unexpected("invalid keyring label, content type, or collection");
    if (collection.starts_with('/') && !g_variant_is_object_path(std::string(collection).c_str()))
        return std::unexpected("invalid keyring collection object path");
    if (!collection.starts_with('/')) {
        for (const char character : collection)
            if (!((character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
                (character >= '0' && character <= '9') || character == '_'))
                return std::unexpected("invalid keyring collection alias");
    }
    if (!state_ || status_.phase != Phase::ready) return std::unexpected("keyring is not ready");
    std::lock_guard lock(state_->mutex);
    if (const auto admitted = state_->admit(next_id_); !admitted) return std::unexpected(admitted.error());
    auto operation = std::make_unique<State::Operation>(State::Kind::store, next_id_ + 1, attributes, options);
    operation->label = label;
    operation->collection = collection;
    const std::string type(content_type);
    operation->value = Secret(secret_value_new(secret.empty() ? "" : reinterpret_cast<const char*>(secret.data()),
        static_cast<gssize>(secret.size()), type.c_str()));
    state_->operation = std::move(operation);
    ++generation_;
    g_main_context_wakeup(state_->context);
    return ++next_id_;
}

std::expected<std::uint64_t, std::string> Connection::remove(std::span<const Attribute> attributes, const Options& options) {
    if (const auto valid = validate(attributes, options); !valid) return std::unexpected(valid.error());
    if (!state_ || status_.phase != Phase::ready) return std::unexpected("keyring is not ready");
    std::lock_guard lock(state_->mutex);
    if (const auto admitted = state_->admit(next_id_); !admitted) return std::unexpected(admitted.error());
    state_->operation = std::make_unique<State::Operation>(State::Kind::remove, next_id_ + 1, attributes, options);
    ++generation_;
    g_main_context_wakeup(state_->context);
    return ++next_id_;
}

std::expected<void, std::string> Connection::cancel(std::uint64_t id) {
    if (!state_) return std::unexpected("unknown keyring request");
    std::lock_guard lock(state_->mutex);
    if (!state_->operation || state_->operation->id != id || state_->operation->terminal || state_->stopping)
        return std::unexpected("unknown keyring request");
    state_->cancel_operation(ActionOutcome::cancelled, "");
    ++generation_;
    return {};
}

}
