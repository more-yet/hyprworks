#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <cairo.h>

namespace hyprworks::lua {

struct Images;
struct Image {
    Images& images;
    std::string path, encoded, icon, theme, error;
    int width = 0, height = 0, channels = 0, pixels = 0;
    int icon_size = 0, max_width = 8192, max_height = 8192;
    cairo_surface_t* surface = nullptr;
    std::size_t bytes = 0;
    enum class State { pending, decoding, ready };
    std::atomic<State> state{State::pending};
    std::atomic<bool> cancelled{false};
    std::optional<bool> opaque;
    explicit Image(Images& owner) : images(owner) {}
    void allocate();
    void set_data(std::string_view data);
    bool ready() const { return state.load(std::memory_order_acquire) == State::ready; }
    void publish();
    ~Image();
};

struct Images {
    static constexpr std::size_t limit = 128 * 1024 * 1024;
    static constexpr std::size_t input_limit = 8 * 1024 * 1024;
    int wake_fd;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::weak_ptr<Image>> queue;
    std::atomic<std::size_t> bytes{0};
    std::atomic<std::size_t> collection_request{0};
    std::thread decode_thread;
    std::atomic<bool> stopping{false};
    std::atomic<bool> stopped{true};
    std::atomic<bool> wake_pending{false};
    explicit Images(int wake_fd) : wake_fd(wake_fd) {}
    void run();
    void request_stop();
    void stop();
    bool submit(const std::shared_ptr<Image>& image);
    ~Images();
};

}
