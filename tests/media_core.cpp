#include "../src/gui/media.hpp"
#include <hyprworks/host.hpp>
#include <cassert>
#include <filesystem>
#include <iostream>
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
    cairo_surface_flush(image->surface); image->ready = true;
    const int wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    assert(wake >= 0);
    const auto wait = [&](MediaJob& job) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (!job.done.load(std::memory_order_acquire)) {
            assert(std::chrono::steady_clock::now() < deadline);
            pollfd event{wake, POLLIN, 0};
            assert(poll(&event, 1, 10) >= 0);
            std::uint64_t value;
            (void)read(wake, &value, sizeof(value));
        }
    };
    auto cropped = crop_image(image, 7, 5, 17, 19);
    {
        MediaJob first(MediaJob::Kind::png, png, wake, 0, image);
        MediaJob second(MediaJob::Kind::png, root + "/crop.png", wake, 0, cropped);
        cropped.reset();
        wait(first); wait(second);
        assert(first.error.empty() && second.error.empty());
    }
    try { (void)crop_image(image, 63, 0, 2, 1); assert(false); }
    catch (const std::runtime_error&) {}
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
