#pragma once

#include "ext-data-control-v1-client.h"
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace hyprworks::lua {
struct Portal;
struct Offer;
struct WaitSet;
struct PortalClipboard {
    struct Write {
        std::uint32_t serial = 0;
        std::string mime;
        int fd = -1;
        bool announced = false, delivered = false;
        std::chrono::steady_clock::time_point deadline;
    };
    Portal& portal;
    std::string session;
    std::uint32_t seat = 0;
    ext_data_control_device_v1* native = nullptr;
    ext_data_control_source_v1* source = nullptr;
    std::vector<std::unique_ptr<Offer>> offers;
    Offer* selection = nullptr;
    std::vector<std::string> types;
    std::vector<Write> writes;
    bool changed = true, failed = false;
    PortalClipboard(Portal& portal, std::string session);
    ~PortalClipboard();
    void prepare(WaitSet& wait);
    void dispatch();
    void publish(std::vector<std::string> types);
};
}
