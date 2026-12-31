#include "../lua/bytes.hpp"
#include "../lua/dispatch.hpp"
#include "../lua/dbus_value.hpp"
#include "../native/helper.hpp"
#include "gui.hpp"
#include "media_output.hpp"
#include "image_lua.hpp"
#include "screenshots.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <cerrno>
#include <span>
#include <unistd.h>
#include <dlfcn.h>

namespace hyprworks::lua {
namespace {

using Clock = std::chrono::steady_clock;
constexpr char media_type[] = "hyprworks.media";
constexpr char load_type[] = "hyprworks.image_load";

void save_png(MediaJob& job, const MediaJob::Frame& frame) {
    MediaOutput output(job);
    std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> image(
        cairo_image_surface_create_for_data(frame.pixels, CAIRO_FORMAT_ARGB32, frame.image->width, frame.image->height, frame.stride),
        cairo_surface_destroy);
    const auto result = cairo_surface_write_to_png_stream(image.get(), [](void* data, const unsigned char* bytes, unsigned int size) {
        auto& output = *static_cast<MediaOutput*>(data);
        try { output.write({reinterpret_cast<const char*>(bytes), size}); return CAIRO_STATUS_SUCCESS; }
        catch (const std::exception& error) {
            try { output.job.error = error.what(); } catch (...) {}
            return CAIRO_STATUS_WRITE_ERROR;
        }
    }, &output);
    if (result != CAIRO_STATUS_SUCCESS) throw std::runtime_error(job.error.empty() ? cairo_status_to_string(result) : job.error);
    output.commit(); job.frames = 1;
}

void record(MediaJob& job, int fps, const std::array<std::string, 2>& sources) {
    static const auto module = [] {
        const auto path = native::helper_path("hyprworks-record-" HYPRWORKS_VERSION ".so");
        auto* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!handle) throw std::runtime_error(dlerror());
        return std::unique_ptr<void, int(*)(void*)>(handle, dlclose);
    }();
    const auto run = reinterpret_cast<decltype(&hyprworks_record)>(dlsym(module.get(), "hyprworks_record"));
    if (!run) throw std::runtime_error(dlerror());
    run(job, fps, sources);
}

const std::shared_ptr<Image>& checked_image(lua_State* lua, int index) {
    return *static_cast<std::shared_ptr<Image>*>(luaL_checkudata(lua, index, image_type));
}

void reuse_loaded_image(Gui& gui, std::shared_ptr<Image>& image) {
    constexpr int min_heap_kib = 4096;
    constexpr std::size_t max_compare_bytes = 8 * 1024 * 1024;
    if (image->bytes > max_compare_bytes || lua_gc(gui.owner.lua, LUA_GCCOUNT) < min_heap_kib) return;

    const auto pixels = [](const Image& source) {
        return std::string_view(reinterpret_cast<const char*>(cairo_image_surface_get_data(source.surface)), source.bytes);
    };
    auto last = gui.last_load.lock();
    if (last && last->width == image->width && last->height == image->height &&
        same_bytes(pixels(*image), pixels(*last), gui.image_mismatch)) {
        image = std::move(last);
    } else gui.last_load = image;
}

int image_load_close(lua_State* lua) {
    (*static_cast<std::shared_ptr<ImageLoadBinding>*>(luaL_checkudata(lua, 1, load_type)))->close();
    return 0;
}

int image_load(lua_State* lua) {
    luaL_checktype(lua, 1, LUA_TTABLE);
    luaL_checktype(lua, 2, LUA_TFUNCTION);
    auto& gui = gui_state(lua);
    auto image = std::make_shared<Image>(gui.images);
    lua_pushvalue(lua, 1);
    if (protected_call(lua, [&](lua_State* lua) {
        image->max_width = static_cast<int>(integer_field(lua, 2, "max_width", 8192, 1, 8192));
        image->max_height = static_cast<int>(integer_field(lua, 2, "max_height", 8192, 1, 8192));
        image->pixels = static_cast<int>(integer_field(lua, 2, "pixels", 0, 0, 4096));
        if (!text_field(lua, 2, "path", image->path, 4096)) {
            field(lua, 2, "data");
            const auto data = check_view(lua, -1);
            collect_images(lua, gui.images, data.size());
            image->set_data(data);
        }
        return 0;
    }, 0, 0, 1) < 0) return -1;
    auto binding = std::make_shared<ImageLoadBinding>(gui, image);
    auto& slot = vacant_slot(gui.image_loads);
    if (!gui.images.submit(image))
        throw std::runtime_error("image decode queue is full");
    return open_active(lua, slot, binding, load_type, &binding->callback);
}

const std::shared_ptr<MediaFileBinding>& media_handle(lua_State* lua) {
    return *static_cast<std::shared_ptr<MediaFileBinding>*>(luaL_checkudata(lua, 1, media_type));
}

int media_close(lua_State* lua) { media_handle(lua)->close(); return 0; }
int media_stop(lua_State* lua) { media_handle(lua)->stop(); return 0; }
int media_status(lua_State* lua) {
    const auto& binding = media_handle(lua);
    const auto& job = binding->job;
    const auto done = job.done.load(std::memory_order_acquire);
    const auto& error = binding->error.empty() ? job.error : binding->error;
    lua_createtable(lua, 0, 6);
    string_field(lua, "phase", binding->closed ? "closed" : done ? (error.empty() ? "completed" : "failed") :
        job.finishing || job.cancelled ? "finishing" : "running");
    string_field(lua, "path", job.path);
    identifier(lua, job.bytes.load()); lua_setfield(lua, -2, "bytes");
    identifier(lua, job.frames.load()); lua_setfield(lua, -2, "frames");
    identifier(lua, binding->dropped); lua_setfield(lua, -2, "dropped");
    if (done) {
        string_field(lua, "error", error);
        if (error.empty() && !job.warning.empty()) string_field(lua, "warning", job.warning);
    }
    return 1;
}

std::shared_ptr<MediaFileBinding>& media_slot(Gui& gui) {
    const auto slot = std::ranges::find(gui.media, nullptr);
    if (slot == gui.media.end()) throw std::runtime_error("media operation limit reached (4)");
    return *slot;
}

std::string_view image_destination(lua_State* lua) {
    const auto path = check_view(lua, 2);
    luaL_argcheck(lua, !path.empty() && path.size() <= 4096 && !path.contains('\0'), 2, "invalid image destination");
    return path;
}

int image_save(lua_State* lua) {
    const auto& source = checked_image(lua, 1);
    const auto path = image_destination(lua);
    luaL_checktype(lua, 3, LUA_TFUNCTION);
    auto& gui = gui_state(lua);
    auto& slot = media_slot(gui);
    auto binding = std::make_shared<MediaFileBinding>(gui, MediaJob::Kind::png, std::string(path), 0, source);
    return open_active(lua, slot, binding, media_type, &binding->callback, 3);
}

int image_encode(lua_State* lua) {
    const auto& source = checked_image(lua, 1);
    luaL_checktype(lua, 2, LUA_TFUNCTION);
    auto& gui = gui_state(lua);
    auto& slot = media_slot(gui);
    auto binding = std::make_shared<MediaFileBinding>(gui, MediaJob::Kind::encoded_png, std::string{}, 0, source);
    return open_active(lua, slot, binding, media_type, &binding->callback);
}

int png_size(lua_State* lua) {
    lua_pushinteger(lua, static_cast<lua_Integer>(sealed_png_size(read_descriptor(lua, 1))));
    return 1;
}

int save_png_descriptor(lua_State* lua) {
    const auto path = image_destination(lua);
    luaL_checktype(lua, 3, LUA_TFUNCTION);
    const auto input = read_descriptor(lua, 1);
    sealed_png_size(input);
    auto& gui = gui_state(lua);
    auto& slot = media_slot(gui);
    auto binding = std::make_shared<MediaFileBinding>(gui, MediaJob::Kind::copied_png, std::string(path), 0, nullptr, input);
    return open_active(lua, slot, binding, media_type, &binding->callback, 3);
}

int image_crop(lua_State* lua) {
    const auto& source = checked_image(lua, 1);
    const auto x = check_integer(lua, 2), y = check_integer(lua, 3);
    const auto width = check_integer(lua, 4), height = check_integer(lua, 5);
    if (x < 0 || y < 0 || width < 1 || height < 1 || width > source->width - x || height > source->height - y)
        throw std::runtime_error("crop is outside the image");
    if (width == source->width && height == source->height) {
        const auto image = source;
        return protected_call(lua, [&](lua_State* lua) { return push_image_reference(lua, image); }, 1);
    }
    collect_images(lua, source->images, static_cast<std::size_t>(width * height) * 4);
    auto image = std::make_shared<Image>(source->images);
    image->width = static_cast<int>(width);
    image->height = static_cast<int>(height);
    image->allocate();
    const auto stride = cairo_image_surface_get_stride(source->surface);
    const auto target_stride = cairo_image_surface_get_stride(image->surface);
    const auto* data = cairo_image_surface_get_data(source->surface);
    auto* target = cairo_image_surface_get_data(image->surface);
    for (int row = 0; row < height; ++row)
        std::memcpy(target + row * target_stride, data + (row + y) * stride + x * 4, static_cast<std::size_t>(width) * 4);
    cairo_surface_mark_dirty(image->surface);
    if (source->opaque == true) image->opaque = true;
    image->publish();
    return protected_call(lua, [&](lua_State* lua) { return push_new_image(lua, image); }, 1);
}

int image_pixel(lua_State* lua) {
    const auto& source = checked_image(lua, 1);
    const auto x = check_integer(lua, 2), y = check_integer(lua, 3);
    luaL_argcheck(lua, x >= 0 && y >= 0 && x < source->width && y < source->height, 2, "pixel is outside the image");
    const auto* row = cairo_image_surface_get_data(source->surface) + y * cairo_image_surface_get_stride(source->surface);
    std::uint32_t pixel;
    std::memcpy(&pixel, row + x * 4, sizeof(pixel));
    for (const auto shift : {16, 8, 0}) lua_pushnumber(lua, ((pixel >> shift) & 255) / 255.0);
    return 3;
}

bool pixels_opaque(const Image& image) {
    const auto* pixels = reinterpret_cast<const std::uint32_t*>(cairo_image_surface_get_data(image.surface));
    for (int y = 0; y < image.height; ++y) {
        std::uint32_t mask = UINT32_MAX;
        for (int x = 0; x < image.width; ++x) mask &= pixels[x];
        if ((mask >> 24) != 255) return false;
        pixels += image.width;
    }
    return true;
}

bool is_opaque(Image& image) {
    if (!image.opaque.has_value()) image.opaque = pixels_opaque(image);
    return *image.opaque;
}

void initialize_canvas(Image& image, const Image* base) {
    auto* target = reinterpret_cast<std::uint32_t*>(cairo_image_surface_get_data(image.surface));
    const int pixels = image.width * image.height;
    if (base) {
        const auto* source = reinterpret_cast<const std::uint32_t*>(cairo_image_surface_get_data(base->surface));
        for (int i = 0; i < pixels; ++i) target[i] = source[i] | 0xff000000u;
    } else std::fill_n(target, pixels, 0xff000000u);
    cairo_surface_mark_dirty(image.surface);
}

int compose_images(lua_State* lua) {
    luaL_checktype(lua, 1, LUA_TTABLE);
    const auto width = static_cast<int>(integer_field(lua, 1, "width", std::nullopt, 1, 8192));
    const auto height = static_cast<int>(integer_field(lua, 1, "height", std::nullopt, 1, 8192));
    luaL_argcheck(lua, std::uint64_t(width) * std::uint64_t(height) <= 16 * 1024 * 1024, 1, "composed image exceeds 64 MiB");
    struct Layer { std::shared_ptr<Image> image; int x, y, width, height; };
    std::array<Layer, 8> layers;
    std::size_t count = 0;
    lua_pushvalue(lua, 1);
    if (protected_call(lua, [&](lua_State* lua) {
        field(lua, 2, "layers"); luaL_checktype(lua, -1, LUA_TTABLE);
        const auto size = lua_rawlen(lua, -1);
        luaL_argcheck(lua, size > 0 && size <= layers.size(), 1, "composition requires 1..8 layers");
        for (std::size_t i = 0; i < size; ++i) {
            lua_rawgeti(lua, -1, static_cast<lua_Integer>(i + 1)); luaL_checktype(lua, -1, LUA_TTABLE);
            field(lua, -1, "source");
            const auto& image = checked_image(lua, -1);
            const auto x = static_cast<int>(integer_field(lua, -2, "x", 0, -8192, 8192));
            const auto y = static_cast<int>(integer_field(lua, -2, "y", 0, -8192, 8192));
            const auto w = static_cast<int>(integer_field(lua, -2, "width", image->width, 1, 8192));
            const auto h = static_cast<int>(integer_field(lua, -2, "height", image->height, 1, 8192));
            if (x < width && y < height && x + w > 0 && y + h > 0)
                layers[count++] = {image, x, y, w, h};
            lua_pop(lua, 2);
        }
        return 0;
    }, 0, 0, 1) < 0) return -1;
    auto& gui = gui_state(lua);
    const Image* base = nullptr;
    auto remaining = std::span(layers).first(count);
    for (std::size_t i = count; i > 0; --i) {
        const auto& layer = layers[i - 1];
        const auto& source = layer.image;
        if (layer.x || layer.y || layer.width != width || layer.height != height ||
            source->width != width || source->height != height) continue;
        if (i > 1 && !is_opaque(*source)) continue;
        if (i == count && is_opaque(*source))
            return protected_call(lua, [&](lua_State* lua) { return push_image_reference(lua, source); }, 1);
        base = source.get();
        remaining = remaining.subspan(i);
        break;
    }

    auto image = std::make_shared<Image>(gui.images);
    collect_images(lua, image->images, static_cast<std::size_t>(width * height) * 4);
    image->width = width; image->height = height; image->allocate();
    initialize_canvas(*image, base);
    if (!remaining.empty()) {
        std::unique_ptr<cairo_t, decltype(&cairo_destroy)> painter(cairo_create(image->surface), cairo_destroy);
        for (const auto& layer : remaining) {
            cairo_save(painter.get());
            cairo_rectangle(painter.get(), layer.x, layer.y, layer.width, layer.height); cairo_clip(painter.get());
            cairo_translate(painter.get(), layer.x, layer.y);
            cairo_scale(painter.get(), double(layer.width) / layer.image->width, double(layer.height) / layer.image->height);
            cairo_set_source_surface(painter.get(), layer.image->surface, 0, 0); cairo_paint(painter.get());
            cairo_restore(painter.get());
        }
        if (cairo_status(painter.get()) != CAIRO_STATUS_SUCCESS) throw std::runtime_error(cairo_status_to_string(cairo_status(painter.get())));
    }
    image->opaque = true;
    image->publish();
    return protected_call(lua, [&](lua_State* lua) { return push_new_image(lua, image); }, 1);
}

int recording_open(lua_State* lua) {
    luaL_checktype(lua, 1, LUA_TTABLE); luaL_checktype(lua, 2, LUA_TFUNCTION);
    auto& gui = gui_state(lua);
    const auto fps = static_cast<int>(integer_field(lua, 1, "max_fps", 30, 1, 60));
    std::string path, window, output;
    std::array<std::string, 2> sources;
    std::optional<Capture::Crop> crop;
    lua_pushvalue(lua, 1);
    if (protected_call(lua, [&](lua_State* lua) {
        text_field(lua, 2, "path", path, 4096);
        text_field(lua, 2, "window", window, 256); text_field(lua, 2, "output", output, 256);
        text_field(lua, 2, "microphone", sources[0], 512);
        text_field(lua, 2, "monitor", sources[1], 512);
        field(lua, 2, "crop");
        if (!lua_isnil(lua, -1)) {
            luaL_checktype(lua, -1, LUA_TTABLE);
            crop = Capture::Crop{static_cast<int>(integer_field(lua, -1, "x", 0, 0, 8192)),
                static_cast<int>(integer_field(lua, -1, "y", 0, 0, 8192)),
                static_cast<int>(integer_field(lua, -1, "width", std::nullopt, 1, 8192)),
                static_cast<int>(integer_field(lua, -1, "height", std::nullopt, 1, 8192))};
        }
        return 0;
    }, 0, 0, 1) < 0) return -1;
    const bool video = !window.empty() || !output.empty();
    if (path.empty() || (!output.empty() && !window.empty()) || (!video && (crop || (sources[0].empty() && sources[1].empty()))))
        throw std::runtime_error("recording requires a path and valid sources");
    std::uint32_t output_id = 0;
    if (!output.empty()) {
        const auto found = std::ranges::find_if(gui.outputs, [&](const auto& value) { return value->state.name == output; });
        if (found == gui.outputs.end()) throw std::runtime_error("recording output is unavailable");
        output_id = (*found)->id;
    } else if (video) start_windows(gui);
    auto& slot = media_slot(gui);
    std::unique_ptr<Capture> capture;
    if (video) {
        capture = std::make_unique<Capture>(gui);
        capture->crop = crop;
        start_capture(*capture, window, output_id, true, fps);
    }
    auto binding = std::make_shared<MediaFileBinding>(gui, MediaJob::Kind::recording, std::move(path), video ? fps : 0,
        nullptr, dbus::FileDescriptor{}, std::move(sources));
    binding->capture = std::move(capture);
    return open_active(lua, slot, binding, media_type, &binding->callback);
}

}

void ImageLoadBinding::close() {
    if (closed) return;
    ++generation;
    if (image) image->cancelled = true;
    unref(gui.owner.lua, callback);
    untrack(gui.owner.lua, gui.image_loads, *this);
    image.reset();
}

MediaJob::MediaJob(Kind kind, std::string path, int wake, int fps, std::shared_ptr<Image> image, dbus::FileDescriptor input,
    std::array<std::string, 2> sources)
    : kind(kind), path(std::move(path)), started(Clock::now()) {
    assert(kind == Kind::recording || kind == Kind::copied_png || image);
    if (kind == Kind::recording && fps) queue.reserve(2);
    Frame initial;
    if (image) {
        initial.pixels = cairo_image_surface_get_data(image->surface);
        initial.stride = cairo_image_surface_get_stride(image->surface);
        initial.image = std::move(image);
    }
    thread = std::thread([this, wake, fps, initial = std::move(initial), input = std::move(input), sources = std::move(sources)] {
        try {
            if (this->kind == Kind::copied_png) {
                const auto size = sealed_png_size(input);
                host::AtomicFileWriter writer(this->path);
                std::array<char, 65536> buffer;
                std::uint64_t offset = 0;
                while (offset < size) {
                    if (cancelled) throw std::runtime_error("screenshot cancelled");
                    const auto count = pread(input.get(), buffer.data(), std::min<std::uint64_t>(buffer.size(), size - offset),
                        static_cast<off_t>(offset));
                    if (count < 0 && errno == EINTR) continue;
                    if (count <= 0) throw std::runtime_error("cannot read screenshot extent");
                    writer.append({buffer.data(), static_cast<std::size_t>(count)});
                    offset += static_cast<std::uint64_t>(count);
                }
                if (cancelled) throw std::runtime_error("screenshot cancelled");
                writer.commit(false);
                bytes = size;
            } else if (this->kind != Kind::recording) save_png(*this, initial);
            else record(*this, fps, sources);
        } catch (const std::exception& failure) { if (error.empty()) error = failure.what(); }
        {
            std::lock_guard lock(mutex);
            std::vector<Frame>{}.swap(queue);
            done.store(true, std::memory_order_release);
        }
        signal_event(wake);
    });
}
MediaJob::~MediaJob() { cancel(); if (thread.joinable()) thread.join(); }
bool MediaJob::submit(std::shared_ptr<Image> image) {
    std::lock_guard lock(mutex);
    if (finishing || cancelled || done || queue.size() == 2) return false;
    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - started).count();
    auto* pixels = cairo_image_surface_get_data(image->surface);
    const auto stride = cairo_image_surface_get_stride(image->surface);
    queue.push_back({std::move(image), timestamp, pixels, stride}); changed.notify_one();
    return true;
}
void MediaJob::cancel() { std::lock_guard lock(mutex); cancelled = true; changed.notify_one(); }

MediaFileBinding::MediaFileBinding(Gui& gui, MediaJob::Kind kind, std::string path, int fps, std::shared_ptr<Image> image,
    dbus::FileDescriptor input, std::array<std::string, 2> sources)
    : gui(gui), job(kind, std::move(path), gui.owner.wake_fd, fps, std::move(image), std::move(input), std::move(sources)) {}

MediaFileBinding::~MediaFileBinding() = default;

void MediaFileBinding::stop() {
    if (closed) return;
    capture.reset();
    job.finish();
}

void MediaFileBinding::close() {
    if (closed) return;
    closed = true; ++generation;
    capture.reset();
    job.cancel();
    unref(gui.owner.lua, callback); unref(gui.owner.lua, handle);
}

void prepare_media(Gui& gui, WaitSet& wait) {
    if (gui.images.collection_request) wait.include_deadline(Clock::time_point::min());
    for (const auto& binding : gui.image_loads)
        if (binding && binding->image->ready()) wait.include_deadline(Clock::time_point::min());
    for (const auto& binding : gui.media) if (binding) {
        if (binding->job.done.load(std::memory_order_acquire)) wait.include_deadline(Clock::time_point::min());
    }
}

int dispatch_media(Gui& gui) {
    for (auto& slot : gui.media) {
        auto binding = slot;
        if (!binding) continue;
        auto& job = binding->job;
        if (job.finishing) binding->capture.reset();
        if (binding->capture) {
            try {
                auto image = advance_capture(*binding->capture);
                if (image && !job.submit(std::move(image))) ++binding->dropped;
                if (binding->capture->unavailable) {
                    binding->capture.reset();
                    job.finish(source_disconnected);
                } else if (binding->capture->error) throw std::runtime_error(binding->capture->error);
            } catch (const std::exception& error) {
                binding->error = error.what(); binding->capture.reset(); job.cancel();
            }
        }
        if (!job.done.load(std::memory_order_acquire)) continue;
        job.thread.join();
        slot.reset();
        binding->capture.reset();
        if (dispatch_callback(gui.owner.lua, *binding, binding->callback, binding->generation, [&](lua_State* lua) {
            const auto& error = binding->error.empty() ? job.error : binding->error;
            lua_createtable(lua, 0, 6);
            string_field(lua, "path", job.path);
            string_field(lua, "error", error);
            if (error.empty() && !job.warning.empty()) string_field(lua, "warning", job.warning);
            lua_pushboolean(lua, error.empty()); lua_setfield(lua, -2, "success");
            identifier(lua, job.bytes.load()); lua_setfield(lua, -2, "bytes");
            identifier(lua, job.frames.load()); lua_setfield(lua, -2, "frames");
            if (job.encoded.get() >= 0) { push_descriptor(lua, job.encoded); lua_setfield(lua, -2, "fd"); }
            return 1;
        }) < 0) return -1;
        unref(gui.owner.lua, binding->callback); unref(gui.owner.lua, binding->handle);
        job.encoded = {};
    }
    for (auto& slot : std::span(gui.image_loads)) {
        if (!slot || !slot->image->ready()) continue;
        auto binding = std::move(slot);
        auto image = std::move(binding->image);
        if (image->surface) {
            std::string{}.swap(image->path);
            reuse_loaded_image(gui, image);
        }
        if (dispatch_callback(gui.owner.lua, *binding, binding->callback, binding->generation, [&](lua_State* lua) {
            lua_createtable(lua, 0, 5);
            lua_pushboolean(lua, image->surface != nullptr); lua_setfield(lua, -2, "success");
            string_field(lua, "error", image->error);
            if (image->surface) {
                push_new_image(lua, image); lua_setfield(lua, -2, "source");
                lua_pushinteger(lua, image->width); lua_setfield(lua, -2, "width");
                lua_pushinteger(lua, image->height); lua_setfield(lua, -2, "height");
            }
            return 1;
        }) < 0) return -1;
        binding->close();
    }
    if (const auto bytes = gui.images.collection_request.load()) {
        collect_images(gui.owner.lua, gui.images, bytes);
        std::lock_guard lock(gui.images.mutex);
        gui.images.collection_request = 0;
        gui.images.changed.notify_one();
    }
    return 0;
}

void close_media(Gui& gui) {
    for (auto binding : std::span(gui.image_loads)) if (binding) binding->close();
    for (auto& binding : gui.media) if (binding) {
        const bool report = !binding->closed;
        binding->close();
        if (binding->job.thread.joinable()) binding->job.thread.join();
        const auto& error = binding->error.empty() ? binding->job.error : binding->error;
        if (report && !error.empty()) {
            std::fprintf(stderr, "Media shutdown (%s): %s\n", binding->job.path.c_str(), error.c_str());
            gui.owner.exit_code = 1;
        }
        binding.reset();
    }
}

void register_media(lua_State* lua) {
    lua_newtable(lua);
    luaL_newmetatable(lua, image_type);
    const luaL_Reg image_methods[] = {{"crop", guarded<image_crop>}, {"pixel", guarded<image_pixel>},
        {"save", guarded<image_save>}, {"encode", guarded<image_encode>}, {nullptr, nullptr}};
    userdata_methods(lua, image_methods);
    lua_pushcfunction(lua, release_userdata<Image>); lua_setfield(lua, -2, "__gc");
    lua_pushliteral(lua, "hyprworks image"); lua_setfield(lua, -2, "__metatable"); lua_pop(lua, 1);
    luaL_newmetatable(lua, load_type);
    const luaL_Reg load_methods[] = {{"close", guarded<image_load_close>}, {nullptr, nullptr}};
    userdata_methods(lua, load_methods);
    lua_pushcfunction(lua, guarded<image_load_close>); lua_setfield(lua, -2, "__close");
    lua_pushcfunction(lua, release_userdata<ImageLoadBinding>); lua_setfield(lua, -2, "__gc");
    lua_pushliteral(lua, "hyprworks image load"); lua_setfield(lua, -2, "__metatable"); lua_pop(lua, 1);
    lua_pushcfunction(lua, operation_call<image_load>); lua_setfield(lua, -2, "load_image");
    luaL_newmetatable(lua, media_type);
    const luaL_Reg methods[] = {{"status", guarded<media_status>}, {"stop", guarded<media_stop>}, {"close", guarded<media_close>}, {nullptr, nullptr}};
    userdata_methods(lua, methods);
    lua_pushcfunction(lua, guarded<media_close>); lua_setfield(lua, -2, "__close");
    lua_pushcfunction(lua, release_userdata<MediaFileBinding>); lua_setfield(lua, -2, "__gc");
    lua_pushliteral(lua, "hyprworks media operation"); lua_setfield(lua, -2, "__metatable"); lua_pop(lua, 1);
    lua_pushcfunction(lua, guarded<compose_images>); lua_setfield(lua, -2, "compose_images");
    lua_pushcfunction(lua, guarded<png_size>); lua_setfield(lua, -2, "png_size");
    lua_pushcfunction(lua, guarded<save_png_descriptor>); lua_setfield(lua, -2, "save_png");
    lua_pushcfunction(lua, guarded<recording_open>); lua_setfield(lua, -2, "record");
    lua_setfield(lua, -2, "media");
}
}
