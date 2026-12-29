#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>
#include <pulse/pulseaudio.h>

namespace hyprworks::lua {

struct AudioMix {
    static constexpr int rate = 48000;
    struct Input {
        pa_stream* stream = nullptr;
        std::int64_t next = -1;
    };
    std::chrono::steady_clock::time_point start;
    pa_mainloop* loop = nullptr;
    pa_context* context = nullptr;
    std::array<Input, 2> inputs;
    std::vector<std::int32_t> samples;
    std::int64_t position = 0;
    bool mixed = false;
    explicit AudioMix(std::chrono::steady_clock::time_point start);
    ~AudioMix();
    AudioMix(const AudioMix&) = delete;
    void connect(const std::array<std::string, 2>& sources, const std::atomic<bool>& cancelled);
    bool collect();
    void read(std::uint8_t* output, int frames);
};

}
