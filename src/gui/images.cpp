#include "images.hpp"
#include "icons.hpp"
#include <hyprworks/host.hpp>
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
#include <unistd.h>
#ifdef __SSE2__
#include <emmintrin.h>
#endif

namespace hyprworks::lua {
namespace {

constexpr std::size_t input_limit = 8 * 1024 * 1024;
constexpr std::size_t image_limit = 128 * 1024 * 1024;

void dimensions(std::int64_t width, std::int64_t height) {
    if (width < 1 || height < 1 || width > 8192 || height > 8192 ||
        std::uint64_t(width) * std::uint64_t(height) > 16 * 1024 * 1024)
        throw std::runtime_error("image exceeds 8192 per axis or 16 million pixels");
}

void check_cancelled(const Image& image) {
    if (image.cancelled || image.images.stopping) throw std::runtime_error("image load cancelled");
}

void reserve(Image& image, std::size_t bytes) {
    auto used = image.images.bytes.load(std::memory_order_relaxed);
    do {
        if (bytes > image_limit - used) throw std::runtime_error("image memory limit reached (128 MiB)");
    } while (!image.images.bytes.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));
    image.bytes += bytes;
}

template<int Channels>
void premultiply(Image& image, const unsigned char* source) {
    auto* target = reinterpret_cast<std::uint32_t*>(cairo_image_surface_get_data(image.surface));
    const auto count = static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height);
    std::size_t i = 0;
#ifdef __SSE2__
    if constexpr (Channels == 4) {
        const auto zero = _mm_setzero_si128(), rounding = _mm_set1_epi16(128);
        const auto red = _mm_set1_epi32(0x00ff0000), green = _mm_set1_epi32(0x0000ff00);
        const auto alpha = _mm_slli_epi32(_mm_set1_epi32(255), 24);
        for (; i + 4 <= count; i += 4, source += 16) {
            const auto rgba = _mm_loadu_si128(reinterpret_cast<const __m128i*>(source));
            auto low = _mm_unpacklo_epi8(rgba, zero), high = _mm_unpackhi_epi8(rgba, zero);
            const auto low_alpha = _mm_shufflehi_epi16(_mm_shufflelo_epi16(low, _MM_SHUFFLE(3, 3, 3, 3)), _MM_SHUFFLE(3, 3, 3, 3));
            const auto high_alpha = _mm_shufflehi_epi16(_mm_shufflelo_epi16(high, _MM_SHUFFLE(3, 3, 3, 3)), _MM_SHUFFLE(3, 3, 3, 3));
            low = _mm_add_epi16(_mm_mullo_epi16(low, low_alpha), rounding);
            high = _mm_add_epi16(_mm_mullo_epi16(high, high_alpha), rounding);
            low = _mm_srli_epi16(_mm_add_epi16(low, _mm_srli_epi16(low, 8)), 8);
            high = _mm_srli_epi16(_mm_add_epi16(high, _mm_srli_epi16(high, 8)), 8);
            const auto scaled = _mm_packus_epi16(low, high);
            const auto argb = _mm_or_si128(_mm_or_si128(_mm_and_si128(rgba, alpha), _mm_and_si128(scaled, green)),
                _mm_or_si128(_mm_and_si128(_mm_slli_epi32(scaled, 16), red),
                    _mm_srli_epi32(_mm_and_si128(scaled, red), 16)));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(target + i), argb);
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
        reserve(image, input_limit);
        auto data = host::read_file(path, input_limit);
        if (!data) throw std::runtime_error(data.error());
        image.encoded = std::move(*data);
    }
    if (image.channels) {
        image.allocate();
        if (image.channels == 3) premultiply<3>(image, reinterpret_cast<const unsigned char*>(image.encoded.data()));
        else premultiply<4>(image, reinterpret_cast<const unsigned char*>(image.encoded.data()));
    } else if (image.encoded.size() >= 8 && png_sig_cmp(reinterpret_cast<const unsigned char*>(image.encoded.data()), 0, 8) == 0) {
        png_image png{};
        png.version = PNG_IMAGE_VERSION;
        struct Cleanup { png_image& png; ~Cleanup() { png_image_free(&png); } } cleanup{png};
        if (!png_image_begin_read_from_memory(&png, image.encoded.data(), image.encoded.size()))
            throw std::runtime_error(png.message);
        dimensions(png.width, png.height);
        image.width = static_cast<int>(png.width); image.height = static_cast<int>(png.height);
        image.allocate();
        png.format = PNG_FORMAT_RGBA;
        auto* pixels = cairo_image_surface_get_data(image.surface);
        if (!png_image_finish_read(&png, nullptr, pixels, cairo_image_surface_get_stride(image.surface), nullptr))
            throw std::runtime_error(png.message);
        premultiply<4>(image, pixels);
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
        config.output.colorspace = MODE_RGBA; config.output.is_external_memory = 1;
        config.output.u.RGBA.rgba = cairo_image_surface_get_data(image.surface);
        config.output.u.RGBA.stride = cairo_image_surface_get_stride(image.surface);
        config.output.u.RGBA.size = static_cast<std::size_t>(config.output.u.RGBA.stride) * static_cast<std::size_t>(image.height);
        check_cancelled(image);
        if (WebPDecode(input, image.encoded.size(), &config) != VP8_STATUS_OK) throw std::runtime_error("WebP decode failed");
        premultiply<4>(image, config.output.u.RGBA.rgba);
    } else {
        GError* error = nullptr;
        const std::unique_ptr<RsvgHandle, decltype(&g_object_unref)> svg(
            rsvg_handle_new_from_data(reinterpret_cast<const guint8*>(image.encoded.data()), image.encoded.size(), &error), g_object_unref);
        if (!svg) {
            std::string message = error ? error->message : "expected PNG, JPEG, WebP or SVG";
            g_clear_error(&error);
            throw std::runtime_error(message);
        }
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
        Image scaled(image.images);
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
        const auto source_bytes = static_cast<std::size_t>(image.width) * static_cast<std::size_t>(image.height) * 4;
        image.bytes = image.bytes - source_bytes + scaled.bytes;
        scaled.bytes = source_bytes;
        std::swap(image.surface, scaled.surface);
        image.width = scaled.width; image.height = scaled.height;
    }
}

}

void Image::set_data(std::string_view data) {
    assert(state == State::pending && !bytes);
    if (data.size() > input_limit) throw std::runtime_error("image input exceeds 8 MiB");
    if (channels && ((channels != 3 && channels != 4) || width < 1 || height < 1 || width > 4096 || height > 4096 ||
        data.size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * static_cast<std::size_t>(channels)))
        throw std::runtime_error("raw image requires matching dimensions and RGB or RGBA data");
    reserve(*this, data.size());
    encoded.assign(data);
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
    std::string{}.swap(encoded);
    const auto retained = surface ? static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4 : 0;
    assert(bytes >= retained);
    images.bytes.fetch_sub(bytes - retained, std::memory_order_relaxed);
    bytes = retained;
    if (surface) cairo_surface_flush(surface);
    state.store(State::ready, std::memory_order_release);
}

std::shared_ptr<Image> Image::crop(std::int64_t x, std::int64_t y, std::int64_t width, std::int64_t height) const {
    assert(ready() && surface);
    if (x < 0 || y < 0 || width < 1 || height < 1 ||
        width > this->width - x || height > this->height - y) throw std::runtime_error("crop is outside the image");
    auto image = std::make_shared<Image>(images);
    image->width = static_cast<int>(width); image->height = static_cast<int>(height); image->allocate();
    const auto stride = cairo_image_surface_get_stride(surface);
    const auto target_stride = cairo_image_surface_get_stride(image->surface);
    const auto* data = cairo_image_surface_get_data(surface);
    auto* target = cairo_image_surface_get_data(image->surface);
    for (int row = 0; row < height; ++row)
        std::memcpy(target + row * target_stride, data + (row + y) * stride + x * 4, static_cast<std::size_t>(width) * 4);
    cairo_surface_mark_dirty(image->surface); image->publish();
    return image;
}

bool Images::submit(const std::shared_ptr<Image>& image) {
    assert(&image->images == this);
    if (image->state.load(std::memory_order_acquire) != Image::State::pending) return true;
    assert(!image->surface && image->bytes == image->encoded.size());
    std::lock_guard lock(mutex);
    std::erase_if(queue, [](const auto& job) { return job.use_count() == 1 || job->cancelled; });
    if (stopping || queue.size() >= 32) return false;
    queue.push_back(image);
    image->state = Image::State::decoding;
    changed.notify_one();
    return true;
}

void Images::start(int wake) {
    stopped = false;
    try { decode_thread = std::thread([this, wake] {
        std::optional<IconTheme> icon_cache;
        for (;;) {
            std::shared_ptr<Image> image;
            {
                std::unique_lock lock(mutex);
                changed.wait(lock, [&] { return stopping || !queue.empty(); });
                if (stopping) break;
                image = std::move(queue.front()); queue.pop_front();
            }
            if (image.use_count() > 1) {
                try { decode(*image, icon_cache); }
                catch (const std::exception& error) { image->error = error.what(); }
                catch (...) { image->error = "image decoding failed"; }
                image->publish();
            }
            image.reset();
            const std::uint64_t value = 1;
            while (::write(wake, &value, sizeof(value)) < 0 && errno == EINTR) {}
        }
        stopped.store(true, std::memory_order_release);
        const std::uint64_t value = 1;
        while (::write(wake, &value, sizeof(value)) < 0 && errno == EINTR) {}
    }); } catch (...) { stopped = true; throw; }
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
