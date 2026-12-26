#include "launch.hpp"
#include "launch_protocol.hpp"
#include "reaper.hpp"
#include "system.hpp"
#include <cerrno>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <dlfcn.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/pidfd.h>
#include <sys/socket.h>
#include <unistd.h>

extern char** environ;

namespace hyprworks::native {
namespace {

using namespace launch_protocol;

void close_fd(int& fd) noexcept { if (fd >= 0) ::close(std::exchange(fd, -1)); }

void check(int result, const char* operation) {
    if (result < 0) throw std::system_error(errno, std::generic_category(), operation);
}

void spawn_check(int result) {
    if (result) throw std::system_error(result, std::generic_category(), "spawn launch helper");
}

void move_fd(int& fd) {
    if (fd > reply_fd) return;
    const int replacement = fcntl(fd, F_DUPFD_CLOEXEC, reply_fd + 1);
    check(replacement, "move launch descriptor");
    close_fd(fd);
    fd = replacement;
}

std::string helper_path() {
    static const char anchor = 0;
    Dl_info info{};
    if (!dladdr(&anchor, &info) || !info.dli_fname) throw std::runtime_error("cannot locate launch helper library");
    const auto library = std::filesystem::canonical(info.dli_fname).parent_path();
    std::error_code error;
    const auto build = std::filesystem::canonical(HYPRWORKS_LAUNCH_BUILD_DIRECTORY, error);
    if (!error && library == build) return (library / "hyprworks-launch").string();
    return (library / HYPRWORKS_LAUNCH_HELPER_RELATIVE).lexically_normal().string();
}

std::string payload(const LaunchRequest& request) {
    if ((request.kind != LaunchKind::desktop && request.kind != LaunchKind::uri) || request.target.empty() ||
        request.uris.size() > uri_limit || (!request.action.empty() && !request.uris.empty()) ||
        (request.kind == LaunchKind::uri && (!request.uris.empty() || !request.action.empty())))
        throw std::runtime_error("invalid launch request");
    std::string result;
    const auto word = [&](std::uint32_t value) { result.append(reinterpret_cast<const char*>(&value), sizeof(value)); };
    const auto text = [&](std::string_view value) {
        if (value.size() > string_limit || value.contains('\0') || value.size() + sizeof(std::uint32_t) > payload_limit - result.size())
            throw std::runtime_error("launch request exceeds 64 KiB per string or 1 MiB total");
        word(static_cast<std::uint32_t>(value.size()));
        result.append(value);
    };
    word(magic);
    word(static_cast<std::uint32_t>(request.kind));
    word(static_cast<std::uint32_t>(request.uris.size()));
    text(request.target);
    text(request.action);
    text(request.activation_token);
    for (const auto uri : request.uris) text(uri);
    return result;
}

}

LaunchJob::~LaunchJob() { cancel(); }

void LaunchJob::release() noexcept {
    close_fd(channel_);
    if (pidfd_ >= 0) host::detail::adopt_child(std::exchange(reaper_slot_, -1), std::exchange(pidfd_, -1));
    else if (reaper_slot_ >= 0) host::detail::release_child(reaper_slot_);
    ++generation_;
}

void LaunchJob::cancel() noexcept {
    if (pidfd_ >= 0) pidfd_send_signal(pidfd_, SIGKILL, nullptr, 0);
    release();
}

std::expected<void, std::string> LaunchJob::start(const LaunchRequest& request) {
    if (pidfd_ >= 0) return std::unexpected("a launch helper is already running");
    authorized_ = false;
    int input = -1, sockets[2]{-1, -1};
    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attributes{};
    bool have_actions = false, have_attributes = false;
    try {
        const auto data = payload(request);
        std::vector<std::string> arguments{helper_path(), std::to_string(getpid())};
        if (!request.scope.empty()) {
            arguments.emplace_back("--scoped");
            system::scope_command(request.scope, arguments);
        }
        std::vector<char*> argv;
        argv.reserve(arguments.size() + 1);
        for (auto& argument : arguments) argv.push_back(argument.data());
        argv.push_back(nullptr);
        input = memfd_create("hyprworks-launch", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        check(input, "create launch payload");
        move_fd(input);
        std::size_t written = 0;
        while (written < data.size()) {
            const auto count = write(input, data.data() + written, data.size() - written);
            if (count < 0 && errno == EINTR) continue;
            check(static_cast<int>(count), "write launch payload");
            if (!count) throw std::runtime_error("cannot write launch payload");
            written += static_cast<std::size_t>(count);
        }
        check(fcntl(input, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE), "seal launch payload");
        check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets), "create launch reply channel");
        move_fd(sockets[0]); move_fd(sockets[1]);
        check(fcntl(sockets[0], F_SETFL, O_NONBLOCK), "set launch channel nonblocking");
        spawn_check(posix_spawn_file_actions_init(&actions)); have_actions = true;
        spawn_check(posix_spawnattr_init(&attributes)); have_attributes = true;
        spawn_check(posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0));
        spawn_check(posix_spawn_file_actions_adddup2(&actions, input, request_fd));
        spawn_check(posix_spawn_file_actions_adddup2(&actions, sockets[1], reply_fd));
        spawn_check(posix_spawn_file_actions_addclosefrom_np(&actions, reply_fd + 1));
        sigset_t empty, defaults;
        sigemptyset(&empty); sigfillset(&defaults);
        spawn_check(posix_spawnattr_setsigmask(&attributes, &empty));
        spawn_check(posix_spawnattr_setsigdefault(&attributes, &defaults));
        spawn_check(posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF));
        reaper_slot_ = host::detail::reserve_child();
        spawn_check(pidfd_spawn(&pidfd_, argv.front(), &actions, &attributes, argv.data(), environ));
        channel_ = std::exchange(sockets[0], -1);
        ++generation_;
        posix_spawn_file_actions_destroy(&actions); posix_spawnattr_destroy(&attributes);
        close_fd(input); close_fd(sockets[1]);
        return {};
    } catch (const std::exception& error) {
        if (have_actions) posix_spawn_file_actions_destroy(&actions);
        if (have_attributes) posix_spawnattr_destroy(&attributes);
        close_fd(input); close_fd(sockets[0]); close_fd(sockets[1]);
        cancel();
        return std::unexpected(error.what());
    }
}

LaunchWait LaunchJob::prepare_wait() {
    LaunchWait wait;
    wait.generation = ++generation_;
    wait.fds = {{{channel_, POLLIN, 0}, {pidfd_, POLLIN, 0}}};
    return wait;
}

std::optional<ActionResult> LaunchJob::dispatch(const LaunchWait& ready) {
    if (ready.generation != generation_ || ready.fds[0].fd != channel_ || ready.fds[1].fd != pidfd_ || pidfd_ < 0)
        return {};
    ++generation_;
    try {
        if (ready.fds[0].revents || ready.fds[1].revents) {
            for (unsigned turn = 0; turn < 3; ++turn) {
                std::array<char, sizeof(Packet) + error_limit> buffer{};
                const auto count = recv(channel_, buffer.data(), buffer.size(), MSG_DONTWAIT | MSG_TRUNC);
                if (count < 0 && errno == EINTR) continue;
                if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                check(static_cast<int>(count), "read launch reply");
                if (!count && !authorized_) throw std::runtime_error("launch helper exited before authorization");
                if (count < static_cast<ssize_t>(sizeof(Packet)) || count > static_cast<ssize_t>(buffer.size()))
                    throw std::runtime_error("launch helper closed its channel or returned an invalid reply");
                Packet packet;
                std::memcpy(&packet, buffer.data(), sizeof(packet));
                const std::string_view text(buffer.data() + sizeof(packet), static_cast<std::size_t>(count) - sizeof(packet));
                if (packet.version != magic || text.contains('\0')) throw std::runtime_error("invalid launch reply");
                if (packet.message == Message::ready && !authorized_ && text.empty()) {
                    const Packet authorize{magic, Message::authorize};
                    const auto sent = send(channel_, &authorize, sizeof(authorize), MSG_NOSIGNAL | MSG_DONTWAIT);
                    check(static_cast<int>(sent), "authorize launch helper");
                    if (sent != sizeof(authorize)) throw std::runtime_error("incomplete launch authorization");
                    authorized_ = true;
                    continue;
                }
                if (packet.message == Message::failed ||
                    (packet.message == Message::acknowledged && authorized_ && text.empty())) {
                    ActionResult result{0, packet.message == Message::failed ? ActionOutcome::failed : ActionOutcome::acknowledged,
                        authorized_, std::string(text)};
                    release();
                    return result;
                }
                throw std::runtime_error("unexpected launch reply");
            }
        }
        if (ready.fds[1].revents) throw std::runtime_error("launch helper exited without a result");
    } catch (const std::exception& error) {
        cancel();
        return ActionResult{0, ActionOutcome::failed, authorized_, error.what()};
    }
    return {};
}

}
