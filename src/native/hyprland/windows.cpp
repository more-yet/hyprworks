#include "windows.hpp"
#include "protocol.hpp"
#include "../operation.hpp"
#include "../worker_wait.hpp"
#include <algorithm>
#include <json-c/json.h>
#include <unistd.h>

namespace hyprworks::hyprland {
namespace {

std::string request(Operation& job, const std::string_view command) {
    const auto session = session_from_environment();
    if (!session) throw std::runtime_error(session.error().message);
    struct Socket {
        int fd = -1;
        ~Socket() { if (fd >= 0) close(fd); }
    } socket;
    const auto connected = protocol::connect_socket(socket.fd, session->directory + "/.socket.sock");
    if (!connected) throw std::runtime_error(connected.error().message);
    auto phase = *connected ? SocketPhase::sending : SocketPhase::connecting;
    std::string reply;
    WorkerWait worker(job.cancellation());
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (phase != SocketPhase::complete) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (remaining.count() <= 0) throw std::runtime_error("Hyprland request timed out");
        std::array fds{pollfd{socket.fd, static_cast<short>(phase == SocketPhase::reading ? POLLIN : POLLOUT), 0}};
        if (!worker.wait(fds, static_cast<int>(remaining.count()))) continue;
        const auto next = protocol::advance_request(socket.fd, fds[0].revents, phase, command, reply, 4 * 1024 * 1024);
        if (!next) throw std::runtime_error(next.error().message);
        phase = *next;
    }
    return reply;
}

json_object* member(json_object* object, const char* key, json_type type) {
    json_object* value = nullptr;
    if (!json_object_object_get_ex(object, key, &value) || !json_object_is_type(value, type))
        throw std::runtime_error(std::string("invalid window field: ") + key);
    return value;
}

std::string text(json_object* object, const char* key) {
    auto* value = member(object, key, json_type_string);
    const std::string_view result(json_object_get_string(value), static_cast<std::size_t>(json_object_get_string_len(value)));
    if (result.size() > 16384 || result.contains('\0')) throw std::runtime_error("invalid window text");
    return std::string(result);
}

std::unique_ptr<json_object, decltype(&json_object_put)> parse(std::string_view input, json_type type) {
    std::unique_ptr<json_tokener, decltype(&json_tokener_free)> tokener(json_tokener_new_ex(32), json_tokener_free);
    if (!tokener) throw std::bad_alloc();
    json_tokener_set_flags(tokener.get(), JSON_TOKENER_STRICT | JSON_TOKENER_VALIDATE_UTF8);
    std::unique_ptr<json_object, decltype(&json_object_put)> value(
        json_tokener_parse_ex(tokener.get(), input.data(), static_cast<int>(input.size())), json_object_put);
    if (json_tokener_get_error(tokener.get()) != json_tokener_success ||
        json_tokener_get_parse_end(tokener.get()) != input.size() || !json_object_is_type(value.get(), type))
        throw std::runtime_error("invalid Hyprland JSON reply");
    return value;
}

}

std::vector<WindowRecord> parse_windows(std::string_view reply, const std::string& prefix) {
    constexpr std::string_view separator = "\n\n\n";
    const auto split = reply.find(separator);
    if (split == std::string::npos) throw std::runtime_error("missing active-window reply");
    auto clients = parse(reply.substr(0, split), json_type_array);
    auto active = parse(reply.substr(split + separator.size()), json_type_object);
    json_object* focused = nullptr;
    const std::string address = json_object_object_get_ex(active.get(), "address", &focused) ? text(active.get(), "address") : "";
    const auto count = json_object_array_length(clients.get());
    if (count > 4096) throw std::runtime_error("window snapshot exceeds 4096 records");
    std::vector<WindowRecord> records;
    records.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        auto* object = json_object_array_get_idx(clients.get(), i);
        WindowRecord record;
        record.address = text(object, "address");
        record.capture_id = text(object, "stableId");
        if (!record.address.starts_with("0x") || record.address.size() <= 2 || record.address.size() > 18 ||
            record.address.find_first_not_of("0123456789abcdefABCDEF", 2) != std::string::npos ||
            record.capture_id.empty() || record.capture_id.size() > 16 ||
            record.capture_id.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
            throw std::runtime_error("invalid window identity");
        record.id = prefix + record.capture_id;
        record.app_class = text(object, "class"); record.title = text(object, "title");
        record.mapped = json_object_get_boolean(member(object, "mapped", json_type_boolean));
        record.focused = record.mapped && record.address == address;
        auto* workspace = member(object, "workspace", json_type_object);
        if (!text(workspace, "address").empty()) {
            auto value = hyprland::protocol::parse_workspace_identity(workspace);
            if (!value) throw std::runtime_error(value.error().message);
            record.workspace = std::move(*value);
        }
        record.output = json_object_get_int64(member(object, "monitor", json_type_int));
        if (record.output < -1 || record.output > INT32_MAX) throw std::runtime_error("invalid window output identity");
        auto* size = member(object, "size", json_type_array);
        if (json_object_array_length(size) != 2) throw std::runtime_error("invalid window dimensions");
        int* dimensions[] = {&record.width, &record.height};
        for (std::size_t axis = 0; axis < 2; ++axis) {
            auto* dimension = json_object_array_get_idx(size, axis);
            if (!json_object_is_type(dimension, json_type_int)) throw std::runtime_error("invalid window dimension");
            const auto pixels = json_object_get_int64(dimension);
            if (pixels < -1048576 || pixels > 1048576) throw std::runtime_error("window dimension out of range");
            *dimensions[axis] = std::max(0, static_cast<int>(pixels));
        }
        records.push_back(std::move(record));
    }
    std::ranges::sort(records, {}, &WindowRecord::id);
    for (std::size_t i = 1; i < records.size(); ++i)
        if (records[i].id == records[i - 1].id) throw std::runtime_error("duplicate window identity");
    return records;
}

void list_windows(Operation& job) {
    for (const auto& window : parse_windows(request(job, window_query), {})) {
        Record data{{"kind", "window"}, {"address", window.address}, {"stable_id", window.capture_id},
            {"class", window.app_class}, {"title", window.title}, {"width", window.width}, {"height", window.height},
            {"output", window.output}, {"focused", window.focused}, {"mapped", window.mapped}};
        if (window.workspace) data.emplace_back("workspace", window.workspace->key.address);
        job.send(std::move(data));
    }
}

void inspect(Operation& job, const std::string& query) {
    const auto reply = request(job, query);
    const auto publish = [&](json_object* object, const char* kind) {
        if (!json_object_is_type(object, json_type_object)) throw std::runtime_error("invalid Hyprland record");
        Record record{{"kind", kind}};
        json_object_object_foreach(object, key, value) {
            const std::string_view name(key);
            if (name == "kind") throw std::runtime_error("invalid Hyprland record key");
            switch (json_object_get_type(value)) {
            case json_type_string: record.emplace_back(key, text(object, key)); break;
            case json_type_boolean: record.emplace_back(key, json_object_get_boolean(value) != 0); break;
            case json_type_int: record.emplace_back(key, json_object_get_int64(value)); break;
            case json_type_double: record.emplace_back(key, json_object_get_double(value)); break;
            case json_type_array:
                if (name != "vec2" || json_object_array_length(value) != 2) throw std::runtime_error("unsupported Hyprland array");
                record.emplace_back("x", json_object_get_double(json_object_array_get_idx(value, 0)));
                record.emplace_back("y", json_object_get_double(json_object_array_get_idx(value, 1)));
                break;
            case json_type_null: break;
            case json_type_object: throw std::runtime_error("unsupported nested Hyprland object");
            }
        }
        job.send(std::move(record));
    };
    if (query == "j/binds") {
        auto binds = parse(reply, json_type_array);
        for (std::size_t i = 0; i < json_object_array_length(binds.get()); ++i)
            publish(json_object_array_get_idx(binds.get(), i), "binding");
    } else {
        if (reply == "no such option") throw std::runtime_error(reply);
        publish(parse(reply, json_type_object).get(), "option");
    }
}

void command(Operation& job, const std::string& command) {
    if (command.size() > protocol::max_command_bytes) throw std::runtime_error("encoded command exceeds byte limit");
    const auto reply = request(job, command);
    if (reply != "ok") throw std::runtime_error(reply.empty() ? "empty compositor reply" : reply);
}

}
