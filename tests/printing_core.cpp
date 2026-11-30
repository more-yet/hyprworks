#include "../src/gui/printing.hpp"
#include <hyprworks/host.hpp>
#include <cassert>
#include <filesystem>
#include <fcntl.h>
#include <iostream>
#include <sys/eventfd.h>
#include <unistd.h>

using namespace hyprworks;
using namespace hyprworks::lua;
using namespace std::chrono_literals;

int main() {
    const auto root = *host::temporary(std::filesystem::temp_directory_path(), true);
    const auto source = root + "/document";
    const auto output = root + "/printed";
    assert(host::write_file(source, "%PDF-1.7\nowned document\n", false));
    const int fd = open(source.c_str(), O_RDONLY | O_CLOEXEC);
    assert(fd >= 0);
    auto descriptor = *dbus::FileDescriptor::duplicate(fd);
    PrintJob::Document document(descriptor);
    close(fd);
    const int wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    assert(wake >= 0);
    const auto wait = [&](PrintJob& job) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!job.done.load(std::memory_order_acquire)) {
            assert(std::chrono::steady_clock::now() < deadline);
            pollfd event{wake, POLLIN, 0};
            assert(poll(&event, 1, 10) >= 0);
            std::uint64_t value;
            if (read(wake, &value, sizeof(value)) < 0) assert(errno == EAGAIN || errno == EINTR);
        }
    };
    {
        PrintJob job(1, wake, {.destination = output, .document = document});
        wait(job);
        assert(job.error.empty());
        assert(*host::read_file(output, 1024) == *host::read_file(source, 1024));
    }
    {
        PrintJob job(2, wake, {.destination = output, .document = document});
        wait(job);
        assert(!job.error.empty());
        assert(*host::read_file(output, 1024) == *host::read_file(source, 1024));
        assert(std::distance(std::filesystem::directory_iterator(root), {}) == 2);
    }
    const int large = open(source.c_str(), O_RDWR | O_CLOEXEC);
    assert(large >= 0 && ftruncate(large, 256 * 1024 * 1024) == 0);
    close(large);
    {
        PrintJob job(3, wake, {.destination = root + "/cancelled", .document = PrintJob::Document(descriptor)});
        job.cancelled = true;
        wait(job);
        assert(!job.error.empty() && !std::filesystem::exists(root + "/cancelled"));
        assert(std::distance(std::filesystem::directory_iterator(root), {}) == 2);
    }
    int pipe[2];
    assert(pipe2(pipe, O_CLOEXEC) == 0);
    try { PrintJob::Document invalid(*dbus::FileDescriptor::duplicate(pipe[0])); assert(false); }
    catch (const std::runtime_error&) {}
    close(pipe[0]); close(pipe[1]);
    close(wake);
    std::filesystem::remove_all(root);
    std::cout << "Printing: descriptor ownership, atomic commit, collision preservation and cancellation cleanup passed\n";
}
