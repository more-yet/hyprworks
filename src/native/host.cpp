#include <hyprworks/host.hpp>
#include "reaper.hpp"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <fcntl.h>
#include <linux/close_range.h>
#include <spawn.h>
#include <mutex>
#include <thread>
#include <sys/eventfd.h>
#include <sys/pidfd.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace hyprworks::host {
namespace {

void close_fd(int& fd) noexcept { if (fd >= 0) ::close(std::exchange(fd, -1)); }

void check(int result, const char* operation) {
    if (result < 0) throw std::system_error(errno, std::generic_category(), operation);
}

void spawn_check(int result) {
    if (result) throw std::system_error(result, std::generic_category(), "spawn process");
}

void move_fd_above_stdio(int& fd) {
    if (fd >= 3) return;
    const int replacement = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    check(replacement, "move descriptor above stdio");
    close_fd(fd);
    fd = replacement;
}

constexpr unsigned read_limit = 4;
constexpr std::size_t chunk_limit = 65536;

ssize_t read_chunk(int fd, std::string& chunk) {
    const auto used = chunk.size();
    ssize_t count;
    int error = 0;
    chunk.resize_and_overwrite(chunk_limit, [&](char* data, std::size_t) noexcept {
        count = ::read(fd, data + used, chunk_limit - used);
        if (count < 0) error = errno;
        return used + static_cast<std::size_t>(std::max<ssize_t>(0, count));
    });
    if (error) errno = error;
    return count;
}

std::vector<char*> argv_for(std::span<const std::string> arguments, const std::string& directory) {
    if (arguments.empty() || arguments.size() > 256 || arguments[0].empty() || directory.size() > 16384 || directory.contains('\0'))
        throw std::runtime_error("invalid process arguments or directory");
    std::size_t bytes = 0;
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1);
    for (const auto& argument : arguments) {
        if (argument.contains('\0') || argument.size() > 65536 || (bytes += argument.size() + 1) > 1024 * 1024)
            throw std::runtime_error("process arguments exceed 64 KiB per argument or 1 MiB total");
        argv.push_back(const_cast<char*>(argument.c_str()));
    }
    argv.push_back(nullptr);
    return argv;
}

struct Reaper {
    struct Child {
        bool reserved = false;
        int pidfd = -1, output = -1, error = -1;
        std::array<bool, 2> drained{};
    };
    std::array<Child, 256> children{};
    std::mutex mutex;
    int wake = -1;

    Reaper() {
        wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        check(wake, "create process reaper wake descriptor");
        try { std::thread([this] { run(); }).detach(); }
        catch (...) { close_fd(wake); throw; }
    }
    int reserve() {
        std::lock_guard lock(mutex);
        for (std::size_t i = 0; i < children.size(); ++i) if (!children[i].reserved) {
            children[i].reserved = true;
            return static_cast<int>(i);
        }
        throw std::runtime_error("process capacity reached");
    }
    void release(int& index) noexcept {
        if (index < 0) return;
        std::lock_guard lock(mutex);
        auto& child = children[static_cast<std::size_t>(std::exchange(index, -1))];
        assert(child.reserved && child.pidfd < 0);
        child = {};
    }
    void adopt(int index, int pidfd, int output, int error) noexcept {
        {
            std::lock_guard lock(mutex);
            auto& child = children[static_cast<std::size_t>(index)];
            assert(child.reserved && child.pidfd < 0);
            child = {true, pidfd, output, error};
        }
        const std::uint64_t one = 1;
        while (write(wake, &one, sizeof(one)) < 0 && errno == EINTR) {}
    }
    void run() noexcept {
        std::array<pollfd, 1 + 3 * 256> fds{};
        for (;;) {
            std::size_t count = 1;
            fds[0] = {wake, POLLIN, 0};
            {
                std::lock_guard lock(mutex);
                for (auto& child : children) if (child.pidfd >= 0) {
                    const std::array streams{child.output, child.error};
                    for (std::size_t i = 0; i < streams.size(); ++i) if (streams[i] >= 0 && !child.drained[i]) {
                        for (unsigned turn = 0; turn < 4; ++turn) {
                            char buffer[16384];
                            const auto size = read(streams[i], buffer, sizeof(buffer));
                            if (!size || (size < 0 && errno != EINTR && errno != EAGAIN)) { child.drained[i] = true; break; }
                            if (size < 0 && errno == EAGAIN) break;
                        }
                    }
                    siginfo_t info{};
                    const auto observed = waitid(P_PIDFD, static_cast<id_t>(child.pidfd), &info, WEXITED | WNOHANG);
                    if ((!observed && info.si_pid) || (observed < 0 && errno == ECHILD)) {
                        close_fd(child.output); close_fd(child.error); close_fd(child.pidfd); child = {};
                    } else {
                        fds[count++] = {child.pidfd, POLLIN, 0};
                        fds[count++] = {child.drained[0] ? -1 : child.output, POLLIN, 0};
                        fds[count++] = {child.drained[1] ? -1 : child.error, POLLIN, 0};
                    }
                }
            }
            const int result = poll(fds.data(), count, -1);
            if (result > 0 && fds[0].revents) {
                std::uint64_t value;
                while (read(wake, &value, sizeof(value)) < 0 && errno == EINTR) {}
            }
        }
    }
};

Reaper& reaper() {
    static auto* instance = new Reaper;
    return *instance;
}

std::string executable_path(const std::string& program, const std::string& directory, const char* path) {
    if (program.contains('/')) return program;
    const auto base = std::filesystem::absolute(directory.empty() ? "." : directory);
    std::string_view search(path ? path : "/bin:/usr/bin");
    for (;;) {
        const auto colon = search.find(':');
        const auto candidate = base / search.substr(0, colon) / program;
        struct stat status{};
        if (stat(candidate.c_str(), &status) == 0 && S_ISREG(status.st_mode) && access(candidate.c_str(), X_OK) == 0)
            return candidate.string();
        if (colon == search.npos) throw std::runtime_error("executable not found in PATH: " + program);
        search.remove_prefix(colon + 1);
    }
}

}

int detail::reserve_child() { return reaper().reserve(); }
void detail::release_child(int& slot) noexcept { reaper().release(slot); }
void detail::adopt_child(int slot, int pidfd) noexcept { reaper().adopt(slot, pidfd, -1, -1); }

std::expected<void, std::string> Timer::start(std::chrono::milliseconds delay, bool repeat) {
    const auto now = Clock::now();
    if (delay.count() < 0 || (repeat && delay.count() == 0) || delay > std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - now))
        return std::unexpected("invalid timer interval");
    interval_ = repeat ? std::chrono::duration_cast<Clock::duration>(delay) : Clock::duration::zero();
    deadline_ = now + delay;
    return {};
}

void Timer::stop() noexcept { deadline_.reset(); }

std::uint64_t Timer::dispatch(Clock::time_point now) noexcept {
    if (!deadline_ || now < *deadline_) return 0;
    if (interval_ == Clock::duration::zero()) { deadline_.reset(); return 1; }
    const auto count = (now - *deadline_) / interval_ + 1;
    const auto remainder = (now - *deadline_) % interval_;
    const auto next = interval_ - remainder;
    if (next > Clock::time_point::max() - now) deadline_.reset();
    else deadline_ = now + next;
    return static_cast<std::uint64_t>(count);
}

struct Process::State {
    int pidfd = -1, output = -1, error = -1, input = -1;
    std::uint64_t generation = 0;
    std::size_t limit = 0;
    Clock::time_point deadline{};
    ProcessResult pending;
    std::optional<ProcessResult> result;
    bool exited = false;
    bool terminal = false, input_close_requested = true;
    bool terminate_on_io_error = true, io_failed = false;
    std::size_t input_limit = 0, sent = 0;
    std::string queue;
    int reaper_slot = -1, signal_error = 0;
    std::optional<ProcessOutcome> stopping;
    std::array<std::uint64_t, 2> received{};

    int exit_fd() const noexcept {
        const bool draining = !stopping && !io_failed && (output >= 0 || error >= 0);
        return exited && draining ? -1 : pidfd;
    }

    void capture(unsigned stream, std::string_view bytes) {
        auto& text = stream == 0 ? pending.stdout_text : pending.stderr_text;
        received[stream] += bytes.size();
        if (!limit) return;
        if (bytes.size() >= limit) {
            text.assign(bytes.substr(bytes.size() - limit));
            return;
        }
        const auto size = text.size() + bytes.size();
        const auto compact_at = std::clamp(text.capacity(), limit + limit / 16, limit + limit / 4);
        if (size > compact_at) text.erase(0, size - limit);
        text.append(bytes);
    }

    void end_input() noexcept {
        pending.stdin_discarded += queue.size() - sent;
        close_fd(input); std::string{}.swap(queue); sent = 0; input_close_requested = true;
    }

    void terminate(ProcessOutcome outcome) noexcept {
        if (pidfd < 0 || stopping) return;
        stopping = outcome;
        if (pidfd_send_signal(pidfd, SIGKILL, nullptr, PIDFD_SIGNAL_PROCESS_GROUP) < 0 && errno != ESRCH)
            signal_error = errno;
        end_input();
    }

    bool finish() {
        siginfo_t info{};
        int status;
        do { status = waitid(P_PIDFD, static_cast<id_t>(pidfd), &info, WEXITED | WNOHANG); }
        while (status < 0 && errno == EINTR);
        if (status < 0) pending.error = std::string("reap process: ") + std::strerror(errno);
        else if (!info.si_pid) {
            exited = false;
            return false;
        }
        close_fd(output); close_fd(error);
        end_input();
        if (info.si_code == CLD_EXITED) pending.exit_code = info.si_status;
        else pending.signal = info.si_status;
        pending.outcome = stopping.value_or(pending.signal ? ProcessOutcome::signalled : ProcessOutcome::exited);
        if (!pending.error.empty()) pending.outcome = ProcessOutcome::failed;
        if (signal_error) {
            pending.error = std::string("process cancellation signal: ") + std::strerror(signal_error);
            pending.outcome = ProcessOutcome::failed;
        }
        pending.truncated = received[0] > limit || received[1] > limit;
        for (auto* text : {&pending.stdout_text, &pending.stderr_text})
            if (text->size() > limit) text->erase(0, text->size() - limit);
        result = std::move(pending);
        close_fd(pidfd);
        reaper().release(reaper_slot);
        ++generation;
        return true;
    }
};

Process::Process() : state_(std::make_unique<State>()) {}
Process::~Process() {
    auto& state = *state_;
    if (state.pidfd >= 0) {
        state.terminate(ProcessOutcome::cancelled);
        reaper().adopt(state.reaper_slot, state.pidfd, state.output, state.error);
    } else if (state.reaper_slot >= 0) reaper().release(state.reaper_slot);
}

std::expected<void, std::string> Process::start(std::span<const std::string> arguments, const ProcessOptions& options) {
    auto& state = *state_;
    if (state.pidfd >= 0) return std::unexpected("process is already running");
    int in[2]{-1, -1}, out[2]{-1, -1}, err[2]{-1, -1};
    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attributes{};
    bool have_actions = false, have_attributes = false;
    try {
        const auto argv = argv_for(arguments, options.directory);
        if (options.timeout.count() < 0 || options.timeout > std::chrono::hours(24) || options.output_limit > 16 * 1024 * 1024 ||
            !options.input_limit || options.input_limit > 1024 * 1024)
            throw std::runtime_error("invalid process timeout or stream limit");
        std::vector<std::string> overrides;
        std::vector<char*> environment;
        const char* search_path = getenv("PATH");
        if (!options.environment.empty()) {
            if (options.environment.size() > 128) throw std::runtime_error("environment exceeds 128 overrides");
            std::size_t size = 0;
            for (const auto& [name, value] : options.environment) {
                if (name.empty() || name.size() > 255 || name.contains('=') || name.contains('\0') ||
                    value.size() > 65536 || value.contains('\0') || (size += name.size() + value.size() + 2) > 1024 * 1024)
                    throw std::runtime_error("invalid process environment");
                if (name == "PATH") search_path = value.c_str();
                if (std::ranges::any_of(overrides, [&](const std::string& entry) {
                    return std::string_view(entry).substr(0, entry.find('=')) == name;
                })) throw std::runtime_error("duplicate process environment override");
                overrides.push_back(name + "=" + value);
            }
            for (char** variable = environ; *variable; ++variable) {
                const std::string_view entry(*variable);
                if (!std::ranges::any_of(options.environment, [&](const auto& pair) { return entry.substr(0, entry.find('=')) == pair.first; }))
                    environment.push_back(*variable);
            }
            for (auto& entry : overrides) environment.push_back(entry.data());
            environment.push_back(nullptr);
        }
        const auto executable = executable_path(arguments[0], options.directory, search_path);
        if (options.stdin_fd && (*options.stdin_fd < 0 || !options.stdin_file.empty() || options.terminal))
            throw std::runtime_error("stdin descriptor requires pipe mode without an input file");
        spawn_check(posix_spawn_file_actions_init(&actions)); have_actions = true;
        spawn_check(posix_spawnattr_init(&attributes)); have_attributes = true;
        if (!options.directory.empty()) spawn_check(posix_spawn_file_actions_addchdir_np(&actions, options.directory.c_str()));
        if (options.terminal) {
            if (!options.terminal->rows || !options.terminal->columns) throw std::runtime_error("terminal dimensions must be positive");
            out[0] = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK); check(out[0], "open PTY master");
            move_fd_above_stdio(out[0]);
            check(grantpt(out[0]), "grant PTY"); check(unlockpt(out[0]), "unlock PTY");
            char slave[128]; spawn_check(ptsname_r(out[0], slave, sizeof(slave)));
            termios settings{};
            check(tcgetattr(out[0], &settings), "read terminal settings");
            if (options.terminal->raw) cfmakeraw(&settings);
            if (options.terminal->echo) settings.c_lflag |= ECHO; else settings.c_lflag &= ~static_cast<tcflag_t>(ECHO);
            check(tcsetattr(out[0], TCSANOW, &settings), "set terminal settings");
            const winsize size{options.terminal->rows, options.terminal->columns, 0, 0};
            check(ioctl(out[0], TIOCSWINSZ, &size), "set terminal size");
            spawn_check(posix_spawn_file_actions_addopen(&actions, 0, slave, O_RDWR, 0));
            spawn_check(posix_spawn_file_actions_adddup2(&actions, 0, 1));
            spawn_check(posix_spawn_file_actions_adddup2(&actions, 0, 2));
        } else {
            const auto stream = [&](int (&pipe)[2], const std::string& path, int target) {
                if (target == STDIN_FILENO && options.stdin_fd) {
                    spawn_check(posix_spawn_file_actions_adddup2(&actions, *options.stdin_fd, target));
                    return;
                }
                if (!path.empty()) {
                    if (path.size() > 16384 || path.contains('\0'))
                        throw std::runtime_error("invalid redirection path");
                    spawn_check(posix_spawn_file_actions_addopen(&actions, target, path.c_str(),
                        target ? O_WRONLY | O_CREAT | O_EXCL : O_RDONLY | O_NOCTTY | O_NONBLOCK | O_NOFOLLOW, 0600));
                    return;
                }
                check(pipe2(pipe, O_CLOEXEC), "create process pipe");
                move_fd_above_stdio(pipe[0]); move_fd_above_stdio(pipe[1]);
                const auto child_end = target == STDIN_FILENO ? 0 : 1;
                check(fcntl(pipe[1 - child_end], F_SETFL, O_NONBLOCK), "set process pipe nonblocking");
                spawn_check(posix_spawn_file_actions_adddup2(&actions, pipe[child_end], target));
            };
            stream(in, options.stdin_file, 0); stream(out, options.stdout_file, 1); stream(err, options.stderr_file, 2);
        }
        spawn_check(posix_spawn_file_actions_addclosefrom_np(&actions, 3));
        sigset_t empty, defaults;
        sigemptyset(&empty); sigfillset(&defaults);
        spawn_check(posix_spawnattr_setsigmask(&attributes, &empty));
        spawn_check(posix_spawnattr_setsigdefault(&attributes, &defaults));
        spawn_check(posix_spawnattr_setpgroup(&attributes, 0));
        spawn_check(posix_spawnattr_setflags(&attributes, (options.terminal ? POSIX_SPAWN_SETSID : POSIX_SPAWN_SETPGROUP) | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF));
        state.reaper_slot = reaper().reserve();
        char* const* env = environment.empty() ? environ : environment.data();
        spawn_check(pidfd_spawn(&state.pidfd, executable.c_str(), &actions, &attributes, argv.data(), env));
        state.pending = {}; state.result.reset(); state.exited = false;
        state.stopping.reset(); state.signal_error = 0; state.received = {};
        state.terminal = options.terminal.has_value();
        state.terminate_on_io_error = options.terminate_on_io_error; state.io_failed = false;
        state.input_close_requested = !state.terminal && in[1] < 0;
        state.input_limit = options.input_limit;
        state.input = std::exchange(in[1], -1);
        state.output = std::exchange(out[0], -1); state.error = std::exchange(err[0], -1);
        state.limit = options.output_limit;
        state.deadline = options.timeout.count() ? Clock::now() + options.timeout : Clock::time_point::max();
        ++state.generation;
        posix_spawn_file_actions_destroy(&actions); posix_spawnattr_destroy(&attributes);
        close_fd(in[0]); close_fd(out[1]); close_fd(err[1]);
        return {};
    } catch (const std::exception& error) {
        if (have_actions) posix_spawn_file_actions_destroy(&actions);
        if (have_attributes) posix_spawnattr_destroy(&attributes);
        close_fd(in[0]); close_fd(in[1]); close_fd(out[0]); close_fd(out[1]); close_fd(err[0]); close_fd(err[1]);
        if (state.pidfd < 0 && state.reaper_slot >= 0) reaper().release(state.reaper_slot);
        return std::unexpected(error.what());
    }
}

std::expected<void, std::string> Process::cancel() {
    state_->terminate(ProcessOutcome::cancelled);
    if (state_->signal_error) return std::unexpected(std::strerror(state_->signal_error));
    return {};
}
bool Process::running() const noexcept { return state_->pidfd >= 0; }
const std::optional<ProcessResult>& Process::result() const noexcept { return state_->result; }

std::string_view Process::output(bool stderr_stream) const noexcept {
    const auto& r = state_->result ? *state_->result : state_->pending;
    std::string_view text = stderr_stream ? r.stderr_text : r.stdout_text;
    if (text.size() > state_->limit) text.remove_prefix(text.size() - state_->limit);
    return text;
}

std::uint64_t Process::output_offset(bool stderr_stream) const noexcept {
    return state_->received[stderr_stream ? 1 : 0] - output(stderr_stream).size();
}

std::array<std::uint64_t, 2> Process::output_counts() const noexcept { return state_->received; }

std::string_view Process::error() const noexcept {
    return state_->result ? state_->result->error : state_->pending.error;
}

std::size_t Process::queued() const noexcept { return state_->queue.size() - state_->sent; }
std::size_t Process::input_discarded() const noexcept {
    return state_->result ? state_->result->stdin_discarded : state_->pending.stdin_discarded;
}

std::expected<std::size_t, std::string> Process::write(std::string_view data) {
    auto& s = *state_;
    if (s.input_close_requested) return std::unexpected("process input is closed");
    const auto accepted = std::min(data.size(), s.input_limit - queued());
    if (!accepted) return 0;
    if (accepted > s.input_limit - s.queue.size()) { s.queue.erase(0, s.sent); s.sent = 0; }
    s.queue.append(data.substr(0, accepted));
    ++s.generation;
    return accepted;
}

std::expected<void, std::string> Process::close_input() {
    auto& s = *state_;
    if (s.terminal) return std::unexpected("a PTY is bidirectional; send the terminal EOF character or a signal");
    s.input_close_requested = true;
    if (!queued()) s.end_input();
    ++s.generation;
    return {};
}

std::expected<void, std::string> Process::resize(unsigned short rows, unsigned short columns) {
    if (!state_->terminal || state_->output < 0 || !rows || !columns) return std::unexpected("resize requires an active PTY and positive dimensions");
    const winsize size{rows, columns, 0, 0};
    if (ioctl(state_->output, TIOCSWINSZ, &size) < 0) return std::unexpected(std::strerror(errno));
    return {};
}

std::expected<void, std::string> Process::hangup() {
    if (!state_->terminal || state_->output < 0) return std::unexpected("hangup requires an active PTY");
    state_->end_input();
    close_fd(state_->output);
    ++state_->generation;
    return {};
}

std::expected<void, std::string> Process::signal(int number) {
    if (!running() || number <= 0 || number >= NSIG) return std::unexpected("signal requires an active process and valid signal");
    if (pidfd_send_signal(state_->pidfd, number, nullptr, PIDFD_SIGNAL_PROCESS_GROUP) < 0)
        return std::unexpected(std::strerror(errno));
    return {};
}

ProcessWait Process::prepare_wait() {
    auto& state = *state_;
    ProcessWait wait;
    wait.generation = ++state.generation;
    if (state.pidfd < 0) return wait;
    wait.fds = {{{state.output, POLLIN, 0}, {state.error, POLLIN, 0}, {state.exit_fd(), POLLIN, 0},
        {queued() ? state.input : -1, POLLOUT, 0}}};
    if (state.io_failed) wait.fds[0].fd = wait.fds[1].fd = wait.fds[3].fd = -1;
    if (state.terminal && queued()) wait.fds[0].events |= POLLOUT;
    if (!state.stopping && state.deadline != Clock::time_point::max()) wait.deadline = state.deadline;
    return wait;
}

bool Process::dispatch(const ProcessWait& ready, std::array<std::string, 2>* chunks) {
    if (chunks) for (auto& chunk : *chunks) chunk.clear();
    auto& state = *state_;
    if (ready.generation != state.generation || ready.fds[0].fd != (state.io_failed ? -1 : state.output) ||
        ready.fds[1].fd != (state.io_failed ? -1 : state.error) ||
        ready.fds[2].fd != state.exit_fd() ||
        ready.fds[3].fd != (!state.io_failed && queued() ? state.input : -1)) return false;
    ++state.generation;
    if (state.pidfd < 0) return false;
    try {
        const auto& writer = ready.fds[state.terminal ? 0 : 3];
        if (queued() && (writer.revents & (POLLOUT | POLLERR | POLLHUP | POLLNVAL))) {
            const auto count = write_pipe(writer.fd, state.queue.data() + state.sent, std::min<std::size_t>(queued(), 65536));
            if (count < 0 && (errno == EPIPE || (state.terminal && errno == EIO))) state.end_input();
            else if (count < 0 && errno != EAGAIN && errno != EINTR) check(-1, "write process input");
            else if (count > 0) {
                state.sent += static_cast<std::size_t>(count);
                if (!queued()) { state.queue.clear(); state.sent = 0; if (state.input_close_requested) state.end_input(); }
            }
        }
        for (unsigned stream = 0; stream < 2; ++stream) {
            int& fd = stream == 0 ? state.output : state.error;
            if (!(ready.fds[stream].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) || fd < 0) continue;
            auto* chunk = chunks ? &(*chunks)[stream] : nullptr;
            const bool direct = chunk && chunk->capacity() >= chunk_limit;
            for (unsigned reads = 0; reads < read_limit; ++reads) {
                char buffer[chunk_limit / read_limit];
                const auto size = direct ? read_chunk(fd, *chunk) : ::read(fd, buffer, sizeof(buffer));
                if (size == 0 || (size < 0 && state.terminal && errno == EIO)) {
                    if (state.terminal && !state.terminate_on_io_error && !state.exited) {
                        state.io_failed = true;
                        state.end_input();
                        break;
                    }
                    close_fd(fd);
                    if (state.terminal) state.end_input();
                    break;
                }
                if (size < 0) {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    check(-1, "read process output");
                }
                const auto count = static_cast<std::size_t>(size);
                if (direct) state.capture(stream, std::string_view(*chunk).substr(chunk->size() - count));
                else {
                    if (chunk) chunk->append(buffer, count);
                    state.capture(stream, {buffer, count});
                }
                if (chunk && chunk->size() == chunk_limit) break;
            }
        }
        if (ready.fds[2].revents) state.exited = true;
        if (state.exited && state.output < 0 && state.error < 0) return state.finish();
        if (Clock::now() >= state.deadline) state.terminate(ProcessOutcome::timed_out);
        if (state.exited && (state.io_failed || state.stopping)) return state.finish();
        return false;
    } catch (const std::exception& error) {
        state.pending.error = error.what();
        if (state.terminate_on_io_error) {
            close_fd(state.output); close_fd(state.error);
            state.terminate(ProcessOutcome::failed);
        } else state.io_failed = true;
        return false;
    }
}

std::expected<void, std::string> launch(std::span<const std::string> arguments, const std::string& directory) {
    int report[2]{-1, -1}, nullfd = -1;
    try {
        const auto argv = argv_for(arguments, directory);
        const auto executable = executable_path(arguments[0], directory, getenv("PATH"));
        nullfd = open("/dev/null", O_RDWR | O_CLOEXEC); check(nullfd, "open /dev/null");
        check(pipe2(report, O_CLOEXEC), "launch result pipe");
        for (auto* fd : {&nullfd, &report[0], &report[1]}) move_fd_above_stdio(*fd);
        const pid_t child = _Fork(); check(child, "fork launch");
        if (!child) {
            ::close(report[0]);
            int error = 0;
            if (setsid() < 0) error = errno;
            if (!error) {
                const pid_t detached = _Fork();
                if (detached < 0) error = errno;
                else if (detached > 0) _exit(0);
            }
            if (!error && !directory.empty() && chdir(directory.c_str()) < 0) error = errno;
            for (int fd = 0; !error && fd < 3; ++fd) if (dup2(nullfd, fd) < 0) error = errno;
            if (!error && syscall(SYS_close_range, 3U, UINT_MAX, CLOSE_RANGE_CLOEXEC) < 0) error = errno;
            sigset_t empty;
            sigemptyset(&empty);
            if (!error && sigprocmask(SIG_SETMASK, &empty, nullptr) < 0) error = errno;
            if (!error) { execve(executable.c_str(), argv.data(), environ); error = errno; }
            while (::write(report[1], &error, sizeof(error)) < 0 && errno == EINTR) {}
            _exit(127);
        }
        close_fd(report[1]); close_fd(nullfd);
        while (waitpid(child, nullptr, 0) < 0) if (errno != EINTR) check(-1, "reap launch helper");
        int error = 0;
        ssize_t received;
        do { received = ::read(report[0], &error, sizeof(error)); } while (received < 0 && errno == EINTR);
        check(static_cast<int>(received), "read launch result");
        close_fd(report[0]);
        if (received) throw std::system_error(error, std::generic_category(), "launch application");
        return {};
    } catch (const std::exception& error) {
        close_fd(report[0]); close_fd(report[1]); close_fd(nullfd);
        return std::unexpected(error.what());
    }
}

ssize_t write_pipe(int fd, const char* data, std::size_t size) {
    sigset_t block, previous, pending;
    sigemptyset(&block); sigaddset(&block, SIGPIPE);
    const int error = pthread_sigmask(SIG_BLOCK, &block, &previous);
    if (error) { errno = error; return -1; }
    sigpending(&pending); const bool existed = sigismember(&pending, SIGPIPE);
    const auto result = write(fd, data, size); const int saved = errno;
    if (result < 0 && saved == EPIPE && !existed) {
        timespec timeout{};
        while (sigtimedwait(&block, nullptr, &timeout) < 0 && errno == EINTR) {}
    }
    pthread_sigmask(SIG_SETMASK, &previous, nullptr); errno = saved; return result;
}

}
