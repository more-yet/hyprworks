#include "images.hpp"
#include "icons.hpp"
#include "../native/eventfd.hpp"
#include "../native/files.hpp"
#include <librsvg/rsvg.h>
#include <png.h>
#include <turbojpeg.h>
#include <webp/decode.h>
#include <algorithm>
#include <cassert>
#include <bit>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <utility>
#ifdef __SSE2__
#include <emmintrin.h>
#endif

namespace hyprworks::lua {
namespace {

void dimensions(std::int64_t width, std::int64_t height) {
    if (width < 1 || height < 1 || width > 8192 || height > 8192 ||
        std::uint64_t(width) * std::uint64_t(height) > 16 * 1024 * 1024)
        throw std::runtime_error("image exceeds 8192 per axis or 16 million pixels");
}

void check_cancelled(const Image& image) {
    if (image.cancelled || image.images.stopping) throw std::runtime_error("image load cancelled");
}

bool try_reserve(Image& image, std::size_t bytes) {
    auto used = image.images.bytes.load(std::memory_order_relaxed);
    do {
        if (bytes > Images::limit - used) return false;
    } while (!image.images.bytes.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));
    image.bytes += bytes;
    return true;
}

void reserve(Image& image, std::size_t bytes) {
    if (try_reserve(image, bytes)) return;
    if (image.state == Image::State::decoding) {
        auto& images = image.images;
        std::unique_lock lock(images.mutex);
        check_cancelled(image);
        images.collection_request = bytes;
        signal_event(images.wake_fd);
        images.changed.wait(lock, [&] { return images.stopping || !images.collection_request; });
        check_cancelled(image);
        if (try_reserve(image, bytes)) return;
    }
    throw std::runtime_error("image memory limit reached (128 MiB)");
}

void release_input(Image& image) {
    std::string{}.swap(image.encoded);
    const auto retained = image.surface ? static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height) * 4 : 0;
    assert(image.bytes >= retained);
    if (image.bytes != retained) image.images.bytes.fetch_sub(image.bytes - retained, std::memory_order_relaxed);
    image.bytes = retained;
}

template<int Channels>
void premultiply(Image& image, const unsigned char* source) {
    auto* target = reinterpret_cast<std::uint32_t*>(cairo_image_surface_get_data(image.surface));
    const auto count = static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height);
    std::size_t i = 0;
#ifdef __SSE2__
    if constexpr (Channels == 4) {
        const auto rounding = _mm_set1_epi16(128), scale = _mm_set1_epi16(257);
        const auto mask = _mm_set1_epi16(255), opaque = _mm_set1_epi32(0x00ff0000);
        for (; i + 4 <= count; i += 4, source += 16) {
            const auto rgba = _mm_loadu_si128(reinterpret_cast<const __m128i*>(source));
            const auto ga = _mm_srli_epi16(rgba, 8);
            const auto alpha = _mm_shufflehi_epi16(_mm_shufflelo_epi16(ga, _MM_SHUFFLE(3, 3, 1, 1)), _MM_SHUFFLE(3, 3, 1, 1));
            const auto multiply = [&](const __m128i value) {
                return _mm_mulhi_epu16(_mm_add_epi16(_mm_mullo_epi16(value, alpha), rounding), scale);
            };
            const auto rb = multiply(_mm_and_si128(rgba, mask));
            const auto br = _mm_shufflehi_epi16(_mm_shufflelo_epi16(rb, _MM_SHUFFLE(2, 3, 0, 1)), _MM_SHUFFLE(2, 3, 0, 1));
            const auto green_alpha = _mm_slli_epi16(multiply(_mm_or_si128(ga, opaque)), 8);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(target + i), _mm_or_si128(br, green_alpha));
        }
    }
#endif
    for (; i < count; ++i) {
        const std::uint32_t r = source[0], g = source[1], b = source[2], a = Channels == 4 ? source[3] : 255;
        target[i] = a << 24 | ((r * a + 127) / 255) << 16 | ((g * a + 127) / 255) << 8 | (b * a + 127) / 255;
        source += Channels;
    }
    cairo_surface_mark_dirty(image.surface);
}

void decode(Image& image, std::optional<IconTheme>& icons) {
    check_cancelled(image);
    std::string resolved;
    if (!image.icon.empty()) {
        resolved = icon_path(icons, image.theme, image.icon, image.pixels);
        if (resolved.empty()) throw std::runtime_error("icon not found: " + image.icon);
    }
    const auto& path = image.icon.empty() ? image.path : resolved;
    if (!path.empty()) {
        auto data = host::read_file(path, Images::input_limit, [&](std::size_t size) {
            if (size > image.bytes) reserve(image, size - image.bytes);
        });
        if (!data) throw std::runtime_error(data.error());
        image.encoded = std::move(*data);
        check_cancelled(image);
    }
    if (image.channels == 4) {
        premultiply<4>(image, cairo_image_surface_get_data(image.surface));
    } else if (image.channels == 3) {
        image.allocate();
        premultiply<3>(image, reinterpret_cast<const unsigned char*>(image.encoded.data()));
    } else if (image.encoded.size() >= 8 && png_sig_cmp(reinterpret_cast<const unsigned char*>(image.encoded.data()), 0, 8) == 0) {
        png_image png{};
        png.version = PNG_IMAGE_VERSION;
        struct Cleanup { png_image& png; ~Cleanup() { png_image_free(&png); } } cleanup{png};
        if (!png_image_begin_read_from_memory(&png, image.encoded.data(), image.encoded.size()))
            throw std::runtime_error(png.message);
        dimensions(png.width, png.height);
        image.width = static_cast<int>(png.width); image.height = static_cast<int>(png.height);
        image.allocate();
        const bool alpha = png.format & PNG_FORMAT_FLAG_ALPHA;
        constexpr auto native = std::endian::native == std::endian::little ? PNG_FORMAT_BGRA : PNG_FORMAT_ARGB;
        png.format = alpha ? PNG_FORMAT_RGBA : native;
        auto* pixels = cairo_image_surface_get_data(image.surface);
        if (!png_image_finish_read(&png, nullptr, pixels, cairo_image_surface_get_stride(image.surface), nullptr))
            throw std::runtime_error(png.message);
        if (alpha) premultiply<4>(image, pixels);
        else {
            image.opaque = true;
            cairo_surface_mark_dirty(image.surface);
        }
    } else if (image.encoded.size() >= 2 && static_cast<unsigned char>(image.encoded[0]) == 0xff &&
        static_cast<unsigned char>(image.encoded[1]) == 0xd8) {
        const std::unique_ptr<void, decltype(&tj3Destroy)> jpeg(tj3Init(TJINIT_DECOMPRESS), tj3Destroy);
        if (!jpeg) throw std::bad_alloc();
        const auto check = [&](int result) {
            if (result < 0) throw std::runtime_error(tj3GetErrorStr(jpeg.get()));
        };
        check(tj3Set(jpeg.get(), TJPARAM_MAXMEMORY, 64));
        check(tj3Set(jpeg.get(), TJPARAM_SCANLIMIT, 100));
        check(tj3DecompressHeader(jpeg.get(), reinterpret_cast<const unsigned char*>(image.encoded.data()), image.encoded.size()));
        const int width = tj3Get(jpeg.get(), TJPARAM_JPEGWIDTH), height = tj3Get(jpeg.get(), TJPARAM_JPEGHEIGHT);
        dimensions(width, height);
        int count = 0;
        const auto* factors = tj3GetScalingFactors(&count);
        tjscalingfactor scale{1, 1};
        const double ratio = std::min({1.0, double(image.max_width) / width, double(image.max_height) / height});
        for (int i = 0; i < count; ++i)
            if (double(factors[i].num) / factors[i].denom >= ratio &&
                double(factors[i].num) / factors[i].denom < double(scale.num) / scale.denom)
                scale = factors[i];
        check(tj3SetScalingFactor(jpeg.get(), scale));
        image.width = TJSCALED(width, scale); image.height = TJSCALED(height, scale);
        image.allocate();
        check_cancelled(image);
        auto* pixels = cairo_image_surface_get_data(image.surface);
        constexpr int format = std::endian::native == std::endian::little ? TJPF_BGRA : TJPF_ARGB;
        check(tj3Decompress8(jpeg.get(), reinterpret_cast<const unsigned char*>(image.encoded.data()), image.encoded.size(),
            pixels, cairo_image_surface_get_stride(image.surface), format));
        image.opaque = true;
        cairo_surface_mark_dirty(image.surface);
    } else if (image.encoded.size() >= 12 && image.encoded.compare(0, 4, "RIFF") == 0 &&
        image.encoded.compare(8, 4, "WEBP") == 0) {
        WebPDecoderConfig config{};
        if (!WebPInitDecoderConfig(&config)) throw std::runtime_error("cannot initialize WebP decoder");
        struct Cleanup { WebPDecBuffer& buffer; ~Cleanup() { WebPFreeDecBuffer(&buffer); } } cleanup{config.output};
        const auto* input = reinterpret_cast<const std::uint8_t*>(image.encoded.data());
        if (WebPGetFeatures(input, image.encoded.size(), &config.input) != VP8_STATUS_OK)
            throw std::runtime_error("invalid WebP header");
        dimensions(config.input.width, config.input.height);
        const double scale = std::min({1.0, double(image.max_width) / config.input.width, double(image.max_height) / config.input.height});
        image.width = std::max(1, static_cast<int>(config.input.width * scale));
        image.height = std::max(1, static_cast<int>(config.input.height * scale));
        image.allocate();
        config.options.use_scaling = 1;
        config.options.scaled_width = image.width; config.options.scaled_height = image.height;
        constexpr auto native = std::endian::native == std::endian::little ? MODE_BGRA : MODE_ARGB;
        config.output.colorspace = config.input.has_alpha ? MODE_RGBA : native;
        config.output.is_external_memory = 1;
        config.output.u.RGBA.rgba = cairo_image_surface_get_data(image.surface);
        config.output.u.RGBA.stride = cairo_image_surface_get_stride(image.surface);
        config.output.u.RGBA.size = static_cast<std::size_t>(config.output.u.RGBA.stride) * static_cast<std::size_t>(image.height);
        check_cancelled(image);
        if (WebPDecode(input, image.encoded.size(), &config) != VP8_STATUS_OK) throw std::runtime_error("WebP decode failed");
        if (config.input.has_alpha) premultiply<4>(image, config.output.u.RGBA.rgba);
        else cairo_surface_mark_dirty(image.surface);
    } else {
        GError* error = nullptr;
        const std::unique_ptr<RsvgHandle, decltype(&g_object_unref)> svg(
            rsvg_handle_new_from_data(reinterpret_cast<const guint8*>(image.encoded.data()), image.encoded.size(), &error), g_object_unref);
        if (!svg) {
            std::string message = error ? error->message : "expected PNG, JPEG, WebP or SVG";
            g_clear_error(&error);
            throw std::runtime_error(message);
        }
        release_input(image);
        double width = 0, height = 0;
        if (!rsvg_handle_get_intrinsic_size_in_pixels(svg.get(), &width, &height)) {
            if (!image.pixels) throw std::runtime_error("SVG without intrinsic dimensions requires pixels");
            gboolean has_viewbox = false;
            RsvgRectangle viewbox{};
            rsvg_handle_get_intrinsic_dimensions(svg.get(), nullptr, nullptr, nullptr, nullptr, &has_viewbox, &viewbox);
            width = has_viewbox ? viewbox.width : image.pixels;
            height = has_viewbox ? viewbox.height : image.pixels;
        }
        if (!std::isfinite(width) || !std::isfinite(height) || width <= 0 || height <= 0)
            throw std::runtime_error("SVG dimensions must be positive and finite");
        if (image.pixels > 0) {
            height = image.pixels * (height / width); width = image.pixels;
        }
        const auto scale = std::min({1.0, image.max_width / width, image.max_height / height});
        width *= scale; height *= scale;
        if (!std::isfinite(width) || !std::isfinite(height) || width <= 0 || height <= 0 || width > 8192 || height > 8192)
            throw std::runtime_error("SVG dimensions must be in 1..8192");
        image.width = static_cast<int>(std::ceil(width)); image.height = static_cast<int>(std::ceil(height));
        dimensions(image.width, image.height);
        image.allocate();
        const std::unique_ptr<cairo_t, decltype(&cairo_destroy)> cr(cairo_create(image.surface), cairo_destroy);
        const RsvgRectangle viewport{0, 0, static_cast<double>(image.width), static_cast<double>(image.height)};
        if (!rsvg_handle_render_document(svg.get(), cr.get(), &viewport, &error)) {
            std::string message = error ? error->message : "SVG render failed";
            g_clear_error(&error);
            throw std::runtime_error(message);
        }
    }
    check_cancelled(image);
    if (image.width > image.max_width || image.height > image.max_height) {
        release_input(image);
        Image scaled(image.images);
        scaled.state = Image::State::decoding;
        const double ratio = std::min(double(image.max_width) / image.width, double(image.max_height) / image.height);
        scaled.width = std::max(1, static_cast<int>(image.width * ratio));
        scaled.height = std::max(1, static_cast<int>(image.height * ratio));
        scaled.allocate();
        const std::unique_ptr<cairo_t, decltype(&cairo_destroy)> cr(cairo_create(scaled.surface), cairo_destroy);
        cairo_scale(cr.get(), double(scaled.width) / image.width, double(scaled.height) / image.height);
        cairo_set_source_surface(cr.get(), image.surface, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr.get()), CAIRO_FILTER_BILINEAR);
        cairo_paint(cr.get());
        if (cairo_status(cr.get()) != CAIRO_STATUS_SUCCESS) throw std::runtime_error(cairo_status_to_string(cairo_status(cr.get())));
        std::swap(image.bytes, scaled.bytes);
        std::swap(image.surface, scaled.surface);
        image.opaque.reset();
        image.width = scaled.width; image.height = scaled.height;
    }
}

}

void Image::set_data(std::string_view data) {
    assert(state == State::pending && !bytes);
    if (data.size() > Images::input_limit) throw std::runtime_error("image input exceeds 8 MiB");
    if (channels && ((channels != 3 && channels != 4) || width < 1 || height < 1 || width > 4096 || height > 4096 ||
        data.size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * static_cast<std::size_t>(channels)))
        throw std::runtime_error("raw image requires matching dimensions and RGB or RGBA data");
    if (channels == 4) {
        allocate();
        std::memcpy(cairo_image_surface_get_data(surface), data.data(), data.size());
    } else {
        reserve(*this, data.size());
        encoded.assign(data);
    }
}

void Image::allocate() {
    assert(width > 0 && width <= 8192 && height > 0 && height <= 8192 &&
        static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) <= 16 * 1024 * 1024 && !surface);
    reserve(*this, static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
    surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS)
        throw std::runtime_error(cairo_status_to_string(cairo_surface_status(surface)));
}

Image::~Image() {
    if (surface) cairo_surface_destroy(surface);
    images.bytes.fetch_sub(bytes, std::memory_order_relaxed);
}

void Image::publish() {
    assert(state != State::ready && (surface || !error.empty()));
    if (!error.empty() && surface) cairo_surface_destroy(std::exchange(surface, nullptr));
    release_input(*this);
    if (surface) cairo_surface_flush(surface);
    state.store(State::ready, std::memory_order_release);
}

bool Images::submit(const std::shared_ptr<Image>& image) {
    assert(&image->images == this);
    if (image->state.load(std::memory_order_acquire) != Image::State::pending) return true;
    assert(image->channels == 4 ? image->surface && image->encoded.empty() :
        !image->surface && image->bytes == image->encoded.size());
    std::lock_guard lock(mutex);
    if (queue.size() == 32) std::erase_if(queue, [](const auto& job) { return job.expired(); });
    if (stopping || queue.size() >= 32) return false;
    if (!decode_thread.joinable()) {
        decode_thread = std::thread(&Images::run, this);
        stopped = false;
    }
    queue.push_back(image);
    image->state = Image::State::decoding;
    if (queue.size() == 1) changed.notify_one();
    return true;
}

void Images::run() {
    std::optional<IconTheme> icon_cache;
    for (;;) {
        std::shared_ptr<Image> image;
        {
            std::unique_lock lock(mutex);
            changed.wait(lock, [&] { return stopping || !queue.empty(); });
            if (stopping) break;
            image = queue.front().lock(); queue.pop_front();
        }
        if (image) {
            try { decode(*image, icon_cache); }
            catch (const std::exception& error) { image->error = error.what(); }
            catch (...) { image->error = "image decoding failed"; }
            image->publish();
        }
        image.reset();
        if (!wake_pending.exchange(true, std::memory_order_release)) signal_event(wake_fd);
    }
    stopped.store(true, std::memory_order_release);
    signal_event(wake_fd);
}

void Images::request_stop() {
    {
        std::lock_guard lock(mutex);
        stopping = true;
        queue.clear();
    }
    changed.notify_one();
}

void Images::stop() {
    request_stop();
    if (decode_thread.joinable()) decode_thread.join();
}

Images::~Images() { stop(); }

}
