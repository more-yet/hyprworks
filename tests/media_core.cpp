#include "../src/gui/media.hpp"
#ifdef HYPRWORKS_HAS_PORTAL
#include "../src/gui/screenshots.hpp"
#endif
#include <hyprworks/host.hpp>
#include <cassert>
#include <filesystem>
#include <iostream>
#include <poll.h>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <unistd.h>

using namespace hyprworks;
using namespace hyprworks::lua;
using namespace std::chrono_literals;

int main() {
    const auto root = *host::temporary(std::filesystem::temp_directory_path(), true);
    const auto png = root + "/capture.png";
    Images images;
    auto image = std::make_shared<Image>(images);
    image->width = 64; image->height = 48; image->allocate();
    auto* painter = cairo_create(image->surface);
    cairo_set_source_rgb(painter, 0.2, 0.4, 0.8); cairo_paint(painter); cairo_destroy(painter);
    image->publish();
    const int wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    assert(wake >= 0);
    const auto wait = [&](auto& job) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (!job.done.load(std::memory_order_acquire)) {
            assert(std::chrono::steady_clock::now() < deadline);
            pollfd event{wake, POLLIN, 0};
            assert(poll(&event, 1, 10) >= 0);
            std::uint64_t value;
            if (read(wake, &value, sizeof(value)) < 0) assert(errno == EAGAIN || errno == EINTR);
        }
    };
    auto cropped = image->crop(7, 5, 17, 19);
    assert(images.submit(image) && images.submit(cropped));
    assert(images.queue.empty() && image->ready() && cropped->ready());
    {
        MediaJob first(MediaJob::Kind::png, png, wake, 0, image);
        MediaJob second(MediaJob::Kind::png, root + "/crop.png", wake, 0, cropped);
        cropped.reset();
        wait(first); wait(second);
        assert(first.error.empty() && second.error.empty());
    }
    try { (void)image->crop(63, 0, 2, 1); assert(false); }
    catch (const std::runtime_error&) {}
#ifdef HYPRWORKS_HAS_PORTAL
    dbus::FileDescriptor encoded;
    {
        MediaJob encoding(MediaJob::Kind::encoded_png, {}, wake, 0, image);
        wait(encoding);
        assert(encoding.error.empty());
        encoded = encoding.encoded;
    }
    assert(pwrite(encoded.get(), "x", 1, 0) < 0 && errno == EPERM);
    const auto storage = root + "/screenshots";
    std::string published;
    {
        ScreenshotStore store(storage);
        try { ScreenshotStore second(storage); assert(false); }
        catch (const std::system_error&) {}
        for (unsigned i = 1; i <= 4; ++i) store.admit(i, encoded, wake);
        try { store.admit(5, encoded, wake); assert(false); }
        catch (const std::runtime_error&) {}
        for (unsigned i = 1; i <= 4; ++i) store.cancel(i);
        while (!store.jobs.empty()) {
            wait(*store.jobs.back());
            assert(store.complete(store.jobs.size() - 1));
            const auto abandoned = store.jobs.back()->path;
            store.finish(store.jobs.size() - 1, false);
            assert(!std::filesystem::exists(abandoned));
        }
        store.admit(6, encoded, wake);
        wait(*store.jobs[0]);
        assert(store.complete(0));
        assert(store.jobs[0]->error.empty());
        published = store.jobs[0]->path;
        store.finish(0, true);
    }
    assert(std::filesystem::exists(published));
    {
        ScreenshotStore store(storage);
        for (unsigned i = 0; i < ScreenshotStore::file_limit - 1; ++i) {
            store.admit(i + 7, encoded, wake); wait(*store.jobs[0]);
            assert(store.complete(0));
            store.finish(0, true);
        }
        try { store.admit(50, encoded, wake); assert(false); }
        catch (const std::runtime_error&) {}
        const int reader = open(published.c_str(), O_RDONLY | O_CLOEXEC);
        assert(reader >= 0);
        store.expire(ScreenshotStore::Clock::now() + ScreenshotStore::lifetime + 1s);
        assert(!std::filesystem::exists(published));
        char signature[8];
        assert(read(reader, signature, sizeof(signature)) == sizeof(signature));
        close(reader);
        store.admit(51, encoded, wake);
    }
    for (const auto& entry : std::filesystem::directory_iterator(storage))
        assert(entry.path().filename() == ".lock");
#endif
#ifdef HYPRWORKS_HAS_RECORDING
    {
        MediaJob recording(MediaJob::Kind::video, root + "/recording.mkv", wake, 30);
        assert(recording.submit(image));
        recording.finish();
        assert(!recording.submit(image));
        wait(recording);
        assert(recording.error.empty() && recording.frames >= 1 && recording.bytes > 0);
    }
    {
        MediaJob cancelled(MediaJob::Kind::video, root + "/cancelled.mkv", wake, 30);
        cancelled.cancel();
        assert(!cancelled.submit(image));
        wait(cancelled);
        assert(!cancelled.error.empty() && !std::filesystem::exists(root + "/cancelled.mkv"));
    }
#endif
    image.reset();
    assert(images.bytes == 0);
    close(wake);
    std::filesystem::remove_all(root);
    std::cout << "Media: immutable frame ownership, concurrent PNG jobs, crop bounds and recording shutdown passed\n";
}
