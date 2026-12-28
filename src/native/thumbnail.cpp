#include "filesystem.hpp"
#include <hyprworks/host.hpp>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <filesystem>
#include <sys/stat.h>

namespace hyprworks::fs {

void thumbnail(Operation& job, const std::string& path) {
    using String = std::unique_ptr<char, decltype(&g_free)>;
    using Pixbuf = std::unique_ptr<GdkPixbuf, decltype(&g_object_unref)>;
    const auto source = std::filesystem::absolute(path);
    struct stat info{};
    if (stat(source.c_str(), &info) < 0) throw std::system_error(errno, std::generic_category(), path);
    if (!S_ISREG(info.st_mode) || info.st_size > 128 * 1024 * 1024) throw std::runtime_error("expected an image up to 128 MiB");
    String uri(g_filename_to_uri(source.c_str(), nullptr, nullptr), g_free);
    if (!uri) throw std::runtime_error("cannot encode thumbnail URI");
    String hash(g_compute_checksum_for_string(G_CHECKSUM_MD5, uri.get(), -1), g_free);
    const auto cache = std::filesystem::path(g_get_user_cache_dir()) / "thumbnails/large";
    const auto target = cache / (std::string(hash.get()) + ".png");
    const auto mtime = std::to_string(info.st_mtim.tv_sec);
    const auto size = std::to_string(info.st_size);
    const auto ns = std::to_string(info.st_mtim.tv_nsec);
    Pixbuf image(nullptr, g_object_unref);
    int width = 0, height = 0;
    if (std::filesystem::is_regular_file(target) && gdk_pixbuf_get_file_info(target.c_str(), &width, &height) &&
        width > 0 && width <= 256 && height > 0 && height <= 256) {
        image.reset(gdk_pixbuf_new_from_file_at_scale(target.c_str(), width, height, TRUE, nullptr));
        if (image && (g_strcmp0(gdk_pixbuf_get_option(image.get(), "tEXt::Thumb::URI"), uri.get()) ||
            g_strcmp0(gdk_pixbuf_get_option(image.get(), "tEXt::Thumb::MTime"), mtime.c_str()) ||
            g_strcmp0(gdk_pixbuf_get_option(image.get(), "tEXt::Thumb::Size"), size.c_str()) ||
            g_strcmp0(gdk_pixbuf_get_option(image.get(), "tEXt::Hyprworks::NS"), ns.c_str()))) image.reset();
    }
    if (!image) {
        if (!gdk_pixbuf_get_file_info(source.c_str(), &width, &height) || width <= 0 || height <= 0 ||
            static_cast<std::int64_t>(width) * height > 64 * 1024 * 1024) throw std::runtime_error("invalid or oversized image");
        job.check();
        image.reset(gdk_pixbuf_new_from_file_at_scale(source.c_str(), std::min(width, 256), std::min(height, 256), TRUE, nullptr));
        if (!image) throw std::runtime_error("cannot decode thumbnail");
        image.reset(gdk_pixbuf_apply_embedded_orientation(image.get()));
        char* buffer = nullptr;
        gsize bytes = 0;
        if (!image || !gdk_pixbuf_save_to_buffer(image.get(), &buffer, &bytes, "png", nullptr,
            "tEXt::Thumb::URI", uri.get(), "tEXt::Thumb::MTime", mtime.c_str(), "tEXt::Thumb::Size", size.c_str(),
            "tEXt::Hyprworks::NS", ns.c_str(), nullptr)) throw std::runtime_error("cannot encode thumbnail");
        String owned(buffer, g_free);
        job.check();
        if (g_mkdir_with_parents(cache.c_str(), 0700)) throw std::system_error(errno, std::generic_category(), cache);
        const auto result = host::write_file(target, {buffer, bytes}, true);
        if (!result) throw std::runtime_error(result.error());
    }
    job.send({{"kind", "thumbnail"}, {"path", target.string()}, {"width", gdk_pixbuf_get_width(image.get())},
        {"height", gdk_pixbuf_get_height(image.get())}});
}

}
