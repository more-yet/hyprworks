#pragma once

#include <hyprworks/action.hpp>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <poll.h>

namespace hyprworks::desktop {

using Clock = std::chrono::steady_clock;
struct Action {
    std::string id, name;
    bool operator==(const Action&) const = default;
};
struct Entry {
    std::string id, name, generic_name, comment, icon, executable, filename, startup_wm_class;
    std::vector<std::string> keywords, categories, mime_types;
    std::vector<Action> actions;
    bool visible = false, terminal = false, supports_files = false, supports_uris = false;
    bool operator==(const Entry&) const = default;
};
struct Snapshot {
    std::uint64_t revision = 0;
    std::vector<Entry> entries;
};
enum class Phase { stopped, ready, failed };
struct Status {
    Phase phase = Phase::stopped;
    std::string error;
};
struct WaitSet {
    std::vector<pollfd> fds;
    std::optional<Clock::time_point> deadline;
private:
    friend class DesktopEntries;
    std::uint64_t generation = 0;
};
struct Update {
    bool status_changed = false, snapshot_changed = false;
    std::optional<ActionResult> result;
};

struct ContentType {
    std::string path, mime, error;
    bool uncertain = false;
};

class MimeJob {
public:
    MimeJob(std::span<const std::string_view> paths, int wake);
    ~MimeJob();
    MimeJob(const MimeJob&) = delete;
    MimeJob& operator=(const MimeJob&) = delete;
    void cancel() noexcept { cancelled_ = true; }
    bool done() const noexcept { return done_.load(std::memory_order_acquire); }
    std::vector<ContentType> take_results();
private:
    std::vector<ContentType> results_;
    std::atomic<bool> cancelled_{false}, done_{false};
    std::thread thread_;
};

class DesktopEntries {
public:
    DesktopEntries();
    ~DesktopEntries();
    DesktopEntries(const DesktopEntries&) = delete;
    DesktopEntries& operator=(const DesktopEntries&) = delete;
    std::expected<void, std::string> start();
    std::optional<ActionResult> stop() noexcept;
    void refresh();
    WaitSet prepare_wait();
    Update dispatch(const WaitSet& ready);
    const Status& status() const noexcept;
    std::shared_ptr<const Snapshot> snapshot() const noexcept;
    std::expected<std::uint64_t, std::string> launch(std::string_view id, std::span<const std::string_view> uris = {},
        std::string_view action = {}, std::string_view activation_token = {});
    std::expected<std::uint64_t, std::string> launch(std::string_view id, std::span<const std::string_view> uris,
        std::string_view action, std::string_view activation_token, std::string_view scope);
    std::expected<void, std::string> cancel(std::uint64_t action);
private:
    struct State;
    std::unique_ptr<State> state_;
};

}
