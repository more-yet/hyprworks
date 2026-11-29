#pragma once

#include <hyprworks/action.hpp>
#include <hyprworks/dbus.hpp>
#include <array>
#include <utility>

namespace hyprworks::connectivity {

using Clock = std::chrono::steady_clock;
enum class Service { network, bluetooth };
enum class Phase { unavailable, synchronizing, ready, failed };
struct ServiceStatus {
    Phase phase = Phase::unavailable;
    std::string owner, error;
    bool agent = false;
    bool operator==(const ServiceStatus&) const = default;
};
struct Object {
    std::uint64_t id = 0;
    std::string path;
    bool operator==(const Object&) const = default;
};
struct NetworkDevice : Object {
    std::string interface, address;
    std::uint32_t type = 0, state = 0, reason = 0;
    bool managed = false;
    std::uint64_t active = 0, access_point = 0;
    std::vector<std::uint64_t> profiles, access_points;
    bool operator==(const NetworkDevice&) const = default;
};
struct AccessPoint : Object {
    std::string ssid, address;
    std::uint32_t flags = 0, wpa_flags = 0, rsn_flags = 0, frequency = 0;
    std::uint8_t strength = 0;
    bool operator==(const AccessPoint&) const = default;
};
struct WifiSettings {
    std::string name, ssid, security = "open", password;
    bool hidden = false, autoconnect = true;
    std::string eap = "peap", identity, anonymous_identity, domain, inner = "mschapv2";
    std::string ca_certificate, client_certificate, private_key;
    bool operator==(const WifiSettings&) const = default;
};
struct Profile : Object {
    std::string name, uuid, type;
    std::optional<WifiSettings> wifi;
    bool operator==(const Profile&) const = default;
};
struct ActiveConnection : Object {
    std::string name, uuid, type;
    std::uint64_t profile = 0;
    std::vector<std::uint64_t> devices;
    std::uint32_t state = 0;
    bool default_ipv4 = false, default_ipv6 = false;
    bool operator==(const ActiveConnection&) const = default;
};
struct Network {
    ServiceStatus status;
    bool enabled = false, wireless = false, wireless_hardware = false;
    std::uint32_t state = 0, connectivity = 0;
    std::uint64_t primary = 0;
    std::vector<NetworkDevice> devices;
    std::vector<AccessPoint> access_points;
    std::vector<Profile> profiles;
    std::vector<ActiveConnection> active;
    bool operator==(const Network&) const = default;
};
struct Adapter : Object {
    std::string name, address;
    bool powered = false, discovering = false, discoverable = false, pairable = false;
    bool discovery_owned = false;
    bool operator==(const Adapter&) const = default;
};
struct BluetoothDevice : Object {
    std::uint64_t adapter = 0;
    std::string name, address, icon;
    bool paired = false, connected = false, trusted = false, blocked = false, services_resolved = false;
    std::optional<std::int16_t> rssi;
    std::optional<std::uint8_t> battery;
    std::vector<std::string> uuids;
    bool operator==(const BluetoothDevice&) const = default;
};
struct Bluetooth {
    ServiceStatus status;
    std::vector<Adapter> adapters;
    std::vector<BluetoothDevice> devices;
    bool operator==(const Bluetooth&) const = default;
};
enum class RequestKind { secrets, pin, passkey, confirmation, authorization, service, display_pin, display_passkey };
struct Request {
    std::uint64_t id = 0, interaction = 0, object = 0;
    Service service = Service::network;
    RequestKind kind = RequestKind::secrets;
    std::string name, setting, uuid, value;
    std::vector<std::string> fields;
    std::uint32_t flags = 0, passkey = 0;
    std::uint16_t entered = 0;
    bool operator==(const Request&) const = default;
};
struct Interaction {
    std::uint64_t id = 0, object = 0;
    Service service = Service::network;
    std::string uuid, active;
    bool operator==(const Interaction&) const = default;
};
struct Snapshot {
    std::uint64_t revision = 0;
    Network network;
    Bluetooth bluetooth;
    std::vector<Request> requests;
    std::vector<Interaction> interactions;
    bool operator==(const Snapshot&) const = default;
};
struct Answer {
    bool accept = true;
    std::string value;
    std::vector<std::pair<std::string, std::string>> secrets;
};
struct Result : ActionResult {
    std::string path;
};
struct WaitSet {
    pollfd fd{-1, 0, 0};
    std::optional<Clock::time_point> deadline;
private:
    friend class Connection;
    dbus::WaitSet bus;
    std::uint64_t generation = 0;
};
struct Update {
    bool status_changed = false, snapshot_changed = false;
    std::vector<Result> results;
};

class Connection {
public:
    Connection();
    ~Connection();
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    std::expected<void, std::string> start(const std::string& address = {});
    std::vector<Result> stop() noexcept;
    const dbus::Status& status() const noexcept;
    std::shared_ptr<const Snapshot> snapshot() const noexcept;
    WaitSet prepare_wait();
    Update dispatch(const WaitSet& ready);
    void refresh();
    std::expected<void, std::string> agent(Service service, bool enabled);
    std::expected<void, std::string> respond(std::uint64_t request, const Answer& answer);
    std::expected<void, std::string> cancel(std::uint64_t action);
    std::expected<std::uint64_t, std::string> set_networking(bool enabled);
    std::expected<std::uint64_t, std::string> set_wireless(bool enabled);
    std::expected<std::uint64_t, std::string> scan(std::uint64_t device);
    std::expected<std::uint64_t, std::string> activate(std::uint64_t device, std::uint64_t profile, std::uint64_t access_point = 0);
    std::expected<std::uint64_t, std::string> connect_wifi(std::uint64_t device, const WifiSettings& settings, std::uint64_t access_point = 0);
    std::expected<std::uint64_t, std::string> update_wifi(std::uint64_t profile, const WifiSettings& settings);
    std::expected<std::uint64_t, std::string> deactivate(std::uint64_t active);
    std::expected<std::uint64_t, std::string> forget_network(std::uint64_t profile);
    std::expected<std::uint64_t, std::string> set_bluetooth_powered(std::uint64_t adapter, bool enabled);
    std::expected<std::uint64_t, std::string> set_trusted(std::uint64_t device, bool trusted);
    std::expected<std::uint64_t, std::string> discover(std::uint64_t adapter, std::chrono::seconds duration = std::chrono::seconds(30));
    std::expected<void, std::string> stop_discovery(std::uint64_t adapter);
    std::expected<std::uint64_t, std::string> pair(std::uint64_t device);
    std::expected<std::uint64_t, std::string> connect_bluetooth(std::uint64_t device);
    std::expected<std::uint64_t, std::string> disconnect_bluetooth(std::uint64_t device);
    std::expected<std::uint64_t, std::string> forget_bluetooth(std::uint64_t device);
private:
    struct State;
    std::unique_ptr<State> state_;
};

}
