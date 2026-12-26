#include "launch.hpp"
#include "launch_protocol.hpp"
#include <gio/gdesktopappinfo.h>
#include <array>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using namespace hyprworks::native;
using namespace hyprworks::native::launch_protocol;

struct TokenContext {
    GAppLaunchContext parent;
    const char* token;
};
struct TokenContextClass { GAppLaunchContextClass parent; };

G_DEFINE_TYPE(TokenContext, token_context, G_TYPE_APP_LAUNCH_CONTEXT)

void token_context_class_init(TokenContextClass* type) {
    G_APP_LAUNCH_CONTEXT_CLASS(type)->get_startup_notify_id = [](GAppLaunchContext* context, GAppInfo*, GList*) -> char* {
        return g_strdup(reinterpret_cast<TokenContext*>(context)->token);
    };
}

void token_context_init(TokenContext* context) { context->token = nullptr; }

bool send_packet(Message message, std::string_view error = {}) noexcept {
    std::array<char, sizeof(Packet) + error_limit> bytes{};
    const Packet packet{magic, message};
    std::memcpy(bytes.data(), &packet, sizeof(packet));
    error = error.substr(0, error_limit);
    if (!error.empty()) std::memcpy(bytes.data() + sizeof(packet), error.data(), error.size());
    const auto size = sizeof(packet) + error.size();
    return send(reply_fd, bytes.data(), size, MSG_NOSIGNAL | MSG_DONTWAIT) == static_cast<ssize_t>(size);
}

[[noreturn]] void finish(Message message, std::string_view error = {}) noexcept {
    const bool sent = send_packet(message, error);
    _exit(sent ? 0 : 125);
}

std::string read_payload() {
    struct stat status{};
    const int seals = fcntl(request_fd, F_GET_SEALS);
    constexpr int required = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK;
    if (fstat(request_fd, &status) < 0 || !S_ISREG(status.st_mode) || status.st_size < 0 ||
        status.st_size > static_cast<off_t>(payload_limit) || seals < 0 || (seals & required) != required)
        throw std::runtime_error("invalid launch payload descriptor");
    std::string bytes(static_cast<std::size_t>(status.st_size), '\0');
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const auto count = pread(request_fd, bytes.data() + offset, bytes.size() - offset, static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw std::runtime_error("incomplete launch payload");
        offset += static_cast<std::size_t>(count);
    }
    close(request_fd);
    return bytes;
}

GDBusMessage* activation_message(GDBusConnection*, GDBusMessage* message, gboolean incoming, gpointer data) {
    if (incoming || g_dbus_message_get_message_type(message) != G_DBUS_MESSAGE_TYPE_METHOD_CALL ||
        g_strcmp0(g_dbus_message_get_interface(message), "org.freedesktop.Application"))
        return message;
    auto* body = g_dbus_message_get_body(message);
    const auto* method = g_dbus_message_get_member(message);
    if (!body || !((g_strcmp0(method, "Activate") == 0 && g_variant_is_of_type(body, G_VARIANT_TYPE("(a{sv})"))) ||
        (g_strcmp0(method, "Open") == 0 && g_variant_is_of_type(body, G_VARIANT_TYPE("(asa{sv})"))) ||
        (g_strcmp0(method, "ActivateAction") == 0 && g_variant_is_of_type(body, G_VARIANT_TYPE("(sava{sv})")))))
        return message;
    const auto count = g_variant_n_children(body);
    std::array<GVariant*, 3> children{};
    for (gsize i = 0; i < count; ++i) children[i] = g_variant_get_child_value(body, i);
    GVariantDict platform;
    g_variant_dict_init(&platform, children[count - 1]);
    const auto* context = static_cast<TokenContext*>(data);
    g_variant_dict_insert(&platform, "activation-token", "s", context->token);
    g_variant_unref(children[count - 1]);
    children[count - 1] = g_variant_ref_sink(g_variant_dict_end(&platform));
    auto* copy = g_dbus_message_copy(message, nullptr);
    if (!copy) _exit(126);
    g_dbus_message_set_body(copy, g_variant_new_tuple(children.data(), count));
    for (gsize i = 0; i < count; ++i) g_variant_unref(children[i]);
    g_object_unref(message);
    return copy;
}

void run(bool scoped) {
    const auto bytes = read_payload();
    std::string_view remaining(bytes);
    const auto word = [&]() {
        if (remaining.size() < sizeof(std::uint32_t)) throw std::runtime_error("truncated launch payload");
        std::uint32_t value;
        std::memcpy(&value, remaining.data(), sizeof(value));
        remaining.remove_prefix(sizeof(value));
        return value;
    };
    const auto text = [&]() {
        const auto size = word();
        if (size > string_limit || size > remaining.size()) throw std::runtime_error("invalid launch string size");
        std::string value(remaining.substr(0, size));
        remaining.remove_prefix(size);
        if (value.contains('\0')) throw std::runtime_error("invalid launch string");
        return value;
    };
    if (word() != magic) throw std::runtime_error("unsupported launch protocol");
    const auto kind = static_cast<LaunchKind>(word());
    const auto count = word();
    if (count > uri_limit) throw std::runtime_error("too many launch URIs");
    const auto target = text(), action = text(), token = text();
    std::vector<std::string> uris;
    uris.reserve(count + 1);
    for (std::uint32_t i = 0; i < count; ++i) uris.push_back(text());
    if (!remaining.empty() || target.empty() || (!action.empty() && !uris.empty()) ||
        !g_utf8_validate(action.c_str(), -1, nullptr) || !g_utf8_validate(token.c_str(), -1, nullptr))
        throw std::runtime_error("invalid launch request");
    GAppInfo* app = nullptr;
    switch (kind) {
    case LaunchKind::desktop:
        if (target.front() != '/') throw std::runtime_error("desktop filename must be absolute");
        app = G_APP_INFO(g_desktop_app_info_new_from_filename(target.c_str()));
        break;
    case LaunchKind::uri: {
        if (!uris.empty() || !action.empty()) throw std::runtime_error("invalid default URI launch");
        char* scheme = g_uri_parse_scheme(target.c_str());
        if (!scheme) throw std::runtime_error("launch URI has no scheme");
        if (!g_ascii_strcasecmp(scheme, "file")) {
            auto* file = g_file_new_for_uri(target.c_str());
            app = g_file_query_default_handler(file, nullptr, nullptr);
            g_object_unref(file);
        } else app = g_app_info_get_default_for_uri_scheme(scheme);
        g_free(scheme);
        uris.push_back(target);
        break;
    }
    default:
        throw std::runtime_error("unsupported launch kind");
    }
    if (!app) throw std::runtime_error("launch application is unavailable");
    if (scoped) {
        if (!G_IS_DESKTOP_APP_INFO(app)) throw std::runtime_error("scoped launch requires a desktop entry");
        auto* desktop = G_DESKTOP_APP_INFO(app);
        const bool activatable = g_desktop_app_info_get_boolean(desktop, G_KEY_FILE_DESKTOP_KEY_DBUS_ACTIVATABLE);
        if (activatable || !action.empty()) {
            const auto* filename = g_desktop_app_info_get_filename(desktop);
            std::unique_ptr<GKeyFile, decltype(&g_key_file_unref)> file(g_key_file_new(), g_key_file_unref);
            if (!filename || !g_key_file_load_from_file(file.get(), filename, G_KEY_FILE_NONE, nullptr))
                throw std::runtime_error("cannot load scoped desktop entry");
            if (!action.empty() && !g_key_file_has_key(file.get(), ("Desktop Action " + action).c_str(), "Exec", nullptr))
                throw std::runtime_error("scoped desktop action requires an Exec command");
            if (activatable) {
                auto* local = g_desktop_app_info_new_from_keyfile(file.get());
                if (!local) throw std::runtime_error("cannot launch desktop entry in a scope");
                g_object_unref(app);
                app = G_APP_INFO(local);
            }
        }
        if (action.empty() && !g_app_info_get_commandline(app))
            throw std::runtime_error("scoped launch requires an Exec command");
    }
    if (!action.empty() && (!G_IS_DESKTOP_APP_INFO(app) ||
        !g_strv_contains(g_desktop_app_info_list_actions(G_DESKTOP_APP_INFO(app)), action.c_str())))
        throw std::runtime_error("unknown desktop action");
    GList* arguments = nullptr;
    for (auto it = uris.rbegin(); it != uris.rend(); ++it) {
        if (!g_utf8_validate(it->c_str(), -1, nullptr)) throw std::runtime_error("launch URI is not UTF-8");
        arguments = g_list_prepend(arguments, it->data());
    }
    auto* context = static_cast<TokenContext*>(g_object_new(token_context_get_type(), nullptr));
    if (!token.empty()) {
        context->token = token.c_str();
        g_app_launch_context_setenv(G_APP_LAUNCH_CONTEXT(context), "XDG_ACTIVATION_TOKEN", token.c_str());
    }
    auto* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (bus) {
        g_dbus_connection_set_exit_on_close(bus, false);
        if (!token.empty()) g_dbus_connection_add_filter(bus, activation_message, context, nullptr);
    }
    if (!send_packet(Message::ready)) _exit(125);
    Packet authorization;
    const auto received = recv(reply_fd, &authorization, sizeof(authorization), MSG_TRUNC);
    if (received != sizeof(authorization) || authorization.version != magic || authorization.message != Message::authorize)
        _exit(125);
    GError* error = nullptr;
    if (!action.empty()) {
        g_desktop_app_info_launch_action(G_DESKTOP_APP_INFO(app), action.c_str(), G_APP_LAUNCH_CONTEXT(context));
    } else {
        struct Completion { bool done = false, success = false; GError* error = nullptr; } completion;
        g_app_info_launch_uris_async(app, arguments, G_APP_LAUNCH_CONTEXT(context), nullptr,
            [](GObject* object, GAsyncResult* result, gpointer data) {
                auto& completion = *static_cast<Completion*>(data);
                completion.success = g_app_info_launch_uris_finish(G_APP_INFO(object), result, &completion.error);
                completion.done = true;
            }, &completion);
        while (!completion.done) g_main_context_iteration(nullptr, true);
        if (!completion.success) finish(Message::failed, completion.error ? completion.error->message : "application launch failed");
    }
    if (bus && !g_dbus_connection_flush_sync(bus, nullptr, &error))
        finish(Message::failed, error ? error->message : "cannot flush application launch");
    finish(Message::acknowledged);
}

}

int main(int argc, char** argv) {
    if (argc != 2 && !(argc == 3 && std::string_view(argv[2]) == "--scoped")) return 125;
    pid_t parent;
    const std::string_view argument(argv[1]);
    const auto parsed = std::from_chars(argument.data(), argument.data() + argument.size(), parent);
    if (parsed.ec != std::errc{} || parsed.ptr != argument.data() + argument.size() || parent <= 0 ||
        prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != parent) return 125;
    if (fcntl(request_fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(reply_fd, F_SETFD, FD_CLOEXEC) < 0) return 125;
    try { run(argc == 3); }
    catch (const std::exception& error) { finish(Message::failed, error.what()); }
}
