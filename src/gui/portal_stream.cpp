#include "gui.hpp"
#include "portal.hpp"
#include "portal_dbus.hpp"
#include "portal_stream.hpp"
#include <cstring>
#include <mutex>
#include <spa/node/io.h>
#include <spa/param/video/format-utils.h>
#include <stdexcept>

namespace hyprworks::lua {
namespace {
using Clock = dbus::Clock;
constexpr std::size_t stream_limit = 256 * 1024 * 1024;

void update_clock(PortalStream& stream, std::uint64_t now) {
    auto* clock = stream.clock;
    if (!clock || !pw_stream_is_driving(stream.stream)) return;
    const auto interval = static_cast<std::uint64_t>(stream.capture.interval.count());
    clock->nsec = now;
    clock->rate = {1, SPA_NSEC_PER_SEC};
    clock->position = now;
    clock->duration = interval;
    clock->rate_diff = 1.0;
    clock->next_nsec = now + interval;
}

const pw_core_events core_events = [] {
    pw_core_events events{};
    events.version = PW_VERSION_CORE_EVENTS;
    events.error = [](void* data, std::uint32_t id, int, int result, const char*) {
        if (id == PW_ID_CORE || result == -EPIPE) static_cast<PortalPipeWire*>(data)->failed = true;
    };
    return events;
}();

const pw_stream_events stream_events = [] {
    pw_stream_events events{};
    events.version = PW_VERSION_STREAM_EVENTS;
    events.state_changed = [](void* data, pw_stream_state, pw_stream_state state, const char*) {
        auto& stream = *static_cast<PortalStream*>(data);
        if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) stream.failed = true;
        if (state == PW_STREAM_STATE_PAUSED &&
            (pw_properties_fetch_uint64(pw_stream_get_properties(stream.stream), PW_KEY_OBJECT_SERIAL, &stream.serial) < 0 || !stream.serial))
            stream.failed = true;
        stream.capture.paused = state != PW_STREAM_STATE_STREAMING;
        if (stream.capture.paused) stream.next_process.reset();
        else stream.next_process = Clock::now();
    };
    events.io_changed = [](void* data, std::uint32_t id, void* area, std::uint32_t size) {
        if (id == SPA_IO_Clock)
            static_cast<PortalStream*>(data)->clock = size >= sizeof(spa_io_clock) ? static_cast<spa_io_clock*>(area) : nullptr;
    };
    events.param_changed = [](void* data, std::uint32_t id, const spa_pod* parameter) {
        if (id != SPA_PARAM_Format || !parameter) return;
        auto& stream = *static_cast<PortalStream*>(data);
        spa_video_info_raw format{};
        if (spa_format_video_raw_parse(parameter, &format) < 0 || format.format != SPA_VIDEO_FORMAT_BGRA ||
            !format.size.width || !format.size.height || format.size.width > 4096 || format.size.height > 4096) {
            stream.failed = true; return;
        }
        const auto bytes = static_cast<std::size_t>(format.size.width) * format.size.height * 4 * 2;
        auto& owner = *stream.owner.pipewire;
        if (bytes > stream_limit - (owner.stream_bytes - stream.reserved)) { stream.failed = true; return; }
        owner.stream_bytes = owner.stream_bytes - stream.reserved + bytes;
        stream.reserved = bytes;
        stream.format_width = format.size.width; stream.format_height = format.size.height;
        update_clock(stream, pw_stream_get_nsec(stream.stream));
        std::uint8_t storage[512];
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
        const spa_pod* params[] = {
            static_cast<spa_pod*>(spa_pod_builder_add_object(&builder,
                SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
                SPA_PARAM_BUFFERS_buffers, SPA_POD_Int(2),
                SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
                SPA_PARAM_BUFFERS_size, SPA_POD_Int(static_cast<int>(bytes / 2)),
                SPA_PARAM_BUFFERS_stride, SPA_POD_Int(static_cast<int>(format.size.width * 4)),
                SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemFd))),
            static_cast<spa_pod*>(spa_pod_builder_add_object(&builder,
                SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
                SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
                SPA_PARAM_META_size, SPA_POD_Int(sizeof(spa_meta_header)))),
        };
        if (pw_stream_update_params(stream.stream, params, 2) < 0) stream.failed = true;
    };
    events.process = [](void* data) {
        auto& stream = *static_cast<PortalStream*>(data);
        const auto now = pw_stream_get_nsec(stream.stream);
        update_clock(stream, now);
        auto* buffer = pw_stream_dequeue_buffer(stream.stream);
        if (!buffer) return;
        auto* native = buffer->buffer;
        if (!native->n_datas || !native->datas[0].chunk) {
            stream.failed = true; pw_stream_queue_buffer(stream.stream, buffer); return;
        }
        auto& plane = native->datas[0];
        plane.chunk->size = 0;
        plane.chunk->flags = SPA_CHUNK_FLAG_CORRUPTED;
        const auto& image = stream.image;
        const auto size = static_cast<std::size_t>(stream.format_width) * stream.format_height * 4;
        if (image && image->width == static_cast<int>(stream.format_width) &&
            image->height == static_cast<int>(stream.format_height) && plane.data && plane.maxsize >= size) {
            const auto* source = cairo_image_surface_get_data(image->surface);
            const auto stride = cairo_image_surface_get_stride(image->surface);
            for (std::uint32_t row = 0; row < stream.format_height; ++row)
                std::memcpy(static_cast<char*>(plane.data) + row * stream.format_width * 4,
                    source + static_cast<std::size_t>(row) * static_cast<std::size_t>(stride), stream.format_width * 4);
            plane.chunk->offset = 0; plane.chunk->size = static_cast<std::uint32_t>(size);
            plane.chunk->stride = static_cast<std::int32_t>(stream.format_width * 4); plane.chunk->flags = 0;
            if (auto* header = static_cast<spa_meta_header*>(spa_buffer_find_meta_data(native, SPA_META_Header, sizeof(spa_meta_header)))) {
                header->flags = 0; header->seq = stream.sequence++;
                header->pts = static_cast<std::int64_t>(now);
                header->dts_offset = 0;
            }
        }
        pw_stream_queue_buffer(stream.stream, buffer);
    };
    return events;
}();

}

void Portal::connect_pipewire() {
    if (pipewire) return;
    static std::once_flag initialized;
    std::call_once(initialized, [] { pw_init(nullptr, nullptr); });
    auto connection = std::make_unique<PortalPipeWire>();
    connection->loop = pw_loop_new(nullptr);
    if (!connection->loop) throw std::runtime_error("cannot create PipeWire loop");
    pw_loop_enter(connection->loop);
    connection->context = pw_context_new(connection->loop, nullptr, 0);
    if (!connection->context) throw std::runtime_error("cannot create PipeWire context");
    connection->core = pw_context_connect(connection->context, nullptr, 0);
    if (!connection->core) throw std::runtime_error("cannot connect to PipeWire");
    pw_core_add_listener(connection->core, &connection->listener, &core_events, connection.get());
    pipewire = std::move(connection);
}

PortalPipeWire::~PortalPipeWire() {
    if (core) { spa_hook_remove(&listener); pw_core_disconnect(core); }
    if (context) pw_context_destroy(context);
    if (loop) { pw_loop_leave(loop); pw_loop_destroy(loop); }
}

PortalStream::PortalStream(Portal& owner, const PortalSource& source, bool cursor)
    : owner(owner), type(source.type), x(source.x), y(source.y), width(source.width), height(source.height), capture(owner.gui) {
    start_capture(capture, source.window, source.output, cursor, owner.fps);
    stream = pw_stream_new(owner.pipewire->core, "Hyprworks ScreenCast",
        pw_properties_new(PW_KEY_MEDIA_CLASS, "Video/Source", PW_KEY_MEDIA_ROLE, "Screen",
            PW_KEY_NODE_NAME, "hyprworks.screencast", PW_KEY_NODE_DESCRIPTION, source.title.c_str(), nullptr));
    if (!stream) throw std::runtime_error("cannot create PipeWire stream");
    pw_stream_add_listener(stream, &listener, &stream_events, this);
}

bool PortalStream::advance() {
    const int previous_width = image ? image->width : 0;
    const int previous_height = image ? image->height : 0;
    image = advance_capture(capture, std::move(image));
    if (capture.error) throw std::runtime_error(capture.error);
    if (failed) throw std::runtime_error("PipeWire stream failed");
    if (image && (image->width != previous_width || image->height != previous_height)) {
        std::uint8_t storage[512];
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
        const spa_rectangle size{static_cast<std::uint32_t>(image->width), static_cast<std::uint32_t>(image->height)};
        const spa_fraction rate{static_cast<std::uint32_t>(owner.fps), 1};
        const spa_pod* params[] = {static_cast<spa_pod*>(spa_pod_builder_add_object(&builder,
            SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_BGRA),
            SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&rate)))};
        int result;
        if (!previous_width)
            result = pw_stream_connect(stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                static_cast<pw_stream_flags>(PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_MAP_BUFFERS), params, 1);
        else {
            next_process.reset();
            result = pw_stream_update_params(stream, params, 1);
        }
        if (result < 0) throw std::runtime_error("PipeWire format negotiation failed");
    }
    if (const auto now = Clock::now(); next_process && now >= *next_process) {
        next_process = now + capture.interval;
        if (pw_stream_trigger_process(stream) < 0) throw std::runtime_error("PipeWire frame submission failed");
    }
    return serial != 0;
}

dbus::Value PortalStream::description(bool remote) const {
    using namespace portal_dbus;
    Body properties;
    add_field(properties, "source_type", number(type));
    add_field(properties, "pipewire-serial", number(serial, "t"));
    add_field(properties, "size", {"(ii)", Body{{"i", std::int64_t(width)}, {"i", std::int64_t(height)}}});
    if (type == 1) {
        add_field(properties, "position", {"(ii)", Body{{"i", std::int64_t(x)}, {"i", std::int64_t(y)}}});
        if (remote) add_field(properties, "mapping_id", text("output:" + std::to_string(capture.output)));
    }
    return {"(ua{sv})", Body{number(pw_stream_get_node_id(stream)), {"a{sv}", std::move(properties)}}};
}

PortalStream::~PortalStream() {
    spa_hook_remove(&listener); pw_stream_destroy(stream);
    owner.pipewire->stream_bytes -= reserved;
}

}
