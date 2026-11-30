#include <hyprworks/session.hpp>
#include "../src/native/dbus.hpp"
#include <algorithm>
#include <cassert>
#include <fcntl.h>
#include <iostream>

using namespace hyprworks;
using namespace hyprworks::session;
using namespace std::chrono_literals;
using dbus::check;
using dbus::Message;
constexpr char login[] = "org.freedesktop.login1";
constexpr char root[] = "/org/freedesktop/login1";
constexpr char manager[] = "org.freedesktop.login1.Manager";
constexpr char first[] = "/org/freedesktop/login1/session/one";
constexpr char second[] = "/org/freedesktop/login1/session/two";

struct Daemon {
    sd_bus* bus = nullptr;
    bool locked = false, target = true, hold_read = false;
    unsigned activations = 0;
    std::vector<Message> held;
    std::exception_ptr error;
    Daemon() {
        dbus::open(bus, {}, false);
        check(sd_bus_add_filter(bus, nullptr, receive, this));
        check(sd_bus_request_name(bus, login, 0));
    }
    ~Daemon() { sd_bus_close_unref(bus); }
    static int receive(sd_bus_message* message, void* data, sd_bus_error*) noexcept {
        auto& self = *static_cast<Daemon*>(data);
        if (!sd_bus_message_is_method_call(message, nullptr, nullptr)) return 0;
        try {
            const std::string_view member = sd_bus_message_get_member(message);
            if (member == "GetAll") {
                if (self.hold_read) self.held.emplace_back(sd_bus_message_ref(message), sd_bus_message_unref);
                else self.properties(message);
            } else if (member == "GetSession") check(sd_bus_reply_method_return(message, "o", first));
            else if (member == "ListSessions") check(sd_bus_reply_method_return(message, "a(susso)", self.target ? 2 : 1,
                "one", 1000u, "first", "seat0", first, "two", 1001u, "second", "seat0", second));
            else if (member.starts_with("Can")) check(sd_bus_reply_method_return(message, "s", "yes"));
            else if (member == "ActivateSessionOnSeat") {
                ++self.activations;
                check(sd_bus_reply_method_return(message, ""));
            } else self.held.emplace_back(sd_bus_message_ref(message), sd_bus_message_unref);
        } catch (...) { self.error = std::current_exception(); }
        return 1;
    }
    void properties(sd_bus_message* message) {
        if (std::string_view(sd_bus_message_get_path(message)) == root)
            check(sd_bus_reply_method_return(message, "a{sv}", 2, "PreparingForSleep", "b", 0, "InhibitDelayMaxUSec", "t", UINT64_C(5000000)));
        else check(sd_bus_reply_method_return(message, "a{sv}", 4,
            "Type", "s", "wayland", "Class", "s", "user", "Active", "b", 1, "LockedHint", "b", locked));
    }
    bool holding(std::string_view member) const {
        return std::ranges::any_of(held, [&](const auto& message) { return member == sd_bus_message_get_member(message.get()); });
    }
    Message take(std::string_view member) {
        const auto found = std::ranges::find_if(held, [&](const auto& message) { return member == sd_bus_message_get_member(message.get()); });
        assert(found != held.end());
        auto message = std::move(*found); held.erase(found); return message;
    }
    void changed() {
        check(sd_bus_emit_signal(bus, first, "org.freedesktop.DBus.Properties", "PropertiesChanged",
            "sa{sv}as", "org.freedesktop.login1.Session", 1, "LockedHint", "b", locked, 0));
    }
    int inhibitor(Message message) {
        int descriptors[2];
        assert(pipe2(descriptors, O_CLOEXEC | O_NONBLOCK) == 0);
        check(sd_bus_reply_method_return(message.get(), "h", descriptors[1]));
        close(descriptors[1]);
        return descriptors[0];
    }
};

int main() {
    Daemon daemon;
    Connection connection;
    assert(connection.start({.address = getenv("DBUS_SESSION_BUS_ADDRESS")}));
    std::vector<ActionResult> results;
    const auto until = [&](auto done) {
        const auto deadline = Clock::now() + 5s;
        while (!done()) {
            assert(Clock::now() < deadline);
            dbus::process(daemon.bus, daemon.error);
            auto wait = connection.prepare_wait();
            poll(wait.fds.data(), wait.fds.size(), wait.deadline && *wait.deadline <= Clock::now() ? 0 : 1);
            auto update = connection.dispatch(wait);
            if (connection.status().phase == dbus::Phase::failed) std::cerr << connection.status().error << '\n';
            assert(connection.status().phase != dbus::Phase::failed);
            for (auto& result : update.results) {
                assert(std::ranges::find(results, result.id, &ActionResult::id) == results.end());
                results.push_back(std::move(result));
            }
        }
    };
    const auto completed = [&](std::uint64_t id) { return std::ranges::find(results, id, &ActionResult::id) != results.end(); };
    const auto ready = [&] { return connection.snapshot() && connection.snapshot()->login.phase == Phase::ready; };
    const auto closed = [](int fd) {
        char byte;
        return read(fd, &byte, 1) == 0;
    };
    until(ready);
    const auto source = connection.snapshot()->login.current;
    const auto target = connection.snapshot()->login.sessions[1].id;

    // Activation waits for an observed lock and cancellation ends the continuation.
    const auto switching = *connection.switch_to(target);
    until([&] { return daemon.holding("LockSession"); });
    auto locking = daemon.take("LockSession");
    check(sd_bus_reply_method_return(locking.get(), ""));
    daemon.hold_read = true;
    until([&] { return daemon.holding("GetAll"); });
    auto stale = daemon.take("GetAll");
    assert(daemon.activations == 0 && connection.cancel(switching));
    daemon.locked = true; daemon.changed(); daemon.hold_read = false; daemon.properties(stale.get());
    until([&] { return completed(switching) && connection.snapshot()->login.sessions[0].locked; });
    assert(daemon.activations == 0);
    const auto successful = *connection.switch_to(target);
    until([&] { return daemon.holding("LockSession"); });
    locking = daemon.take("LockSession"); check(sd_bus_reply_method_return(locking.get(), ""));
    until([&] { return completed(successful); });
    assert(daemon.activations == 1);

    // Removing a target retires its generation before another object reuses the path.
    const auto retiring = *connection.switch_to(target);
    until([&] { return daemon.holding("LockSession"); });
    locking = daemon.take("LockSession");
    daemon.target = false;
    check(sd_bus_emit_signal(daemon.bus, root, manager, "SessionRemoved", "so", "two", second));
    until([&] { return completed(retiring) && connection.snapshot()->login.sessions.size() == 1; });
    assert(!connection.lock(target));
    daemon.target = true;
    check(sd_bus_emit_signal(daemon.bus, root, manager, "SessionNew", "so", "two", second));
    check(sd_bus_reply_method_return(locking.get(), ""));
    until([&] { return connection.snapshot()->login.sessions.size() == 2; });
    assert(connection.snapshot()->login.sessions[1].id != target && daemon.activations == 1);

    // Inhibitor descriptors close on release, late cancellation replies and owner loss.
    const auto lease = *connection.inhibit("sleep", "fixture", "lifetime", "delay");
    until([&] { return daemon.holding("Inhibit"); });
    int descriptor = daemon.inhibitor(daemon.take("Inhibit"));
    until([&] { return completed(lease) && connection.snapshot()->inhibitors.size() == 1; });
    assert(!closed(descriptor));
    assert(connection.release(lease));
    until([&] { return closed(descriptor); });
    close(descriptor);
    const auto cancelled = *connection.inhibit("idle", "fixture", "cancellation", "block");
    until([&] { return daemon.holding("Inhibit"); });
    auto pending = daemon.take("Inhibit");
    assert(connection.cancel(cancelled));
    descriptor = daemon.inhibitor(std::move(pending));
    until([&] { return completed(cancelled) && closed(descriptor); });
    assert(connection.snapshot()->inhibitors.empty());
    close(descriptor);
    const auto departing = *connection.inhibit("sleep", "fixture", "replacement", "delay");
    until([&] { return daemon.holding("Inhibit"); });
    descriptor = daemon.inhibitor(daemon.take("Inhibit"));
    until([&] { return completed(departing); });
    const auto outstanding = *connection.lock(source);
    until([&] { return daemon.holding("LockSession"); });
    locking = daemon.take("LockSession");
    check(sd_bus_release_name(daemon.bus, login));
    until([&] { return completed(outstanding) && closed(descriptor) && connection.snapshot()->login.phase == Phase::unavailable; });
    close(descriptor);
    check(sd_bus_request_name(daemon.bus, login, 0));
    check(sd_bus_reply_method_return(locking.get(), ""));
    until(ready);
    assert(!connection.lock(source));

    // Outstanding results and shutdown share the fixed operation budget.
    std::vector<std::uint64_t> pending_actions;
    for (unsigned i = 0; i < 16; ++i) pending_actions.push_back(*connection.lock(connection.snapshot()->login.current));
    assert(!connection.lock(connection.snapshot()->login.current));
    assert(connection.cancel(pending_actions.back()));
    assert(!connection.lock(connection.snapshot()->login.current));
    auto abandoned = connection.stop();
    assert(abandoned.size() == 16 && connection.stop().empty());
    for (auto id : pending_actions) assert(std::ranges::count(abandoned, id, &ActionResult::id) == 1);
    std::cout << "Session core: lock ordering, target generations, inhibitor lifetime, owner replacement and bounded completion passed\n";
}
