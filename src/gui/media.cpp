#include "../lua/dispatch.hpp"
#include "../lua/dbus_value.hpp"
#include "gui.hpp"
#include "media.hpp"
#include "record_audio.hpp"
#include "image_lua.hpp"
#include "screenshots.hpp"
#include <hyprworks/host.hpp>
#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <cerrno>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

namespace hyprworks::lua {
namespace {

using Clock = std::chrono::steady_clock;
constexpr char media_type[] = "hyprworks.media";
constexpr char load_type[] = "hyprworks.image_load";
constexpr char source_disconnected[] = "recording source disconnected";
constexpr std::uint64_t png_limit = 128 * 1024 * 1024, video_limit = UINT64_C(8) * 1024 * 1024 * 1024;

struct Output {
    MediaJob& job;
    std::optional<host::AtomicFileWriter> writer;
    int fd = -1;
    explicit Output(MediaJob& job) : job(job) {
        if (job.kind == MediaJob::Kind::encoded_png) {
            fd = memfd_create("hyprworks-image", MFD_CLOEXEC | MFD_ALLOW_SEALING);
            if (fd < 0) throw std::system_error(errno, std::generic_category(), "create encoded image");
        } else writer.emplace(job.path);
    }
    ~Output() { if (fd >= 0) close(fd); }
    void write(std::string_view data) {
        if (job.cancelled) throw std::runtime_error("media operation cancelled");
        const auto limit = job.kind == MediaJob::Kind::recording ? video_limit : png_limit;
        if (data.size() > limit - job.bytes.load(std::memory_order_relaxed))
            throw std::runtime_error("media file size limit reached");
        const auto size = data.size();
        if (writer) writer->append(data);
        else while (!data.empty()) {
            const auto count = ::write(fd, data.data(), data.size());
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw std::system_error(count < 0 ? errno : EIO, std::generic_category(), "write encoded image");
            data.remove_prefix(static_cast<std::size_t>(count));
        }
        job.bytes.fetch_add(size, std::memory_order_relaxed);
    }
    void commit() {
        if (job.cancelled) throw std::runtime_error("media operation cancelled");
        if (writer) writer->commit(false);
        else {
            if (fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) < 0)
                throw std::system_error(errno, std::generic_category(), "seal encoded image");
            auto descriptor = dbus::FileDescriptor::duplicate(fd);
            if (!descriptor) throw std::runtime_error(descriptor.error());
            job.encoded = std::move(*descriptor);
        }
    }
};

void save_png(MediaJob& job, const MediaJob::Frame& frame) {
    Output output(job);
    std::unique_ptr<cairo_surface_t, decltype(&cairo_surface_destroy)> image(
        cairo_image_surface_create_for_data(frame.pixels, CAIRO_FORMAT_ARGB32, frame.image->width, frame.image->height, frame.stride),
        cairo_surface_destroy);
    const auto result = cairo_surface_write_to_png_stream(image.get(), [](void* data, const unsigned char* bytes, unsigned int size) {
        auto& output = *static_cast<Output*>(data);
        try { output.write({reinterpret_cast<const char*>(bytes), size}); return CAIRO_STATUS_SUCCESS; }
        catch (const std::exception& error) {
            try { output.job.error = error.what(); } catch (...) {}
            return CAIRO_STATUS_WRITE_ERROR;
        }
    }, &output);
    if (result != CAIRO_STATUS_SUCCESS) throw std::runtime_error(job.error.empty() ? cairo_status_to_string(result) : job.error);
    output.commit(); job.frames = 1;
}

void video_check(int result) {
    if (result >= 0) return;
    std::array<char, AV_ERROR_MAX_STRING_SIZE> text{};
    av_strerror(result, text.data(), text.size());
    throw std::runtime_error(text.data());
}

struct Video {
    Output output;
    AVFormatContext* format = nullptr;
    AVCodecContext* codec = nullptr;
    AVIOContext* io = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* packet = nullptr;
    SwsContext* scaler = nullptr;
    AVStream* stream = nullptr;
    AVStream* audio = nullptr;
    std::optional<AudioMix> mix;
    std::int64_t last_timestamp = -1;
    explicit Video(MediaJob& job) : output(job) {}
    ~Video() {
        sws_freeContext(scaler);
        av_packet_free(&packet); av_frame_free(&frame);
        avcodec_free_context(&codec);
        avformat_free_context(format);
        if (io) { av_freep(&io->buffer); avio_context_free(&io); }
    }
    void open_video(const Image& image, int fps) {
        const auto* encoder = avcodec_find_encoder_by_name("libx264");
        if (!encoder) throw std::runtime_error("FFmpeg H.264 encoder is unavailable");
        codec = avcodec_alloc_context3(encoder);
        if (!codec) throw std::bad_alloc();
        codec->log_level_offset = AV_LOG_INFO - AV_LOG_WARNING;
        codec->width = (image.width + 1) & ~1; codec->height = (image.height + 1) & ~1;
        codec->pix_fmt = AV_PIX_FMT_YUV420P; codec->time_base = {1, 1000000}; codec->framerate = {fps, 1};
        codec->gop_size = fps * 2; codec->max_b_frames = 0; codec->thread_count = 2;
        if (format->oformat->flags & AVFMT_GLOBALHEADER) codec->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        AVDictionary* options = nullptr;
        av_dict_set(&options, "preset", "veryfast", 0); av_dict_set(&options, "crf", "23", 0);
        const auto opened = avcodec_open2(codec, encoder, &options);
        av_dict_free(&options); video_check(opened);
        stream = avformat_new_stream(format, nullptr);
        if (!stream) throw std::bad_alloc();
        stream->time_base = codec->time_base;
        video_check(avcodec_parameters_from_context(stream->codecpar, codec));
        frame = av_frame_alloc();
        if (!frame) throw std::bad_alloc();
        frame->width = codec->width; frame->height = codec->height; frame->format = codec->pix_fmt;
        video_check(av_frame_get_buffer(frame, 32));
    }
    void open(const Image* image, int fps, const std::array<std::string, 2>& sources) {
        video_check(avformat_alloc_output_context2(&format, nullptr, "matroska", nullptr));
        if (image) open_video(*image, fps);
        if (!sources[0].empty() || !sources[1].empty()) {
            mix.emplace(output.job.started).connect(sources);
            audio = avformat_new_stream(format, nullptr);
            if (!audio) throw std::bad_alloc();
            audio->time_base = {1, AudioMix::rate};
            auto* params = audio->codecpar;
            params->codec_type = AVMEDIA_TYPE_AUDIO;
            params->codec_id = AV_CODEC_ID_PCM_S16LE;
            params->sample_rate = AudioMix::rate;
            params->bits_per_coded_sample = 16;
            params->block_align = 4;
            av_channel_layout_default(&params->ch_layout, 2);
        }
        auto* buffer = static_cast<unsigned char*>(av_malloc(65536));
        if (!buffer) throw std::bad_alloc();
        io = avio_alloc_context(buffer, 65536, 1, &output, nullptr, [](void* data, const std::uint8_t* bytes, int size) -> int {
            auto& output = *static_cast<Output*>(data);
            try { output.write({reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(size)}); return size; }
            catch (const std::exception& error) {
                try { output.job.error = error.what(); } catch (...) {}
                return AVERROR(EIO);
            }
        }, nullptr);
        if (!io) { av_free(buffer); throw std::bad_alloc(); }
        format->pb = io; format->flags |= AVFMT_FLAG_CUSTOM_IO;
        video_check(avformat_write_header(format, nullptr));
        packet = av_packet_alloc();
        if (!packet) throw std::bad_alloc();
    }
    void append_audio(std::int64_t until) {
        const auto end = until * AudioMix::rate / 1000000;
        while (mix->position < end) {
            const auto frames = static_cast<int>(std::min<std::int64_t>(960, end - mix->position));
            video_check(av_new_packet(packet, frames * 4));
            packet->pts = packet->dts = mix->position;
            packet->duration = frames;
            packet->stream_index = audio->index;
            packet->flags |= AV_PKT_FLAG_KEY;
            mix->read(packet->data, frames);
            av_packet_rescale_ts(packet, {1, AudioMix::rate}, audio->time_base);
            video_check(av_interleaved_write_frame(format, packet));
            av_packet_unref(packet);
        }
    }
    void drain() {
        for (;;) {
            const auto result = avcodec_receive_packet(codec, packet);
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
            video_check(result);
            av_packet_rescale_ts(packet, codec->time_base, stream->time_base);
            packet->stream_index = stream->index;
            const auto written = av_interleaved_write_frame(format, packet);
            av_packet_unref(packet); video_check(written);
        }
    }
    void append(const MediaJob::Frame& input) {
        if (output.job.cancelled) throw std::runtime_error("recording cancelled");
        video_check(av_frame_make_writable(frame));
        const auto& image = *input.image;
        scaler = sws_getCachedContext(scaler, image.width, image.height, AV_PIX_FMT_BGRA,
            codec->width, codec->height, codec->pix_fmt, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!scaler) throw std::runtime_error("cannot convert recording pixels");
        const std::uint8_t* pixels[]{input.pixels};
        const int stride[]{input.stride};
        if (sws_scale(scaler, pixels, stride, 0, image.height, frame->data, frame->linesize) != codec->height)
            throw std::runtime_error("incomplete recording frame");
        frame->pts = std::max(last_timestamp + 1, input.timestamp); last_timestamp = frame->pts;
        video_check(avcodec_send_frame(codec, frame)); drain();
        output.job.frames.fetch_add(1, std::memory_order_relaxed);
    }
    void finish() {
        if (codec) { video_check(avcodec_send_frame(codec, nullptr)); drain(); }
        video_check(av_write_trailer(format)); avio_flush(io); video_check(io->error);
        output.commit();
    }
};

void record(MediaJob& job, int fps, const std::array<std::string, 2>& sources) {
    Video video(job);
    if (!fps) video.open(nullptr, 0, sources);
    MediaJob::Frame latest;
    std::int64_t finish_timestamp = 0;
    bool disconnected = false;
    for (;;) {
        MediaJob::Frame frame;
        bool last;
        {
            std::unique_lock lock(job.mutex);
            const auto ready = [&] { return job.cancelled || job.finishing || !job.queue.empty(); };
            if (video.audio) job.changed.wait_for(lock, std::chrono::milliseconds(10), ready);
            else job.changed.wait(lock, ready);
            if (job.cancelled) throw std::runtime_error("recording cancelled");
            if (!job.queue.empty()) { frame = std::move(job.queue.front()); job.queue.pop_front(); }
            last = job.finishing && job.queue.empty();
            if (last) finish_timestamp = job.finish_timestamp;
        }
        if (frame.image) {
            if (!video.format) video.open(frame.image.get(), fps, sources);
            video.append(frame);
            latest = std::move(frame);
        }
        if (video.audio && !disconnected && !video.mix->collect()) {
            disconnected = true;
            job.finish(source_disconnected);
        }
        if (last) break;
        if (video.audio && !disconnected) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - job.started).count();
            video.append_audio(elapsed - 120000);
        }
    }
    if (!video.format) throw std::runtime_error("recording ended before a frame arrived");
    if (video.audio) video.append_audio(finish_timestamp);
    if (video.codec && finish_timestamp > latest.timestamp) {
        latest.timestamp = finish_timestamp; video.append(latest);
    }
    video.finish();
}

const std::shared_ptr<Image>& checked_image(lua_State* lua, int index) {
    return *static_cast<std::shared_ptr<Image>*>(luaL_checkudata(lua, index, image_type));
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
            image->set_data(check_view(lua, -1));
        }
        return 0;
    }, 0, 0, 1) < 0) return -1;
    auto binding = std::make_shared<ImageLoadBinding>(gui, image);
    auto& slot = vacant_slot(gui.image_loads);
    const auto result = open_active(lua, slot, binding, load_type, &binding->callback);
    if (result < 0) return result;
    if (!gui.images.submit(image)) {
        binding->close();
        throw std::runtime_error("image decode queue is full");
    }
    return result;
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
    image->publish();
    return protected_call(lua, [&](lua_State* lua) { return push_image(lua, image); }, 1);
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

int compose_images(lua_State* lua) {
    luaL_checktype(lua, 1, LUA_TTABLE);
    const auto width = static_cast<int>(integer_field(lua, 1, "width", std::nullopt, 1, 8192));
    const auto height = static_cast<int>(integer_field(lua, 1, "height", std::nullopt, 1, 8192));
    luaL_argcheck(lua, std::uint64_t(width) * std::uint64_t(height) <= 16 * 1024 * 1024, 1, "composed image exceeds 64 MiB");
    struct Layer { std::shared_ptr<Image> image; int x, y, width, height; };
    std::vector<Layer> layers;
    lua_pushvalue(lua, 1);
    if (protected_call(lua, [&](lua_State* lua) {
        field(lua, 2, "layers"); luaL_checktype(lua, -1, LUA_TTABLE);
        const auto count = lua_rawlen(lua, -1);
        luaL_argcheck(lua, count > 0 && count <= 8, 1, "composition requires 1..8 layers");
        for (std::size_t i = 0; i < count; ++i) {
            lua_rawgeti(lua, -1, static_cast<lua_Integer>(i + 1)); luaL_checktype(lua, -1, LUA_TTABLE);
            field(lua, -1, "source");
            const auto& image = checked_image(lua, -1);
            const auto x = static_cast<int>(integer_field(lua, -2, "x", 0, -8192, 8192));
            const auto y = static_cast<int>(integer_field(lua, -2, "y", 0, -8192, 8192));
            const auto width = static_cast<int>(integer_field(lua, -2, "width", image->width, 1, 8192));
            const auto height = static_cast<int>(integer_field(lua, -2, "height", image->height, 1, 8192));
            layers.push_back({image, x, y, width, height});
            lua_pop(lua, 2);
        }
        return 0;
    }, 0, 0, 1) < 0) return -1;
    auto image = std::make_shared<Image>(gui_state(lua).images);
    collect_images(lua, image->images, static_cast<std::size_t>(width * height) * 4);
    image->width = width; image->height = height; image->allocate();
    std::unique_ptr<cairo_t, decltype(&cairo_destroy)> painter(cairo_create(image->surface), cairo_destroy);
    cairo_set_source_rgb(painter.get(), 0, 0, 0); cairo_paint(painter.get());
    for (const auto& layer : layers) {
        cairo_save(painter.get());
        cairo_rectangle(painter.get(), layer.x, layer.y, layer.width, layer.height); cairo_clip(painter.get());
        cairo_translate(painter.get(), layer.x, layer.y);
        cairo_scale(painter.get(), double(layer.width) / layer.image->width, double(layer.height) / layer.image->height);
        cairo_set_source_surface(painter.get(), layer.image->surface, 0, 0); cairo_paint(painter.get());
        cairo_restore(painter.get());
    }
    if (cairo_status(painter.get()) != CAIRO_STATUS_SUCCESS) throw std::runtime_error(cairo_status_to_string(cairo_status(painter.get())));
    image->publish();
    return protected_call(lua, [&](lua_State* lua) { return push_image(lua, image); }, 1);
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
    image->cancelled = true;
    unref(gui.owner.lua, callback);
    untrack(gui.owner.lua, gui.image_loads, *this);
    image.reset();
}

MediaJob::MediaJob(Kind kind, std::string path, int wake, int fps, std::shared_ptr<Image> image, dbus::FileDescriptor input,
    std::array<std::string, 2> sources)
    : kind(kind), path(std::move(path)), started(Clock::now()) {
    assert(kind == Kind::recording || kind == Kind::copied_png || image);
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
            queue.clear();
            done.store(true, std::memory_order_release);
        }
        const std::uint64_t one = 1;
        ssize_t written;
        do { written = write(wake, &one, sizeof(one)); } while (written < 0 && errno == EINTR);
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
void MediaJob::finish(std::string reason) {
    std::lock_guard lock(mutex);
    if (finishing || done) return;
    warning = std::move(reason);
    finish_timestamp = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - started).count();
    finishing = true; changed.notify_one();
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
        auto binding = slot;
        if (!binding || !binding->image->ready()) continue;
        const auto image = binding->image;
        slot.reset();
        if (image->surface) collect_images(gui.owner.lua, gui.images, image->bytes + Images::input_limit);
        if (dispatch_callback(gui.owner.lua, *binding, binding->callback, binding->generation, [&](lua_State* lua) {
            lua_createtable(lua, 0, 5);
            lua_pushboolean(lua, image->surface != nullptr); lua_setfield(lua, -2, "success");
            string_field(lua, "error", image->error);
            if (image->surface) {
                push_image(lua, image); lua_setfield(lua, -2, "source");
                lua_pushinteger(lua, image->width); lua_setfield(lua, -2, "width");
                lua_pushinteger(lua, image->height); lua_setfield(lua, -2, "height");
            }
            return 1;
        }) < 0) return -1;
        binding->close();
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
    if (!avcodec_find_encoder_by_name("libx264")) throw std::runtime_error("FFmpeg libx264 encoding is required");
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
