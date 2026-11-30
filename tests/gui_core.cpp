#include "../src/runtime/invocation.hpp"
#include "../src/gui/gui.hpp"
#include "../src/gui/media.hpp"
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <linux/input-event-codes.h>
#include <png.h>
#include <turbojpeg.h>
#include <webp/encode.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

using namespace hyprworks::lua;
using Clock = std::chrono::steady_clock;

static void image_worker() {
    const int wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    assert(wake >= 0);
    Images images;
    std::vector<std::shared_ptr<Image>> pending;
    for (int i = 0; i < 33; ++i) {
        auto job = std::make_shared<Image>(images);
        job->width = job->height = 1; job->channels = 4;
        job->set_data({"\xff\0\0\x80", 4});
        assert(images.submit(job) == (i < 32));
        pending.push_back(std::move(job));
    }
    assert(images.bytes.load() == 33 * 4);
    auto image = pending.back();
    pending.clear();
    assert(images.submit(image));
    assert(images.bytes.load() == 4);
    images.start(wake);
    const auto deadline = Clock::now() + std::chrono::seconds(10);
    while (!image->ready()) {
        assert(Clock::now() < deadline);
        pollfd fd{wake, POLLIN, 0};
        assert(poll(&fd, 1, 100) >= 0);
        std::uint64_t value;
        if (read(wake, &value, sizeof(value)) < 0) assert(errno == EAGAIN || errno == EINTR);
    }
    assert(image->error.empty() && image->encoded.empty());
    cairo_surface_flush(image->surface);
    assert(*reinterpret_cast<std::uint32_t*>(cairo_image_surface_get_data(image->surface)) == 0x80800000);
    image.reset();
    for (const int format : {-1, 0, 1, 2}) {
        const std::string source(9 * 7 * 4, '\xff');
        auto decoded = std::make_shared<Image>(images);
        decoded->max_width = 3; decoded->max_height = 3;
        if (format == -1) {
            decoded->width = 9; decoded->height = 7; decoded->channels = 3;
            decoded->set_data(std::string_view(source).substr(0, 9 * 7 * 3));
        } else if (format == 0) {
            png_image png{};
            png.version = PNG_IMAGE_VERSION; png.width = 9; png.height = 7; png.format = PNG_FORMAT_RGBA;
            png_alloc_size_t size = 0;
            assert(png_image_write_to_memory(&png, nullptr, &size, 0, source.data(), 0, nullptr));
            std::string encoded(size, '\0');
            assert(png_image_write_to_memory(&png, encoded.data(), &size, 0, source.data(), 0, nullptr));
            decoded->set_data(std::string_view(encoded).substr(0, size));
            png_image_free(&png);
        } else if (format == 1) {
            const auto jpeg = tj3Init(TJINIT_COMPRESS);
            assert(jpeg);
            assert(tj3Set(jpeg, TJPARAM_QUALITY, 90) == 0);
            assert(tj3Set(jpeg, TJPARAM_SUBSAMP, TJSAMP_420) == 0);
            unsigned char* data = nullptr;
            std::size_t size = 0;
            assert(tj3Compress8(jpeg, reinterpret_cast<const unsigned char*>(source.data()), 9, 0, 7, TJPF_RGBA, &data, &size) == 0);
            decoded->set_data({reinterpret_cast<const char*>(data), size});
            tj3Free(data); tj3Destroy(jpeg);
        } else {
            std::uint8_t* data = nullptr;
            const auto size = WebPEncodeLosslessRGBA(reinterpret_cast<const std::uint8_t*>(source.data()), 9, 7, 9 * 4, &data);
            assert(size);
            decoded->set_data({reinterpret_cast<const char*>(data), size});
            WebPFree(data);
        }
        const auto input = decoded->encoded;
        assert(images.submit(decoded));
        while (!decoded->ready()) {
            pollfd fd{wake, POLLIN, 0};
            assert(poll(&fd, 1, 3000) > 0);
            std::uint64_t value;
            assert(read(wake, &value, sizeof(value)) == sizeof(value));
        }
        assert(decoded->error.empty() && decoded->encoded.empty());
        assert(decoded->width <= 3 && decoded->height <= 3);
        assert(decoded->bytes == static_cast<std::size_t>(decoded->width * decoded->height * 4));
        const auto retained = decoded->bytes;
        auto truncated = std::make_shared<Image>(images);
        truncated->set_data(std::string_view(input).substr(0, 20));
        assert(images.submit(truncated));
        while (!truncated->ready()) {
            assert(Clock::now() < deadline);
            pollfd fd{wake, POLLIN, 0};
            assert(poll(&fd, 1, 100) >= 0);
            std::uint64_t value;
            if (read(wake, &value, sizeof(value)) < 0) assert(errno == EAGAIN || errno == EINTR);
        }
        assert(!truncated->error.empty() && !truncated->surface && truncated->bytes == 0);
        assert(images.bytes == retained);
    }
    for (int i = 0; i < 200; ++i) {
        auto job = std::make_shared<Image>(images);
        job->width = job->height = 1; job->channels = 4;
        job->set_data({"\xff\0\0\xff", 4});
        assert(images.submit(job));
    }
    images.stop();
    assert(images.bytes.load() == 0);
    std::uint64_t value;
    while (read(wake, &value, sizeof(value)) > 0) {}
    Images canceled;
    auto abandoned = std::make_shared<Image>(canceled);
    abandoned->set_data({"\0\0\0\0", 4});
    assert(canceled.submit(abandoned));
    abandoned.reset();
    canceled.start(wake);
    pollfd fd{wake, POLLIN, 0};
    assert(poll(&fd, 1, 3000) == 1);
    assert(canceled.bytes.load() == 0);
    canceled.stop();
    close(wake);
    std::cout << "Image worker: queue capacity, cancellation, publication and shutdown passed\n";
}

static void run_script(lua_State* lua, const char* source) {
    if (luaL_dostring(lua, source) != LUA_OK) {
        std::cerr << lua_tostring(lua, -1) << '\n' << source << '\n'; std::abort();
    }
}

static void image_load_lifetimes() {
    InvocationState state;
    state.lua = luaL_newstate();
    assert(state.lua);
    *static_cast<InvocationState**>(lua_getextraspace(state.lua)) = &state;
    luaL_openlibs(state.lua);
    state.wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    assert(state.wake_fd >= 0);
    state.gui = std::make_unique<Gui>(state);
    auto& gui = *state.gui;
    lua_newtable(state.lua); register_media(state.lua); lua_setglobal(state.lua, "hw");
    run_script(state.lua, R"(
        local options = {data = '<svg xmlns="http://www.w3.org/2000/svg" width="32" height="16"/>', max_width = 8, max_height = 8}
        local cancelled = assert(hw.load_image(options, function() error("cancelled image delivered") end))
        cancelled:close()
        delivered = 0
        local function loaded(handle, result)
            handle:close()
            assert(result.success, result.error)
            retained = result.source
            delivered = delivered + 1
            if delivered == 1 then assert(hw.load_image(options, loaded)) end
        end
        assert(hw.load_image(options, loaded))
    )");
    gui.images.start(state.wake_fd);
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (std::ranges::any_of(gui.image_loads, [](const auto& slot) { return bool(slot); })) {
        assert(Clock::now() < deadline);
        pollfd event{state.wake_fd, POLLIN, 0};
        assert(poll(&event, 1, 100) >= 0);
        std::uint64_t value;
        if (read(state.wake_fd, &value, sizeof(value)) < 0) assert(errno == EAGAIN || errno == EINTR);
        assert(dispatch_media(gui) == 0);
    }
    run_script(state.lua, "assert(delivered == 2); assert(retained:crop(0, 0, 1, 1)); retained = nil; collectgarbage('collect')");
    close_gui(gui);
    lua_close(state.lua); state.lua = nullptr;
    assert(gui.images.bytes == 0);
    state.gui.reset();
    close(state.wake_fd);
}

static void capture_lifetimes() {
    InvocationState state;
    state.lua = luaL_newstate();
    assert(state.lua);
    *static_cast<InvocationState**>(lua_getextraspace(state.lua)) = &state;
    luaL_openlibs(state.lua);
    state.gui = std::make_unique<Gui>(state);
    auto& gui = *state.gui;
    lua_newtable(state.lua); register_windows(state.lua); register_media(state.lua); lua_setglobal(state.lua, "hw");
    const auto script = [&](const char* source) { run_script(state.lua, source); };
    WindowCatalog catalog;
    int wayland[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wayland) == 0);
    gui.display = wl_display_connect_to_fd(wayland[0]);
    assert(gui.display);
    catalog.gui = &gui; catalog.phase = WindowCatalog::Phase::synchronizing;
    catalog.identity_prefix = "session:1:";
    catalog.invalidation = 1;
    catalog.subscribed = true;
    int notifications[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, notifications) == 0);
    catalog.events = notifications[0]; catalog.event_offset = 1;
    const std::string reply = R"([{"address":"0x123","stableId":"abc","class":"app","title":"title","mapped":true,"size":[640,480],"workspace":{"address":"2","id":2,"type":"normal","name":"two"},"monitor":0}])"
        "\n\n\n" R"({"address":"0x123"})";
    int sockets[2];
    const auto begin_query = [&] {
        assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sockets) == 0);
        catalog.fd = sockets[0]; catalog.query = WindowCatalog::Query::reading;
        catalog.queried_invalidation = catalog.invalidation;
        return WaitSet{{{sockets[0], POLLIN, POLLIN}, {notifications[0], POLLIN, POLLIN}}, {}};
    };
    auto wait = begin_query();
    const auto finish_query = [&] {
        read_windows(catalog, wait);
        assert(catalog.query == WindowCatalog::Query::complete && catalog.sync);
        wl_callback_destroy(std::exchange(catalog.sync, nullptr));
        read_windows(catalog, wait);
    };
    const auto split = reply.size() / 2;
    assert(write(sockets[1], reply.data(), split) == static_cast<ssize_t>(split));
    read_windows(catalog, wait);
    assert(!catalog.records);
    const std::string moved = "movewindowv2>>0x123,2,two\n";
    assert(write(notifications[1], moved.data(), moved.size()) == static_cast<ssize_t>(moved.size()));
    assert(write(sockets[1], reply.data() + split, reply.size() - split) == static_cast<ssize_t>(reply.size() - split));
    close(sockets[1]);
    finish_query();
    assert(!catalog.records && catalog.refresh_at && catalog.fd < 0);
    wait = begin_query();
    assert(write(sockets[1], reply.data(), reply.size()) == static_cast<ssize_t>(reply.size()));
    close(sockets[1]);
    read_windows(catalog, wait);
    assert(catalog.query == WindowCatalog::Query::complete && catalog.sync);
    wl_callback_destroy(std::exchange(catalog.sync, nullptr));
    assert(write(notifications[1], moved.data(), moved.size() - 1) == static_cast<ssize_t>(moved.size() - 1));
    read_windows(catalog, wait);
    assert(!catalog.records && catalog.query == WindowCatalog::Query::complete && !catalog.events_drained);
    assert(write(notifications[1], "\n", 1) == 1);
    read_windows(catalog, wait);
    assert(!catalog.records && catalog.query == WindowCatalog::Query::idle);
    wait = begin_query();
    assert(write(sockets[1], reply.data(), reply.size()) == static_cast<ssize_t>(reply.size()));
    close(sockets[1]);
    finish_query();
    assert(catalog.records && catalog.revision == 1 && catalog.records->size() == 1);
    const auto published = catalog.records;
    assert(published->front().id == "session:1:abc" && published->front().workspace->key.address == "2");
    const auto renamed = [&] {
        auto next = reply;
        next.replace(next.find("\"two\""), 5, "\"renamed\"");
        return next;
    }();
    wait = begin_query();
    assert(write(sockets[1], renamed.data(), renamed.size()) == static_cast<ssize_t>(renamed.size()));
    close(sockets[1]); finish_query();
    assert(catalog.records->front().workspace->name == "renamed" && published->front().workspace->name == "two");
    auto* registry = wl_display_get_registry(gui.display);
    bind_captures(gui, registry, 91, "ext_image_copy_capture_manager_v1");
    bind_captures(gui, registry, 92, "hyprland_workspace_image_capture_source_manager_v1");
    bind_captures(gui, registry, 93, "ext_workspace_manager_v1");
    const auto manager_id = wl_proxy_get_id(reinterpret_cast<wl_proxy*>(gui.capture_workspaces));
    const std::uint32_t target_events[] = {
        manager_id, 12u << 16, 0xff000000u,
        manager_id, (12u << 16) | 1u, 0xff000001u,
    };
    assert(write(wayland[1], target_events, sizeof(target_events)) == sizeof(target_events));
    assert(wl_display_dispatch(gui.display) >= 0);
    assert(gui.capture_groups.size() == 1 && gui.capture_targets.size() == 1);
    auto* group = gui.capture_groups.front().get();
    auto* target = gui.capture_targets.front().get();
    const auto& group_events = *reinterpret_cast<const ext_workspace_group_handle_v1_listener*>(
        wl_proxy_get_listener(reinterpret_cast<wl_proxy*>(group->native)));
    const auto& workspace_events = *reinterpret_cast<const ext_workspace_handle_v1_listener*>(
        wl_proxy_get_listener(reinterpret_cast<wl_proxy*>(target->native)));
    const auto& manager_events = *reinterpret_cast<const ext_workspace_manager_v1_listener*>(
        wl_proxy_get_listener(reinterpret_cast<wl_proxy*>(gui.capture_workspaces)));
    auto& output = gui.outputs.emplace_back(std::make_unique<Output>());
    output->id = 94; output->state.name = "screen";
    output->native = reinterpret_cast<wl_output*>(wl_proxy_create(reinterpret_cast<wl_proxy*>(gui.display), &wl_output_interface));
    gui.shm = reinterpret_cast<wl_shm*>(wl_proxy_create(reinterpret_cast<wl_proxy*>(gui.display), &wl_shm_interface));
    assert(output->native && gui.shm);
    group_events.output_enter(group, group->native, output->native);
    group_events.workspace_enter(group, group->native, target->native);
    workspace_events.name(target, target->native, "test");
    script(R"(
        capture_options = {name = "test", output = "screen", mode = "windows_only", max_width = 8, max_height = 8, max_fps = 1}
        capture_frames, capture_ended = 0, 0
        function captured(handle, event)
            if event.kind == "frame" then
                capture_frames = capture_frames + 1
                retained_source = retained_source or event.source
                latest_source = event.source
            else
                assert(event.kind == "unavailable")
                capture_ended = capture_ended + 1
                handle:close()
            end
        end
        assert(not hw.capture_workspace(capture_options, captured))
    )");
    manager_events.done(&gui, gui.capture_workspaces);
    script("capture = assert(hw.capture_workspace(capture_options, captured))");
    auto capture = gui.captures[0];
    wait = begin_query();
    assert(write(sockets[1], "invalid", 7) == 7);
    close(sockets[1]);
    finish_query();
    assert(catalog.phase == WindowCatalog::Phase::failed && !catalog.records);
    assert(published->front().id == "session:1:abc" && published->front().width == 640);
    close_windows(catalog);
    close(notifications[1]);
    assert(capture->session && !capture->closed);
    const auto& session_events = *reinterpret_cast<const ext_image_copy_capture_session_v1_listener*>(
        wl_proxy_get_listener(reinterpret_cast<wl_proxy*>(capture->session)));
    session_events.shm_format(capture, capture->session, WL_SHM_FORMAT_ARGB8888);
    session_events.buffer_size(capture, capture->session, 8, 4);
    session_events.shm_format(capture, capture->session, WL_SHM_FORMAT_XRGB8888);
    assert(!capture->constraints && capture->format == WL_SHM_FORMAT_ARGB8888);
    session_events.done(capture, capture->session);
    assert(dispatch_captures(gui) == 0 && capture->frame && gui.capture_bytes == 128);
    const auto& frame_events = *reinterpret_cast<const ext_image_copy_capture_frame_v1_listener*>(
        wl_proxy_get_listener(reinterpret_cast<wl_proxy*>(capture->frame)));
    std::fill_n(static_cast<std::uint32_t*>(capture->pixels), 32, 0x80402010u);
    frame_events.ready(capture, capture->frame);
    assert(dispatch_captures(gui) == 0 && !capture->deadline);
    const auto latest = [&] {
        lua_getglobal(state.lua, "latest_source");
        auto image = *static_cast<std::shared_ptr<Image>*>(luaL_checkudata(state.lua, -1, image_type));
        lua_pop(state.lua, 1);
        return image;
    };
    auto retained = latest();
    const auto* retained_pixels = reinterpret_cast<const std::uint32_t*>(cairo_image_surface_get_data(retained->surface));
    assert(retained_pixels[0] == 0x80402010u);
    capture->next_frame = Clock::now();
    assert(dispatch_captures(gui) == 0 && capture->frame);
    session_events.buffer_size(capture, capture->session, 4, 8);
    assert(!capture->constraints && capture->format == UINT32_MAX);
    frame_events.ready(capture, capture->frame);
    assert(dispatch_captures(gui) == 0 && !capture->frame && latest() == retained);
    script("assert(capture_frames == 1)");
    session_events.shm_format(capture, capture->session, WL_SHM_FORMAT_XRGB8888);
    session_events.done(capture, capture->session);
    assert(dispatch_captures(gui) == 0 && capture->frame && capture->buffer_width == 4 && capture->buffer_height == 8);
    for (unsigned failure = 1; failure <= 3; ++failure) {
        frame_events.failed(capture, capture->frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
        assert(!capture->error && capture->constraint_failures == failure && capture->next_frame);
        capture->next_frame = Clock::now();
        assert(dispatch_captures(gui) == 0 && capture->frame);
    }
    std::fill_n(static_cast<std::uint32_t*>(capture->pixels), 32, 0x00204060u);
    frame_events.ready(capture, capture->frame);
    assert(dispatch_captures(gui) == 0 && latest() != retained && capture->constraint_failures == 0);
    assert(*reinterpret_cast<const std::uint32_t*>(cairo_image_surface_get_data(latest()->surface)) == 0xff204060u);
    assert(retained_pixels[0] == 0x80402010u);
    script("assert(capture_frames == 2); latest_source = nil; collectgarbage('collect')");
    assert(gui.images.bytes.load() == retained->bytes);
    script(R"(
        retry_capture = assert(hw.capture_workspace(capture_options, function(_, event)
            assert(event.kind == "error" and not retry_failed)
            retry_failed = true
        end))
    )");
    auto retry = gui.captures[1];
    session_events.buffer_size(retry, retry->session, 8, 4);
    session_events.shm_format(retry, retry->session, WL_SHM_FORMAT_ARGB8888);
    session_events.done(retry, retry->session);
    for (unsigned failure = 1; failure <= 4; ++failure) {
        retry->next_frame = Clock::now();
        assert(dispatch_captures(gui) == 0 && retry->frame && gui.capture_bytes == 256);
        frame_events.failed(retry, retry->frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
    }
    assert(retry->error && !retry->session && gui.capture_bytes == 128);
    WaitSet capture_wait;
    prepare_captures(gui, capture_wait);
    assert(capture_wait.deadline == Clock::time_point::min());
    assert(dispatch_captures(gui) == 0);
    assert(dispatch_captures(gui) == 0);
    script("assert(retry_failed); retry_capture:close(); retry_capture = nil");
    assert(gui.captures[1] == nullptr);
    group_events.workspace_leave(group, group->native, target->native);
    group_events.removed(group, group->native);
    assert(!target->group && gui.capture_groups.empty());
    workspace_events.removed(target, target->native);
    assert(gui.capture_targets.empty() && capture->error && capture->unavailable && gui.capture_bytes == 0);
    assert(dispatch_captures(gui) == 0 && capture->closed);
    assert(gui.captures[0] == nullptr);
    script("assert(capture_ended == 1); capture = nil; retained_source = nil; collectgarbage('collect')");
    assert(retained_pixels[0] == 0x80402010u);
    retained.reset();
    assert(gui.images.bytes.load() == 0);
    close_captures(gui);
    wl_shm_destroy(std::exchange(gui.shm, nullptr));
    wl_output_destroy(output->native); gui.outputs.clear();
    wl_registry_destroy(registry);
    wl_display_disconnect(std::exchange(gui.display, nullptr));
    close(wayland[1]);
    close_gui(gui);
    lua_close(state.lua);
}

static void dialog_lifetimes() {
    InvocationState state;
    state.lua = luaL_newstate();
    assert(state.lua);
    *static_cast<InvocationState**>(lua_getextraspace(state.lua)) = &state;
    luaL_openlibs(state.lua);
    state.gui = std::make_unique<Gui>(state);
    auto& gui = *state.gui;
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
    gui.display = wl_display_connect_to_fd(sockets[0]);
    assert(gui.display);
    auto* registry = wl_display_get_registry(gui.display);
    gui.compositor = static_cast<wl_compositor*>(wl_registry_bind(registry, 1, &wl_compositor_interface, 4));
    gui.shell = static_cast<xdg_wm_base*>(wl_registry_bind(registry, 2, &xdg_wm_base_interface, 3));
    gui.importer = static_cast<zxdg_importer_v2*>(wl_registry_bind(registry, 3, &zxdg_importer_v2_interface, 1));
    gui.activation = static_cast<xdg_activation_v1*>(wl_registry_bind(registry, 4, &xdg_activation_v1_interface, 1));
    gui.dialogs = static_cast<xdg_wm_dialog_v1*>(wl_registry_bind(registry, 5, &xdg_wm_dialog_v1_interface, 1));
    lua_newtable(state.lua); register_surfaces(state.lua); lua_setglobal(state.lua, "hw");
    const auto script = [&](const char* source) { run_script(state.lua, source); };
    script(R"(
        surface = assert(hw.window {width = 100, height = 100, parent_window = "wayland:parent", modal = true})
        assert(surface:activation_token("org.test.Chosen", function(token, err)
            assert(token == "one-shot" and not err)
            delivered = true
            surface:close()
        end))
        assert(not surface:activation_token("", function() error("duplicate token callback") end))
    )");
    auto& surface = *gui.surfaces[0];
    assert(surface.imported_parent && surface.dialog && surface.activation);
    const auto imported = *reinterpret_cast<const zxdg_imported_v2_listener*>(
        wl_proxy_get_listener(reinterpret_cast<wl_proxy*>(surface.imported_parent)));
    imported.destroyed(&surface, surface.imported_parent);
    assert(!surface.imported_parent);
    auto* token = surface.activation.get();
    const auto listener = *reinterpret_cast<const xdg_activation_token_v1_listener*>(
        wl_proxy_get_listener(reinterpret_cast<wl_proxy*>(token->native)));
    listener.done(token, token->native, "one-shot");
    assert(!token->native);
    assert(dispatch_activation(surface) == 0 && surface.closed && !surface.activation);
    script("assert(delivered)");
    retire_surface(gui.surfaces[0]);

    script(R"(
        surface = assert(hw.window {width = 100, height = 100})
        assert(surface:activation_token("", function(token, err)
            assert(not token and err:find("timed out", 1, true))
            assert(surface:activation_token("", function() error("cancelled callback") end))
        end))
    )");
    auto& next = *gui.surfaces[0];
    next.activation->deadline = Clock::time_point::min();
    assert(dispatch_activation(next) == 0 && next.activation && next.activation->native);
    script("surface:close(); collectgarbage('collect')");
    assert(!next.activation);
    assert(dispatch_activation(next) == 0);
    retire_surface(gui.surfaces[0]);

    // Registry allocation can finalize and close the surface before token admission.
    script(R"(
        surface = assert(hw.window {width = 100, height = 100})
        local requested, entered = surface.activation_token, false
        collectgarbage("stop")
        do local pending = setmetatable({}, {__gc = function() surface:close() end}) end
        debug.sethook(function(event)
            if event == "call" and debug.getinfo(2, "f").func == requested then entered = true
            elseif entered and event == "return" and debug.getinfo(3, "f").func == requested then
                debug.sethook()
                collectgarbage("collect")
            end
        end, "cr")
        assert(not surface:activation_token("", function() error("closed surface callback") end))
        collectgarbage("restart")
    )");
    assert(!gui.surfaces[0]->activation && gui.surfaces[0]->closed);
    wl_registry_destroy(registry);
    close_gui(gui); close(sockets[1]); lua_close(state.lua);
}

static void clipboard_transport() {
    InvocationState state;
    state.lua = luaL_newstate();
    assert(state.lua);
    *static_cast<InvocationState**>(lua_getextraspace(state.lua)) = &state;
    luaL_openlibs(state.lua);
    state.gui = std::make_unique<Gui>(state);
    auto& gui = *state.gui;
    lua_newtable(state.lua); register_input(state.lua); register_media(state.lua); register_host(state.lua);
    register_surfaces(state.lua); lua_setglobal(state.lua, "hw");
    const auto script = [&](const char* text) { run_script(state.lua, text); };
    int descriptors[2];
    assert(pipe2(descriptors, O_NONBLOCK | O_CLOEXEC) == 0);
    close(descriptors[0]);
    assert(hyprworks::host::write_pipe(descriptors[1], "x", 1) == -1 && errno == EPIPE);
    close(descriptors[1]);

    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, descriptors) == 0);
    auto* display = gui.display = wl_display_connect_to_fd(descriptors[0]);
    assert(display);
    auto* offer_proxy = wl_proxy_create(reinterpret_cast<wl_proxy*>(display), &wl_data_offer_interface);
    assert(offer_proxy);
    Offer offer;
    offer.native = reinterpret_cast<wl_data_offer*>(offer_proxy);
    offer.types = {"image/png", "text/plain"}; offer.gui = &gui;
    auto& seat = *gui.seats.emplace_back(std::make_unique<Seat>());
    seat.gui = &gui; seat.id = 7; seat.selection = &offer;
    script(R"(
        dir = assert(hw.temp_dir(os.getenv("TMPDIR") or "/tmp"))
        path = dir .. "/img"
        assert(hw.clipboard_read(7, "image/png", {file = path, limit = 2 * 1024 * 1024}, function(n, err)
            assert(n == 1024 * 1024 + 2, err)
            received = true
        end))
    )");
    assert(wl_display_flush(display) >= 0);
    char request[256];
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
    iovec vector{request, sizeof(request)};
    msghdr message{};
    message.msg_iov = &vector; message.msg_iovlen = 1;
    message.msg_control = control; message.msg_controllen = sizeof(control);
    assert(recvmsg(descriptors[1], &message, MSG_CMSG_CLOEXEC) > 0);
    const auto* rights = CMSG_FIRSTHDR(&message);
    assert(rights && rights->cmsg_level == SOL_SOCKET && rights->cmsg_type == SCM_RIGHTS);
    int writer;
    std::memcpy(&writer, CMSG_DATA(rights), sizeof(writer));
    assert(!(fcntl(writer, F_GETFL) & O_NONBLOCK));
    auto& transfer = gui.transfers.back();
    assert(fcntl(transfer.fd, F_GETFL) & O_NONBLOCK);
    assert(fcntl(transfer.fd, F_SETPIPE_SZ, 4096) >= 0);
    const auto clipboard = std::string("\0\xff", 2) + std::string(1024 * 1024, 'x');
    std::thread source([&] {
        assert(hyprworks::host::write_pipe(writer, clipboard.data(), clipboard.size()) == static_cast<ssize_t>(clipboard.size()));
        close(writer);
    });
    while (transfer.fd >= 0) {
        pollfd ready{transfer.fd, POLLIN, 0};
        assert(poll(&ready, 1, 100) >= 0);
        transfer_io(transfer, ready.revents);
    }
    source.join();
    assert(transfer.error.empty() && dispatch_input(gui) == 0);
    auto* registry = wl_display_get_registry(display);
    gui.data = static_cast<wl_data_device_manager*>(wl_registry_bind(registry, 11, &wl_data_device_manager_interface, 3));
    seat.native = static_cast<wl_seat*>(wl_registry_bind(registry, 12, &wl_seat_interface, 7));
    seat.serial = 73; attach_seat_services(seat);
    {
        auto frame = std::make_shared<Image>(gui.images);
        frame->width = frame->height = 4; frame->allocate(); frame->publish();
        push_image(state.lua, frame); lua_setglobal(state.lua, "frame");
    }
    script(R"(
        assert(hw.clipboard_write(7, {{mime = "image/png", image = frame}}))
        frame = nil; collectgarbage("collect")
    )");
    assert(seat.clipboard.front().payload->data.starts_with("\x89PNG\r\n\x1a\n"));
    script(R"(
        assert(received)
        assert(hw.clipboard_write(7, {{mime = "image/png", file = path}}))
        assert(os.remove(path)); assert(os.remove(dir))
    )");
    const auto& listener = *reinterpret_cast<const wl_data_source_listener*>(wl_proxy_get_listener(reinterpret_cast<wl_proxy*>(seat.source)));
    int copy[2];
    assert(pipe2(copy, O_CLOEXEC) == 0);
    listener.send(&seat, seat.source, "image/png", copy[1]);
    script(R"(assert(hw.clipboard_write(7, {{mime = "text/plain", data = "new selection"}})))");
    std::string pasted;
    std::thread recipient([&] {
        char bytes[8192]; ssize_t n;
        while ((n = read(copy[0], bytes, sizeof(bytes))) > 0) pasted.append(bytes, static_cast<std::size_t>(n));
        assert(n == 0); close(copy[0]);
    });
    auto& send = gui.transfers.front();
    while (send.fd >= 0) {
        pollfd ready{send.fd, POLLOUT, 0};
        assert(poll(&ready, 1, 100) >= 0); transfer_io(send, ready.revents);
    }
    recipient.join();
    assert(send.error.empty() && pasted == clipboard);
    assert(dispatch_input(gui) == 0);
    gui.data_control = static_cast<ext_data_control_manager_v1*>(
        wl_registry_bind(registry, 13, &ext_data_control_manager_v1_interface, 1));
    script(R"(
        hw.on_clipboard(function(snapshot) observed = snapshot end, {history = true, persist = true})
    )");
    const auto& control_listener = *reinterpret_cast<const ext_data_control_device_v1_listener*>(
        wl_proxy_get_listener(reinterpret_cast<wl_proxy*>(seat.control)));
    const auto offer_control = [&](bool primary) {
        auto* native = reinterpret_cast<ext_data_control_offer_v1*>(
            wl_proxy_create(reinterpret_cast<wl_proxy*>(display), &ext_data_control_offer_v1_interface));
        assert(native);
        control_listener.data_offer(&seat, seat.control, native);
        auto* retained = seat.control_offers.back().get();
        const auto& listener = *reinterpret_cast<const ext_data_control_offer_v1_listener*>(
            wl_proxy_get_listener(reinterpret_cast<wl_proxy*>(native)));
        listener.offer(retained, native, "text/plain");
        if (!primary) listener.offer(retained, native, "text/html");
        if (primary) control_listener.primary_selection(&seat, seat.control, native);
        else control_listener.selection(&seat, seat.control, native);
    };
    offer_control(false);
    assert(gui.transfers.size() == 1);
    const auto stale_revision = gui.transfers.front().history_revision;
    offer_control(false);
    assert(gui.transfers.size() == 2 && gui.transfers.front().fd == -1);
    assert(seat.selections[0].revision != stale_revision);
    assert(dispatch_input(gui) == 0);
    assert(gui.clipboard_entries.empty() && gui.transfers.size() == 1);
    const auto complete = [&](std::string data) {
        auto& transfer = gui.transfers.back();
        close(std::exchange(transfer.fd, -1));
        transfer.data = std::move(data);
        assert(dispatch_input(gui) == 0);
    };
    complete("retained");
    assert(gui.clipboard_entries.empty() && !seat.selections[0].source && gui.transfers.size() == 1);
    complete("<p>retained</p>");
    assert(gui.clipboard_entries.size() == 1 && seat.selections[0].source);
    offer_control(true);
    complete("primary");
    assert(gui.clipboard_entries.size() == 2 && seat.selections[1].source);
    script(R"(
        assert(#observed.history == 2 and observed.seats[1].primary_available)
        local first = observed.history[1].id
        assert(hw.clipboard_history_read(first, "text/plain") == "retained")
        hw.clipboard_restore(first)
        hw.clipboard_forget(first)
        assert(hw.clipboard_history_read(first, "text/plain") == nil)
    )");
    auto* owned = seat.selections[0].source;
    const auto& owned_listener = *reinterpret_cast<const ext_data_control_source_v1_listener*>(
        wl_proxy_get_listener(reinterpret_cast<wl_proxy*>(owned)));
    assert(pipe2(copy, O_CLOEXEC) == 0);
    owned_listener.send(&seat, owned, "text/plain", copy[1]);
    owned_listener.cancelled(&seat, owned);
    script("hw.clipboard_forget()");
    transfer_io(gui.transfers.back(), POLLOUT);
    char retained[8]{};
    assert(read(copy[0], retained, sizeof(retained)) == 8 && std::string_view(retained, 8) == "retained");
    close(copy[0]);
    assert(dispatch_input(gui) == 0);
    assert(gui.clipboard_entries.empty() && gui.clipboard_bytes == 0);
    control_listener.finished(&seat, seat.control);
    assert(!seat.control && seat.control_offers.empty() && !seat.selections[1].source);
    gui.surfaces[0] = std::make_unique<Surface>(gui);
    auto& target = *gui.surfaces[0];
    target.native = reinterpret_cast<wl_surface*>(wl_proxy_create(reinterpret_cast<wl_proxy*>(display), &wl_surface_interface));
    wl_surface_set_user_data(target.native, &target);
    script(R"(
        function drop_handler(_, event)
            if event.kind == "drag_enter" then
                assert(event.types[1] == "text/plain")
                hw.drag_accept(event.seat, "text/plain")
            elseif event.kind == "drop" then
                hw.drag_read(event.seat, "text/plain", {limit = 1024}, function(data, err)
                    assert(data == "drop survives surface closure", err)
                    dropped = true
                end)
            end
            return true
        end
    )");
    lua_getglobal(state.lua, "drop_handler"); target.on_input = luaL_ref(state.lua, LUA_REGISTRYINDEX);
    const auto& device_listener = *reinterpret_cast<const wl_data_device_listener*>(
        wl_proxy_get_listener(reinterpret_cast<wl_proxy*>(seat.data_device)));
    auto* dropped_offer = reinterpret_cast<wl_data_offer*>(
        wl_proxy_create(reinterpret_cast<wl_proxy*>(display), &wl_data_offer_interface));
    device_listener.data_offer(&seat, seat.data_device, dropped_offer);
    auto* retained_offer = seat.offers.back().get();
    const auto& drop_listener = *reinterpret_cast<const wl_data_offer_listener*>(
        wl_proxy_get_listener(reinterpret_cast<wl_proxy*>(dropped_offer)));
    drop_listener.offer(retained_offer, dropped_offer, "text/plain");
    drop_listener.source_actions(retained_offer, dropped_offer, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    device_listener.enter(&seat, seat.data_device, 74, target.native, 0, 0, dropped_offer);
    assert(dispatch_input(gui) == 0 && seat.drag_accepted);
    drop_listener.action(retained_offer, dropped_offer, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    device_listener.drop(&seat, seat.data_device);
    device_listener.leave(&seat, seat.data_device);
    assert(dispatch_input(gui) == 0 && gui.transfers.size() == 1 && gui.transfers[0].drop);
    close_surface(target);
    complete("drop survives surface closure");
    script("assert(dropped)");
    assert(seat.offers.empty() && !seat.drag_offer);
    wl_data_offer_destroy(std::exchange(offer.native, nullptr)); wl_registry_destroy(registry);
    close_gui(gui); close(descriptors[1]); lua_close(state.lua);

}

static void surface_safety() {
    InvocationState state;
    state.wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    assert(state.wake_fd >= 0);
    state.lua = luaL_newstate();
    assert(state.lua);
    *static_cast<InvocationState**>(lua_getextraspace(state.lua)) = &state;
    luaL_openlibs(state.lua);
    state.gui = std::make_unique<Gui>(state);
    auto& gui = *state.gui;
    gui.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    assert(gui.xkb);
    constexpr char compose[] = "<Multi_key> <a> <e> : \"æ\" ae\n";
    gui.compose = xkb_compose_table_new_from_buffer(gui.xkb, compose, sizeof(compose) - 1, "C.UTF-8",
        XKB_COMPOSE_FORMAT_TEXT_V1, XKB_COMPOSE_COMPILE_NO_FLAGS);
    assert(gui.compose);
    auto& keyboard = gui.seats.emplace_back(std::make_unique<Seat>());
    keyboard->gui = &gui; keyboard->id = 7; keyboard->keyboard_surface = 1;
    keyboard->compose = xkb_compose_state_new(gui.compose, XKB_COMPOSE_STATE_NO_FLAGS);
    assert(keyboard->compose);
    gui.fonts = pango_cairo_font_map_new();
    gui.text_context = pango_font_map_create_context(gui.fonts);
    gui.images.start(state.wake_fd);
    gui.surfaces[0] = std::make_unique<Surface>(gui);
    auto& surface = *gui.surfaces[0];
    surface.width = 320; surface.height = 160; surface.configured = true;
    lua_newtable(state.lua); open_gui(state.lua);
    register_windows(state.lua); lua_setglobal(state.lua, "hw");
    push_handle(state.lua, {1, 0, -1}, surface_type); lua_setglobal(state.lua, "surface");
    const auto script = [&](const char* source) { run_script(state.lua, source); };

    script(R"(
        notifications = 0
        assert(surface:set_content {
            kind = "column", background = "#ff0000",
            children = {
                {kind = "input", id = "input", font = "Sans 12", text = "éz", on_change = function()
                    notifications = notifications + 1
                end},
                {kind = "button", id = "replace", font = "Sans 12", text = "replace", on_activate = function()
                    assert(surface:set_content {kind = "text", id = "new", font = "Sans 12", text = "new tree"})
                end},
            },
        })
        input = assert(surface:find("input"))
        assert(input:focus())
        local setter, entered, finalized = input.set, false, false
        collectgarbage("stop")
        do
            local pending = setmetatable({}, {__gc = function()
                assert(input:set {text = "finalizer edit"})
                finalized = true
            end})
        end
        debug.sethook(function(event)
            if event == "call" and debug.getinfo(2, "f").func == setter then entered = true
            elseif entered and event == "return" and debug.getinfo(3, "f").func == setter then
                debug.sethook()
                collectgarbage("collect")
            end
        end, "cr")
        assert(input:set {color = "#ffffff"})
        assert(finalized and input:state().text == "finalizer edit")
        collectgarbage("restart")
        assert(input:set {text = "éz"})
    )");
    layout(surface);
    auto& input = surface.elements[1];
    xkb_compose_state_feed(keyboard->compose, XKB_KEY_Multi_key);
    assert(xkb_compose_state_get_status(keyboard->compose) == XKB_COMPOSE_COMPOSING);
    focus(surface, -1);
    assert(xkb_compose_state_get_status(keyboard->compose) == XKB_COMPOSE_NOTHING);
    focus(surface, 1);
    keyboard->keymap = xkb_keymap_new_from_names(gui.xkb, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
    assert(keyboard->keymap);
    keyboard->keys = xkb_state_new(keyboard->keymap);
    assert(keyboard->keys);
    keyboard->repeat_at = Clock::now();
    const int keymap_fd = eventfd(0, EFD_CLOEXEC);
    assert(keymap_fd >= 0);
    keyboard_listener.keymap(keyboard.get(), nullptr, WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP, keymap_fd, 0);
    assert(!keyboard->keymap && !keyboard->keys && !keyboard->repeat_at);
    assert(fcntl(keymap_fd, F_GETFD) == -1 && errno == EBADF);
    input.cursor = input.anchor = 3;
    Input backspace{.type = Input::Type::key, .surface = 1, .key = XKB_KEY_BackSpace, .pressed = true};
    assert(process_input(surface, backspace) == 1);
    assert(input.text == "z");
    assert(surface.content_bytes <= max_content);

    Input stale{.type = Input::Type::ime, .surface = 1, .revision = surface.revision - 1};
    stale.element = 1; stale.commit_set = true; stale.text = "obsolete";
    assert(process_input(surface, stale) == -1 && input.text == "z");

    Input ime{.type = Input::Type::ime, .surface = 1, .revision = surface.revision};
    ime.element = 1; ime.commit_set = true; ime.text = "日本";
    assert(process_input(surface, ime) == 1 && input.text == "日本z");
    assert(not replace_text(surface, input, 1, 2, ""));
    assert(!replace_text(surface, input, 0, 0, std::string(16385, 'x')));
    script("assert(input:set {text = 'A'})");
    ime.before = 1; ime.after = 0; ime.text.assign(16385, 'x');
    assert(process_input(surface, ime) == -1 && input.text == "A");
    input.cursor = 0; input.anchor = 1;
    ime.before = 0; ime.after = 0; ime.commit_set = false;
    ime.preedit_set = true; ime.preedit = "日本";
    ime.preedit_cursor = ime.preedit_end = 1;
    assert(process_input(surface, ime) == -1 && input.text == "A");
    ime.preedit_cursor = ime.preedit_end = 6;
    assert(process_input(surface, ime) == 1 && input.text.empty());
    assert(input.cursor == 0 && input.anchor == 0 && input.preedit == "日本");
    assert(process_input(surface, ime) == -1 && input.text.empty());
    Input ime_leave{.type = Input::Type::ime_leave, .surface = 1, .revision = surface.revision, .seat = 12, .element = 1};
    assert(process_input(surface, ime_leave) == -1 && input.preedit == "日本");
    ime_leave.seat = ime.seat;
    assert(process_input(surface, ime_leave) == -1 && input.preedit.empty());
    ime.preedit.clear(); ime.preedit_cursor = ime.preedit_end = 0;
    assert(process_input(surface, ime) == -1 && input.text.empty() && input.preedit.empty());
    script("assert(input:set {text = 'é日本', password = true, mask = '•', width = 200})");
    ime.commit_set = true; ime.text = "secret";
    assert(process_input(surface, ime) == -1 && input.text == "é日本");

    layout(surface);
    const auto button = surface.elements[2].box;
    Input press{.type = Input::Type::button, .surface = 1, .seat = 11, .serial = 42,
        .key = BTN_LEFT, .x = button.x + button.w / 2, .y = button.y + button.h / 2, .pressed = true};
    assert(process_input(surface, press) == -1 && surface.pressed == 2);
    Input release = press; release.pressed = false; release.seat = 12;
    assert(process_input(surface, release) == -1 && surface.pressed == 2);
    release.seat = 11; release.touch = true;
    assert(process_input(surface, release) == -1 && surface.pressed == 2);
    Input leave{.type = Input::Type::leave, .surface = 1, .seat = 12};
    assert(process_input(surface, leave) == -1 && surface.pressed == 2);
    release.touch = false;
    assert(process_input(surface, release) == 2 && surface.pressed == -1 && gui.event_serial == 42);

    const auto old_revision = surface.revision;
    focus(surface, 1);
    xkb_compose_state_feed(keyboard->compose, XKB_KEY_Multi_key);
    assert(notify_element(surface, 2, "activate") == 0);
    assert(surface.revision != old_revision && surface.elements.size() == 1);
    assert(xkb_compose_state_get_status(keyboard->compose) == XKB_COMPOSE_NOTHING);
    script("assert(not input:set {text = 'stale'}); assert(notifications == 0)");

    script(R"(
        assert(surface:set_content {kind = "column", children = {
            {kind = "box", id = "branch", children = {{kind = "text", id = "removed", font = "Sans 12", text = "old"}}},
            {kind = "input", id = "retained", font = "Sans 12", text = "selection"},
        }})
        branch = assert(surface:find("branch"))
        retained = assert(surface:find("retained"))
        assert(retained:focus())
        assert(not branch:replace_children {{kind = "text", id = "retained"}})
        assert(surface:find("removed"))
        assert(retained:state().text == "selection")
        assert(branch:replace_children {
            {kind = "button", id = "new", children = {{kind = "text", font = "Sans 12", text = "new"}}},
            {kind = "text", id = "tail", font = "Sans 12", text = "tail"},
        })
        assert(not retained:set {text = "stale"})
        assert(not surface:find("removed"))
        assert(surface:find("retained"):state().text == "selection")
    )");
    assert(surface.elements[static_cast<std::size_t>(surface.focused)].id == "retained");
    const auto index_of = [&](std::string_view id) {
        for (std::size_t i = 0; i < surface.elements.size(); ++i)
            if (surface.elements[i].id == id) return static_cast<int>(i);
        std::abort();
    };
    script(R"(
        function editor_tree(reordered)
            local editor = {kind = "input", id = "editor", font = "Sans 12", text = "aé日z"}
            local button = {kind = "button", id = "action", font = "Sans 12", text = "Action"}
            return {kind = "column", id = "root", children = reordered and {
                {kind = "text", font = "Sans 12", text = "inserted"}, button, editor,
            } or {editor, button}}
        end
        assert(surface:set_content(editor_tree(false)))
        assert(surface:find("editor"):focus())
        old_editor = surface:find("editor")
    )");
    layout(surface);
    auto& editor = surface.elements[static_cast<std::size_t>(index_of("editor"))];
    editor.anchor = 1; editor.cursor = 6;
    const auto editor_revision = editor.edit_revision;
    script(R"(
        local tree = editor_tree(true)
        tree.background = "#123456"
        assert(surface:set_content(tree, {preserve_state = true}))
        assert(not old_editor:state())
    )");
    layout(surface);
    auto& moved_editor = surface.elements[static_cast<std::size_t>(index_of("editor"))];
    assert(surface.focused == index_of("editor"));
    assert(moved_editor.anchor == 1 && moved_editor.cursor == 6 && moved_editor.edit_revision == editor_revision);
    surface.width = 480; dirty(surface); layout(surface);
    Input typing{.type = Input::Type::key, .surface = 1, .key = XKB_KEY_x, .pressed = true, .text = "x"};
    assert(process_input(surface, typing) == index_of("editor") && moved_editor.text == "axz");
    script(R"(
        local tree = editor_tree(false)
        tree.children[1].text = nil
        assert(surface:find("root"):replace_children(tree.children, {preserve_state = true}))
        assert(surface:find("editor"):state().text == "axz")
    )");
    auto& retained_editor = surface.elements[static_cast<std::size_t>(index_of("editor"))];
    retained_editor.cursor = 2; retained_editor.anchor = 1;
    const auto transaction_revision = surface.revision;
    script(R"(
        assert(not surface:set_content({kind = "column", children = {
            {kind = "input", id = "editor", font = "Sans 12", text = "changed"}, {kind = "button", id = "editor"},
        }}, {preserve_state = true}))
        assert(not pcall(function()
            surface:find("root"):replace_children({{kind = "input", text = "\255"}}, {preserve_state = true})
        end))
    )");
    assert(surface.revision == transaction_revision && surface.focused == index_of("editor"));
    assert(retained_editor.cursor == 2 && retained_editor.anchor == 1);
    script(R"(
        assert(surface:set_content({kind = "button", id = "editor"}, {preserve_state = true}))
    )");
    assert(surface.focused == -1);
    script(R"(
        activations = 0
        assert(surface:set_content {kind = "button", id = "pressed",
            on_activate = function() activations = activations + 1 end})
    )");
    press.x = 20; press.y = 20;
    process_input(surface, press);
    assert(surface.pressed == 0);
    enqueue(*keyboard, press); enqueue(*keyboard, release);
    enqueue(*keyboard, {.type = Input::Type::key, .surface = 1, .key = XKB_KEY_Return, .pressed = true});
    script(R"(
        assert(surface:set_content({kind = "button", id = "replacement",
            on_activate = function() activations = activations + 1 end}, {preserve_state = true}))
    )");
    assert(surface.pressed == -1 && surface.focused == -1);
    assert(dispatch_input(gui) == 0 && gui.event_count == 0);
    assert(process_input(surface, release) == -1);
    script("assert(activations == 0)");

    script(R"(
        assert(surface:set_content {kind = "row", children = {
            {kind = "button", id = "key", font = "Sans 12", text = "Activate", on_activate = function() activations = activations + 1 end},
            {kind = "toggle", id = "toggle"},
        }})
        assert(surface:find("key"):focus())
    )");
    Input key_press{.type = Input::Type::key, .surface = 1, .seat = 7, .serial = 50,
        .key = XKB_KEY_Return, .code = KEY_ENTER, .pressed = true};
    Input key_repeat = key_press; key_repeat.serial = 0; key_repeat.repeated = true;
    Input key_release = key_press; key_release.pressed = false;
    assert(process_input(surface, key_press) == -1 && surface.key_pressed == index_of("key"));
    assert(process_input(surface, key_repeat) == -1);
    key_release.seat = 12;
    assert(process_input(surface, key_release) == -1 && surface.key_pressed == index_of("key"));
    key_release.seat = 7;
    assert(process_input(surface, key_release) == index_of("key") && surface.key_pressed == -1);
    assert(process_input(surface, key_release) == -1);
    process_input(surface, key_press);
    script(R"(
        assert(surface:set_content({kind = "button", id = "key", font = "Sans 12",
            on_activate = function() activations = activations + 1 end}, {preserve_state = true}))
    )");
    assert(surface.focused == 0 && process_input(surface, key_release) == -1);
    script(R"(
        function consume_release(_, event) return event.kind == "key" and not event.pressed end
    )");
    lua_getglobal(state.lua, "consume_release"); surface.on_input = luaL_ref(state.lua, LUA_REGISTRYINDEX);
    enqueue(*keyboard, key_press); enqueue(*keyboard, key_repeat); enqueue(*keyboard, key_release);
    assert(dispatch_input(gui) == 0 && surface.key_pressed == -1);
    script("assert(activations == 0)");
    unref(state.lua, surface.on_input);
    enqueue(*keyboard, key_press); enqueue(*keyboard, key_repeat); enqueue(*keyboard, key_release);
    assert(dispatch_input(gui) == 0);
    script(R"(
        assert(activations == 1)
        assert(surface:set_content {kind = "row", children = {
            {kind = "button", id = "key", on_activate = function() activations = activations + 1 end},
            {kind = "button", id = "other"},
        }})
        assert(surface:find("key"):focus())
        function redirect_key(_, event)
            if event.pressed then
                assert(surface:find("other"):focus())
                assert(surface:find("key"):focus())
            end
        end
    )");
    key_press.key = key_repeat.key = key_release.key = XKB_KEY_space;
    key_press.code = key_repeat.code = key_release.code = KEY_SPACE;
    lua_getglobal(state.lua, "redirect_key"); surface.on_input = luaL_ref(state.lua, LUA_REGISTRYINDEX);
    enqueue(*keyboard, key_press); enqueue(*keyboard, key_release);
    assert(dispatch_input(gui) == 0);
    script("assert(activations == 1)");
    unref(state.lua, surface.on_input);

    script(R"(
        local function scroller(callback)
            return {kind = "scroll", horizontal = false, width = 100, height = 100,
                on_change = callback, children = {{kind = "box", height = 400}}}
        end
        assert(surface:set_content {kind = "row", children = {
            scroller(function() assert(surface:set_content {kind = "box"}) end),
            scroller(function() error("retired scroll target delivered") end),
        }})
    )");
    Input wheel{.type = Input::Type::axis, .surface = 1, .seat = 7, .x = 10, .y = 10, .delta = 20};
    process_input(surface, wheel);
    wheel.x = 110; process_input(surface, wheel);
    assert(dispatch_scroll(surface) == 0);
    {
        script(R"(
            drag_events = 0
            function drag_tree(horizontal)
                return {kind = "box", children = {
                    {kind = "slider", id = "drag", scroll_target = "viewport", horizontal = horizontal,
                        x = 130, y = 20, width = horizontal and 100 or 20, height = horizontal and 20 or 100,
                        jump = true, children = {{kind = "box", id = "thumb", thumb = true}}},
                    {kind = "scroll", id = "viewport", x = 30, y = 20,
                        width = 100, height = 100, horizontal = horizontal,
                        children = {{kind = "box", width = 400, height = 400}},
                        on_change = function(element)
                            drag_events = drag_events + 1
                            assert(element:replace_children({{kind = "box", width = 400, height = 400}}))
                        end},
                }}
            end
            assert(surface:set_content {kind = "box", id = "root", children = {drag_tree(false)}})
        )");
        layout(surface);
        const auto thumb = surface.elements[static_cast<std::size_t>(index_of("thumb"))].box;
        Input hover{.type = Input::Type::motion, .surface = 1, .seat = 7,
            .x = thumb.x + 1, .y = thumb.y + thumb.h / 2};
        Input grab = hover;
        grab.type = Input::Type::button; grab.key = BTN_LEFT; grab.pressed = true;
        process_input(surface, grab);
        assert(surface.pressed == index_of("drag"));
        const auto drag_revision = surface.revision;
        script(R"(
            local tree = drag_tree(false)
            tree.children[1].scroll_target = "missing"
            assert(not surface:set_content(tree, {preserve_state = true}))
            assert(not surface:find("drag"):replace_children {
                {kind = "box", thumb = true}, {kind = "box", thumb = true},
            })
            assert(not surface:find("drag"):replace_children {
                {kind = "box", thumb = true, children = {
                    {kind = "scroll", horizontal = false},
                }},
            })
        )");
        assert(surface.revision == drag_revision && surface.pressed == index_of("drag"));
        auto drag = hover;
        drag.x += 100; drag.y += 35;
        drag.seat = 8;
        process_input(surface, drag);
        assert(surface.elements[static_cast<std::size_t>(index_of("viewport"))].scroll == 0);
        drag.seat = 7; drag.touch = true;
        process_input(surface, drag);
        assert(surface.elements[static_cast<std::size_t>(index_of("viewport"))].scroll == 0);
        drag.touch = false;
        process_input(surface, drag);
        assert(surface.elements[static_cast<std::size_t>(index_of("viewport"))].scroll > 0);
        assert(dispatch_scroll(surface) == 0);
        assert(surface.pressed == index_of("drag"));
        script("assert(drag_events == 1)");
        Input drop = drag;
        drop.type = Input::Type::button; drop.key = BTN_LEFT; drop.pressed = false;
        enqueue(*keyboard, drop);
        script(R"(
            assert(surface:find("root"):replace_children({
                {kind = "box", width = 1, height = 1}, drag_tree(false),
            }, {preserve_state = true}))
        )");
        assert(surface.pressed == index_of("drag") && gui.events[0].surface == 1);
        assert(dispatch_input(gui) == 0 && surface.pressed == -1);
        const auto stopped = surface.elements[static_cast<std::size_t>(index_of("viewport"))].scroll;
        drag.y = 0;
        process_input(surface, drag);
        assert(surface.elements[static_cast<std::size_t>(index_of("viewport"))].scroll == stopped);

        layout(surface);
        const auto& current_thumb = surface.elements[static_cast<std::size_t>(index_of("thumb"))].box;
        grab.y = current_thumb.y + current_thumb.h / 2;
        process_input(surface, grab);
        assert(surface.pressed == index_of("drag"));
        script("assert(surface:find('viewport'):set {enabled = false})");
        assert(surface.pressed == -1);

    }
    {
        surface.width = 480; surface.height = 160; surface.scale = 1.25;
        script(R"(
            assert(surface:set_content {kind = "box", background = "#203040", children = {
                {kind = "column", width = 120, children = {
                    {kind = "text", id = "paint", font = "Sans 12", color = "#ffffff", text = "Paint", width = 100, wrap = true},
                    {kind = "button", id = "below", font = "Sans 12", color = "#ffffff", text = "Below"},
                }},
                {kind = "text", id = "stable", font = "Sans 12", color = "#ffffff", text = "Unchanged shaping", x = 200, width = 220},
                {kind = "box", x = 30, y = 10, width = 40, height = 40, background = "#ff000060"},
            }})
        )");
        const auto buffer = [&] {
            auto value = std::make_unique<Buffer>();
            value->gui = &gui; value->surface = surface.id;
            value->width = static_cast<int>(std::ceil(surface.width * surface.scale));
            value->height = static_cast<int>(std::ceil(surface.height * surface.scale));
            value->cairo = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, value->width, value->height);
            assert(cairo_surface_status(value->cairo) == CAIRO_STATUS_SUCCESS);
            value->damage = {0, 0, double(surface.width), double(surface.height)};
            return value;
        };
        gui.buffers.push_back(buffer()); gui.buffers.push_back(buffer());
        auto& first = *gui.buffers[0]; auto& delayed = *gui.buffers[1];
        paint_buffer(surface, first); paint_buffer(surface, delayed);
        delayed.busy = true;
        const auto size = static_cast<std::size_t>(cairo_image_surface_get_stride(delayed.cairo) * delayed.height);
        const auto* pixels = cairo_image_surface_get_data(delayed.cairo);
        const std::vector<unsigned char> submitted(pixels, pixels + size);
        script(R"(
            assert(surface:find("paint"):set {text = "Text that wraps across several lines"})
            assert(surface:find("below"):set {background = "#0055ff80"})
        )");
        paint_buffer(surface, first);
        assert(std::memcmp(cairo_image_surface_get_data(delayed.cairo), submitted.data(), size) == 0);
        delayed.busy = false;
        paint_buffer(surface, delayed);
        assert(std::memcmp(cairo_image_surface_get_data(delayed.cairo), cairo_image_surface_get_data(first.cairo), size) == 0);
        gui.buffers.clear();
        surface.scale = 1;
    }
    script("assert(surface:set_content {kind = 'box'})");
    gui.images.stop();
    assert(gui.images.bytes.load() == 0);

    script(R"(
        assert(surface:set_content {
            kind = "button", text = "close", font = "Sans 12",
            on_activate = function() surface:close() end,
        })
    )");
    assert(notify_element(surface, 0, "activate") == 0);
    assert(surface.closed);
    script("assert(surface:close()); assert(not surface:set_content {kind = 'text'})");
    close_gui(gui);
    lua_close(state.lua); state.lua = nullptr;
    state.gui.reset();
    close(state.wake_fd);
    std::cout << "GUI core: finalizer-safe callbacks, input cancellation, tree transactions, snapshot and clipboard ownership passed\n";
}

int main(int argc, char**) {
    if (argc > 1) image_worker();
    else { surface_safety(); capture_lifetimes(); image_load_lifetimes(); dialog_lifetimes(); clipboard_transport(); }
}
