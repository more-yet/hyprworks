#include "../runtime/invocation.hpp"
#include "gui.hpp"
#include "portal.hpp"
#include "portal_clipboard.hpp"
#include <fcntl.h>
#include <unistd.h>

namespace hyprworks::lua {
namespace {
using dbus::Body;
using dbus::Value;
constexpr char interface[] = "org.freedesktop.impl.portal.Clipboard";
constexpr char path[] = "/org/freedesktop/portal/desktop";
template<class T> T require(std::expected<T, std::string> value) {
    if (!value) throw std::runtime_error(value.error());
    if constexpr (!std::is_void_v<T>) return std::move(*value);
}
Value field(std::string key, Value value) {
    return {"{sv}", Body{{"s", std::move(key)}, {"v", Body{std::move(value)}}}};
}
const Value* option(const Value& options, std::string_view name, std::string_view signature) {
    for (const auto& value : std::get<Body>(options.data)) {
        const auto& pair = std::get<Body>(value.data);
        if (std::get<std::string>(pair[0].data) != name) continue;
        const auto& content = std::get<Body>(pair[1].data).front();
        return content.signature == signature ? &content : nullptr;
    }
    return nullptr;
}
void validate_mime(std::string_view mime) {
    if (mime.empty() || mime.size() > 255 || mime.contains('\0')) throw std::runtime_error("invalid clipboard MIME type");
}
const ext_data_control_offer_v1_listener offer_listener{
    .offer = [](void* data, ext_data_control_offer_v1*, const char* mime) {
        auto& offer = *static_cast<Offer*>(data);
        protocol(*offer.gui, [&] {
            validate_mime(mime);
            if (offer.types.size() >= 64) throw std::runtime_error("clipboard MIME type limit reached");
            if (!std::ranges::contains(offer.types, mime)) offer.types.emplace_back(mime);
        });
    }
};
const ext_data_control_device_v1_listener device_listener{
    .data_offer = [](void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* native) {
        auto& clipboard = *static_cast<PortalClipboard*>(data);
        protocol(clipboard.portal.gui, [&] {
            auto offer = std::make_unique<Offer>();
            offer->control = native; offer->gui = &clipboard.portal.gui;
            if (clipboard.offers.size() >= 8) throw std::runtime_error("clipboard offer limit reached");
            ext_data_control_offer_v1_add_listener(native, &offer_listener, offer.get());
            clipboard.offers.push_back(std::move(offer));
        });
    },
    .selection = [](void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* native) {
        auto& clipboard = *static_cast<PortalClipboard*>(data);
        clipboard.selection = nullptr;
        for (auto& offer : clipboard.offers) if (offer->control == native) clipboard.selection = offer.get();
        std::erase_if(clipboard.offers, [&](const auto& offer) { return offer.get() != clipboard.selection; });
        clipboard.changed = true;
    },
    .finished = [](void* data, ext_data_control_device_v1*) {
        static_cast<PortalClipboard*>(data)->failed = true;
    },
    .primary_selection = [](void* data, ext_data_control_device_v1*, ext_data_control_offer_v1* native) {
        auto& clipboard = *static_cast<PortalClipboard*>(data);
        std::erase_if(clipboard.offers, [&](const auto& offer) { return offer->control == native; });
    }
};
const ext_data_control_source_v1_listener source_listener{
    .send = [](void* data, ext_data_control_source_v1*, const char* mime, int fd) {
        auto& clipboard = *static_cast<PortalClipboard*>(data);
        try {
            validate_mime(mime);
            if (clipboard.writes.size() == 16 || clipboard.portal.next_clipboard_serial == UINT32_MAX ||
                !std::ranges::contains(clipboard.types, mime)) throw std::runtime_error("clipboard transfer unavailable");
            if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) throw std::runtime_error("cannot protect clipboard descriptor");
            clipboard.writes.push_back({++clipboard.portal.next_clipboard_serial, mime, fd, false, false,
                dbus::Clock::now() + std::chrono::seconds(10)});
        } catch (...) { close(fd); clipboard.failed = true; }
    },
    .cancelled = [](void* data, ext_data_control_source_v1* source) {
        auto& clipboard = *static_cast<PortalClipboard*>(data);
        if (clipboard.source == source) {
            ext_data_control_source_v1_destroy(std::exchange(clipboard.source, nullptr));
            clipboard.changed = true;
        }
    }
};
}

PortalClipboard::PortalClipboard(Portal& owner, std::string path) : portal(owner), session(std::move(path)) {
    if (!portal.gui.data_control || portal.gui.seats.empty()) throw std::runtime_error("clipboard control is unavailable");
    auto& target = *portal.gui.seats.front();
    seat = target.id;
    native = ext_data_control_manager_v1_get_data_device(portal.gui.data_control, target.native);
    if (!native) throw std::runtime_error("cannot create portal clipboard");
    ext_data_control_device_v1_add_listener(native, &device_listener, this);
}
PortalClipboard::~PortalClipboard() {
    for (auto& write : writes) if (write.fd >= 0) close(write.fd);
    if (source) ext_data_control_source_v1_destroy(source);
    if (native) ext_data_control_device_v1_destroy(native);
}
void PortalClipboard::publish(std::vector<std::string> formats) {
    ext_data_control_source_v1* next = nullptr;
    if (!formats.empty()) {
        next = ext_data_control_manager_v1_create_data_source(portal.gui.data_control);
        if (!next) throw std::runtime_error("cannot publish portal clipboard");
        ext_data_control_source_v1_add_listener(next, &source_listener, this);
        for (const auto& mime : formats) ext_data_control_source_v1_offer(next, mime.c_str());
    }
    ext_data_control_device_v1_set_selection(native, next);
    if (source) ext_data_control_source_v1_destroy(source);
    source = next;
    types = std::move(formats);
    changed = true;
}
void PortalClipboard::prepare(WaitSet& wait) {
    if (changed || failed) wait.include_deadline(dbus::Clock::time_point::min());
    for (const auto& write : writes)
        wait.include_deadline(write.announced ? write.deadline : dbus::Clock::time_point::min());
}
void PortalClipboard::dispatch() {
    if (changed) {
        Body mimes;
        if (source) for (const auto& mime : types) mimes.push_back({"s", mime});
        else if (selection) for (const auto& mime : selection->types) mimes.push_back({"s", mime});
        require(portal.bus.emit(path, interface, "SelectionOwnerChanged", {{"o", session},
            {"a{sv}", Body{field("mime_types", {"as", std::move(mimes)}), field("session_is_owner", {"b", source != nullptr})}}},
            portal.frontend));
        changed = false;
    }
    std::erase_if(writes, [](auto& write) {
        if (dbus::Clock::now() < write.deadline) return false;
        if (write.fd >= 0) close(write.fd);
        return true;
    });
    for (auto& write : writes) if (!write.announced) {
        require(portal.bus.emit(path, interface, "SelectionTransfer",
            {{"o", session}, {"s", write.mime}, {"u", std::uint64_t(write.serial)}}, portal.frontend));
        write.announced = true;
    }
}
void Portal::clipboard_method(const dbus::Event& event) {
    const auto& args = event.arguments;
    const auto& path = std::get<std::string>(args[0].data);
    const auto found = std::ranges::find(sessions, path, &PortalSession::path);
    if (found == sessions.end() || (found->kind != PortalSession::Kind::input && found->kind != PortalSession::Kind::remote))
        throw std::runtime_error("session does not support clipboard access");
    if (event.member == "RequestClipboard") {
        if (found->phase != PortalSession::Phase::created && found->phase != PortalSession::Phase::selected)
            throw std::runtime_error("request clipboard before starting the session");
        if (!gui.data_control) throw std::runtime_error("clipboard control is unavailable");
        found->clipboard_requested = true;
        changed = true;
        require(bus.reply(event.id, {}));
        return;
    }
    if (!found->clipboard || found->phase != PortalSession::Phase::streaming || found->clipboard->failed)
        throw std::runtime_error("session does not have active clipboard access");
    auto& clipboard = *found->clipboard;
    if (event.member == "SetSelection") {
        const auto* values = option(args[1], "mime_types", "as");
        if (!values || std::get<Body>(values->data).size() > 64) throw std::runtime_error("expected up to 64 clipboard MIME types");
        std::vector<std::string> types;
        for (const auto& value : std::get<Body>(values->data)) {
            const auto& mime = std::get<std::string>(value.data);
            validate_mime(mime);
            if (std::ranges::contains(types, mime)) throw std::runtime_error("duplicate clipboard MIME type");
            types.push_back(mime);
        }
        clipboard.publish(std::move(types));
        require(bus.reply(event.id, {}));
    } else if (event.member == "SelectionRead") {
        const auto& mime = std::get<std::string>(args[1].data);
        validate_mime(mime);
        if (!clipboard.selection || !std::ranges::contains(clipboard.selection->types, mime))
            throw std::runtime_error("clipboard MIME type is unavailable");
        int pipe[2];
        if (pipe2(pipe, O_CLOEXEC) < 0) throw std::runtime_error("cannot create clipboard transfer");
        auto descriptor = dbus::FileDescriptor::duplicate(pipe[0]);
        close(pipe[0]);
        if (!descriptor) { close(pipe[1]); throw std::runtime_error(descriptor.error()); }
        ext_data_control_offer_v1_receive(clipboard.selection->control, mime.c_str(), pipe[1]);
        close(pipe[1]);
        require(bus.reply(event.id, {{"h", std::move(*descriptor)}}));
    } else if (event.member == "SelectionWrite" || event.member == "SelectionWriteDone") {
        const auto serial = std::get<std::uint64_t>(args[1].data);
        const auto write = std::ranges::find(clipboard.writes, serial, &PortalClipboard::Write::serial);
        if (write == clipboard.writes.end() || !write->announced || dbus::Clock::now() >= write->deadline)
            throw std::runtime_error("clipboard transfer is stale");
        if (event.member == "SelectionWrite") {
            if (write->delivered) throw std::runtime_error("clipboard transfer was already delivered");
            auto descriptor = require(dbus::FileDescriptor::duplicate(write->fd));
            require(bus.reply(event.id, {{"h", std::move(descriptor)}}));
            close(std::exchange(write->fd, -1));
            write->delivered = true;
        } else {
            if (std::get<bool>(args[2].data) && !write->delivered) throw std::runtime_error("clipboard transfer has not been delivered");
            if (write->fd >= 0) close(write->fd);
            clipboard.writes.erase(write);
            require(bus.reply(event.id, {}));
        }
    } else throw std::runtime_error("unsupported clipboard method");
}
}
