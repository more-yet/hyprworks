#include <hyprworks/connectivity.hpp>
#include "../src/native/dbus.hpp"
#include <algorithm>
#include <cassert>
#include <iostream>
#include <map>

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
constexpr char active_path[] = "/org/freedesktop/NetworkManager/ActiveConnection/1";

struct Daemon {
    sd_bus* bus = nullptr;
    bool network, hold_settings = false, hold_objects = false, malformed = false, active = false;
    unsigned stops = 0, failures = 0, settings_failures = 0, active_state = 1;
    std::string agent, uuid = "original-uuid", active_uuid = uuid;
    std::map<std::string, std::string> registrations;
    std::vector<Clock::time_point> reads;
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
                self.reads.push_back(Clock::now());
                if (self.hold_objects) self.held.emplace_back(sd_bus_message_ref(message), sd_bus_message_unref);
                else if (self.failures) {
                    --self.failures;
                    if (self.network) self.updated();
                    check(sd_bus_reply_method_errorf(message, SD_BUS_ERROR_FAILED, "temporary synchronization failure"));
                } else self.snapshot(message);
            } else if (member == "GetSettings" && !self.hold_settings) {
                if (self.settings_failures) {
                    --self.settings_failures;
                    check(sd_bus_reply_method_errorf(message, SD_BUS_ERROR_FAILED, "temporary profile failure"));
                } else self.settings(message);
            }
            else if (member == "Register" || member == "RegisterAgent") {
                const char* identifier;
                check(sd_bus_message_read(message, self.network ? "s" : "o", &identifier));
                if (self.network && self.registrations.contains(identifier)) {
                    check(sd_bus_reply_method_errorf(message, "org.freedesktop.NetworkManager.AgentManager.AlreadyRegistered", "duplicate identity"));
                    return 1;
                }
                self.agent = sd_bus_message_get_sender(message);
                self.registrations.emplace(identifier, self.agent);
                check(sd_bus_reply_method_return(message, ""));
            } else if (member == "Unregister" || member == "UnregisterAgent") {
                std::erase_if(self.registrations, [&](const auto& entry) { return entry.second == sd_bus_message_get_sender(message); });
                check(sd_bus_reply_method_return(message, ""));
            } else if (member == "CancelPairing") check(sd_bus_reply_method_return(message, ""));
            else if (member == "StopDiscovery") { ++self.stops; check(sd_bus_reply_method_return(message, "")); }
            else self.held.emplace_back(sd_bus_message_ref(message), sd_bus_message_unref);
        } catch (...) { self.error = std::current_exception(); }
        return 1;
    }
    void snapshot(sd_bus_message* message) {
        if (malformed) check(sd_bus_reply_method_return(message, "a{oa{sa{sv}}}", 1,
            root, 1, nm, 1, "NetworkingEnabled", "s", "invalid"));
        else if (network) check(sd_bus_reply_method_return(message, "a{oa{sa{sv}}}", active ? 5 : 4,
            root, 1, nm, 3, "NetworkingEnabled", "b", 1, "WirelessEnabled", "b", 1, "WirelessHardwareEnabled", "b", 1,
            device, 2,
                "org.freedesktop.NetworkManager.Device", 5, "DeviceType", "u", 2u, "Interface", "s", "wlan-test",
                    "State", "u", active ? 40u : 30u, "AvailableConnections", "ao", 1, profile,
                    "ActiveConnection", "o", active ? active_path : "/",
                "org.freedesktop.NetworkManager.Device.Wireless", 1, "AccessPoints", "ao", 1, ap,
            ap, 1, "org.freedesktop.NetworkManager.AccessPoint", 2, "Ssid", "ay", 4, 't', 'e', 's', 't', "Strength", "y", 50,
            profile, 1, "org.freedesktop.NetworkManager.Settings.Connection", 0,
            active_path, 1, "org.freedesktop.NetworkManager.Connection.Active", 4,
                "State", "u", active_state, "Uuid", "s", active_uuid.c_str(), "Connection", "o", profile, "Devices", "ao", 1, device));
        else check(sd_bus_reply_method_return(message, "a{oa{sa{sv}}}", 2,
            adapter, 1, "org.bluez.Adapter1", 2, "Alias", "s", "Adapter", "Powered", "b", 1,
            peripheral, 1, "org.bluez.Device1", 2, "Alias", "s", "Device", "Adapter", "o", adapter));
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
    void credentials(const std::string& destination, const std::string& identity = {}, const char* connection_path = profile) {
        auto message = dbus::method(bus, destination.c_str(), "/org/freedesktop/NetworkManager/SecretAgent",
            "org.freedesktop.NetworkManager.SecretAgent", "GetSecrets");
        check(sd_bus_message_append(message.get(), "a{sa{sv}}osasu", 3,
            "connection", 2, "id", "s", "test", "uuid", "s", identity.empty() ? uuid.c_str() : identity.c_str(),
            "802-11-wireless", 1, "ssid", "ay", 4, 't', 'e', 's', 't',
            "802-11-wireless-security", 1, "key-mgmt", "s", "wpa-psk",
            connection_path, "802-11-wireless-security", 0, 1u));
        send(std::move(message));
    }
    void updated() {
        check(sd_bus_emit_signal(bus, profile, "org.freedesktop.NetworkManager.Settings.Connection", "Updated", ""));
    }
    void confirmation() {
        auto message = dbus::method(bus, agent.c_str(), "/org/hyprworks/BluetoothAgent", "org.bluez.Agent1", "RequestConfirmation");
        check(sd_bus_message_append(message.get(), "ou", peripheral, 123456u));
        send(std::move(message));
    }
};

int main() {
    Daemon network(true), bluetooth(false);
    std::vector<Daemon*> peers{&network, &bluetooth};
    Connection connection;
    assert(connection.start(getenv("DBUS_SESSION_BUS_ADDRESS")));
    Connection secondary;
    std::vector<Connection*> clients{&connection};
    std::vector<Result> results;
    const auto until = [&](auto done) {
        const auto deadline = Clock::now() + 10s;
        while (!done()) {
            if (Clock::now() >= deadline) {
                std::cerr << "connectivity fixture deadline: " << connection.status().error << '\n';
                if (const auto snapshot = connection.snapshot())
                    std::cerr << snapshot->network.status.error << " / " << snapshot->bluetooth.status.error << '\n';
                std::abort();
            }
            for (auto* peer : peers) dbus::process(peer->bus, peer->error);
            for (auto* client : clients) {
                auto wait = client->prepare_wait();
                poll(&wait.fd, 1, wait.deadline && *wait.deadline <= Clock::now() ? 0 : 2);
                auto update = client->dispatch(wait);
                assert(client->status().phase != dbus::Phase::failed);
                for (auto& result : update.results) {
                    assert(client == &connection);
                    assert(std::ranges::find(results, result.id, &Result::id) == results.end());
                    results.push_back(std::move(result));
                }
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
    const auto network_agent = network.agent;
    assert(secondary.start(getenv("DBUS_SESSION_BUS_ADDRESS")));
    clients.push_back(&secondary);
    until([&] { return secondary.snapshot() && secondary.snapshot()->network.status.phase == Phase::ready; });
    assert(secondary.agent(Service::network, true));
    until([&] { return secondary.snapshot()->network.status.agent; });
    assert(network.registrations.size() == 2);
    secondary.stop(); clients.pop_back(); network.agent = network_agent;

    // A foreign peer cannot inject prompts; invalid answers leave the transaction pending.
    bluetooth.credentials(network.agent);
    until([&] { return !bluetooth.replies.empty(); });
    assert(sd_bus_message_is_method_error(bluetooth.replies.back().get(), SD_BUS_ERROR_ACCESS_DENIED));
    network.credentials(network.agent);
    until([&] { return network.replies.size() == 1; });
    assert(sd_bus_message_is_method_error(network.replies.back().get(), nullptr));
    network.replies.clear();
    const auto wifi_action = *connection.activate(original_device, original_profile);
    until([&] { return network.holding("ActivateConnection"); });
    network.credentials(network.agent, "another-profile");
    until([&] { return network.replies.size() == 1; });
    assert(sd_bus_message_is_method_error(network.replies.back().get(), nullptr));
    network.replies.clear();
    network.credentials(network.agent);
    until([&] { return connection.snapshot()->requests.size() == 1; });
    const auto prompt = connection.snapshot()->requests[0].id;
    assert(connection.snapshot()->requests[0].interaction == wifi_action);
    assert(!connection.respond(prompt, {}));
    assert(network.replies.empty());
    assert(connection.respond(prompt, {true, {}, {{"psk", "test-secret"}}}));
    until([&] { return !network.replies.empty(); });
    assert(!sd_bus_message_is_method_error(network.replies.back().get(), nullptr));
    assert(!connection.respond(prompt, {false, {}, {}}));

    // A read begun before acknowledgment cannot retire the retained activation.
    network.hold_objects = true; connection.refresh();
    until([&] { return network.holding("GetManagedObjects"); });
    auto activating = network.take("ActivateConnection"), early = network.take("GetManagedObjects");
    check(sd_bus_reply_method_return(activating.get(), "o", active_path));
    network.snapshot(early.get());
    network.hold_objects = false; network.active = true;
    until([&] { return completed(wifi_action) && !connection.snapshot()->network.active.empty(); });
    assert(connection.snapshot()->interactions.size() == 1 && connection.snapshot()->interactions[0].id == wifi_action);
    network.credentials(network.agent);
    until([&] { return connection.snapshot()->requests.size() == 1; });
    const auto retained_prompt = connection.snapshot()->requests[0].id;
    assert(connection.cancel(wifi_action));
    assert(!connection.respond(retained_prompt, {}));
    until([&] { return network.holding("DeactivateConnection") && network.replies.size() == 2; });
    assert(!connection.activate(original_device, original_profile));
    network.credentials(network.agent);
    until([&] { return network.replies.size() == 3; });
    assert(sd_bus_message_is_method_error(network.replies.back().get(), nullptr));
    auto deactivate = network.take("DeactivateConnection");
    check(sd_bus_reply_method_return(deactivate.get(), ""));
    network.active = false; connection.refresh();
    until([&] { return connection.snapshot()->interactions.empty() && connection.snapshot()->network.active.empty(); });

    // Cancellation before acknowledgment drains the late active connection once.
    const auto cancelled_activation = *connection.activate(original_device, original_profile);
    until([&] { return network.holding("ActivateConnection"); });
    network.credentials(network.agent);
    until([&] { return connection.snapshot()->requests.size() == 1; });
    const auto cancelled_prompt = connection.snapshot()->requests[0].id;
    assert(connection.cancel(cancelled_activation));
    until([&] { return completed(cancelled_activation) && network.replies.size() == 4; });
    assert(!connection.respond(cancelled_prompt, {}));
    network.credentials(network.agent);
    until([&] { return network.replies.size() == 5; });
    assert(sd_bus_message_is_method_error(network.replies.back().get(), nullptr));
    auto delayed_activation = network.take("ActivateConnection");
    check(sd_bus_reply_method_return(delayed_activation.get(), "o", active_path));
    until([&] { return network.holding("DeactivateConnection"); });
    deactivate = network.take("DeactivateConnection");
    check(sd_bus_reply_method_return(deactivate.get(), ""));

    // A new profile has its UUID before credential admission and daemon acknowledgment.
    WifiSettings wifi;
    wifi.ssid = "test"; wifi.security = "wpa-psk";
    std::uint64_t created = 0;
    until([&] { created = connection.connect_wifi(original_device, wifi).value_or(0); return created != 0; });
    until([&] { return network.holding("AddAndActivateConnection2") && connection.snapshot()->interactions.size() == 1; });
    auto create_call = network.take("AddAndActivateConnection2");
    const auto created_uuid = connection.snapshot()->interactions[0].uuid;
    check(sd_bus_message_enter_container(create_call.get(), 'a', "{sa{sv}}"));
    std::string sent_uuid;
    while (sd_bus_message_enter_container(create_call.get(), 'e', "sa{sv}") > 0) {
        const char* group;
        check(sd_bus_message_read(create_call.get(), "s", &group));
        if (std::string_view(group) != "connection") check(sd_bus_message_skip(create_call.get(), "a{sv}"));
        else {
            check(sd_bus_message_enter_container(create_call.get(), 'a', "{sv}"));
            while (sd_bus_message_enter_container(create_call.get(), 'e', "sv") > 0) {
                const char* key;
                check(sd_bus_message_read(create_call.get(), "s", &key));
                if (std::string_view(key) == "uuid") {
                    const char* value;
                    check(sd_bus_message_read(create_call.get(), "v", "s", &value)); sent_uuid = value;
                } else check(sd_bus_message_skip(create_call.get(), "v"));
                check(sd_bus_message_exit_container(create_call.get()));
            }
            check(sd_bus_message_exit_container(create_call.get()));
        }
        check(sd_bus_message_exit_container(create_call.get()));
    }
    assert(sent_uuid == created_uuid && created_uuid != network.uuid);
    network.credentials(network.agent, created_uuid, "/org/freedesktop/NetworkManager/Settings/2");
    until([&] { return connection.snapshot()->requests.size() == 1; });
    assert(connection.snapshot()->requests[0].interaction == created);
    assert(connection.cancel(created));
    check(sd_bus_reply_method_return(create_call.get(), "ooa{sv}", "/org/freedesktop/NetworkManager/Settings/2", active_path, 0));
    until([&] { return network.holding("DeactivateConnection") && completed(created); });
    deactivate = network.take("DeactivateConnection"); check(sd_bus_reply_method_return(deactivate.get(), ""));

    // Established connections return to daemon ownership when the interaction completes.
    std::uint64_t established = 0;
    until([&] { established = connection.activate(original_device, original_profile).value_or(0); return established != 0; });
    until([&] { return network.holding("ActivateConnection"); });
    auto establish_call = network.take("ActivateConnection");
    network.active = true; network.active_state = 2;
    check(sd_bus_reply_method_return(establish_call.get(), "o", active_path));
    until([&] { return completed(established) && connection.snapshot()->interactions.empty(); });
    assert(!connection.cancel(established) && !network.holding("DeactivateConnection"));
    network.active = false; connection.refresh();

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
    bluetooth.confirmation();
    until([&] { return connection.snapshot()->requests.size() == 1; });
    const auto old_prompt = connection.snapshot()->requests[0].id;
    assert(connection.cancel(pairing));
    until([&] { return completed(pairing) && bluetooth.replies.size() == 2; });
    assert(std::ranges::find(results, pairing, &Result::id)->outcome == ActionOutcome::cancelled);
    assert(sd_bus_message_is_method_error(bluetooth.replies.back().get(), nullptr));
    auto paired = bluetooth.take("Pair");
    check(sd_bus_reply_method_return(paired.get(), ""));
    assert(!connection.respond(old_prompt, {}));

    // Removal retires the old interaction; its late reply cannot touch a replacement.
    std::uint64_t retiring_pair = 0;
    until([&] { retiring_pair = connection.pair(original_bluetooth).value_or(0); return retiring_pair != 0; });
    until([&] { return bluetooth.holding("Pair"); });
    auto old_pair = bluetooth.take("Pair");
    bluetooth.confirmation();
    until([&] { return connection.snapshot()->requests.size() == 1; });
    const auto removed_prompt = connection.snapshot()->requests[0].id;
    check(sd_bus_emit_signal(bluetooth.bus, "/", objects, "InterfacesRemoved", "oas", peripheral, 1, "org.bluez.Device1"));
    check(sd_bus_emit_signal(bluetooth.bus, "/", objects, "InterfacesAdded", "oa{sa{sv}}", peripheral, 1, "org.bluez.Device1", 0));
    until([&] { return connection.snapshot()->bluetooth.devices[0].id != original_bluetooth; });
    until([&] { return completed(retiring_pair) && bluetooth.replies.size() == 3; });
    assert(!connection.pair(original_bluetooth));
    assert(!connection.respond(removed_prompt, {}));
    const auto replacement_device = connection.snapshot()->bluetooth.devices[0].id;
    assert(!connection.pair(replacement_device));
    bluetooth.confirmation();
    until([&] { return bluetooth.replies.size() == 4; });
    assert(sd_bus_message_is_method_error(bluetooth.replies.back().get(), nullptr));
    check(sd_bus_reply_method_return(old_pair.get(), ""));
    std::uint64_t replacement_pair = 0;
    until([&] { replacement_pair = connection.pair(replacement_device).value_or(0); return replacement_pair != 0; });
    until([&] { return bluetooth.holding("Pair"); });
    bluetooth.confirmation();
    until([&] { return connection.snapshot()->requests.size() == 1; });
    assert(connection.snapshot()->requests[0].interaction == replacement_pair);
    assert(connection.respond(connection.snapshot()->requests[0].id, {}));
    auto new_pair = bluetooth.take("Pair");
    check(sd_bus_reply_method_return(new_pair.get(), ""));
    until([&] { return completed(replacement_pair) && bluetooth.replies.size() == 5; });
    assert(!sd_bus_message_is_method_error(bluetooth.replies.back().get(), nullptr));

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
    network.credentials(network.agent);
    until([&] { return connection.snapshot()->requests.size() == 1; });
    const auto departed_prompt = connection.snapshot()->requests[0].id;
    check(sd_bus_release_name(network.bus, nm));
    until([&] { return completed(activation) && connection.snapshot()->network.status.phase == Phase::unavailable; });
    assert(!connection.respond(departed_prompt, {}));
    {
        Daemon replacement(true);
        peers.push_back(&replacement);
        until([&] { return ready() && connection.snapshot()->network.status.agent; });
        network.replies.clear();
        network.credentials(network.agent);
        until([&] { return network.replies.size() == 1; });
        assert(sd_bus_message_is_method_error(network.replies.back().get(), SD_BUS_ERROR_ACCESS_DENIED));
        check(sd_bus_release_name(replacement.bus, nm));
        until([&] { return connection.snapshot()->network.status.phase == Phase::unavailable; });
        peers.pop_back();
    }
    network.registrations.clear();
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

    // Transient profile reads preserve the published transaction and recover with delay.
    network.settings_failures = 1;
    network.updated();
    until([&] { return connection.snapshot()->network.status.phase == Phase::failed; });
    assert(connection.snapshot()->network.devices == retained);
    assert(connection.snapshot()->bluetooth.status.phase == Phase::ready);
    const auto retry_started = Clock::now();
    until(ready);
    assert(Clock::now() - retry_started >= 900ms);

    // Signals during failed reads preserve the retry budget; replacement resets it.
    network.failures = 4;
    const auto read_count = network.reads.size();
    network.updated();
    until([&] {
        return network.reads.size() == read_count + 4 && connection.snapshot()->network.status.phase == Phase::failed &&
            !connection.prepare_wait().deadline;
    });
    for (std::size_t i = read_count + 1; i < network.reads.size(); ++i)
        assert(network.reads[i] - network.reads[i - 1] >= 900ms);
    check(sd_bus_release_name(network.bus, nm));
    until([&] { return connection.snapshot()->network.status.phase == Phase::unavailable; });
    network.registrations.clear(); network.failures = 1;
    check(sd_bus_request_name(network.bus, nm, 0));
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
    connection.refresh();
    const auto failed_wait = connection.prepare_wait();
    assert(failed_wait.fd.fd < 0 && !failed_wait.deadline);
    connection.dispatch(failed_wait);
    assert(connection.status().phase == dbus::Phase::failed);
    assert(connection.start(getenv("DBUS_SESSION_BUS_ADDRESS")));
    until(ready);
    std::cout << "Connectivity: ownership, stale identities, credentials, discovery and operation lifetimes passed\n";
}
