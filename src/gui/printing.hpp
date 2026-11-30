#pragma once

#include <hyprworks/dbus.hpp>
#include <atomic>
#include <chrono>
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
    std::atomic<bool> cancelled{false}, done{false};
    std::chrono::steady_clock::time_point deadline;
    std::thread worker;
    PrintJob(std::uint64_t token, int wake, Options options);
    ~PrintJob();
    void check() const;
};

}
