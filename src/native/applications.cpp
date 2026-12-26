#include "applications.hpp"
#include "launch.hpp"
#include <hyprworks/host.hpp>
#include <gio/gdesktopappinfo.h>
#include <filesystem>
#include <set>

namespace hyprworks::desktop {
namespace {

using App = std::unique_ptr<GAppInfo, decltype(&g_object_unref)>;
using Path = std::filesystem::path;

void validate_id(const std::string& id) {
    if (id.contains('/') || !id.ends_with(".desktop") || !g_utf8_validate(id.c_str(), -1, nullptr))
        throw std::runtime_error("invalid desktop file ID");
}

void validate_type(const std::string& type) {
    if (!type.contains('/') || type.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789/!#$&^_.+-") != type.npos)
        throw std::runtime_error("invalid MIME type");
}

App application(const std::string& id) {
    validate_id(id);
    App app(G_APP_INFO(g_desktop_app_info_new(id.c_str())), g_object_unref);
    if (!app) throw std::runtime_error("desktop application not found");
    return app;
}

void change(const std::string& type, const std::string& id, gboolean (*apply)(GAppInfo*, const char*, GError**)) {
    validate_type(type);
    auto app = application(id);
    GError* error = nullptr;
    if (!apply(app.get(), type.c_str(), &error)) {
        std::unique_ptr<GError, decltype(&g_error_free)> owned(error, g_error_free);
        throw std::runtime_error(error ? error->message : "cannot update association");
    }
}

Path user_startup() {
    return Path(g_get_user_config_dir()) / "autostart";
}

void set_startup(const std::string& id, bool enabled) {
    validate_id(id);
    const auto dir = user_startup();
    Path source = dir / id;
    if (!std::filesystem::exists(source)) {
        for (auto dirs = g_get_system_config_dirs(); *dirs; ++dirs) {
            const auto entry = Path(*dirs) / "autostart" / id;
            if (std::filesystem::exists(entry)) { source = entry; break; }
        }
    }
    if (!std::filesystem::exists(source)) {
        auto app = application(id);
        const auto* filename = g_desktop_app_info_get_filename(G_DESKTOP_APP_INFO(app.get()));
        if (!filename) throw std::runtime_error("missing application filename");
        source = filename;
    }
    const auto data = host::read_file(source, 1024 * 1024);
    if (!data) throw std::runtime_error(data.error());
    std::unique_ptr<GKeyFile, decltype(&g_key_file_unref)> key(g_key_file_new(), g_key_file_unref);
    if (!g_key_file_load_from_data(key.get(), data->data(), data->size(),
        static_cast<GKeyFileFlags>(G_KEY_FILE_KEEP_COMMENTS | G_KEY_FILE_KEEP_TRANSLATIONS), nullptr) ||
        !g_key_file_has_group(key.get(), "Desktop Entry"))
        throw std::runtime_error("invalid startup entry");
    g_key_file_set_boolean(key.get(), "Desktop Entry", "Hidden", !enabled);
    gsize size;
    std::unique_ptr<char, decltype(&g_free)> output(g_key_file_to_data(key.get(), &size, nullptr), g_free);
    if (!output) throw std::runtime_error("cannot encode startup entry");
    std::filesystem::create_directories(dir);
    const auto result = host::write_file(dir / id, {output.get(), size}, true);
    if (!result) throw std::runtime_error(result.error());
}

}

void handlers(Operation& job, const std::string& type) {
    validate_type(type);
    App selected(g_app_info_get_default_for_type(type.c_str(), false), g_object_unref);
    const auto free_list = [](GList* list) { g_list_free_full(list, g_object_unref); };
    std::unique_ptr<GList, decltype(free_list)> apps(g_app_info_get_all_for_type(type.c_str()));
    for (auto* item = apps.get(); item; item = item->next) {
        auto* app = G_APP_INFO(item->data);
        if (const auto* id = g_app_info_get_id(app))
            job.send({{"kind", "handler"}, {"id", id}, {"name", g_app_info_get_display_name(app)},
                {"default", selected && g_app_info_equal(selected.get(), app)}});
    }
}

void set_default(Operation&, const std::string& type, const std::string& id) {
    change(type, id, g_app_info_set_as_default_for_type);
}

void associate(Operation&, const std::string& type, const std::string& id) {
    change(type, id, g_app_info_add_supports_type);
}

void dissociate(Operation&, const std::string& type, const std::string& id) {
    change(type, id, g_app_info_remove_supports_type);
}

void open_uri(Operation& job, const std::string& uri, const std::string& scope) {
    if (!g_uri_is_valid(uri.c_str(), G_URI_FLAGS_NONE, nullptr)) throw std::runtime_error("invalid URI");
    native::LaunchJob launch;
    auto result = launch.start({native::LaunchKind::uri, uri, {}, {}, {}, scope});
    if (!result) throw std::runtime_error(result.error());
    for (;;) {
        job.check();
        auto wait = launch.prepare_wait();
        if (poll(wait.fds.data(), wait.fds.size(), 100) < 0) {
            if (errno == EINTR) continue;
            throw std::system_error(errno, std::generic_category(), "poll launch helper");
        }
        if (auto outcome = launch.dispatch(wait)) {
            if (outcome->outcome != ActionOutcome::acknowledged) throw std::runtime_error(outcome->error);
            return;
        }
    }
}

void startup(Operation& job) {
    std::vector<Path> paths{user_startup()};
    for (auto dirs = g_get_system_config_dirs(); *dirs; ++dirs) paths.push_back(Path(*dirs) / "autostart");
    std::set<std::string> seen;
    for (const auto& dir : paths) {
        if (!std::filesystem::exists(dir)) continue;
        for (const auto& file : std::filesystem::directory_iterator(dir)) {
            job.check();
            const auto id = file.path().filename().string();
            if (!id.ends_with(".desktop") || !seen.insert(id).second || !file.is_regular_file()) continue;
            std::unique_ptr<GKeyFile, decltype(&g_key_file_unref)> key(g_key_file_new(), g_key_file_unref);
            if (!g_key_file_load_from_file(key.get(), file.path().c_str(), G_KEY_FILE_NONE, nullptr)) continue;
            const bool hidden = g_key_file_get_boolean(key.get(), "Desktop Entry", "Hidden", nullptr);
            job.send({{"kind", "startup"}, {"id", id}, {"path", file.path().string()}, {"hidden", hidden}});
        }
    }
}

void enable_startup(Operation&, const std::string& id) {
    set_startup(id, true);
}

void disable_startup(Operation&, const std::string& id) {
    set_startup(id, false);
}

}
