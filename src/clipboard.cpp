#include "ext-data-control-v1-client.h"
#include <wayland-client.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {

constexpr std::size_t limit = 16 * 1024 * 1024;

struct Transfer {
    int fd = -1;
    std::size_t offset = 0;
};

struct Clipboard {
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_seat* seat = nullptr;
    ext_data_control_manager_v1* manager = nullptr;
    ext_data_control_device_v1* device = nullptr;
    ext_data_control_offer_v1* selection = nullptr;
    ext_data_control_source_v1* source = nullptr;
    std::vector<std::string> formats;
    std::vector<std::string> incoming;
    std::array<Transfer, 16> sends;
    std::string data;
    bool primary = false, finished = false, changed = false;
    ~Clipboard() {
        for (auto& send : sends) if (send.fd >= 0) close(send.fd);
        if (source) ext_data_control_source_v1_destroy(source);
        if (selection) ext_data_control_offer_v1_destroy(selection);
        if (device) ext_data_control_device_v1_destroy(device);
        if (manager) ext_data_control_manager_v1_destroy(manager);
        if (seat) wl_seat_destroy(seat);
        if (registry) wl_registry_destroy(registry);
        if (display) wl_display_disconnect(display);
    }
    void selected(ext_data_control_offer_v1* offer, bool is_primary) {
        if (is_primary != primary) {
            if (offer) ext_data_control_offer_v1_destroy(offer);
            return;
        }
        if (selection) ext_data_control_offer_v1_destroy(selection);
        selection = offer;
        formats.clear();
        if (offer) formats.swap(incoming);
        changed = true;
    }
    void sync() {
        if (wl_display_roundtrip(display) < 0 || finished) throw std::runtime_error("clipboard device disconnected");
    }
};

const wl_registry_listener registry_events{
    [](void* data, wl_registry* registry, std::uint32_t id, const char* name, std::uint32_t) {
        auto& c = *static_cast<Clipboard*>(data);
        if (!c.seat && !strcmp(name, wl_seat_interface.name))
            c.seat = static_cast<wl_seat*>(wl_registry_bind(registry, id, &wl_seat_interface, 1));
        if (!c.manager && !strcmp(name, ext_data_control_manager_v1_interface.name))
            c.manager = static_cast<ext_data_control_manager_v1*>(wl_registry_bind(registry, id, &ext_data_control_manager_v1_interface, 1));
    },
    [](void*, wl_registry*, std::uint32_t) {}
};

const ext_data_control_offer_v1_listener offer_events{
    [](void* data, auto*, const char* mime) {
        auto& c = *static_cast<Clipboard*>(data);
        try {
            if (c.incoming.size() == 256 || strlen(mime) > 4096) c.finished = true;
            else c.incoming.emplace_back(mime);
        } catch (...) { c.finished = true; }
    }
};

const ext_data_control_device_v1_listener device_events{
    [](void* data, auto*, auto* offer) {
        static_cast<Clipboard*>(data)->incoming.clear();
        ext_data_control_offer_v1_add_listener(offer, &offer_events, data);
    },
    [](void* data, auto*, auto* offer) { static_cast<Clipboard*>(data)->selected(offer, false); },
    [](void* data, auto*) { static_cast<Clipboard*>(data)->finished = true; },
    [](void* data, auto*, auto* offer) { static_cast<Clipboard*>(data)->selected(offer, true); }
};

const ext_data_control_source_v1_listener source_events{
    [](void* data, auto*, const char*, int fd) {
        auto& c = *static_cast<Clipboard*>(data);
        const auto slot = std::ranges::find(c.sends, -1, &Transfer::fd);
        if (slot == c.sends.end() || c.data.empty() || fcntl(fd, F_SETFL, O_NONBLOCK) < 0) close(fd);
        else *slot = {fd, 0};
    },
    [](void* data, auto*) { static_cast<Clipboard*>(data)->finished = true; }
};

void serve(Clipboard& c) {
    for (;;) {
        if (wl_display_dispatch_pending(c.display) < 0) throw std::runtime_error("Wayland dispatch failed");
        std::array<pollfd, 17> fds{};
        fds[0] = {wl_display_get_fd(c.display), POLLIN, 0};
        if (wl_display_flush(c.display) < 0) {
            if (errno != EAGAIN) throw std::runtime_error("Wayland flush failed");
            fds[0].events |= POLLOUT;
        }
        bool active = false;
        for (std::size_t i = 0; i < c.sends.size(); ++i) {
            fds[i + 1] = {c.sends[i].fd, POLLOUT, 0};
            active |= c.sends[i].fd >= 0;
        }
        if (c.finished && !active) return;
        const auto ready = poll(fds.data(), fds.size(), c.finished ? 5000 : -1);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) throw std::system_error(errno, std::generic_category(), "poll clipboard");
        if (!ready) return;
        if ((fds[0].revents & (POLLIN | POLLHUP | POLLERR)) && wl_display_dispatch(c.display) < 0)
            throw std::runtime_error("Wayland disconnected");
        for (std::size_t i = 0; i < c.sends.size(); ++i) {
            if (!fds[i + 1].revents) continue;
            auto& send = c.sends[i];
            const auto count = write(send.fd, c.data.data() + send.offset, c.data.size() - send.offset);
            if (count < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (count > 0) send.offset += static_cast<std::size_t>(count);
            if (count <= 0 || send.offset == c.data.size()) {
                close(send.fd);
                send.fd = -1;
            }
        }
    }
}

std::string receive(int fd) {
    std::string bytes;
    for (;;) {
        pollfd source{fd, POLLIN, 0};
        const auto ready = poll(&source, 1, 10000);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) throw std::runtime_error("clipboard transfer failed or timed out");
        char buffer[65536];
        const auto count = read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) throw std::system_error(errno, std::generic_category(), "read clipboard");
        if (!count) return bytes;
        if (static_cast<std::size_t>(count) > limit - bytes.size()) throw std::runtime_error("clipboard exceeds 16 MiB");
        bytes.append(buffer, static_cast<std::size_t>(count));
    }
}

}

int main(int argc, char** argv) try {
    signal(SIGPIPE, SIG_IGN);
    Clipboard c;
    int index = 1;
    if (index < argc && std::string_view(argv[index]) == "--primary") { ++index; c.primary = true; }
    const std::string_view mode = index < argc ? argv[index++] : "";
    if ((mode != "copy" && mode != "paste" && mode != "persist" && mode != "clear" && mode != "types") ||
        argc - index > 1 || (index < argc && (mode == "types" || mode == "clear"))) {
        std::puts("usage: hyprworks-clipboard [--primary] copy|paste|persist|clear|types [MIME]");
        return mode == "--help" ? 0 : 2;
    }
    c.display = wl_display_connect(nullptr);
    if (!c.display) throw std::runtime_error("cannot connect to Wayland");
    const char* mime = index < argc ? argv[index] : "text/plain;charset=utf-8";
    if (!*mime || strlen(mime) > 4096) throw std::runtime_error("invalid MIME type");
    if (mode == "copy") c.data = receive(STDIN_FILENO);
    c.registry = wl_display_get_registry(c.display);
    wl_registry_add_listener(c.registry, &registry_events, &c);
    c.sync();
    if (!c.manager || !c.seat) throw std::runtime_error("ext-data-control and a seat are required");
    c.device = ext_data_control_manager_v1_get_data_device(c.manager, c.seat);
    ext_data_control_device_v1_add_listener(c.device, &device_events, &c);
    c.sync();
    if (c.primary && !c.changed) throw std::runtime_error("primary selection unavailable");
    if (mode == "types") {
        for (const auto& format : c.formats) std::puts(format.c_str());
        return 0;
    }
    if (mode == "paste" || mode == "persist") {
        if (index == argc && !std::ranges::contains(c.formats, mime)) mime = "text/plain";
        if (!c.selection || !std::ranges::contains(c.formats, mime)) throw std::runtime_error("clipboard format unavailable");
        int pipe[2];
        if (pipe2(pipe, O_CLOEXEC)) throw std::system_error(errno, std::generic_category(), "clipboard pipe");
        c.changed = false;
        ext_data_control_offer_v1_receive(c.selection, mime, pipe[1]);
        close(pipe[1]);
        if (wl_display_flush(c.display) < 0) throw std::runtime_error("cannot request selection");
        c.data = receive(pipe[0]);
        close(pipe[0]);
        if (mode == "paste") return fwrite(c.data.data(), 1, c.data.size(), stdout) == c.data.size() && fflush(stdout) == 0 ? 0 : 1;
        c.sync();
        if (c.changed) throw std::runtime_error("selection changed during handoff");
    }
    if (mode != "clear") {
        c.source = ext_data_control_manager_v1_create_data_source(c.manager);
        ext_data_control_source_v1_add_listener(c.source, &source_events, &c);
        ext_data_control_source_v1_offer(c.source, mime);
    }
    if (c.primary) ext_data_control_device_v1_set_primary_selection(c.device, c.source);
    else ext_data_control_device_v1_set_selection(c.device, c.source);
    c.sync();
    if (c.source) serve(c);
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "hyprworks-clipboard: %s\n", error.what());
    return 1;
}
