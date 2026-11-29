#include <hyprworks/connectivity.hpp>
#include <algorithm>
#include <cassert>
#include <map>
#include <pwd.h>
#include <stdexcept>
#include <systemd/sd-id128.h>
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
constexpr unsigned retry_limit = 3;

std::string uuid() {
    sd_id128_t id;
    if (sd_id128_randomize(&id) < 0) throw std::runtime_error("cannot generate connectivity identity");
    std::array<char, SD_ID128_UUID_STRING_MAX> buffer{};
    return sd_id128_to_uuid_string(id, buffer.data());
}
bool transient_error(std::string_view name) {
    return name == "org.freedesktop.DBus.Error.NoReply" || name == "org.freedesktop.DBus.Error.Timeout" ||
        name == "org.freedesktop.DBus.Error.Failed" || name == "org.freedesktop.DBus.Error.LimitsExceeded";
}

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
        set_field(connection, "uuid", text(uuid()));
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
        unsigned retries = 0;
        std::optional<Clock::time_point> refresh_at, read_deadline;
    };
    struct Saved { Profile profile; Value settings; };
    enum class Kind { plain, activate, create, update, pair, connect, discover };
    enum class Stage { waiting, observing, retiring };
    struct Action {
        std::uint64_t id = 0, call = 0, cleanup = 0;
        Service service = Service::network;
        Kind kind = Kind::plain;
        Stage stage = Stage::waiting;
        Object object{};
        std::string profile{}, uuid{}, active{};
        Clock::time_point deadline{};
        bool release = false;
        bool interactive() const { return kind == Kind::activate || kind == Kind::create || kind == Kind::pair || kind == Kind::connect; }
    };
    struct Pending {
        Request request;
        std::uint64_t call = 0;
        std::string path;
        Clock::time_point deadline;
    };
    struct Discovery : Object {
        std::uint64_t stop = 0;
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
    std::string agent_identifier;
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
        if (!peer.owner.empty() && service_status(service).phase != Phase::failed && !peer.refresh_at)
            peer.refresh_at = Clock::now() + 50ms;
    }
    std::uint64_t call(Service service, std::string path, std::string interface, std::string member, Body arguments = {}, bool allow_interaction = false) {
        const auto& owner = daemon(service).owner;
        if (owner.empty()) throw std::runtime_error("connectivity service is unavailable");
        return require(bus.call({owner, std::move(path), std::move(interface), std::move(member),
            std::move(arguments), allow_interaction ? 120s : 10s, allow_interaction}));
    }
    void lookup_owner(Service service) {
        daemon(service).owner_call = require(bus.call({"org.freedesktop.DBus", "/org/freedesktop/DBus",
            "org.freedesktop.DBus", "GetNameOwner", {text(service_name(service))}, 5s}));
    }
    std::uint64_t submit(Action action, std::string path, std::string interface, std::string member, Body arguments = {}) {
        if (service_status(action.service).phase != Phase::ready)
            throw std::runtime_error("connectivity service is not ready");
        const auto waiting = static_cast<std::size_t>(std::ranges::count(actions, Stage::waiting, &Action::stage));
        if (actions.size() == operation_limit || waiting + results.size() == operation_limit)
            throw std::runtime_error("connectivity action limit reached");
        if (action.interactive()) {
            if (action.kind == Kind::pair && !service_status(action.service).agent) throw std::runtime_error("Bluetooth agent is not ready");
            for (const auto& old : actions)
                if (old.service == action.service && old.interactive() &&
                    (action.service == Service::bluetooth || old.object.path == action.object.path ||
                     (!action.uuid.empty() && old.uuid == action.uuid)))
                    throw std::runtime_error("connectivity interaction is still active");
        }
        action.id = identity(); action.deadline = Clock::now() + 120s;
        action.call = call(action.service, std::move(path), std::move(interface), std::move(member), std::move(arguments), true);
        const auto id = action.id;
        actions.push_back(std::move(action));
        changed = true;
        return id;
    }
    void retire(std::size_t index, bool reply = true) {
        auto& pending = requests[index];
        if (reply && pending.call) (void)bus.error(pending.call, cancelled(pending.request.service), "Request cancelled");
        requests.erase(requests.begin() + static_cast<std::ptrdiff_t>(index));
        changed = true;
    }
    void retire_prompts(std::uint64_t interaction) {
        for (std::size_t i = requests.size(); i-- > 0;)
            if (requests[i].request.interaction == interaction) retire(i);
    }
    void result(Action& action, ActionOutcome outcome, bool executed, std::string error = {}) {
        assert(action.stage == Stage::waiting);
        results.push_back({{action.id, outcome, executed, std::move(error)}, action.active});
        action.stage = Stage::observing; changed = true;
    }
    void release(Action& action) {
        if (!action.release) return;
        if (action.service == Service::network) {
            if (action.active.empty()) return;
            action.cleanup = call(action.service, nm_path, nm, "DeactivateConnection", {text(action.active, "o")});
        } else {
            action.cleanup = call(action.service, action.object.path, "org.bluez.Device1",
                action.kind == Kind::pair ? "CancelPairing" : "Disconnect");
        }
        action.release = false;
    }
    void retire_action(std::size_t index, ActionOutcome outcome, const std::string& error, bool release_remote) {
        auto& action = actions[index];
        retire_prompts(action.id);
        if (!release_remote) action.release = false;
        if (action.stage == Stage::waiting) result(action, outcome, true, error);
        if (action.stage == Stage::retiring) return;
        // Retained calls and cleanup replies fence reuse of the interaction's target.
        action.stage = Stage::retiring; action.deadline = Clock::now() + 10s; changed = true;
        if (action.interactive()) {
            action.release = release_remote;
            release(action);
        } else if (action.kind == Kind::discover) {
            const auto scan = std::ranges::find(discoveries, action.object.id, &Discovery::id);
            if (scan != discoveries.end()) scan->deadline = Clock::now();
        } else {
            if (action.call) (void)bus.cancel(std::exchange(action.call, 0));
        }
        if (!action.call && !action.cleanup) actions.erase(actions.begin() + static_cast<std::ptrdiff_t>(index));
    }
    void retire_object(Service service, const std::string& path) {
        auto& peer = daemon(service);
        const auto id = resolve(peer.ids, path);
        peer.ids.erase(path);
        if (service == Service::network) profiles.erase(path);
        for (std::size_t i = actions.size(); i-- > 0;) {
            auto& action = actions[i];
            if (action.service == service && ((id && action.object.id == id) || action.profile == path || action.active == path))
                retire_action(i, ActionOutcome::failed, "Connectivity object disappeared", false);
        }
        if (service == Service::bluetooth) {
            const auto scan = std::ranges::find(discoveries, id, &Discovery::id);
            if (scan != discoveries.end()) {
                if (scan->stop) (void)bus.cancel(scan->stop);
                discoveries.erase(scan);
            }
        }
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
            auto& action = actions[i];
            if (action.call) (void)bus.cancel(action.call);
            if (action.cleanup) (void)bus.cancel(action.cleanup);
            if (action.stage == Stage::waiting) result(action, ActionOutcome::failed, true, "Connectivity service changed");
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
        data.interactions.clear();
        for (const auto& action : actions)
            if (action.interactive() && action.stage != Stage::retiring)
                data.interactions.push_back({action.id, action.object.id, action.service, action.uuid, action.active});
        for (auto& adapter : data.bluetooth.adapters)
            adapter.discovery_owned = std::ranges::find(discoveries, adapter.id, &Discovery::id) != discoveries.end();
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
                peer.registering ? "Register" : "Unregister", peer.registering ? Body{text(agent_identifier)} : Body{});
        else
            peer.agent_call = call(service, "/org/bluez", "org.bluez.AgentManager1",
                peer.registering ? "RegisterAgent" : "UnregisterAgent",
                peer.registering ? Body{text(bt_agent, "o"), text("KeyboardDisplay")} : Body{text(bt_agent, "o")});
    }
    void read_objects(Service service, const Value& value);
    void read_next_profile();
    void read_failed(Service service, std::string error, bool retry) {
        auto& peer = daemon(service);
        discard_read(service); peer.refresh_at.reset();
        service_status(service).phase = Phase::failed; service_status(service).error = std::move(error);
        if (retry && peer.retries < retry_limit) peer.refresh_at = Clock::now() + std::chrono::seconds(1u << peer.retries++);
        changed = true;
    }
    void reconcile_network();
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
        data.bluetooth = std::move(next); peer.read_deadline.reset(); peer.retries = 0; changed = true;
    }
    for (auto it = peer.ids.begin(); it != peer.ids.end();) {
        const auto path = (it++)->first;
        if (!ids.contains(path)) retire_object(service, path);
    }
    peer.ids = std::move(ids);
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
    pending_network->status.error.clear();
    data.network = std::move(*pending_network); pending_network.reset(); reading_profile.clear();
    peer.read_deadline.reset(); peer.retries = 0; changed = true;
    reconcile_network();
}

void Connection::State::reconcile_network() {
    // Accepted reads started after the latest activation acknowledgment invalidated the epoch.
    for (std::size_t i = actions.size(); i-- > 0;) {
        const auto& action = actions[i];
        if (action.service != Service::network || !action.interactive() || action.stage == Stage::retiring) continue;
        if (!action.profile.empty()) {
            const auto saved = std::ranges::find(data.network.profiles, action.profile, &Profile::path);
            if (saved != data.network.profiles.end() && saved->uuid != action.uuid) {
                retire_action(i, ActionOutcome::failed, "Activation profile changed", false);
                continue;
            }
        }
        if (action.stage == Stage::observing) {
            const auto active = std::ranges::find(data.network.active, action.active, &ActiveConnection::path);
            if (active == data.network.active.end() || active->state >= 2 || active->uuid != action.uuid)
                retire_action(i, ActionOutcome::failed, "Activation ended", false);
        }
    }
}

void Connection::State::complete(const dbus::Event& event, std::size_t index) {
    auto& action = actions[index];
    action.call = 0;
    const bool uncertain = event.error_name == "org.freedesktop.DBus.Error.NoReply" ||
        event.error_name == "org.freedesktop.DBus.Error.Timeout" || event.error_name == "org.freedesktop.DBus.Error.Disconnected";
    auto outcome = event.error.empty() ? ActionOutcome::acknowledged : uncertain ? ActionOutcome::failed : ActionOutcome::rejected;
    auto error = event.error;
    if (event.error.empty()) {
        try {
            if (action.kind == Kind::activate) { signature(event.arguments, "o"); action.active = string(event.arguments[0]); }
            else if (action.kind == Kind::create) {
                signature(event.arguments, "ooa{sv}");
                action.profile = string(event.arguments[0]); action.active = string(event.arguments[1]);
            } else if (action.kind == Kind::update) signature(event.arguments, "a{sv}");
            else signature(event.arguments, "");
        } catch (const std::exception& failure) {
            if (action.interactive()) throw;
            outcome = ActionOutcome::failed; error = failure.what();
        }
    }
    if (action.interactive() && uncertain) throw std::runtime_error("Connectivity interaction timed out: " + error);
    if (action.kind == Kind::discover) {
        const auto found = std::ranges::find(discoveries, action.object.id, &Discovery::id);
        if (found != discoveries.end()) {
            if (event.error.empty() || uncertain) {
                found->starting = false;
                if (uncertain) found->deadline = Clock::now();
            } else discoveries.erase(found);
        }
    }
    invalidate(action.service); changed = true;
    if (action.stage == Stage::retiring) {
        if (!event.error.empty()) action.release = false;
        release(action);
        if (action.cleanup) return;
    } else {
        result(action, outcome, event.error.empty() || uncertain, std::move(error));
        if (action.service == Service::network && action.interactive() && outcome == ActionOutcome::acknowledged) return;
    }
    retire_prompts(action.id);
    actions.erase(actions.begin() + static_cast<std::ptrdiff_t>(index));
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
                if (retired) retire_object(service, path);
            } else if (service == Service::network && event.interface == "org.freedesktop.NetworkManager.Settings.Connection" &&
                (event.member == "Updated" || event.member == "Removed")) {
                if (event.member == "Removed") retire_object(service, event.path);
                else { profiles.erase(event.path); peer.ids.erase(event.path); }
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
            if (event.error.empty()) { signature(event.arguments, "s"); reset(service, string(event.arguments[0])); }
            else if (event.error_name == "org.freedesktop.DBus.Error.NameHasNoOwner") reset(service, {});
            else read_failed(service, event.error, transient_error(event.error_name));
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
                if (!event.error.empty() && transient_error(event.error_name)) {
                    read_failed(service, event.error, true);
                    return;
                }
                if (peer.read_epoch != peer.epoch) {
                    discard_read(service);
                    if (!peer.refresh_at) peer.refresh_at = Clock::now() + 50ms;
                    return;
                }
                if (!event.error.empty()) {
                    const bool omitted_profile = service == Service::network && !reading_profile.empty() &&
                        (event.error_name.ends_with(".PermissionDenied") || event.error_name.ends_with(".UnknownConnection") ||
                         event.error_name == "org.freedesktop.DBus.Error.UnknownObject");
                    if (omitted_profile) { reading_profile.clear(); read_next_profile(); }
                    else read_failed(service, event.error, false);
                    return;
                }
                if (service == Service::network && !reading_profile.empty()) {
                    signature(event.arguments, "a{sa{sv}}");
                    auto profile = read_profile({peer.ids.at(reading_profile), reading_profile}, event.arguments[0]);
                    pending_network->profiles.push_back(profile);
                    profiles.insert_or_assign(reading_profile, Saved{std::move(profile), event.arguments[0]});
                    reading_profile.clear(); read_next_profile();
                } else {
                    signature(event.arguments, "a{oa{sa{sv}}}");
                    read_objects(service, event.arguments[0]);
                }
            } catch (const std::exception& error) {
                read_failed(service, error.what(), false);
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
    if (action != actions.end()) { complete(event, static_cast<std::size_t>(action - actions.begin())); return; }
    const auto cleanup = std::ranges::find(actions, event.id, &Action::cleanup);
    if (cleanup != actions.end()) {
        if (!event.error.empty() && event.error_name != "org.bluez.Error.DoesNotExist" &&
            event.error_name != "org.bluez.Error.NotConnected" && event.error_name != "org.bluez.Error.NotReady" &&
            event.error_name != "org.freedesktop.NetworkManager.ConnectionNotActive" &&
            event.error_name != "org.freedesktop.DBus.Error.UnknownObject")
            throw std::runtime_error("cannot release connectivity interaction: " + event.error);
        cleanup->cleanup = 0;
        if (!cleanup->call) actions.erase(cleanup);
    }
}

void Connection::State::advance() {
    const auto now = Clock::now();
    for (const auto service : {Service::network, Service::bluetooth}) {
        auto& peer = daemon(service);
        if (peer.read_deadline && now >= *peer.read_deadline) {
            read_failed(service, "Connectivity synchronization timed out", true);
        }
        if (peer.refresh_at && now >= *peer.refresh_at && !peer.read && !peer.owner_call) {
            peer.refresh_at.reset(); peer.read_epoch = peer.epoch;
            if (peer.owner.empty()) lookup_owner(service);
            else {
                peer.read = call(service, service == Service::network ? "/org/freedesktop" : "/", object_manager, "GetManagedObjects");
                peer.read_deadline = now + 15s;
            }
        }
        sync_agent(service);
    }
    for (std::size_t i = actions.size(); i-- > 0;) {
        const auto& action = actions[i];
        if (now < action.deadline) continue;
        if (action.stage == Stage::retiring) throw std::runtime_error("Connectivity cancellation timed out");
        if (action.interactive()) retire_action(i, ActionOutcome::failed, "Connectivity interaction timed out", true);
    }
    for (auto& scan : discoveries) {
        if (scan.starting || scan.stop || now < scan.deadline) continue;
        scan.stop = call(Service::bluetooth, scan.path, "org.bluez.Adapter1", "StopDiscovery");
    }
    for (std::size_t i = requests.size(); i-- > 0;) if (now >= requests[i].deadline) retire(i);
}

Connection::Connection() : state_(std::make_unique<State>()) {}
Connection::~Connection() { stop(); }
const dbus::Status& Connection::status() const noexcept { return state_->status; }
std::shared_ptr<const Snapshot> Connection::snapshot() const noexcept { return state_->published; }

std::vector<Result> Connection::stop() noexcept {
    auto& state = *state_;
    for (auto& action : state.actions)
        if (action.stage == State::Stage::waiting) state.result(action, ActionOutcome::cancelled, true);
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
        state.agent_identifier = "org.hyprworks.connectivity.i" + uuid();
        require(state.bus.start(true, address));
        state.status = state.bus.status(); state.changed = true;
        for (const auto service : {Service::network, Service::bluetooth}) {
            const std::string name = service_name(service);
            require(state.bus.subscribe("type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='" + name + "'"));
            require(state.bus.subscribe("type='signal',sender='" + name + "'"));
            state.lookup_owner(service);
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
        if (!peer.read && !peer.owner_call && peer.refresh_at) due(*peer.refresh_at);
        if (peer.read_deadline) due(*peer.read_deadline);
    }
    for (const auto& scan : state.discoveries) if (!scan.starting && !scan.stop) due(scan.deadline);
    for (const auto& request : state.requests) due(request.deadline);
    for (const auto& action : state.actions)
        if (action.interactive() || action.stage == State::Stage::retiring) due(action.deadline);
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
    if (state_->status.phase != dbus::Phase::ready) return;
    for (const auto service : {Service::network, Service::bluetooth}) {
        auto& peer = state_->daemon(service);
        peer.retries = 0; ++peer.epoch;
        peer.refresh_at = Clock::now();
    }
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
            for (std::size_t i = actions.size(); i-- > 0;)
                if (actions[i].service == service && actions[i].interactive())
                    retire_action(i, ActionOutcome::cancelled, "Connectivity agent released", true);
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
    pending.call = event.id;
    Action* interaction = nullptr;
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
        if (const auto* connection = group(args[0], "connection")) {
            request.name = text_field(*connection, "id"); request.uuid = text_field(*connection, "uuid");
        }
        const auto found = std::ranges::find_if(actions, [&](const auto& action) {
            return action.service == service && action.interactive() && action.stage != Stage::retiring &&
                !request.uuid.empty() && action.uuid == request.uuid &&
                (action.profile.empty() || action.profile == pending.path);
        });
        if (found == actions.end()) {
            require(bus.error(event.id, "org.freedesktop.NetworkManager.SecretAgent.Error.NoSecrets", "Activation interaction has ended"));
            return;
        }
        interaction = &*found;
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
        pending.path = string(args[0]);
        const auto found = std::ranges::find_if(actions, [&](const auto& action) {
            return action.service == service && action.interactive() && action.stage != Stage::retiring &&
                action.object.path == pending.path;
        });
        if (found == actions.end()) {
            require(bus.error(event.id, "org.bluez.Error.Rejected", "Bluetooth interaction has ended"));
            return;
        }
        interaction = &*found;
        const auto& device = object(data.bluetooth.devices, peer.ids, interaction->object.id);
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
    assert(interaction);
    request.interaction = interaction->id; request.object = interaction->object.id;
    pending.deadline = interaction->deadline;
    const auto matches = [&](const Pending& old) {
        return old.request.interaction == request.interaction && old.request.setting == request.setting;
    };
    if (Clock::now() >= pending.deadline) {
        require(bus.error(event.id, cancelled(service), "Connectivity interaction expired"));
        return;
    }
    if (requests.size() == request_limit && std::ranges::none_of(requests, matches)) {
        require(bus.error(event.id, cancelled(service), "Connectivity request limit reached"));
        return;
    }
    if (service == Service::network) interaction->profile = pending.path;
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
        if (!enabled) {
            for (std::size_t i = state.actions.size(); i-- > 0;)
                if (state.actions[i].service == service && state.actions[i].interactive())
                    state.retire_action(i, ActionOutcome::cancelled, "Connectivity agent withdrawn", true);
        }
        state.sync_agent(service);
    });
}

std::expected<void, std::string> Connection::respond(std::uint64_t id, const Answer& answer) {
    return attempt([&] {
        auto& state = *state_;
        const auto found = std::ranges::find_if(state.requests, [&](const auto& pending) { return pending.request.id == id; });
        if (found == state.requests.end()) throw std::runtime_error("connectivity request is stale");
        const auto index = static_cast<std::size_t>(found - state.requests.begin());
        if (Clock::now() >= found->deadline) {
            state.retire(index);
            throw std::runtime_error("connectivity request expired");
        }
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
        state.retire_action(static_cast<std::size_t>(found - state.actions.begin()), ActionOutcome::cancelled, {}, true);
    });
}

std::expected<std::uint64_t, std::string> Connection::set_networking(bool enabled) {
    return attempt([&] { return state_->submit({}, nm_path, nm, "Enable", {{"b", enabled}}); });
}
std::expected<std::uint64_t, std::string> Connection::set_wireless(bool enabled) {
    return attempt([&] { return state_->submit({}, nm_path, properties, "Set",
        {text(nm), text("WirelessEnabled"), {"v", Body{{"b", enabled}}}}); });
}
std::expected<std::uint64_t, std::string> Connection::scan(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto& device = object(state.data.network.devices, state.daemon(Service::network).ids, id);
        if (device.type != 2) throw std::runtime_error("device is not a Wi-Fi adapter");
        return state.submit({.object = device}, device.path, std::string(nm) + ".Device.Wireless", "RequestScan", {dictionary({})});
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
        return state.submit({.kind = State::Kind::activate, .object = device, .profile = profile.path, .uuid = profile.uuid},
            nm_path, nm, "ActivateConnection", {text(profile.path, "o"), text(device.path, "o"), text(ap, "o")});
    });
}
std::expected<std::uint64_t, std::string> Connection::connect_wifi(std::uint64_t device_id, const WifiSettings& wifi, std::uint64_t ap_id) {
    return attempt([&] {
        auto settings = wifi_settings(wifi);
        const auto profile_uuid = text_field(*group(settings, "connection"), "uuid");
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
        return state.submit({.kind = State::Kind::create, .object = device, .uuid = profile_uuid}, nm_path, nm, "AddAndActivateConnection2",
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
        return state.submit({.kind = State::Kind::update, .object = profile}, profile.path, std::string(nm) + ".Settings.Connection", "Update2",
            {std::move(settings), number(1), dictionary({})});
    });
}
std::expected<std::uint64_t, std::string> Connection::deactivate(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto& active = object(state.data.network.active, state.daemon(Service::network).ids, id);
        return state.submit({.object = active}, nm_path, nm, "DeactivateConnection", {text(active.path, "o")});
    });
}
std::expected<std::uint64_t, std::string> Connection::forget_network(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto& profile = object(state.data.network.profiles, state.daemon(Service::network).ids, id);
        return state.submit({.object = profile}, profile.path, std::string(nm) + ".Settings.Connection", "Delete");
    });
}
std::expected<std::uint64_t, std::string> Connection::set_bluetooth_powered(std::uint64_t id, bool enabled) {
    return attempt([&] {
        auto& state = *state_;
        const auto& adapter = object(state.data.bluetooth.adapters, state.daemon(Service::bluetooth).ids, id);
        return state.submit({.service = Service::bluetooth, .object = adapter}, adapter.path, properties, "Set",
            {text("org.bluez.Adapter1"), text("Powered"), {"v", Body{{"b", enabled}}}});
    });
}
std::expected<std::uint64_t, std::string> Connection::set_trusted(std::uint64_t id, bool trusted) {
    return attempt([&] {
        auto& state = *state_;
        const auto& device = object(state.data.bluetooth.devices, state.daemon(Service::bluetooth).ids, id);
        return state.submit({.service = Service::bluetooth, .object = device}, device.path, properties, "Set",
            {text("org.bluez.Device1"), text("Trusted"), {"v", Body{{"b", trusted}}}});
    });
}
std::expected<std::uint64_t, std::string> Connection::discover(std::uint64_t id, std::chrono::seconds duration) {
    return attempt([&] {
        auto& state = *state_;
        if (duration < 1s || duration > 300s) throw std::runtime_error("discovery duration requires 1–300 seconds");
        const auto& adapter = object(state.data.bluetooth.adapters, state.daemon(Service::bluetooth).ids, id);
        if (std::ranges::find(state.discoveries, id, &State::Discovery::id) != state.discoveries.end())
            throw std::runtime_error("adapter already has an owned discovery session");
        if (state.discoveries.size() == 32) throw std::runtime_error("discovery session limit reached");
        const auto action = state.submit({.service = Service::bluetooth, .kind = State::Kind::discover, .object = adapter},
            adapter.path, "org.bluez.Adapter1", "StartDiscovery");
        state.discoveries.push_back({adapter, 0, true, Clock::now() + duration}); state.changed = true;
        return action;
    });
}
std::expected<void, std::string> Connection::stop_discovery(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto scan = std::ranges::find(state.discoveries, id, &State::Discovery::id);
        if (scan == state.discoveries.end()) throw std::runtime_error("discovery session is stale");
        scan->deadline = Clock::now();
    });
}
std::expected<std::uint64_t, std::string> Connection::pair(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto& device = object(state.data.bluetooth.devices, state.daemon(Service::bluetooth).ids, id);
        return state.submit({.service = Service::bluetooth, .kind = State::Kind::pair, .object = device}, device.path, "org.bluez.Device1", "Pair");
    });
}
std::expected<std::uint64_t, std::string> Connection::connect_bluetooth(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto& device = object(state.data.bluetooth.devices, state.daemon(Service::bluetooth).ids, id);
        return state.submit({.service = Service::bluetooth, .kind = State::Kind::connect, .object = device}, device.path, "org.bluez.Device1", "Connect");
    });
}
std::expected<std::uint64_t, std::string> Connection::disconnect_bluetooth(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_;
        const auto& device = object(state.data.bluetooth.devices, state.daemon(Service::bluetooth).ids, id);
        return state.submit({.service = Service::bluetooth, .object = device}, device.path, "org.bluez.Device1", "Disconnect");
    });
}
std::expected<std::uint64_t, std::string> Connection::forget_bluetooth(std::uint64_t id) {
    return attempt([&] {
        auto& state = *state_; const auto& ids = state.daemon(Service::bluetooth).ids;
        const auto& device = object(state.data.bluetooth.devices, ids, id);
        const auto& adapter = object(state.data.bluetooth.adapters, ids, device.adapter);
        return state.submit({.service = Service::bluetooth, .object = device}, adapter.path, "org.bluez.Adapter1", "RemoveDevice", {text(device.path, "o")});
    });
}

}
