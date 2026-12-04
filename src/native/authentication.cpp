#include <hyprworks/authentication.hpp>
#include <security/pam_appl.h>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <pwd.h>
#include <stdexcept>
#include <sys/eventfd.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>

namespace hyprworks::authentication {
namespace {
std::atomic<unsigned> active_sessions{0};
}

struct Session::State {
    std::mutex mutex;
    std::condition_variable changed;
    int fd = -1;
    std::string service;
    Clock::time_point deadline;
    std::optional<Prompt> prompt;
    std::optional<Result> result;
    std::vector<std::string> responses;
    std::uint64_t next_prompt = 0;
    bool delivered = false, answered = false, cancelled = false, done = false, reserved = true;

    State(std::string_view service, std::chrono::milliseconds timeout, std::uint64_t previous)
        : service(service), deadline(Clock::now() + timeout), next_prompt(previous) {
        if (active_sessions.fetch_add(1) >= 8) {
            active_sessions.fetch_sub(1);
            throw std::runtime_error("authentication session limit reached (8)");
        }
        fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (fd < 0) {
            active_sessions.fetch_sub(1);
            throw std::system_error(errno, std::generic_category(), "authentication event descriptor");
        }
    }
    ~State() {
        wipe();
        if (fd >= 0) ::close(fd);
        if (reserved) active_sessions.fetch_sub(1);
    }
    void wipe() {
        for (auto& response : responses) explicit_bzero(response.data(), response.size());
        responses.clear();
    }
    void notify() {
        const std::uint64_t one = 1;
        while (::write(fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
    }
    void retire(Outcome outcome, std::string error = {}) {
        cancelled = true;
        prompt.reset();
        wipe();
        result = Result{outcome, std::move(error)};
        changed.notify_all();
        notify();
    }
    static int conversation(int count, const pam_message** messages, pam_response** output, void* data) noexcept {
        auto& state = *static_cast<State*>(data);
        if (count < 1 || count > 16) return PAM_CONV_ERR;
        try {
            std::unique_lock lock(state.mutex);
            if (state.cancelled || Clock::now() >= state.deadline || state.next_prompt == UINT64_MAX) return PAM_CONV_ERR;
            Prompt prompt;
            prompt.id = ++state.next_prompt;
            for (int i = 0; i < count; ++i) {
                if (!messages[i] || !messages[i]->msg || strnlen(messages[i]->msg, 4097) > 4096) return PAM_CONV_ERR;
                MessageKind kind;
                switch (messages[i]->msg_style) {
                case PAM_PROMPT_ECHO_OFF: kind = MessageKind::secret; break;
                case PAM_PROMPT_ECHO_ON: kind = MessageKind::text; break;
                case PAM_TEXT_INFO: kind = MessageKind::information; break;
                case PAM_ERROR_MSG: kind = MessageKind::error; break;
                default: return PAM_CONV_ERR;
                }
                prompt.messages.push_back({kind, messages[i]->msg});
            }
            state.prompt = std::move(prompt);
            state.delivered = false;
            state.answered = false;
            state.notify();
            state.changed.wait_until(lock, state.deadline, [&] { return state.cancelled || state.answered; });
            if (state.cancelled || !state.answered || Clock::now() >= state.deadline) {
                state.prompt.reset();
                state.wipe();
                return PAM_CONV_ERR;
            }
            auto* replies = static_cast<pam_response*>(std::calloc(static_cast<std::size_t>(count), sizeof(pam_response)));
            if (!replies) return PAM_BUF_ERR;
            for (int i = 0; i < count; ++i) {
                if (messages[i]->msg_style != PAM_PROMPT_ECHO_OFF && messages[i]->msg_style != PAM_PROMPT_ECHO_ON) continue;
                replies[i].resp = strdup(state.responses[static_cast<std::size_t>(i)].c_str());
                if (!replies[i].resp) {
                    for (int j = 0; j < i; ++j) if (replies[j].resp) {
                        explicit_bzero(replies[j].resp, std::strlen(replies[j].resp));
                        std::free(replies[j].resp);
                    }
                    std::free(replies);
                    state.wipe();
                    return PAM_BUF_ERR;
                }
            }
            state.prompt.reset();
            state.wipe();
            *output = replies;
            return PAM_SUCCESS;
        } catch (...) {
            return PAM_CONV_ERR;
        }
    }
    void run() {
        int status = PAM_SYSTEM_ERR;
        std::vector<char> buffer(65536);
        passwd user{}, *found = nullptr;
        pam_handle_t* pam = nullptr;
        const pam_conv conv{conversation, this};
        if (getpwuid_r(getuid(), &user, buffer.data(), buffer.size(), &found) == 0 && found) {
            status = pam_start(service.c_str(), user.pw_name, &conv, &pam);
            if (status == PAM_SUCCESS) status = pam_authenticate(pam, PAM_DISALLOW_NULL_AUTHTOK);
            if (status == PAM_SUCCESS) status = pam_acct_mgmt(pam, PAM_DISALLOW_NULL_AUTHTOK);
        }
        if (pam) {
            const int ended = pam_end(pam, status);
            if (status == PAM_SUCCESS) status = ended;
        }
        std::lock_guard lock(mutex);
        done = true;
        prompt.reset();
        wipe();
        if (!cancelled) {
            if (Clock::now() >= deadline) result = Result{Outcome::failed, "authentication timed out"};
            else if (status == PAM_SUCCESS) result = Result{Outcome::authenticated, {}};
            else if (status == PAM_AUTH_ERR || status == PAM_USER_UNKNOWN || status == PAM_MAXTRIES ||
                status == PAM_PERM_DENIED || status == PAM_ACCT_EXPIRED || status == PAM_NEW_AUTHTOK_REQD)
                result = Result{Outcome::denied, "authentication denied"};
            else result = Result{Outcome::failed, "PAM authentication failed"};
        }
        reserved = false;
        active_sessions.fetch_sub(1);
        notify();
    }
};

Session::Session() = default;
Session::~Session() { cancel(); }

std::expected<void, std::string> Session::start(std::string_view service, std::chrono::milliseconds timeout) {
    if (service.empty() || service.size() > 128 || service.find_first_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string_view::npos)
        return std::unexpected("invalid PAM service name");
    if (timeout < std::chrono::milliseconds(1) || timeout > std::chrono::minutes(2))
        return std::unexpected("authentication timeout must be between 1 and 120000 milliseconds");
    if (state_) {
        std::lock_guard lock(state_->mutex);
        if (!state_->done || state_->result) return std::unexpected("authentication is pending or draining");
        previous_prompt_ = state_->next_prompt;
    }
    try {
        state_.reset();
        auto state = std::make_shared<State>(service, timeout, previous_prompt_);
        std::thread([state] {
            try { state->run(); }
            catch (...) {
                std::lock_guard lock(state->mutex);
                state->done = true;
                state->prompt.reset();
                state->wipe();
                if (!state->cancelled) state->result = Result{Outcome::failed, {}};
                state->reserved = false;
                active_sessions.fetch_sub(1);
                state->notify();
            }
        }).detach();
        state_ = std::move(state);
        ++generation_;
        return {};
    } catch (const std::exception& error) {
        return std::unexpected(error.what());
    }
}

std::expected<void, std::string> Session::respond(std::uint64_t id, std::span<const std::string_view> responses) {
    if (!state_) return std::unexpected("authentication is not running");
    std::lock_guard lock(state_->mutex);
    if (state_->cancelled || !state_->prompt || state_->prompt->id != id || state_->answered ||
        Clock::now() >= state_->deadline) return std::unexpected("authentication prompt is stale");
    if (responses.size() != state_->prompt->messages.size()) return std::unexpected("one response per PAM message is required");
    for (const auto response : responses)
        if (response.size() > 4096 || response.contains('\0')) return std::unexpected("invalid PAM response");
    state_->wipe();
    state_->responses.reserve(responses.size());
    for (const auto response : responses) state_->responses.emplace_back(response);
    state_->answered = true;
    state_->changed.notify_all();
    return {};
}

void Session::cancel() noexcept {
    if (!state_) return;
    std::lock_guard lock(state_->mutex);
    if (!state_->cancelled && (!state_->done || state_->result)) state_->retire(Outcome::cancelled);
}

bool Session::busy() const noexcept {
    if (!state_) return false;
    std::lock_guard lock(state_->mutex);
    return !state_->done || state_->result.has_value();
}

WaitSet Session::prepare_wait() {
    WaitSet wait;
    wait.generation = ++generation_;
    if (!state_) return wait;
    std::lock_guard lock(state_->mutex);
    wait.fd.fd = state_->fd;
    if (!state_->done && !state_->cancelled) wait.deadline = state_->deadline;
    if ((state_->prompt && !state_->delivered) || state_->result) wait.deadline = Clock::time_point::min();
    return wait;
}

Update Session::dispatch(const WaitSet& wait) {
    if (!state_ || wait.generation != generation_ || wait.fd.fd != state_->fd) return {};
    ++generation_;
    std::lock_guard lock(state_->mutex);
    std::uint64_t value;
    while (::read(state_->fd, &value, sizeof(value)) < 0 && errno == EINTR) {}
    if (!state_->done && !state_->cancelled && Clock::now() >= state_->deadline)
        state_->retire(Outcome::failed, "authentication timed out");
    Update update;
    if (state_->prompt && !state_->delivered) {
        update.prompt = state_->prompt;
        state_->delivered = true;
    }
    update.result = std::exchange(state_->result, {});
    if (state_->done && state_->fd >= 0) ::close(std::exchange(state_->fd, -1));
    return update;
}

}
