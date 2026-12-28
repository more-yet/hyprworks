#pragma once

#include <hyprworks/dbus.hpp>
#include <gio/gio.h>
#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace hyprworks::lua {

struct Printer {
    std::string name, description, location;
    bool default_printer = false;
};

struct PrintJob {
    struct Document {
        dbus::FileDescriptor fd;
        std::uint64_t size;
        explicit Document(dbus::FileDescriptor fd);
    };
    struct Options {
        std::string printer{}, title{}, destination{};
        std::vector<std::pair<std::string, std::string>> values{};
        std::optional<Document> document;
    };
    std::uint64_t token = 0;
    std::vector<Printer> printers;
    std::string error;
    std::atomic<bool> done{false};
    std::unique_ptr<GCancellable, decltype(&g_object_unref)> cancellation{g_cancellable_new(), g_object_unref};
    std::thread thread;
    PrintJob(std::uint64_t token, int wake, Options options);
    ~PrintJob();
    void cancel() noexcept;
    void check() const;
};

}
