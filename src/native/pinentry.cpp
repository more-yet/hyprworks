#include <hyprworks/pinentry.hpp>
#include <hyprworks/host.hpp>
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fcntl.h>
#include <gpg-error.h>
#include <stdexcept>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace hyprworks::pinentry {
namespace {

constexpr std::size_t line_limit = 1000, secret_limit = 4096;
using namespace std::chrono_literals;

unsigned number(std::string_view text) {
    unsigned value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || value > 86400)
        throw std::invalid_argument("invalid pinentry timeout");
    return value;
}

std::string decode(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '%') { result += text[i]; continue; }
        if (text.size() - i < 3) throw std::invalid_argument("invalid percent escape");
        unsigned byte = 0;
        const auto parsed = std::from_chars(text.data() + i + 1, text.data() + i + 3, byte, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + i + 3 || !byte)
            throw std::invalid_argument("invalid percent escape");
        result += static_cast<char>(byte);
        i += 2;
    }
    return result;
}

struct Descriptor {
    int fd = -1, flags = 0;
    ~Descriptor() { close(); }
    void close() noexcept {
        if (fd < 0) return;
        fcntl(fd, F_SETFL, flags);
        ::close(std::exchange(fd, -1));
    }
    void open(int source) {
        fd = fcntl(source, F_DUPFD_CLOEXEC, 3);
        if (fd < 0) throw std::system_error(errno, std::generic_category(), "duplicate pinentry descriptor");
        const int original = fcntl(fd, F_GETFL);
        if (original < 0) {
            const int error = errno;
            ::close(std::exchange(fd, -1));
            throw std::system_error(error, std::generic_category(), "read pinentry descriptor flags");
        }
        flags = original;
        if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
            throw std::system_error(errno, std::generic_category(), "set pinentry descriptor nonblocking");
    }
};

}

struct Connection::State {
    Descriptor input, output;
    Status status;
    std::string incoming;
    std::array<char, 16384> outgoing{};
    std::size_t written = 0, used = 0;
    std::map<std::string, std::string> fields, options;
    std::shared_ptr<const Request> request;
    std::chrono::seconds timeout{60};
    std::optional<Clock::time_point> request_deadline, write_deadline;
    std::uint64_t generation = 0, next_id = 0;
    bool changed = false, ending = false;

    void clear_output() noexcept {
        explicit_bzero(outgoing.data(), outgoing.size());
        written = used = 0;
        write_deadline.reset();
    }
    void retire_request() {
        if (request && request->kind == Kind::secret) fields.erase("repeat");
        request.reset();
        request_deadline.reset();
        fields.erase("error");
        fields.erase("quality");
        changed = true;
    }
    void finish(Phase phase, std::string error = {}) {
        output.close(); input.close();
        clear_output();
        retire_request();
        incoming.clear();
        status = {phase, std::move(error)};
    }
    void append(std::string_view value) {
        if (value.size() > outgoing.size() - used) throw std::runtime_error("pinentry output limit exceeded");
        std::memcpy(outgoing.data() + used, value.data(), value.size());
        used += value.size();
        if (!write_deadline) write_deadline = Clock::now() + 5s;
    }
    void error(gpg_err_code_t code) {
        append("ERR ");
        append(std::to_string(gpg_err_make(GPG_ERR_SOURCE_PINENTRY, code)));
        append(" ");
        append(gpg_strerror(code));
        append("\n");
    }
    void data(std::string_view text) {
        constexpr char hex[] = "0123456789ABCDEF";
        std::size_t line = 2;
        append("D ");
        for (const char value : text) {
            const auto byte = static_cast<unsigned char>(value);
            const bool escaped = byte == '%' || byte == '\r' || byte == '\n';
            const std::size_t size = escaped ? 3 : 1;
            if (line + size > line_limit - 2) { append("\nD "); line = 2; }
            if (escaped) {
                const char encoded[]{'%', hex[byte >> 4], hex[byte & 15]};
                append({encoded, 3});
            } else {
                append({&value, 1});
            }
            line += size;
        }
        append("\n");
    }
    void command(std::string_view line) {
        const auto space = line.find_first_of(" \t");
        const auto name = line.substr(0, space);
        auto value = space == line.npos ? std::string_view{} : line.substr(space + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
        if (name.empty() || name.front() == '#') return;
        if (name == "BYE") { append("OK closing connection\n"); ending = true; return; }
        if (name == "RESET") { fields.clear(); append("OK\n"); return; }
        if (name == "NOP") { append("OK\n"); return; }
        if (name == "OPTION") {
            const auto separator = value.find('=');
            const auto key = value.substr(0, separator);
            const auto argument = separator == value.npos ? std::string_view{} : value.substr(separator + 1);
            constexpr std::string_view supported[]{
                "grab", "no-grab", "display", "ttyname", "ttytype", "ttyalert", "lc-ctype", "lc-messages",
                "owner", "parent-wid", "default-ok", "default-cancel", "default-prompt", "invisible-char",
                "default-cf-visi", "default-tt-visi", "default-tt-hide", "default-capshint",
                "allow-external-password-cache", "pinentry-user-data"
            };
            if (!std::ranges::contains(supported, key)) { error(GPG_ERR_UNKNOWN_OPTION); return; }
            options[std::string(key)] = argument;
            if (key == "grab") options.erase("no-grab");
            if (key == "no-grab") options.erase("grab");
            append("OK\n");
            return;
        }
        constexpr std::pair<std::string_view, std::string_view> setters[]{
            {"SETTITLE", "title"}, {"SETDESC", "description"}, {"SETPROMPT", "prompt"}, {"SETERROR", "error"},
            {"SETOK", "ok"}, {"SETNOTOK", "not_ok"}, {"SETCANCEL", "cancel"}, {"SETREPEAT", "repeat"},
            {"SETREPEATERROR", "repeat_error"}, {"SETREPEATOK", "repeat_ok"}, {"SETKEYINFO", "keyinfo"},
            {"SETQUALITYBAR", "quality"}, {"SETQUALITYBAR_TT", "quality_tooltip"}
        };
        for (const auto& [command, field] : setters) {
            if (name != command) continue;
            fields[std::string(field)] = decode(value);
            if (field == "keyinfo" && (value.empty() || value == "--clear")) fields.erase("keyinfo");
            append("OK\n");
            return;
        }
        if (name == "SETTIMEOUT") { timeout = std::chrono::seconds(number(value)); append("OK\n"); return; }
        if (name == "GETINFO") {
            if (value == "pid") data(std::to_string(getpid()));
            else if (value == "version") data(HYPRWORKS_VERSION);
            else if (value == "flavor") data("hyprworks");
            else { error(GPG_ERR_ASS_PARAMETER); return; }
            append("OK\n");
            return;
        }
        if (name == "GETPIN" || name == "CONFIRM" || name == "MESSAGE") {
            if (!value.empty() && (name != "CONFIRM" || (value != "--focus=ok" && value != "--focus=cancel"))) {
                error(GPG_ERR_ASS_PARAMETER);
                return;
            }
            auto next = std::make_shared<Request>();
            next->id = ++next_id;
            next->kind = name == "GETPIN" ? Kind::secret : name == "CONFIRM" ? Kind::confirm : Kind::message;
            next->fields = fields;
            next->options = options;
            if (value == "--focus=ok") next->fields["focus"] = "ok";
            else if (value == "--focus=cancel") next->fields["focus"] = "cancel";
            request = std::move(next);
            if (timeout.count()) request_deadline = Clock::now() + timeout;
            changed = true;
            return;
        }
        error(GPG_ERR_ASS_UNKNOWN_CMD);
    }
    void advance() {
        if (request_deadline && Clock::now() >= *request_deadline) {
            retire_request();
            error(GPG_ERR_TIMEOUT);
        }
        if (!request && !used && !ending) {
            const auto newline = incoming.find('\n');
            if (newline != incoming.npos) {
                auto line = std::string_view(incoming).substr(0, newline);
                if (line.ends_with('\r')) line.remove_suffix(1);
                try { command(line); }
                catch (const std::invalid_argument&) { error(GPG_ERR_ASS_PARAMETER); }
                incoming.erase(0, newline + 1);
            }
        }
        if (used) {
            const auto count = host::write_pipe(output.fd, outgoing.data() + written, used - written);
            if (count > 0) {
                explicit_bzero(outgoing.data() + written, static_cast<std::size_t>(count));
                written += static_cast<std::size_t>(count);
                if (written == used) clear_output();
            } else if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                throw std::system_error(errno, std::generic_category(), "write pinentry response");
            }
        }
        if (write_deadline && Clock::now() >= *write_deadline)
            throw std::runtime_error("pinentry client is not reading responses");
        if (input.fd < 0 && request) finish(Phase::finished);
        else if (!used && (ending || (input.fd < 0 && incoming.empty()))) finish(Phase::finished);
        else if (input.fd < 0 && !incoming.empty() && !incoming.contains('\n'))
            throw std::runtime_error("incomplete pinentry command");
    }
};

Connection::Connection() : state_(std::make_unique<State>()) {}
Connection::~Connection() { stop(); }
const Status& Connection::status() const noexcept { return state_->status; }
std::shared_ptr<const Request> Connection::request() const noexcept { return state_->request; }

void Connection::stop() noexcept {
    auto& state = *state_;
    state.output.close(); state.input.close(); state.clear_output();
    state.request.reset(); state.request_deadline.reset();
    state.incoming.clear(); state.fields.clear(); state.options.clear();
    state.status = {}; state.ending = false; state.changed = false;
    ++state.generation;
}

std::expected<void, std::string> Connection::start(int input, int output, std::chrono::seconds timeout) {
    if (state_->status.phase == Phase::ready) return std::unexpected("pinentry connection is already open");
    stop();
    auto& state = *state_;
    try {
        if (timeout < 0s || timeout > 24h) throw std::runtime_error("pinentry timeout must be between 0 and 86400 seconds");
        if (input == output) throw std::runtime_error("pinentry requires separate input and output descriptors");
        state.input.open(input); state.output.open(output);
        state.timeout = timeout;
        state.append("OK Hyprworks pinentry ready\n");
        state.status.phase = Phase::ready;
        return {};
    } catch (const std::exception& error) {
        state.finish(Phase::failed, error.what());
        return std::unexpected(error.what());
    }
}

std::expected<void, std::string> Connection::respond(std::uint64_t id, Decision decision,
    std::string_view secret, std::optional<std::string_view> repeated) {
    auto& state = *state_;
    if (!state.request || state.request->id != id) return std::unexpected("pinentry request is stale");
    if (state.request_deadline && Clock::now() >= *state.request_deadline)
        return std::unexpected("pinentry request has timed out");
    if (state.used) return std::unexpected("pinentry response is still draining");
    if (decision == Decision::accept && state.request->kind == Kind::secret) {
        if (secret.size() > secret_limit || secret.contains('\0'))
            return std::unexpected("PIN must be at most 4096 bytes and contain no NUL");
        if (state.request->fields.contains("repeat")) {
            if (!repeated || *repeated != secret) return std::unexpected("passphrases do not match");
            state.append("S PIN_REPEATED\n");
        }
        state.data(secret);
        state.append("OK\n");
    } else if (decision == Decision::accept || state.request->kind == Kind::message) state.append("OK\n");
    else state.error(decision == Decision::cancel ? GPG_ERR_CANCELED : GPG_ERR_NOT_CONFIRMED);
    state.retire_request();
    return {};
}

WaitSet Connection::prepare_wait() {
    auto& state = *state_;
    WaitSet wait;
    wait.generation = ++state.generation;
    if (state.status.phase != Phase::ready) return wait;
    wait.fds[0] = {state.input.fd, static_cast<short>(state.ending ? 0 : POLLIN), 0};
    wait.fds[1] = {state.output.fd, static_cast<short>(state.used ? POLLOUT : 0), 0};
    wait.deadline = state.request_deadline;
    if (state.write_deadline && (!wait.deadline || *state.write_deadline < *wait.deadline)) wait.deadline = state.write_deadline;
    if (state.changed || (!state.request && !state.used && state.incoming.contains('\n')))
        wait.deadline = Clock::time_point::min();
    return wait;
}

Update Connection::dispatch(const WaitSet& ready) {
    auto& state = *state_;
    if (ready.generation != state.generation || state.status.phase != Phase::ready) return {};
    ++state.generation;
    const auto before = state.status;
    try {
        if (ready.fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            state.finish(Phase::finished);
        } else {
            if (ready.fds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
                std::array<char, 1001> bytes{};
                const auto count = ::read(state.input.fd, bytes.data(), bytes.size());
                if (!count) state.input.close();
                else if (count > 0) {
                    if (state.incoming.size() + static_cast<std::size_t>(count) > 8192)
                        throw std::runtime_error("pinentry input limit exceeded");
                    state.incoming.append(bytes.data(), static_cast<std::size_t>(count));
                    if (state.incoming.contains('\0')) throw std::runtime_error("invalid pinentry command line");
                    std::size_t begin = 0;
                    while (begin < state.incoming.size()) {
                        const auto end = state.incoming.find('\n', begin);
                        if ((end == state.incoming.npos ? state.incoming.size() : end) - begin > line_limit)
                            throw std::runtime_error("invalid pinentry command line");
                        if (end == state.incoming.npos) break;
                        begin = end + 1;
                    }
                } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    throw std::system_error(errno, std::generic_category(), "read pinentry command");
                }
            }
            if (state.status.phase == Phase::ready) state.advance();
        }
    } catch (const std::exception& error) { state.finish(Phase::failed, error.what()); }
    return {before != state.status, std::exchange(state.changed, false)};
}

}
