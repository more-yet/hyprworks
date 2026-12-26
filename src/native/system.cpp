#include "system.hpp"
#include <hyprworks/host.hpp>

namespace hyprworks::system {
namespace {

using Variant = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;

struct Service {
    const char* name;
    const char* path;
    GBusType bus = G_BUS_TYPE_SYSTEM;
};

constexpr Service accounts_service{"org.freedesktop.Accounts", "/org/freedesktop/Accounts"};
constexpr Service localed{"org.freedesktop.locale1", "/org/freedesktop/locale1"};
constexpr Service timedated{"org.freedesktop.timedate1", "/org/freedesktop/timedate1"};
constexpr Service manager{"org.freedesktop.systemd1", "/org/freedesktop/systemd1", G_BUS_TYPE_SESSION};
constexpr auto manager_interface = "org.freedesktop.systemd1.Manager";
constexpr auto user_interface = "org.freedesktop.Accounts.User";

Variant call(Operation& job, Service service, const char* interface, const char* method, GVariant* parameters, const char* reply) {
    Variant args(parameters ? g_variant_ref_sink(parameters) : nullptr, g_variant_unref);
    GError* error = nullptr;
    std::unique_ptr<GDBusConnection, decltype(&g_object_unref)> connection(
        g_bus_get_sync(service.bus, job.cancellation(), &error), g_object_unref);
    if (connection) {
        Variant result(g_dbus_connection_call_sync(connection.get(), service.name, service.path, interface, method,
            args.get(), G_VARIANT_TYPE(reply), G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, 120000,
            job.cancellation(), &error), g_variant_unref);
        if (result) return result;
    }
    std::unique_ptr<GError, decltype(&g_error_free)> owned(error, g_error_free);
    throw std::runtime_error(error->message);
}

Variant properties(Operation& job, Service service, const char* interface) {
    auto reply = call(job, service, "org.freedesktop.DBus.Properties", "GetAll", g_variant_new("(s)", interface), "(a{sv})");
    return {g_variant_get_child_value(reply.get(), 0), g_variant_unref};
}

const char* text(const std::string& value) {
    if (!g_utf8_validate(value.c_str(), -1, nullptr)) throw std::runtime_error("invalid D-Bus string");
    return value.c_str();
}

std::string user_path(Operation& job, const std::string& name) {
    auto reply = call(job, accounts_service, accounts_service.name, "FindUserByName", g_variant_new("(s)", text(name)), "(o)");
    const char* path;
    g_variant_get(reply.get(), "(&o)", &path);
    return path;
}

std::string unit(const std::string& name) {
    if (name.empty() || name.size() > 128 || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != name.npos)
        throw std::runtime_error("invalid application scope name");
    return "app-hyprworks-" + name + ".scope";
}

Variant locale_entries(Operation& job) {
    auto data = properties(job, localed, localed.name);
    Variant entries(g_variant_lookup_value(data.get(), "Locale", G_VARIANT_TYPE_STRING_ARRAY), g_variant_unref);
    if (!entries) throw std::runtime_error("missing locale settings");
    return entries;
}

}

void accounts(Operation& job) {
    auto reply = call(job, accounts_service, accounts_service.name, "ListCachedUsers", nullptr, "(ao)");
    Variant paths(g_variant_get_child_value(reply.get(), 0), g_variant_unref);
    GVariantIter iter;
    g_variant_iter_init(&iter, paths.get());
    const char* path;
    while (g_variant_iter_next(&iter, "&o", &path)) {
        auto data = properties(job, {accounts_service.name, path}, user_interface);
        Record user{{"kind", "user"}};
        for (auto key : {"UserName", "RealName", "HomeDirectory", "Shell", "IconFile", "Language"}) {
            const char* value;
            if (g_variant_lookup(data.get(), key, "&s", &value)) user.emplace_back(key, value);
        }
        guint64 uid;
        if (g_variant_lookup(data.get(), "Uid", "t", &uid)) user.emplace_back("uid", std::to_string(uid));
        gboolean locked;
        if (g_variant_lookup(data.get(), "Locked", "b", &locked)) user.emplace_back("locked", locked != 0);
        gint32 type;
        if (g_variant_lookup(data.get(), "AccountType", "i", &type)) user.emplace_back("administrator", type == 1);
        job.send(std::move(user));
    }
}

void create_user(Operation& job, const std::string& user, const std::string& name) {
    auto reply = call(job, accounts_service, accounts_service.name, "CreateUser",
        g_variant_new("(ssi)", text(user), text(name), 0), "(o)");
    const char* path;
    g_variant_get(reply.get(), "(&o)", &path);
    job.send({{"kind", "created"}, {"path", path}});
}

void lock_user(Operation& job, const std::string& user) {
    const auto path = user_path(job, user);
    call(job, {accounts_service.name, path.c_str()}, user_interface, "SetLocked", g_variant_new("(b)", TRUE), "()");
}

void unlock_user(Operation& job, const std::string& user) {
    const auto path = user_path(job, user);
    call(job, {accounts_service.name, path.c_str()}, user_interface, "SetLocked", g_variant_new("(b)", FALSE), "()");
}

void set_real_name(Operation& job, const std::string& user, const std::string& name) {
    const auto path = user_path(job, user);
    call(job, {accounts_service.name, path.c_str()}, user_interface, "SetRealName", g_variant_new("(s)", text(name)), "()");
}

void set_icon(Operation& job, const std::string& user, const std::string& icon) {
    const auto path = user_path(job, user);
    call(job, {accounts_service.name, path.c_str()}, user_interface, "SetIconFile", g_variant_new("(s)", text(icon)), "()");
}

void locale(Operation& job) {
    auto time = properties(job, timedated, timedated.name);
    auto entries = locale_entries(job);
    const char* zone;
    if (g_variant_lookup(time.get(), "Timezone", "&s", &zone)) job.send({{"kind", "timezone"}, {"name", zone}});
    GVariantIter iter;
    g_variant_iter_init(&iter, entries.get());
    const char* entry;
    while (g_variant_iter_next(&iter, "&s", &entry)) job.send({{"kind", "locale"}, {"value", entry}});
}

void set_language(Operation& job, const std::string& language) {
    if (language.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.@") != language.npos)
        throw std::runtime_error("invalid locale");
    const auto lang = "LANG=" + language;
    auto entries = locale_entries(job);
    GVariantBuilder settings;
    g_variant_builder_init(&settings, G_VARIANT_TYPE_STRING_ARRAY);
    g_variant_builder_add(&settings, "s", lang.c_str());
    GVariantIter iter;
    g_variant_iter_init(&iter, entries.get());
    const char* entry;
    while (g_variant_iter_next(&iter, "&s", &entry))
        if (!std::string_view(entry).starts_with("LANG=")) g_variant_builder_add(&settings, "s", entry);
    call(job, localed, localed.name, "SetLocale", g_variant_new("(asb)", &settings, TRUE), "()");
}

void set_timezone(Operation& job, const std::string& timezone) {
    call(job, timedated, timedated.name, "SetTimezone", g_variant_new("(sb)", text(timezone), TRUE), "()");
}

std::expected<void, std::string> launch_scope(const std::string& name, std::vector<std::string> arguments, const std::string& directory) {
    if (arguments.empty() || arguments.front().empty()) return std::unexpected("expected an executable");
    arguments.insert(arguments.begin(), {"/usr/bin/systemd-run", "--user", "--scope", "--collect", "--unit=" + unit(name), "--"});
    return host::launch(arguments, directory);
}

void scopes(Operation& job) {
    const char* empty[]{nullptr};
    const char* pattern[]{"app-hyprworks-*.scope", nullptr};
    auto result = call(job, manager, manager_interface, "ListUnitsByPatterns", g_variant_new("(^as^as)", empty, pattern), "(a(ssssssouso))");
    Variant units(g_variant_get_child_value(result.get(), 0), g_variant_unref);
    for (gsize i = 0; i < g_variant_n_children(units.get()); ++i) {
        Variant row(g_variant_get_child_value(units.get(), i), g_variant_unref);
        const char *name, *state, *path;
        g_variant_get_child(row.get(), 0, "&s", &name);
        g_variant_get_child(row.get(), 3, "&s", &state);
        g_variant_get_child(row.get(), 6, "&o", &path);
        auto data = properties(job, {manager.name, path, manager.bus}, "org.freedesktop.systemd1.Scope");
        const std::string_view full_name(name);
        const auto prefix = std::string_view("app-hyprworks-").size();
        const auto suffix = std::string_view(".scope").size();
        Record scope{{"kind", "scope"}, {"unit", name}, {"state", state},
            {"name", std::string(full_name.substr(prefix, full_name.size() - prefix - suffix))}};
        for (auto key : {"MemoryCurrent", "MemoryMax", "CPUUsageNSec", "CPUWeight", "TasksCurrent", "TasksMax"}) {
            guint64 value;
            if (g_variant_lookup(data.get(), key, "t", &value) && value != UINT64_MAX) scope.emplace_back(key, std::to_string(value));
        }
        job.send(std::move(scope));
    }
}

void limit(Operation& job, const std::string& name, const std::string& property, std::uint64_t value) {
    const auto scope = unit(name);
    GVariantBuilder values;
    g_variant_builder_init(&values, G_VARIANT_TYPE("a(sv)"));
    g_variant_builder_add(&values, "(sv)", property.c_str(), g_variant_new_uint64(value));
    call(job, manager, manager_interface, "SetUnitProperties", g_variant_new("(sba(sv))", scope.c_str(), TRUE, &values), "()");
}

void stop(Operation& job, const std::string& name) {
    call(job, manager, manager_interface, "StopUnit", g_variant_new("(ss)", unit(name).c_str(), "replace"), "(o)");
}

}
