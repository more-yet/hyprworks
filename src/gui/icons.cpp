#include "icons.hpp"

#include <hyprworks/host.hpp>
#include <glib.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <sys/stat.h>
#include <tuple>

namespace hyprworks::lua {
namespace {

constexpr std::size_t max_data_paths = 64;

bool component(const std::string& name) {
    return !name.empty() && name != "." && name != ".." && name.find_first_of("/\\") == std::string::npos;
}

bool file_exists(const std::string& path) {
    struct stat status;
    return ::stat(path.c_str(), &status) == 0 && S_ISREG(status.st_mode);
}

IconTheme read_theme(const std::string& name) {
    if (!component(name)) throw std::runtime_error("invalid icon theme name");
    IconTheme result;
    result.name = name;
    std::vector<std::string> data_paths{g_get_user_data_dir()};
    for (const char* const* path = g_get_system_data_dirs(); *path; ++path) {
        if (data_paths.size() == max_data_paths) throw std::runtime_error("icon search exceeds 64 data paths");
        data_paths.emplace_back(*path);
    }
    for (const auto& path : data_paths) {
        result.fallback_paths.push_back(path + "/icons/");
        result.fallback_paths.push_back(path + "/pixmaps/");
    }

    std::vector<std::string> pending{"hicolor", name}, visited;
    std::size_t bytes = 0, directory_count = 0;
    while (!pending.empty()) {
        auto theme = std::move(pending.back());
        pending.pop_back();
        if (!component(theme) || std::ranges::find(visited, theme) != visited.end()) continue;
        if (visited.size() == 64) throw std::runtime_error("icon inheritance exceeds 64 themes");
        visited.push_back(theme);
        IconTheme::Layer layer;
        for (const auto& path : data_paths) layer.roots.push_back(path + "/icons/" + theme + "/");
        const std::unique_ptr<GKeyFile, decltype(&g_key_file_unref)> index(g_key_file_new(), g_key_file_unref);
        g_key_file_set_list_separator(index.get(), ',');
        bool loaded = false;
        for (const auto& root : layer.roots) {
            const auto text = host::read_file(root + "index.theme", 1024 * 1024);
            if (!text) continue;
            bytes += text->size();
            if (bytes > 4 * 1024 * 1024) throw std::runtime_error("icon theme indexes exceed 4 MiB");
            if (g_key_file_load_from_data(index.get(), text->data(), text->size(), G_KEY_FILE_NONE, nullptr)) {
                loaded = true;
                break;
            }
        }
        if (!loaded) continue;
        const auto number = [&](const char* group, const char* key, double fallback) {
            return g_key_file_has_key(index.get(), group, key, nullptr) ?
                g_key_file_get_double(index.get(), group, key, nullptr) : fallback;
        };
        for (const char* key : {"Directories", "ScaledDirectories"}) {
            const std::unique_ptr<gchar*, decltype(&g_strfreev)> directories(
                g_key_file_get_string_list(index.get(), "Icon Theme", key, nullptr, nullptr), g_strfreev);
            for (char** directory = directories.get(); directory && *directory; ++directory) {
                const char* section = g_strstrip(*directory);
                const auto relative = std::filesystem::path(section).lexically_normal();
                if (relative.empty() || relative.is_absolute() || *relative.begin() == "..") continue;
                const double size = number(section, "Size", 0), scale = number(section, "Scale", 1);
                const std::unique_ptr<gchar, decltype(&g_free)> type(
                    g_key_file_get_string(index.get(), section, "Type", nullptr), g_free);
                double minimum = size, maximum = size;
                if (type && std::string_view(type.get()) == "Scalable") {
                    minimum = number(section, "MinSize", size);
                    maximum = number(section, "MaxSize", size);
                } else if (!type || std::string_view(type.get()) == "Threshold") {
                    const double threshold = number(section, "Threshold", 2);
                    minimum = std::max(0.0, size - threshold);
                    maximum = size + threshold;
                }
                minimum *= scale;
                maximum *= scale;
                if (size <= 0 || scale <= 0 || !std::isfinite(minimum) || !std::isfinite(maximum) || minimum < 0 || maximum < minimum) continue;
                directory_count += layer.roots.size();
                if (directory_count > 16384) throw std::runtime_error("icon theme exceeds 16384 directories");
                layer.directories.push_back({relative.string() + "/", minimum, maximum});
            }
        }
        if (!layer.directories.empty()) result.layers.push_back(std::move(layer));
        const std::unique_ptr<gchar*, decltype(&g_strfreev)> inherits(
            g_key_file_get_string_list(index.get(), "Icon Theme", "Inherits", nullptr, nullptr), g_strfreev);
        const auto begin = pending.size();
        for (char** parent = inherits.get(); parent && *parent; ++parent) {
            if (pending.size() == 64) throw std::runtime_error("icon inheritance exceeds 64 pending themes");
            pending.emplace_back(g_strstrip(*parent));
        }
        std::reverse(pending.begin() + static_cast<std::ptrdiff_t>(begin), pending.end());
    }
    return result;
}

std::string find_icon(IconTheme& theme, const std::string& name, int pixels) {
    std::string candidate;
    const auto probe = [&](const std::string& root, std::string_view directory) {
        candidate.assign(root).append(directory).append(name);
        const auto length = candidate.size();
        for (const char* extension : {".svg", ".png"}) {
            candidate.resize(length);
            candidate.append(extension);
            if (file_exists(candidate)) return true;
        }
        return false;
    };
    for (auto& layer : theme.layers) {
        std::array<const std::string*, max_data_paths> roots;
        std::size_t count = 0;
        for (const auto& root : layer.roots) {
            struct stat status;
            if (::stat(root.c_str(), &status) == 0 && S_ISDIR(status.st_mode)) roots[count++] = &root;
        }
        if (!count) continue;
        if (layer.order.empty()) {
            layer.order.resize(layer.directories.size());
            std::iota(layer.order.begin(), layer.order.end(), 0uz);
        }
        if (layer.pixels != pixels) {
            std::ranges::sort(layer.order, {}, [&](std::size_t i) {
                const auto& dir = layer.directories[i];
                const double distance = std::max({0.0, dir.minimum - pixels, pixels - dir.maximum});
                return std::tuple{distance, pixels > dir.maximum, i};
            });
            layer.pixels = pixels;
        }
        for (auto i : layer.order)
            for (std::size_t root = 0; root < count; ++root)
                if (probe(*roots[root], layer.directories[i].path)) return candidate;
    }
    for (const auto& directory : theme.fallback_paths)
        if (probe(directory, {})) return candidate;
    return {};
}

}

std::string icon_path(std::optional<IconTheme>& cache, const std::string& theme, const std::string& name, int pixels) {
    if (name.starts_with('/')) return file_exists(name) ? name : std::string{};
    if (!component(name)) return {};
    if (!cache || cache->name != theme) cache = read_theme(theme);
    auto key = std::pair{name, pixels};
    if (const auto found = cache->paths.find(key); found != cache->paths.end()) return found->second;
    auto path = find_icon(*cache, name, pixels);
    if (cache->paths.size() == 4096) cache->paths.clear();
    cache->paths.emplace(std::move(key), path);
    return path;
}

}
