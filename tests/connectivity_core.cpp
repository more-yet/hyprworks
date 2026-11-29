#include <hyprworks/connectivity.hpp>
#include "../src/native/dbus.hpp"
#include <algorithm>
#include <cassert>
#include <iostream>

using namespace hyprworks;
using namespace hyprworks::connectivity;
using namespace std::chrono_literals;
using dbus::check;
using dbus::Message;
constexpr char nm[] = "org.freedesktop.NetworkManager";
constexpr char root[] = "/org/freedesktop/NetworkManager";
constexpr char device[] = "/org/freedesktop/NetworkManager/Devices/1";
constexpr char ap[] = "/org/freedesktop/NetworkManager/AccessPoint/1";
constexpr char profile[] = "/org/freedesktop/NetworkManager/Settings/1";
constexpr char adapter[] = "/org/bluez/hci0";
constexpr char peripheral[] = "/org/bluez/hci0/dev_01";
constexpr char objects[] = "org.freedesktop.DBus.ObjectManager";

struct Daemon {
    sd_bus* bus = nullptr;
    bool network, hold_settings = false, malformed = false;
    unsigned stops = 0;
    std::string agent, uuid = "original-uuid";
    std::vector<Message> held, replies;
    std::exception_ptr error;
    explicit Daemon(bool network) : network(network) {
        dbus::open(bus, {}, false);
        check(sd_bus_add_filter(bus, nullptr, receive, this));
        check(sd_bus_request_name(bus, network ? nm : "org.bluez", 0));
    }
    ~Daemon() { sd_bus_close_unref(bus); }
    static int receive(sd_bus_message* message, void* data, sd_bus_error*) noexcept {
        auto& self = *static_cast<Daemon*>(data);
        std::uint8_t type;
        sd_bus_message_get_type(message, &type);
        if (type != SD_BUS_MESSAGE_METHOD_CALL) return 0;
        try {
            const std::string_view member = sd_bus_message_get_member(message);
            if (member == "GetManagedObjects") {
                if (self.malformed) check(sd_bus_reply_method_return(message, "a{oa{sa{sv}}}", 1,
                    root, 1, nm, 1, "NetworkingEnabled", "s", "invalid"));
                else if (self.network) check(sd_bus_reply_method_return(message, "a{oa{sa{sv}}}", 4,
                    root, 1, nm, 3, "NetworkingEnabled", "b", 1, "WirelessEnabled", "b", 1, "WirelessHardwareEnabled", "b", 1,
                    device, 2,
                        "org.freedesktop.NetworkManager.Device", 4, "DeviceType", "u", 2u, "Interface", "s", "wlan-test",
                            "State", "u", 30u, "AvailableConnections", "ao", 1, profile,
                        "org.freedesktop.NetworkManager.Device.Wireless", 1, "AccessPoints", "ao", 1, ap,
                    ap, 1, "org.freedesktop.NetworkManager.AccessPoint", 2, "Ssid", "ay", 4, 't', 'e', 's', 't', "Strength", "y", 50,
                    profile, 1, "org.freedesktop.NetworkManager.Settings.Connection", 0));
                else check(sd_bus_reply_method_return(message, "a{oa{sa{sv}}}", 2,
                    adapter, 1, "org.bluez.Adapter1", 2, "Alias", "s", "Adapter", "Powered", "b", 1,
                    peripheral, 1, "org.bluez.Device1", 2, "Alias", "s", "Device", "Adapter", "o", adapter));
            } else if (member == "GetSettings" && !self.hold_settings) self.settings(message);
            else if (member == "Register" || member == "RegisterAgent") {
                self.agent = sd_bus_message_get_sender(message);
                check(sd_bus_reply_method_return(message, ""));
            } else if (member == "Unregister" || member == "UnregisterAgent" || member == "CancelPairing")
                check(sd_bus_reply_method_return(message, ""));
            else if (member == "StopDiscovery") { ++self.stops; check(sd_bus_reply_method_return(message, "")); }
            else self.held.emplace_back(sd_bus_message_ref(message), sd_bus_message_unref);
        } catch (...) { self.error = std::current_exception(); }
        return 1;
    }
    void settings(sd_bus_message* request) {
        check(sd_bus_reply_method_return(request, "a{sa{sv}}", 3,
            "connection", 3, "id", "s", "test", "uuid", "s", uuid.c_str(), "type", "s", "802-11-wireless",
            "802-11-wireless", 1, "ssid", "ay", 4, 't', 'e', 's', 't',
            "802-11-wireless-security", 1, "key-mgmt", "s", "wpa-psk"));
    }
    bool holding(std::string_view member) const {
        return std::ranges::any_of(held, [&](const auto& message) { return member == sd_bus_message_get_member(message.get()); });
    }
    Message take(std::string_view member) {
        const auto found = std::ranges::find_if(held, [&](const auto& message) { return member == sd_bus_message_get_member(message.get()); });
        assert(found != held.end());
        auto result = std::move(*found); held.erase(found); return result;
    }
    void send(Message message) {
        check(sd_bus_call_async(bus, nullptr, message.get(), +[](sd_bus_message* reply, void* data, sd_bus_error*) noexcept {
            auto& self = *static_cast<Daemon*>(data);
            try { self.replies.emplace_back(sd_bus_message_ref(reply), sd_bus_message_unref); }
            catch (...) { self.error = std::current_exception(); }
            return 1;
        }, this, 5000000));
    }
    void credentials(const std::string& destination) {
        auto message = dbus::method(bus, destination.c_str(), "/org/freedesktop/NetworkManager/SecretAgent",
            "org.freedesktop.NetworkManager.SecretAgent", "GetSecrets");
        check(sd_bus_message_append(message.get(), "a{sa{sv}}osasu", 3,
            "connection", 2, "id", "s", "test", "uuid", "s", uuid.c_str(),
            "802-11-wireless", 1, "ssid", "ay", 4, 't', 'e', 's', 't',
            "802-11-wireless-security", 1, "key-mgmt", "s", "wpa-psk",
            profile, "802-11-wireless-security", 0, 1u));
        send(std::move(message));
    }
    void updated() {
        check(sd_bus_emit_signal(bus, profile, "org.freedesktop.NetworkManager.Settings.Connection", "Updated", ""));
    }
};

int main() {
    Daemon network(true), bluetooth(false);
    Connection connection;
    assert(connection.start(getenv("DBUS_SESSION_BUS_ADDRESS")));
    std::vector<Result> results;
    const auto until = [&](auto done) {
        const auto deadline = Clock::now() + 5s;
        while (!done()) {
            if (Clock::now() >= deadline) {
                std::cerr << "connectivity fixture deadline: " << connection.status().error << '\n';
                if (const auto snapshot = connection.snapshot())
                    std::cerr << snapshot->network.status.error << " / " << snapshot->bluetooth.status.error << '\n';
                std::abort();
            }
            dbus::process(network.bus, network.error); dbus::process(bluetooth.bus, bluetooth.error);
            auto wait = connection.prepare_wait();
            poll(&wait.fd, 1, wait.deadline && *wait.deadline <= Clock::now() ? 0 : 2);
            auto update = connection.dispatch(wait);
            assert(connection.status().phase != dbus::Phase::failed);
            for (auto& result : update.results) {
                assert(std::ranges::find(results, result.id, &Result::id) == results.end());
                results.push_back(std::move(result));
            }
        }
    };
    const auto ready = [&] {
        const auto snapshot = connection.snapshot();
        return snapshot && snapshot->network.status.phase == Phase::ready && snapshot->bluetooth.status.phase == Phase::ready;
    };
    const auto completed = [&](std::uint64_t id) { return std::ranges::find(results, id, &Result::id) != results.end(); };
    until(ready);
    auto snapshot = connection.snapshot();
    const auto original_device = snapshot->network.devices[0].id;
    const auto original_profile = snapshot->network.profiles[0].id;
    const auto original_bluetooth = snapshot->bluetooth.devices[0].id;
    const auto radio = snapshot->bluetooth.adapters[0].id;
    assert(connection.agent(Service::network, true));
    assert(connection.agent(Service::bluetooth, true));
    until([&] { return connection.snapshot()->network.status.agent && connection.snapshot()->bluetooth.status.agent; });

    // A foreign peer cannot inject prompts; invalid answers leave the transaction pending.
    bluetooth.credentials(network.agent);
    until([&] { return !bluetooth.replies.empty(); });
    assert(sd_bus_message_is_method_error(bluetooth.replies.back().get(), SD_BUS_ERROR_ACCESS_DENIED));
    network.credentials(network.agent);
    until([&] { return connection.snapshot()->requests.size() == 1; });
    const auto prompt = connection.snapshot()->requests[0].id;
    assert(!connection.respond(prompt, {}));
    assert(network.replies.empty());
    assert(connection.respond(prompt, {true, {}, {{"psk", "test-secret"}}}));
    until([&] { return !network.replies.empty(); });
    assert(!sd_bus_message_is_method_error(network.replies.back().get(), nullptr));
    assert(!connection.respond(prompt, {false, {}, {}}));

    // Stop requested before StartDiscovery replies must release the eventual session.
    const auto scan = *connection.discover(radio);
    until([&] { return bluetooth.holding("StartDiscovery"); });
    assert(connection.stop_discovery(radio));
    auto start = bluetooth.take("StartDiscovery");
    check(sd_bus_reply_method_return(start.get(), ""));
    until([&] { return completed(scan) && bluetooth.stops == 1 && !connection.snapshot()->bluetooth.adapters[0].discovery_owned; });

    // Pair cancellation retires its prompt and action independently of a late daemon reply.
    const auto pairing = *connection.pair(original_bluetooth);
    until([&] { return bluetooth.holding("Pair"); });
    auto confirmation = dbus::method(bluetooth.bus, bluetooth.agent.c_str(), "/org/hyprworks/BluetoothAgent", "org.bluez.Agent1", "RequestConfirmation");
    check(sd_bus_message_append(confirmation.get(), "ou", peripheral, 123456u));
    bluetooth.send(std::move(confirmation));
    until([&] { return connection.snapshot()->requests.size() == 1; });
    const auto old_prompt = connection.snapshot()->requests[0].id;
    assert(connection.cancel(pairing));
    until([&] { return completed(pairing) && bluetooth.replies.size() == 2; });
    assert(std::ranges::find(results, pairing, &Result::id)->outcome == ActionOutcome::cancelled);
    assert(sd_bus_message_is_method_error(bluetooth.replies.back().get(), nullptr));
    auto paired = bluetooth.take("Pair");
    check(sd_bus_reply_method_return(paired.get(), ""));
    assert(!connection.respond(old_prompt, {}));

    // A path removed and reused in one signal batch still receives a new identity.
    check(sd_bus_emit_signal(bluetooth.bus, "/", objects, "InterfacesRemoved", "oas", peripheral, 1, "org.bluez.Device1"));
    check(sd_bus_emit_signal(bluetooth.bus, "/", objects, "InterfacesAdded", "oa{sa{sv}}", peripheral, 1, "org.bluez.Device1", 0));
    until([&] { return connection.snapshot()->bluetooth.devices[0].id != original_bluetooth; });
    assert(!connection.pair(original_bluetooth));

    // Profile edits invalidate in-flight reads and old decision identities.
    network.hold_settings = true; network.updated();
    until([&] { return network.holding("GetSettings"); });
    auto stale = network.take("GetSettings");
    network.uuid = "replacement-uuid"; network.updated(); network.hold_settings = false;
    network.settings(stale.get());
    until([&] { return connection.snapshot()->network.profiles[0].uuid == "replacement-uuid"; });
    assert(!connection.forget_network(original_profile));

    // Owner loss fails outstanding actions once; reacquisition cannot reuse their object IDs.
    const auto activation = *connection.activate(original_device, connection.snapshot()->network.profiles[0].id);
    until([&] { return network.holding("ActivateConnection"); });
    auto late = network.take("ActivateConnection");
    check(sd_bus_release_name(network.bus, nm));
    until([&] { return completed(activation) && connection.snapshot()->network.status.phase == Phase::unavailable; });
    check(sd_bus_request_name(network.bus, nm, 0));
    until([&] { return ready() && connection.snapshot()->network.devices[0].id != original_device; });
    assert(std::ranges::find(results, activation, &Result::id)->outcome == ActionOutcome::failed);
    assert(!connection.scan(original_device));
    check(sd_bus_reply_method_return(late.get(), "o", "/org/freedesktop/NetworkManager/ActiveConnection/1"));

    // A malformed replacement cannot publish a partial snapshot or admit actions.
    const auto retained = connection.snapshot()->network.devices;
    network.malformed = true; connection.refresh();
    until([&] { return connection.snapshot()->network.status.phase == Phase::failed; });
    assert(connection.snapshot()->network.devices == retained);
    assert(!connection.scan(retained[0].id));
    network.malformed = false; connection.refresh();
    until(ready);

    // Bounded action slots recover after cancellation; close consumes unresolved actions.
    const auto current_device = connection.snapshot()->network.devices[0].id;
    std::vector<std::uint64_t> ids;
    for (unsigned i = 0; i < 16; ++i) ids.push_back(*connection.scan(current_device));
    assert(!connection.scan(current_device));
    for (const auto id : ids) assert(connection.cancel(id));
    until([&] { return std::ranges::all_of(ids, completed); });
    until([&] { return network.held.size() == 16; });
    for (auto& call : network.held) check(sd_bus_reply_method_return(call.get(), ""));
    network.held.clear();
    const auto first = *connection.scan(current_device), second = *connection.scan(current_device);
    const auto closed = connection.stop();
    assert(closed.size() == 2 && closed[0].id == first && closed[1].id == second);
    assert(connection.stop().empty());
    assert(!connection.start("invalid-address"));
    assert(connection.status().phase == dbus::Phase::failed && !connection.snapshot());
    const auto failed_wait = connection.prepare_wait();
    assert(failed_wait.fd.fd < 0 && !failed_wait.deadline);
    connection.dispatch(failed_wait);
    assert(connection.status().phase == dbus::Phase::failed);
    assert(connection.start(getenv("DBUS_SESSION_BUS_ADDRESS")));
    until(ready);
    std::cout << "Connectivity: ownership, stale identities, credentials, discovery and operation lifetimes passed\n";
}
