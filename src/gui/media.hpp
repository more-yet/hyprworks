#pragma once

#include "images.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>
#include <lua.hpp>
#include <hyprworks/dbus.hpp>

namespace hyprworks::lua {

struct Gui;
struct Capture;
struct WaitSet;

struct ImageLoadBinding {
    static constexpr std::size_t limit = 16;
    Gui& gui;
    std::shared_ptr<Image> image;
    int handle = LUA_NOREF, callback = LUA_NOREF;
    std::uint64_t generation = 0;
    bool closed = false;
    ImageLoadBinding(Gui& gui, std::shared_ptr<Image> image) : gui(gui), image(std::move(image)) {}
    void close();
};

struct MediaJob {
    enum class Kind { png, encoded_png, copied_png, recording };
    struct Frame {
        std::shared_ptr<Image> image;
        std::int64_t timestamp = 0;
        unsigned char* pixels = nullptr;
        int stride = 0;
    };
    Kind kind;
    std::string path, error, warning;
    dbus::FileDescriptor encoded;
    std::atomic<bool> cancelled{false}, done{false}, finishing{false};
    std::atomic<std::uint64_t> bytes{0}, frames{0};
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Frame> queue;
    std::thread thread;
    std::chrono::steady_clock::time_point started;
    std::int64_t finish_timestamp = 0;
    MediaJob(Kind kind, std::string path, int wake, int fps, std::shared_ptr<Image> image = {}, dbus::FileDescriptor input = {},
        std::array<std::string, 2> sources = {});
    ~MediaJob();
    bool submit(std::shared_ptr<Image> image);
    void finish(std::string reason = {}) {
        std::lock_guard lock(mutex);
        if (finishing || done) return;
        warning = std::move(reason);
        finish_timestamp = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count();
        finishing = true;
        changed.notify_one();
    }
    void cancel();
};

struct MediaFileBinding {
    Gui& gui;
    MediaJob job;
    std::unique_ptr<Capture> capture;
    int handle = LUA_NOREF, callback = LUA_NOREF;
    std::uint64_t generation = 0, dropped = 0;
    std::string error;
    bool closed = false;
    MediaFileBinding(Gui& gui, MediaJob::Kind kind, std::string path, int fps, std::shared_ptr<Image> image = {}, dbus::FileDescriptor input = {},
        std::array<std::string, 2> sources = {});
    ~MediaFileBinding();
    void stop();
    void close();
};

void register_media(lua_State* lua);
void prepare_media(Gui& gui, WaitSet& wait);
int dispatch_media(Gui& gui);
void close_media(Gui& gui);

}
