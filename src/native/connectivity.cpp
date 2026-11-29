#include <hyprworks/connectivity.hpp>
#include <algorithm>
#include <cassert>
#include <map>
#include <pwd.h>
#include <stdexcept>
#include <unistd.h>

namespace hyprworks::connectivity {
namespace {

using dbus::Body;
using dbus::Value;
using namespace std::chrono_literals;
constexpr char nm[] = "org.freedesktop.NetworkManager";
constexpr char nm_path[] = "/org/freedesktop/NetworkManager";
constexpr char nm_agent[] = "/org/freedesktop/NetworkManager/SecretAgent";
constexpr char bluez[] = "org.bluez";
constexpr char bt_agent[] = "/org/hyprworks/BluetoothAgent";
constexpr char properties[] = "org.freedesktop.DBus.Properties";
constexpr char object_manager[] = "org.freedesktop.DBus.ObjectManager";
constexpr char secret_interface[] = "org.freedesktop.NetworkManager.SecretAgent";
constexpr char agent_interface[] = "org.bluez.Agent1";
constexpr std::size_t operation_limit = 16, request_limit = 8;

const Body& items(const Value& value) { return std::get<Body>(value.data); }
const std::string& string(const Value& value) { return std::get<std::string>(value.data); }
Value text(std::string value, const char* signature = "s") { return {signature, std::move(value)}; }
Value number(std::uint64_t value) { return {"u", value}; }
Value dictionary(std::initializer_list<std::pair<std::string, Value>> fields) {
    Body entries;
    for (const auto& [name, value] : fields) entries.push_back({"{sv}", Body{text(name), {"v", Body{value}}}});
    return {"a{sv}", std::move(entries)};
}
Value strings(const std::vector<std::string>& values) {
    Body result;
    for (const auto& value : values) result.push_back(text(value));
    return {"as", std::move(result)};
}
template<class T> T require(std::expected<T, std::string> result) {
    if (!result) throw std::runtime_error(result.error());
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}
template<class F> auto attempt(F operation) -> std::expected<std::invoke_result_t<F>, std::string> {
    try {
        if constexpr (std::is_void_v<std::invoke_result_t<F>>) { operation(); return {}; }
        else return operation();
    } catch (const std::exception& error) { return std::unexpected(error.what()); }
}
void signature(const Body& body, std::string_view expected) {
    for (const auto& value : body) {
        if (!expected.starts_with(value.signature)) throw std::runtime_error("unexpected connectivity reply signature");
        expected.remove_prefix(value.signature.size());
    }
    if (!expected.empty()) throw std::runtime_error("incomplete connectivity reply");
}
void bounded_text(std::string_view value, std::size_t limit = 4096) {
    if (value.size() > limit || value.contains('\0')) throw std::runtime_error("invalid connectivity text");
}
const Value* field(const Value& values, std::string_view name, std::string_view type) {
    for (const auto& entry : items(values)) {
        const auto& pair = items(entry);
        if (string(pair[0]) != name) continue;
        const auto& value = items(pair[1]).front();
        if (value.signature != type) throw std::runtime_error("invalid connectivity property: " + std::string(name));
        return &value;
    }
    return nullptr;
}
std::string text_field(const Value& values, std::string_view name, const char* type = "s") {
    const auto* value = field(values, name, type);
    if (!value) return {};
    const auto& result = string(*value);
    if (result.size() > 4096) throw std::runtime_error("connectivity property text exceeds 4096 bytes");
    return result;
}
std::uint32_t uint_field(const Value& values, std::string_view name, const char* type = "u") {
    const auto* value = field(values, name, type);
    return value ? static_cast<std::uint32_t>(std::get<std::uint64_t>(value->data)) : 0;
}
bool bool_field(const Value& values, std::string_view name) {
    const auto* value = field(values, name, "b");
    return value && std::get<bool>(value->data);
}
std::vector<std::string> string_fields(const Value& values, std::string_view name, const char* type = "as") {
    std::vector<std::string> result;
    if (const auto* value = field(values, name, type)) {
        if (items(*value).size() > 1024) throw std::runtime_error("connectivity property array exceeds 1024 entries");
        for (const auto& item : items(*value)) {
            if (string(item).size() > 4096) throw std::runtime_error("connectivity array text exceeds 4096 bytes");
            result.push_back(string(item));
        }
    }
    return result;
}
const Value* group(const Value& values, std::string_view name) {
    for (const auto& entry : items(values)) {
        const auto& pair = items(entry);
        if (string(pair[0]) == name) return &pair[1];
    }
    return nullptr;
}
void set_field(Value& values, std::string_view name, Value value) {
    auto& fields = std::get<Body>(values.data);
    const auto found = std::ranges::find_if(fields, [&](const auto& entry) { return string(items(entry)[0]) == name; });
    Value entry{"{sv}", Body{text(std::string(name)), {"v", Body{std::move(value)}}}};
    if (found == fields.end()) fields.push_back(std::move(entry));
    else *found = std::move(entry);
}
void set_group(Value& values, std::string_view name, Value value) {
    auto& fields = std::get<Body>(values.data);
    const auto found = std::ranges::find_if(fields, [&](const auto& entry) { return string(items(entry)[0]) == name; });
    Value entry{"{sa{sv}}", Body{text(std::string(name)), std::move(value)}};
    if (found == fields.end()) fields.push_back(std::move(entry));
    else *found = std::move(entry);
}
void erase_group(Value& values, std::string_view name) {
    std::erase_if(std::get<Body>(values.data), [&](const auto& entry) { return string(items(entry)[0]) == name; });
}
void settings_budget(const Value& value, std::size_t& nodes, std::size_t& bytes) {
    if (++nodes > 2048) throw std::runtime_error("connection settings exceed 2048 values");
    if (std::holds_alternative<dbus::FileDescriptor>(value.data)) throw std::runtime_error("connection settings contain a file descriptor");
    if (const auto* text = std::get_if<std::string>(&value.data)) {
        if (text->size() > 65536 - bytes) throw std::runtime_error("connection settings exceed 64 KiB");
        bytes += text->size();
    } else if (const auto* body = std::get_if<Body>(&value.data))
        for (const auto& child : *body) settings_budget(child, nodes, bytes);
}
std::string certificate(const Value& values, std::string_view key) {
    auto value = text_field(values, key, "ay");
    if (value.starts_with("file://") && value.ends_with('\0')) return value.substr(7, value.size() - 8);
    return {};
}
Profile read_profile(Object object, const Value& settings) {
    std::size_t nodes = 0, bytes = 0;
    settings_budget(settings, nodes, bytes);
    Profile profile;
    static_cast<Object&>(profile) = std::move(object);
    const auto* connection = group(settings, "connection");
    if (!connection) throw std::runtime_error("connection settings lack an identity");
    profile.name = text_field(*connection, "id");
    profile.uuid = text_field(*connection, "uuid");
    profile.type = text_field(*connection, "type");
    if (profile.uuid.empty()) throw std::runtime_error("connection settings lack a UUID");
    if (profile.type != "802-11-wireless") return profile;
    const auto* radio = group(settings, "802-11-wireless");
    if (!radio) throw std::runtime_error("wireless connection lacks wireless settings");
    WifiSettings wifi;
    wifi.name = profile.name; wifi.ssid = text_field(*radio, "ssid", "ay");
    if (wifi.ssid.size() > 32) throw std::runtime_error("wireless SSID exceeds 32 bytes");
    wifi.hidden = bool_field(*radio, "hidden");
    const auto* autoconnect = field(*connection, "autoconnect", "b");
    wifi.autoconnect = !autoconnect || std::get<bool>(autoconnect->data);
    if (const auto* security = group(settings, "802-11-wireless-security"))
        wifi.security = text_field(*security, "key-mgmt");
    if (const auto* eap = group(settings, "802-1x")) {
        const auto methods = string_fields(*eap, "eap");
        if (!methods.empty()) wifi.eap = methods.front();
        wifi.identity = text_field(*eap, "identity");
        wifi.anonymous_identity = text_field(*eap, "anonymous-identity");
        wifi.domain = text_field(*eap, "domain-suffix-match");
        wifi.inner = text_field(*eap, "phase2-auth");
        wifi.ca_certificate = certificate(*eap, "ca-cert");
        wifi.client_certificate = certificate(*eap, "client-cert");
        wifi.private_key = certificate(*eap, "private-key");
    }
    profile.wifi = std::move(wifi);
    return profile;
}
Value wifi_settings(const WifiSettings& wifi, const Value* previous = nullptr) {
    if (wifi.ssid.empty() || wifi.ssid.size() > 32) throw std::runtime_error("SSID requires 1–32 bytes");
    for (const auto* value : {&wifi.name, &wifi.security, &wifi.password, &wifi.eap, &wifi.identity,
        &wifi.anonymous_identity, &wifi.domain, &wifi.inner, &wifi.ca_certificate, &wifi.client_certificate, &wifi.private_key})
        bounded_text(*value);
    Value result = previous ? *previous : Value{"a{sa{sv}}", Body{}};
    Value connection = previous && group(*previous, "connection") ? *group(*previous, "connection") : dictionary({});
    set_field(connection, "id", text(wifi.name.empty() ? "Wi-Fi" : wifi.name));
    set_field(connection, "type", text("802-11-wireless"));
    set_field(connection, "autoconnect", {"b", wifi.autoconnect});
    if (!previous) {
        std::array<char, 16384> buffer{};
        passwd user{}, *found = nullptr;
        if (getpwuid_r(getuid(), &user, buffer.data(), buffer.size(), &found) || !found)
            throw std::runtime_error("cannot determine the desktop account");
        set_field(connection, "permissions", strings({"user:" + std::string(user.pw_name) + ":"}));
        set_group(result, "ipv4", dictionary({{"method", text("auto")}}));
        set_group(result, "ipv6", dictionary({{"method", text("auto")}}));
    }
    set_group(result, "connection", std::move(connection));
    Value radio = previous && group(*previous, "802-11-wireless") ? *group(*previous, "802-11-wireless") : dictionary({});
    set_field(radio, "ssid", text(wifi.ssid, "ay"));
    set_field(radio, "mode", text("infrastructure"));
    set_field(radio, "hidden", {"b", wifi.hidden});
    set_group(result, "802-11-wireless", std::move(radio));
    erase_group(result, "802-11-wireless-security"); erase_group(result, "802-1x");
    if (wifi.security == "open") return result;
    auto security = dictionary({{"key-mgmt", text(wifi.security)}});
    if (wifi.security == "wpa-psk" || wifi.security == "sae") {
        const bool hex = wifi.password.size() == 64 && std::ranges::all_of(wifi.password,
            [](unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); });
        if (!wifi.password.empty() && !(wifi.security == "wpa-psk" && hex) &&
            (wifi.password.size() < (wifi.security == "sae" ? 1u : 8u) || wifi.password.size() > 63))
            throw std::runtime_error("invalid personal Wi-Fi password");
        if (!wifi.password.empty()) set_field(security, "psk", text(wifi.password));
        set_field(security, "psk-flags", number(0));
    } else if (wifi.security == "wpa-eap") {
        if (wifi.eap != "peap" && wifi.eap != "ttls" && wifi.eap != "tls") throw std::runtime_error("unsupported EAP method");
        if (wifi.identity.empty() || wifi.domain.empty()) throw std::runtime_error("EAP identity and server domain are required");
        auto eap = dictionary({{"eap", strings({wifi.eap})}, {"identity", text(wifi.identity)},
            {"domain-suffix-match", text(wifi.domain)}, {"anonymous-identity", text(wifi.anonymous_identity)}});
        const auto add_certificate = [&](const char* key, const std::string& path) {
            if (path.empty() || path.front() != '/') throw std::runtime_error("certificate paths must be absolute");
            set_field(eap, key, text("file://" + path + '\0', "ay"));
        };
        if (wifi.ca_certificate.empty()) set_field(eap, "system-ca-certs", {"b", true});
        else add_certificate("ca-cert", wifi.ca_certificate);
        const char* password = "password";
        if (wifi.eap == "tls") {
            add_certificate("client-cert", wifi.client_certificate);
            add_certificate("private-key", wifi.private_key);
            password = "private-key-password";
        } else {
            if (wifi.inner != "pap" && wifi.inner != "mschapv2" && wifi.inner != "chap" && wifi.inner != "mschap" && wifi.inner != "gtc")
                throw std::runtime_error("unsupported inner authentication method");
            set_field(eap, "phase2-auth", text(wifi.inner));
        }
        if (!wifi.password.empty()) set_field(eap, password, text(wifi.password));
        set_field(eap, std::string(password) + "-flags", number(0));
        set_group(result, "802-1x", std::move(eap));
    } else if (wifi.security != "owe") throw std::runtime_error("unsupported Wi-Fi security");
    set_group(result, "802-11-wireless-security", std::move(security));
    return result;
}

using Ids = std::map<std::string, std::uint64_t>;
using Objects = std::map<std::string, const Value*>;
std::uint64_t resolve(const Ids& ids, const std::string& path) {
    const auto found = ids.find(path);
    return found == ids.end() ? 0 : found->second;
}
std::vector<std::uint64_t> resolve(const Ids& ids, const Value& values, const char* key) {
    std::vector<std::uint64_t> result;
    for (const auto& path : string_fields(values, key, "ao"))
        if (const auto id = resolve(ids, path)) result.push_back(id);
    return result;
}
template<class T> const T& object(const std::vector<T>& objects, const Ids& ids, std::uint64_t id) {
    const auto found = std::ranges::find(objects, id, &T::id);
    if (found == objects.end() || resolve(ids, found->path) != id) throw std::runtime_error("connectivity object is stale");
    return *found;
}
const char* service_name(Service service) { return service == Service::network ? nm : bluez; }
const char* cancelled(Service service) {
    return service == Service::network ? "org.freedesktop.NetworkManager.SecretAgent.Error.UserCanceled" : "org.bluez.Error.Canceled";
}

}

struct Connection::State {
    struct Daemon {
        std::string owner;
        Ids ids;
        std::uint64_t owner_call = 0, read = 0, epoch = 0, read_epoch = 0, agent_call = 0;
        bool wanted_agent = false, registering = false;
        std::optional<Clock::time_point> refresh_at, read_deadline;
    };
    struct Saved { Profile profile; Value settings; };
    struct Action {
        std::uint64_t id, call;
        Service service;
        std::string path, member;
        bool cancelled = false;
    };
    struct Pending {
        Request request;
        std::uint64_t call = 0;
        std::string path;
        Clock::time_point deadline;
    };
    struct Discovery {
        std::uint64_t adapter = 0, stop = 0;
        bool starting = true;
        Clock::time_point deadline;
    };
    dbus::Connection bus;
    dbus::Status status;
    Snapshot data;
    std::shared_ptr<const Snapshot> published;
    std::array<Daemon, 2> daemons;
    std::map<std::string, Saved> profiles;
    std::optional<Network> pending_network;
    std::vector<std::string> profile_queue;
    std::string reading_profile;
    std::vector<Action> actions;
    std::vector<Pending> requests;
    std::vector<Result> results;
    std::vector<Discovery> discoveries;
    std::uint64_t next_id = 0, generation = 0;
    bool changed = false;

    State() { actions.reserve(operation_limit); results.reserve(operation_limit); requests.reserve(request_limit); discoveries.reserve(32); }
    Daemon& daemon(Service service) { return daemons[static_cast<std::size_t>(service)]; }
    ServiceStatus& service_status(Service service) { return service == Service::network ? data.network.status : data.bluetooth.status; }
    std::uint64_t identity() {
        if (next_id == UINT64_MAX) throw std::runtime_error("connectivity identities exhausted");
        return ++next_id;
    }
    void invalidate(Service service) {
        auto& peer = daemon(service);
        ++peer.epoch;
        if (!peer.owner.empty() && !peer.refresh_at) peer.refresh_at = Clock::now() + 50ms;
    }
    std::uint64_t call(Service service, std::string path, std::string interface, std::string member, Body arguments = {}, bool interactive = false) {
        const auto& owner = daemon(service).owner;
        if (owner.empty()) throw std::runtime_error("connectivity service is unavailable");
        return require(bus.call({owner, std::move(path), std::move(interface), std::move(member),
            std::move(arguments), interactive ? 120s : 10s, interactive}));
    }
    std::uint64_t action(Service service, std::string path, std::string interface, std::string member, Body arguments = {}) {
        if (status.phase != dbus::Phase::ready || service_status(service).phase != Phase::ready)
            throw std::runtime_error("connectivity service is not ready");
        if (actions.size() + results.size() == operation_limit) throw std::runtime_error("connectivity action limit reached");
        Action action{identity(), 0, service, std::move(path), std::move(member)};
        action.call = call(service, action.path, std::move(interface), action.member, std::move(arguments), true);
        const auto id = action.id;
        actions.push_back(std::move(action));
        return id;
    }
    void retire(std::size_t index, bool reply = true) {
        auto& pending = requests[index];
        if (reply && pending.call) (void)bus.error(pending.call, cancelled(pending.request.service), "Request cancelled");
        requests.erase(requests.begin() + static_cast<std::ptrdiff_t>(index));
        changed = true;
    }
    void discard_read(Service service) {
        auto& peer = daemon(service);
        if (peer.read) (void)bus.cancel(std::exchange(peer.read, 0));
        peer.read_deadline.reset();
        if (service == Service::network) {
            pending_network.reset(); profile_queue.clear(); reading_profile.clear();
        }
    }
    void reset(Service service, std::string owner) {
        auto& peer = daemon(service);
        discard_read(service);
        for (auto id : {peer.owner_call, peer.agent_call}) if (id) (void)bus.cancel(id);
        for (std::size_t i = actions.size(); i-- > 0;) if (actions[i].service == service) {
            (void)bus.cancel(actions[i].call);
            results.push_back({{actions[i].id, ActionOutcome::failed, true, "Connectivity service changed"}, {}});
            actions.erase(actions.begin() + static_cast<std::ptrdiff_t>(i));
        }
        for (std::size_t i = requests.size(); i-- > 0;) if (requests[i].request.service == service) retire(i);
        const bool wanted = peer.wanted_agent;
        peer = {}; peer.wanted_agent = wanted; peer.owner = std::move(owner);
        if (service == Service::network) {
            data.network = {}; profiles.clear();
        } else {
            for (const auto& scan : discoveries) if (scan.stop) (void)bus.cancel(scan.stop);
            discoveries.clear(); data.bluetooth = {};
        }
        service_status(service) = {peer.owner.empty() ? Phase::unavailable : Phase::synchronizing, peer.owner, {}, false};
        if (!peer.owner.empty()) peer.refresh_at = Clock::now();
        changed = true;
    }
    void publish() {
        if (!changed) return;
        data.requests.clear();
        for (const auto& pending : requests) data.requests.push_back(pending.request);
        for (auto& adapter : data.bluetooth.adapters)
            adapter.discovery_owned = std::ranges::find(discoveries, adapter.id, &Discovery::adapter) != discoveries.end();
        if (!published || data != *published) {
            if (data.revision == UINT64_MAX) throw std::runtime_error("connectivity snapshot revisions exhausted");
            ++data.revision; published = std::make_shared<const Snapshot>(data);
        }
        changed = false;
    }
    void sync_agent(Service service) {
        auto& peer = daemon(service);
        if (peer.owner.empty() || peer.agent_call || peer.wanted_agent == service_status(service).agent) return;
        peer.registering = peer.wanted_agent;
        if (service == Service::network)
            peer.agent_call = call(service, std::string(nm_path) + "/AgentManager", std::string(nm) + ".AgentManager",
                peer.registering ? "Register" : "Unregister", peer.registering ? Body{text("org.hyprworks.connectivity")} : Body{});
        else
            peer.agent_call = call(service, "/org/bluez", "org.bluez.AgentManager1",
                peer.registering ? "RegisterAgent" : "UnregisterAgent",
                peer.registering ? Body{text(bt_agent, "o"), text("KeyboardDisplay")} : Body{text(bt_agent, "o")});
    }
    void read_objects(Service service, const Value& value);
    void read_next_profile();
    void event(const dbus::Event& event);
    void agent_method(const dbus::Event& event);
    void complete(const dbus::Event& event, std::size_t index);
    void advance();
};

void Connection::State::read_objects(Service service, const Value& value) {
    if (items(value).size() > 2048) throw std::runtime_error("connectivity object limit reached (2048)");
    auto& peer = daemon(service);
    Objects objects;
    Ids ids;
    for (const auto& entry : items(value)) {
        const auto& pair = items(entry);
        const auto& path = string(pair[0]);
        if (path.size() > 1024) throw std::runtime_error("connectivity object path exceeds 1024 bytes");
        const auto& interfaces = pair[1];
        const bool relevant = service == Service::network ?
            group(interfaces, nm) || group(interfaces, "org.freedesktop.NetworkManager.Device") ||
            group(interfaces, "org.freedesktop.NetworkManager.AccessPoint") ||
            group(interfaces, "org.freedesktop.NetworkManager.Settings.Connection") ||
            group(interfaces, "org.freedesktop.NetworkManager.Connection.Active") :
            group(interfaces, "org.bluez.Adapter1") || group(interfaces, "org.bluez.Device1");
        if (!relevant || objects.contains(path)) continue;
        objects.emplace(path, &interfaces);
        const auto previous = resolve(peer.ids, path);
        ids.emplace(path, previous ? previous : identity());
    }
    if (service == Service::network) {
        Network next;
        next.status = service_status(service);
        for (const auto& [path, interfaces] : objects) {
            if (const auto* props = group(*interfaces, nm)) {
                next.enabled = bool_field(*props, "NetworkingEnabled");
                next.wireless = bool_field(*props, "WirelessEnabled");
                next.wireless_hardware = bool_field(*props, "WirelessHardwareEnabled");
                next.state = uint_field(*props, "State");
                next.connectivity = uint_field(*props, "Connectivity");
                next.primary = resolve(ids, text_field(*props, "PrimaryConnection", "o"));
            }
            if (const auto* props = group(*interfaces, "org.freedesktop.NetworkManager.Device")) {
                if (next.devices.size() == 128) throw std::runtime_error("network device limit reached (128)");
                NetworkDevice device;
                static_cast<Object&>(device) = {ids.at(path), path};
                device.interface = text_field(*props, "Interface"); device.address = text_field(*props, "HwAddress");
                device.type = uint_field(*props, "DeviceType"); device.state = uint_field(*props, "State");
                device.managed = bool_field(*props, "Managed");
                if (const auto* reason = field(*props, "StateReason", "(uu)"))
                    device.reason = static_cast<std::uint32_t>(std::get<std::uint64_t>(items(*reason)[1].data));
                device.active = resolve(ids, text_field(*props, "ActiveConnection", "o"));
                device.profiles = resolve(ids, *props, "AvailableConnections");
                if (const auto* radio = group(*interfaces, "org.freedesktop.NetworkManager.Device.Wireless")) {
                    device.access_point = resolve(ids, text_field(*radio, "ActiveAccessPoint", "o"));
                    device.access_points = resolve(ids, *radio, "AccessPoints");
                }
                next.devices.push_back(std::move(device));
            }
            if (const auto* props = group(*interfaces, "org.freedesktop.NetworkManager.AccessPoint")) {
                if (next.access_points.size() == 1024) throw std::runtime_error("access point limit reached (1024)");
                AccessPoint ap;
                static_cast<Object&>(ap) = {ids.at(path), path};
                ap.ssid = text_field(*props, "Ssid", "ay");
                if (ap.ssid.size() > 32) throw std::runtime_error("wireless SSID exceeds 32 bytes");
                ap.address = text_field(*props, "HwAddress"); ap.frequency = uint_field(*props, "Frequency");
                ap.flags = uint_field(*props, "Flags"); ap.wpa_flags = uint_field(*props, "WpaFlags"); ap.rsn_flags = uint_field(*props, "RsnFlags");
                const auto strength = uint_field(*props, "Strength", "y");
                if (strength > 100) throw std::runtime_error("invalid wireless signal strength");
                ap.strength = static_cast<std::uint8_t>(strength);
                next.access_points.push_back(std::move(ap));
            }
            if (const auto* props = group(*interfaces, "org.freedesktop.NetworkManager.Connection.Active")) {
                if (next.active.size() == 128) throw std::runtime_error("active connection limit reached (128)");
                ActiveConnection active;
                static_cast<Object&>(active) = {ids.at(path), path};
                active.name = text_field(*props, "Id"); active.uuid = text_field(*props, "Uuid"); active.type = text_field(*props, "Type");
                active.profile = resolve(ids, text_field(*props, "Connection", "o")); active.devices = resolve(ids, *props, "Devices");
                active.state = uint_field(*props, "State"); active.default_ipv4 = bool_field(*props, "Default");
                active.default_ipv6 = bool_field(*props, "Default6");
                next.active.push_back(std::move(active));
            }
        }
        profile_queue.clear();
        for (const auto& [path, interfaces] : objects) if (group(*interfaces, "org.freedesktop.NetworkManager.Settings.Connection")) {
            if (next.profiles.size() + profile_queue.size() == 256) throw std::runtime_error("saved connection limit reached (256)");
            const auto cached = profiles.find(path);
            if (cached != profiles.end() && cached->second.profile.id == ids.at(path)) next.profiles.push_back(cached->second.profile);
            else profile_queue.push_back(path);
        }
        std::erase_if(profiles, [&](const auto& entry) { return !ids.contains(entry.first); });
        pending_network = std::move(next);
    } else {
        Bluetooth next;
        next.status = service_status(service); next.status.phase = Phase::ready; next.status.error.clear();
        for (const auto& [path, interfaces] : objects) {
            if (const auto* props = group(*interfaces, "org.bluez.Adapter1")) {
                if (next.adapters.size() == 32) throw std::runtime_error("Bluetooth adapter limit reached (32)");
                Adapter adapter;
                static_cast<Object&>(adapter) = {ids.at(path), path};
                adapter.name = text_field(*props, "Alias"); adapter.address = text_field(*props, "Address");
                adapter.powered = bool_field(*props, "Powered"); adapter.discovering = bool_field(*props, "Discovering");
                adapter.discoverable = bool_field(*props, "Discoverable"); adapter.pairable = bool_field(*props, "Pairable");
                next.adapters.push_back(std::move(adapter));
            }
            if (const auto* props = group(*interfaces, "org.bluez.Device1")) {
                if (next.devices.size() == 1024) throw std::runtime_error("Bluetooth device limit reached (1024)");
                BluetoothDevice device;
                static_cast<Object&>(device) = {ids.at(path), path};
                device.adapter = resolve(ids, text_field(*props, "Adapter", "o")); device.name = text_field(*props, "Alias");
                device.address = text_field(*props, "Address"); device.icon = text_field(*props, "Icon");
                device.connected = bool_field(*props, "Connected"); device.paired = bool_field(*props, "Paired");
                device.trusted = bool_field(*props, "Trusted"); device.blocked = bool_field(*props, "Blocked");
                device.services_resolved = bool_field(*props, "ServicesResolved"); device.uuids = string_fields(*props, "UUIDs");
                if (const auto* rssi = field(*props, "RSSI", "n")) device.rssi = static_cast<std::int16_t>(std::get<std::int64_t>(rssi->data));
                if (const auto* battery = group(*interfaces, "org.bluez.Battery1")) {
                    const auto percentage = uint_field(*battery, "Percentage", "y");
                    if (percentage > 100) throw std::runtime_error("invalid Bluetooth battery percentage");
                    device.battery = static_cast<std::uint8_t>(percentage);
                }
                next.devices.push_back(std::move(device));
            }
        }
        data.bluetooth = std::move(next); peer.read_deadline.reset(); changed = true;
    }
    peer.ids = std::move(ids);
    for (std::size_t i = requests.size(); i-- > 0;) {
        const auto& request = requests[i];
        if (request.request.service == service && request.request.object &&
            resolve(peer.ids, request.path) != request.request.object) retire(i);
    }
    if (service == Service::network) read_next_profile();
}

void Connection::State::read_next_profile() {
    auto& peer = daemon(Service::network);
    assert(pending_network);
    if (!profile_queue.empty()) {
        reading_profile = std::move(profile_queue.back()); profile_queue.pop_back();
        peer.read = call(Service::network, reading_profile, std::string(nm) + ".Settings.Connection", "GetSettings");
        return;
    }
    std::ranges::sort(pending_network->profiles, {}, &Profile::path);
    pending_network->status = service_status(Service::network);
    pending_network->status.phase = Phase::ready;
    data.network = std::move(*pending_network); pending_network.reset(); reading_profile.clear();
    peer.read_deadline.reset(); changed = true;
}

void Connection::State::complete(const dbus::Event& event, std::size_t index) {
    const auto action = std::move(actions[index]);
    actions.erase(actions.begin() + static_cast<std::ptrdiff_t>(index));
    const bool uncertain = event.error_name == "org.freedesktop.DBus.Error.NoReply" ||
        event.error_name == "org.freedesktop.DBus.Error.Timeout" || event.error_name == "org.freedesktop.DBus.Error.Disconnected";
    Result result{{action.id, event.error.empty() ? ActionOutcome::acknowledged : uncertain ? ActionOutcome::failed : ActionOutcome::rejected,
        event.error.empty() || uncertain, event.error}, {}};
    if (event.error.empty()) {
        try {
            if (action.member == "ActivateConnection") { signature(event.arguments, "o"); result.path = string(event.arguments[0]); }
            else if (action.member == "AddAndActivateConnection2") { signature(event.arguments, "ooa{sv}"); result.path = string(event.arguments[1]); }
            else if (action.member == "Update2") signature(event.arguments, "a{sv}");
            else signature(event.arguments, "");
        } catch (const std::exception& error) {
            result.outcome = ActionOutcome::failed; result.may_have_executed = true; result.error = error.what();
        }
    }
    results.push_back(std::move(result));
    if (action.cancelled) results.back().outcome = ActionOutcome::cancelled;
    if (action.member == "Pair") {
        for (std::size_t i = requests.size(); i-- > 0;)
            if (requests[i].request.service == Service::bluetooth && requests[i].path == action.path) retire(i);
    }
    if (action.member == "StartDiscovery") {
        const auto id = resolve(daemon(Service::bluetooth).ids, action.path);
        const auto found = std::ranges::find(discoveries, id, &Discovery::adapter);
        if (found != discoveries.end()) {
            if (event.error.empty() || uncertain) {
                found->starting = false;
                if (uncertain) found->deadline = Clock::now();
            } else discoveries.erase(found);
        }
    }
    invalidate(action.service); changed = true;
}

void Connection::State::event(const dbus::Event& event) {
    if (event.kind == dbus::EventKind::method) {
        try { agent_method(event); }
        catch (const std::exception& error) { (void)bus.error(event.id, "org.freedesktop.DBus.Error.InvalidArgs", error.what()); }
        return;
    }
    if (event.kind == dbus::EventKind::expired || event.kind == dbus::EventKind::peer_gone) {
        for (std::size_t i = requests.size(); i-- > 0;) if (requests[i].call == event.id) retire(i, false);
        return;
    }
    if (event.kind == dbus::EventKind::signal) {
        if (event.sender == "org.freedesktop.DBus" && event.interface == "org.freedesktop.DBus" && event.member == "NameOwnerChanged") {
            signature(event.arguments, "sss");
            for (const auto service : {Service::network, Service::bluetooth})
                if (string(event.arguments[0]) == service_name(service)) reset(service, string(event.arguments[2]));
            return;
        }
        for (const auto service : {Service::network, Service::bluetooth}) {
            auto& peer = daemon(service);
            if (peer.owner.empty() || event.sender != peer.owner) continue;
            if (event.interface == object_manager && event.member == "InterfacesRemoved") {
                signature(event.arguments, "oas");
                // Object identities are retired immediately, including remove/readd in one read batch.
                const auto& path = string(event.arguments[0]);
                bool retired = false;
                for (const auto& interface : items(event.arguments[1])) {
                    const auto& name = string(interface);
                    retired |= name == "org.bluez.Device1" || name == "org.bluez.Adapter1" ||
                        name == "org.freedesktop.NetworkManager.Device" || name == "org.freedesktop.NetworkManager.AccessPoint" ||
                        name == "org.freedesktop.NetworkManager.Settings.Connection" || name == "org.freedesktop.NetworkManager.Connection.Active";
                }
                if (retired) {
                    peer.ids.erase(path);
                    if (service == Service::network) profiles.erase(path);
                    for (std::size_t i = requests.size(); i-- > 0;)
                        if (requests[i].request.service == service && requests[i].path == path) retire(i);
                }
            } else if (service == Service::network && event.interface == "org.freedesktop.NetworkManager.Settings.Connection" &&
                (event.member == "Updated" || event.member == "Removed")) {
                profiles.erase(event.path); peer.ids.erase(event.path);
            } else if (event.interface != properties && event.interface != object_manager) continue;
            invalidate(service);
        }
        return;
    }
    if (event.kind != dbus::EventKind::reply) return;
    for (const auto service : {Service::network, Service::bluetooth}) {
        auto& peer = daemon(service);
        if (event.id == peer.owner_call) {
            peer.owner_call = 0;
            if (!event.error.empty()) reset(service, {});
            else { signature(event.arguments, "s"); reset(service, string(event.arguments[0])); }
            return;
        }
        if (event.id == peer.agent_call) {
            peer.agent_call = 0;
            auto& status = service_status(service);
            status.agent = event.error.empty() && peer.registering;
            if (!event.error.empty()) {
                status.error = event.error; peer.wanted_agent = false;
                for (std::size_t i = requests.size(); i-- > 0;) if (requests[i].request.service == service) retire(i);
            }
            changed = true; sync_agent(service);
            return;
        }
        if (event.id == peer.read) {
            peer.read = 0;
            try {
                if (peer.read_epoch != peer.epoch) {
                    discard_read(service);
                    if (!peer.refresh_at) peer.refresh_at = Clock::now() + 50ms;
                    return;
                }
                if (service == Service::network && !reading_profile.empty()) {
                    if (event.error.empty()) {
                        signature(event.arguments, "a{sa{sv}}");
                        auto profile = read_profile({peer.ids.at(reading_profile), reading_profile}, event.arguments[0]);
                        pending_network->profiles.push_back(profile);
                        profiles.insert_or_assign(reading_profile, Saved{std::move(profile), event.arguments[0]});
                    }
                    reading_profile.clear(); read_next_profile();
                } else {
                    if (!event.error.empty()) throw std::runtime_error(event.error);
                    signature(event.arguments, "a{oa{sa{sv}}}");
                    service_status(service).error.clear();
                    read_objects(service, event.arguments[0]);
                }
            } catch (const std::exception& error) {
                service_status(service).phase = Phase::failed; service_status(service).error = error.what();
                discard_read(service);
                changed = true;
            }
            return;
        }
    }
    const auto scan = std::ranges::find(discoveries, event.id, &Discovery::stop);
    if (scan != discoveries.end()) {
        // Closing the bus releases discovery even when BlueZ cannot acknowledge StopDiscovery.
        if (!event.error.empty() && event.error_name != "org.bluez.Error.NotReady" && event.error_name != "org.bluez.Error.DoesNotExist")
            throw std::runtime_error("cannot release Bluetooth discovery: " + event.error);
        discoveries.erase(scan); changed = true; return;
    }
    const auto action = std::ranges::find(actions, event.id, &Action::call);
    if (action != actions.end()) complete(event, static_cast<std::size_t>(action - actions.begin()));
}

void Connection::State::advance() {
    const auto now = Clock::now();
    for (const auto service : {Service::network, Service::bluetooth}) {
        auto& peer = daemon(service);
        if (peer.read_deadline && now >= *peer.read_deadline) {
            discard_read(service); peer.refresh_at.reset();
            service_status(service).phase = Phase::failed;
            service_status(service).error = "Connectivity synchronization timed out"; changed = true;
        }
        if (peer.refresh_at && now >= *peer.refresh_at && !peer.read) {
            peer.refresh_at.reset(); peer.read_epoch = peer.epoch;
            peer.read = call(service, service == Service::network ? "/org/freedesktop" : "/", object_manager, "GetManagedObjects");
            peer.read_deadline = now + 15s;
        }
        sync_agent(service);
    }
    for (auto& scan : discoveries) {
        if (scan.starting || scan.stop || now < scan.deadline) continue;
        const auto& peer = daemon(Service::bluetooth);
        const auto found = std::ranges::find(data.bluetooth.adapters, scan.adapter, &Adapter::id);
        if (found == data.bluetooth.adapters.end() || resolve(peer.ids, found->path) != scan.adapter) continue;
        scan.stop = call(Service::bluetooth, found->path, "org.bluez.Adapter1", "StopDiscovery");
    }
    std::erase_if(discoveries, [&](const auto& scan) {
        const auto& peer = daemon(Service::bluetooth);
        const auto found = std::ranges::find(data.bluetooth.adapters, scan.adapter, &Adapter::id);
        const bool gone = found == data.bluetooth.adapters.end() || resolve(peer.ids, found->path) != scan.adapter;
        if (gone && scan.stop) (void)bus.cancel(scan.stop);
        changed |= gone;
        return gone;
    });
    for (std::size_t i = requests.size(); i-- > 0;) if (now >= requests[i].deadline) retire(i);
}

Connection::Connection() : state_(std::make_unique<State>()) {}
Connection::~Connection() { stop(); }
const dbus::Status& Connection::status() const noexcept { return state_->status; }
std::shared_ptr<const Snapshot> Connection::snapshot() const noexcept { return state_->published; }

std::vector<Result> Connection::stop() noexcept {
    auto& state = *state_;
    for (const auto& action : state.actions) state.results.push_back({{action.id, ActionOutcome::cancelled, true, {}}, {}});
    state.actions.clear(); state.requests.clear(); state.discoveries.clear();
    state.bus.stop(); state.status = {}; state.daemons = {};
    state.profiles.clear(); state.pending_network.reset(); state.profile_queue.clear(); state.reading_profile.clear();
    state.data = {}; state.published.reset(); state.changed = false; ++state.generation;
    auto result = std::move(state.results);
    return result;
}

std::expected<void, std::string> Connection::start(const std::string& address) {
    auto& state = *state_;
    if (!state.actions.empty() || !state.results.empty()) return std::unexpected("connectivity operations await completion");
    stop();
    const auto started = attempt([&] {
        state.results.reserve(operation_limit);
        require(state.bus.start(true, address));
        state.status = state.bus.status(); state.changed = true;
        for (const auto service : {Service::network, Service::bluetooth}) {
            const std::string name = service_name(service);
            require(state.bus.subscribe("type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='" + name + "'"));
            require(state.bus.subscribe("type='signal',sender='" + name + "'"));
            state.daemon(service).owner_call = require(state.bus.call({"org.freedesktop.DBus", "/org/freedesktop/DBus",
                "org.freedesktop.DBus", "GetNameOwner", {text(name)}, 5s}));
        }
        require(state.bus.export_interface(nm_agent, secret_interface,
            {{"GetSecrets", "a{sa{sv}}osasu", "a{sa{sv}}"}, {"CancelGetSecrets", "os", ""},
             {"SaveSecrets", "a{sa{sv}}o", ""}, {"DeleteSecrets", "a{sa{sv}}o", ""}}, {}, {}, 120s));
        require(state.bus.export_interface(bt_agent, agent_interface,
            {{"Release", "", ""}, {"Cancel", "", ""}, {"RequestPinCode", "o", "s"}, {"RequestPasskey", "o", "u"},
             {"DisplayPinCode", "os", ""}, {"DisplayPasskey", "ouq", ""}, {"RequestConfirmation", "ou", ""},
             {"RequestAuthorization", "o", ""}, {"AuthorizeService", "os", ""}}, {}, {}, 120s));
    });
    if (!started) { stop(); state.status = {dbus::Phase::failed, started.error()}; }
    return started;
}

WaitSet Connection::prepare_wait() {
    auto& state = *state_;
    WaitSet wait;
    wait.generation = ++state.generation; wait.bus = state.bus.prepare_wait();
    wait.fd = wait.bus.fd; wait.deadline = wait.bus.deadline;
    const auto due = [&](Clock::time_point at) { if (!wait.deadline || at < *wait.deadline) wait.deadline = at; };
    for (const auto& peer : state.daemons) {
        if (!peer.read && peer.refresh_at) due(*peer.refresh_at);
        if (peer.read_deadline) due(*peer.read_deadline);
    }
    for (const auto& scan : state.discoveries) if (!scan.starting && !scan.stop) due(scan.deadline);
    for (const auto& request : state.requests) due(request.deadline);
    if (state.changed || !state.results.empty()) due(Clock::time_point::min());
    return wait;
}

Update Connection::dispatch(const WaitSet& ready) {
    auto& state = *state_;
    if (ready.generation != state.generation) return {};
    if (state.status.phase == dbus::Phase::stopped || state.status.phase == dbus::Phase::failed) return {};
    ++state.generation;
    const auto before = state.status;
    const auto revision = state.published ? state.published->revision : 0;
    try {
        auto wait = ready.bus; wait.fd.revents = ready.fd.revents;
        auto update = state.bus.dispatch(wait);
        state.status = state.bus.status();
        if (state.status.phase == dbus::Phase::failed) throw std::runtime_error(state.status.error);
        for (const auto& event : update.events) state.event(event);
        if (state.status.phase == dbus::Phase::ready) state.advance();
        state.publish();
    } catch (const std::exception& error) {
        const auto completed_count = state.results.size();
        auto completed = stop();
        for (std::size_t i = completed_count; i < completed.size(); ++i) {
            completed[i].outcome = ActionOutcome::failed; completed[i].error = error.what();
        }
        state.results = std::move(completed);
        state.status = {dbus::Phase::failed, error.what()};
    }
    auto results = std::move(state.results); state.results.clear(); state.results.reserve(operation_limit);
    return {before != state.status, revision != (state.published ? state.published->revision : 0), std::move(results)};
}

void Connection::refresh() {
    for (const auto service : {Service::network, Service::bluetooth}) state_->invalidate(service);
}

void Connection::State::agent_method(const dbus::Event& event) {
    const auto service = event.interface == secret_interface ? Service::network : Service::bluetooth;
    auto& peer = daemon(service);
    if (peer.owner.empty() || event.sender != peer.owner) {
        require(bus.error(event.id, "org.freedesktop.DBus.Error.AccessDenied", "Unexpected connectivity agent caller"));
        return;
    }
    const auto& args = event.arguments;
    if (event.member == "Release" || event.member == "Cancel" || event.member == "CancelGetSecrets") {
        for (std::size_t i = requests.size(); i-- > 0;) {
            const auto& request = requests[i];
            if (request.request.service == service && (event.member != "CancelGetSecrets" ||
                (request.path == string(args[0]) && request.request.setting == string(args[1])))) retire(i);
        }
        if (event.member == "Release") {
            peer.wanted_agent = false; service_status(service).agent = false; changed = true;
        }
        require(bus.reply(event.id, {}));
        return;
    }
    if (event.member == "DeleteSecrets") { require(bus.reply(event.id, {})); return; }
    if (event.member == "SaveSecrets") {
        require(bus.error(event.id, "org.freedesktop.NetworkManager.SecretAgent.Error.Failed", "Store credentials through NetworkManager"));
        return;
    }
    if (!peer.wanted_agent) {
        require(bus.error(event.id, service == Service::network ? "org.freedesktop.NetworkManager.SecretAgent.Error.NoSecrets" :
            "org.bluez.Error.Rejected", "Connectivity agent is unavailable"));
        return;
    }
    Pending pending;
    pending.call = event.id; pending.deadline = Clock::now() + 120s;
    auto& request = pending.request;
    request.id = identity(); request.service = service;
    if (service == Service::network) {
        request.flags = static_cast<std::uint32_t>(std::get<std::uint64_t>(args[4].data));
        if (!(request.flags & 1)) {
            require(bus.error(event.id, "org.freedesktop.NetworkManager.SecretAgent.Error.NoSecrets", "Interaction is required"));
            return;
        }
        pending.path = string(args[1]); request.setting = string(args[2]);
        bounded_text(pending.path, 1024); bounded_text(request.setting, 255);
        request.object = resolve(peer.ids, pending.path);
        if (const auto* connection = group(args[0], "connection")) {
            request.name = text_field(*connection, "id"); request.uuid = text_field(*connection, "uuid");
        }
        const auto* setting = group(args[0], request.setting);
        if (!setting) throw std::runtime_error("credential request lacks the requested setting");
        if (request.setting == "802-11-wireless-security") {
            const auto method = text_field(*setting, "key-mgmt");
            if (method == "wpa-psk" || method == "sae") request.fields.push_back("psk");
        } else if (request.setting == "802-1x") {
            const auto eap = string_fields(*setting, "eap");
            request.fields.push_back(!eap.empty() && eap.front() == "tls" ? "private-key-password" : "password");
        }
        if (request.fields.empty()) {
            require(bus.error(event.id, "org.freedesktop.NetworkManager.SecretAgent.Error.NoSecrets", "Unsupported credential setting"));
            return;
        }
    } else {
        pending.path = string(args[0]); request.object = resolve(peer.ids, pending.path);
        const auto& device = object(data.bluetooth.devices, peer.ids, request.object);
        request.name = device.name;
        if (event.member == "RequestPinCode") request.kind = RequestKind::pin;
        else if (event.member == "RequestPasskey") request.kind = RequestKind::passkey;
        else if (event.member == "RequestConfirmation") {
            request.kind = RequestKind::confirmation; request.passkey = static_cast<std::uint32_t>(std::get<std::uint64_t>(args[1].data));
        } else if (event.member == "RequestAuthorization") request.kind = RequestKind::authorization;
        else if (event.member == "AuthorizeService") { request.kind = RequestKind::service; request.uuid = string(args[1]); bounded_text(request.uuid, 255); }
        else if (event.member == "DisplayPinCode") {
            request.kind = RequestKind::display_pin; request.value = string(args[1]); bounded_text(request.value, 16); pending.call = 0;
        } else {
            request.kind = RequestKind::display_passkey; pending.call = 0;
            request.passkey = static_cast<std::uint32_t>(std::get<std::uint64_t>(args[1].data));
            request.entered = static_cast<std::uint16_t>(std::get<std::uint64_t>(args[2].data));
        }
        if (request.passkey > 999999 || request.entered > 6) throw std::runtime_error("invalid Bluetooth passkey");
    }
    const auto matches = [&](const Pending& old) {
        return old.request.service == service && old.path == pending.path && old.request.setting == request.setting;
    };
    if (requests.size() == request_limit && std::ranges::none_of(requests, matches)) {
        require(bus.error(event.id, cancelled(service), "Connectivity request limit reached"));
        return;
    }
    for (std::size_t i = requests.size(); i-- > 0;) {
        const auto& old = requests[i];
        if (matches(old)) retire(i);
    }
    if (!pending.call) require(bus.reply(event.id, {}));
    requests.push_back(std::move(pending)); changed = true;
}

std::expected<void, std::string> Connection::agent(Service service, bool enabled) {
    return attempt([&] {
        auto& state = *state_;
        if (state.status.phase != dbus::Phase::ready) throw std::runtime_error("connectivity bus is not ready");
        state.daemon(service).wanted_agent = enabled;
        if (!enabled)
            for (std::size_t i = state.requests.size(); i-- > 0;)
                if (state.requests[i].request.service == service) state.retire(i);
        state.sync_agent(service);
    });
}

std::expected<void, std::string> Connection::respond(std::uint64_t id, const Answer& answer) {
    return attempt([&] {
        auto& state = *state_;
        const auto found = std::ranges::find_if(state.requests, [&](const auto& pending) { return pending.request.id == id; });
        if (found == state.requests.end()) throw std::runtime_error("connectivity request is stale");
        const auto index = static_cast<std::size_t>(found - state.requests.begin());
        if (!answer.accept) { state.retire(index); return; }
        Body reply;
        const auto& request = found->request;
        if (request.kind == RequestKind::secrets) {
            auto secrets = dictionary({});
            for (const auto& key : request.fields) {
                const auto field = std::ranges::find(answer.secrets, key, &std::pair<std::string, std::string>::first);
                if (field == answer.secrets.end() || field->second.empty()) throw std::runtime_error("complete the requested credentials");
                bounded_text(field->second);
                set_field(secrets, key, text(field->second));
            }
            reply.push_back({"a{sa{sv}}", Body{{"{sa{sv}}", Body{text(request.setting), std::move(secrets)}}}});
        } else if (request.kind == RequestKind::pin) {
            if (answer.value.empty() || answer.value.size() > 16 ||
                std::ranges::any_of(answer.value, [](unsigned char c) { return c < 32 || c > 126; }))
                throw std::runtime_error("PIN requires 1–16 printable ASCII characters");
            reply.push_back(text(answer.value));
        } else if (request.kind == RequestKind::passkey) {
            if (answer.value.empty() || answer.value.size() > 6 ||
                std::ranges::any_of(answer.value, [](unsigned char c) { return c < '0' || c > '9'; }))
                throw std::runtime_error("passkey requires 1–6 digits");
            std::uint32_t value = 0;
            for (const auto c : answer.value) value = value * 10 + static_cast<unsigned>(c - '0');
            reply.push_back(number(value));
        }
        if (found->call) require(state.bus.reply(found->call, reply));
        state.retire(index, false);
    });
}

std::expected<void, std::string> Connection::cancel(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto found = std::ranges::find(state.actions, id, &State::Action::id);
        if (found == state.actions.end()) throw std::runtime_error("connectivity action is stale");
        if (found->member == "StartDiscovery") {
            const auto adapter = resolve(state.daemon(Service::bluetooth).ids, found->path);
            const auto scan = std::ranges::find(state.discoveries, adapter, &State::Discovery::adapter);
            if (scan != state.discoveries.end()) scan->deadline = Clock::now();
            found->cancelled = true;
            return;
        }
        if (found->member == "Pair") {
            (void)state.call(Service::bluetooth, found->path, "org.bluez.Device1", "CancelPairing");
            for (std::size_t i = state.requests.size(); i-- > 0;)
                if (state.requests[i].request.service == Service::bluetooth && state.requests[i].path == found->path) state.retire(i);
        }
        require(state.bus.cancel(found->call));
        state.results.push_back({{found->id, ActionOutcome::cancelled, true, {}}, {}});
        state.actions.erase(found);
    });
}

std::expected<std::uint64_t, std::string> Connection::set_networking(bool enabled) {
    return attempt([&] { return state_->action(Service::network, nm_path, nm, "Enable", {{"b", enabled}}); });
}
std::expected<std::uint64_t, std::string> Connection::set_wireless(bool enabled) {
    return attempt([&] { return state_->action(Service::network, nm_path, properties, "Set",
        {text(nm), text("WirelessEnabled"), {"v", Body{{"b", enabled}}}}); });
}
std::expected<std::uint64_t, std::string> Connection::scan(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto& device = object(state.data.network.devices, state.daemon(Service::network).ids, id);
        if (device.type != 2) throw std::runtime_error("device is not a Wi-Fi adapter");
        return state.action(Service::network, device.path, std::string(nm) + ".Device.Wireless", "RequestScan", {dictionary({})});
    });
}
std::expected<std::uint64_t, std::string> Connection::activate(std::uint64_t device_id, std::uint64_t profile_id, std::uint64_t ap_id) {
    return attempt([&] {
        auto& state = *state_; const auto& ids = state.daemon(Service::network).ids;
        const auto& device = object(state.data.network.devices, ids, device_id);
        const auto& profile = object(state.data.network.profiles, ids, profile_id);
        std::string ap = "/";
        if (ap_id) {
            const auto& offered = object(state.data.network.access_points, ids, ap_id);
            if (!std::ranges::contains(device.access_points, ap_id) || !profile.wifi || profile.wifi->ssid != offered.ssid)
                throw std::runtime_error("access point does not match the device and profile");
            ap = offered.path;
        }
        return state.action(Service::network, nm_path, nm, "ActivateConnection",
            {text(profile.path, "o"), text(device.path, "o"), text(ap, "o")});
    });
}
std::expected<std::uint64_t, std::string> Connection::connect_wifi(std::uint64_t device_id, const WifiSettings& wifi, std::uint64_t ap_id) {
    return attempt([&] {
        auto settings = wifi_settings(wifi);
        auto& state = *state_; const auto& ids = state.daemon(Service::network).ids;
        const auto& device = object(state.data.network.devices, ids, device_id);
        if (device.type != 2) throw std::runtime_error("device is not a Wi-Fi adapter");
        std::string ap = "/";
        if (ap_id) {
            const auto& offered = object(state.data.network.access_points, ids, ap_id);
            if (!std::ranges::contains(device.access_points, ap_id) || offered.ssid != wifi.ssid)
                throw std::runtime_error("access point does not match the device and SSID");
            ap = offered.path;
        }
        return state.action(Service::network, nm_path, nm, "AddAndActivateConnection2",
            {std::move(settings), text(device.path, "o"), text(ap, "o"), dictionary({{"persist", text("disk")}})});
    });
}
std::expected<std::uint64_t, std::string> Connection::update_wifi(std::uint64_t id, const WifiSettings& wifi) {
    return attempt([&] {
        auto& state = *state_;
        const auto& profile = object(state.data.network.profiles, state.daemon(Service::network).ids, id);
        if (!profile.wifi) throw std::runtime_error("profile is not a Wi-Fi connection");
        const auto found = state.profiles.find(profile.path);
        if (found == state.profiles.end() || found->second.profile.id != id) throw std::runtime_error("saved connection changed");
        auto settings = wifi_settings(wifi, &found->second.settings);
        return state.action(Service::network, profile.path, std::string(nm) + ".Settings.Connection", "Update2",
            {std::move(settings), number(1), dictionary({})});
    });
}
std::expected<std::uint64_t, std::string> Connection::deactivate(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto& active = object(state.data.network.active, state.daemon(Service::network).ids, id);
        return state.action(Service::network, nm_path, nm, "DeactivateConnection", {text(active.path, "o")});
    });
}
std::expected<std::uint64_t, std::string> Connection::forget_network(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto& profile = object(state.data.network.profiles, state.daemon(Service::network).ids, id);
        return state.action(Service::network, profile.path, std::string(nm) + ".Settings.Connection", "Delete");
    });
}
std::expected<std::uint64_t, std::string> Connection::set_bluetooth_powered(std::uint64_t id, bool enabled) {
    return attempt([&] {
        auto& state = *state_;
        const auto& adapter = object(state.data.bluetooth.adapters, state.daemon(Service::bluetooth).ids, id);
        return state.action(Service::bluetooth, adapter.path, properties, "Set",
            {text("org.bluez.Adapter1"), text("Powered"), {"v", Body{{"b", enabled}}}});
    });
}
std::expected<std::uint64_t, std::string> Connection::set_trusted(std::uint64_t id, bool trusted) {
    return attempt([&] {
        auto& state = *state_;
        const auto& device = object(state.data.bluetooth.devices, state.daemon(Service::bluetooth).ids, id);
        return state.action(Service::bluetooth, device.path, properties, "Set",
            {text("org.bluez.Device1"), text("Trusted"), {"v", Body{{"b", trusted}}}});
    });
}
std::expected<std::uint64_t, std::string> Connection::discover(std::uint64_t id, std::chrono::seconds duration) {
    return attempt([&] {
        auto& state = *state_;
        if (duration < 1s || duration > 300s) throw std::runtime_error("discovery duration requires 1–300 seconds");
        const auto& adapter = object(state.data.bluetooth.adapters, state.daemon(Service::bluetooth).ids, id);
        if (std::ranges::find(state.discoveries, id, &State::Discovery::adapter) != state.discoveries.end())
            throw std::runtime_error("adapter already has an owned discovery session");
        if (state.discoveries.size() == 32) throw std::runtime_error("discovery session limit reached");
        const auto action = state.action(Service::bluetooth, adapter.path, "org.bluez.Adapter1", "StartDiscovery");
        state.discoveries.push_back({id, 0, true, Clock::now() + duration}); state.changed = true;
        return action;
    });
}
std::expected<void, std::string> Connection::stop_discovery(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto scan = std::ranges::find(state.discoveries, id, &State::Discovery::adapter);
        if (scan == state.discoveries.end()) throw std::runtime_error("discovery session is stale");
        scan->deadline = Clock::now();
    });
}
std::expected<std::uint64_t, std::string> Connection::pair(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        if (!state.data.bluetooth.status.agent) throw std::runtime_error("Bluetooth agent is not ready");
        const auto& device = object(state.data.bluetooth.devices, state.daemon(Service::bluetooth).ids, id);
        return state.action(Service::bluetooth, device.path, "org.bluez.Device1", "Pair");
    });
}
std::expected<std::uint64_t, std::string> Connection::connect_bluetooth(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto& device = object(state.data.bluetooth.devices, state.daemon(Service::bluetooth).ids, id);
        return state.action(Service::bluetooth, device.path, "org.bluez.Device1", "Connect");
    });
}
std::expected<std::uint64_t, std::string> Connection::disconnect_bluetooth(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto& device = object(state.data.bluetooth.devices, state.daemon(Service::bluetooth).ids, id);
        return state.action(Service::bluetooth, device.path, "org.bluez.Device1", "Disconnect");
    });
}
std::expected<std::uint64_t, std::string> Connection::forget_bluetooth(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_; const auto& ids = state.daemon(Service::bluetooth).ids;
        const auto& device = object(state.data.bluetooth.devices, ids, id);
        const auto& adapter = object(state.data.bluetooth.adapters, ids, device.adapter);
        return state.action(Service::bluetooth, adapter.path, "org.bluez.Adapter1", "RemoveDevice", {text(device.path, "o")});
    });
}

}
