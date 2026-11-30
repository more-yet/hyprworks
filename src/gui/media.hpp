#pragma once

#include "images.hpp"
#include "windows.hpp"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#ifdef HYPRWORKS_HAS_DBUS
#include <hyprworks/dbus.hpp>
#endif

namespace hyprworks::lua {

inline constexpr char image_type[] = "hyprworks.image";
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
    enum class Kind { png, encoded_png, video };
    struct Frame {
        std::shared_ptr<Image> image;
        std::int64_t timestamp = 0;
        unsigned char* pixels = nullptr;
        int stride = 0;
    };
    Kind kind;
    std::string path, error;
#ifdef HYPRWORKS_HAS_DBUS
    dbus::FileDescriptor encoded;
#endif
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
int push_image(lua_State* lua, const std::shared_ptr<Image>& image);
void prepare_media(Gui& gui, WaitSet& wait);
int dispatch_media(Gui& gui);
void close_media(Gui& gui);

}
