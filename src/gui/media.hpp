#pragma once

#include "images.hpp"
#include "windows.hpp"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace hyprworks::lua {

struct MediaJob {
    enum class Kind { png, video };
    struct Frame {
        std::shared_ptr<Image> image;
        std::int64_t timestamp = 0;
        unsigned char* pixels = nullptr;
        int stride = 0;
    };
    Kind kind;
    std::string path, error;
    std::atomic<bool> cancelled{false}, done{false};
    std::atomic<std::uint64_t> bytes{0}, frames{0};
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Frame> queue;
    std::thread worker;
    std::chrono::steady_clock::time_point started;
    std::int64_t finish_timestamp = 0;
    bool finishing = false;
    MediaJob(Kind kind, std::string path, int wake, int fps, std::shared_ptr<Image> image = {});
    ~MediaJob();
    bool submit(std::shared_ptr<Image> image);
    void finish();
    void cancel();
};

struct MediaFileBinding {
    Gui& gui;
    MediaJob job;
    std::unique_ptr<Capture> capture;
    std::array<int, 4> crop{};
    int handle = -2, callback = -2;
    std::uint64_t generation = 0, dropped = 0;
    std::string error;
    bool closed = false, finishing = false;
    MediaFileBinding(Gui& gui, MediaJob::Kind kind, std::string path, int fps, std::shared_ptr<Image> image = {});
    void stop();
    void close();
};

std::shared_ptr<Image> crop_image(const std::shared_ptr<Image>& source,
    std::int64_t x, std::int64_t y, std::int64_t width, std::int64_t height);
void register_media(lua_State* lua);
void register_image_methods(lua_State* lua);
void prepare_media(Gui& gui, WaitSet& wait);
int dispatch_media(Gui& gui);
void close_media(Gui& gui);

}
