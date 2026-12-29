#include "record_audio.hpp"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace hyprworks::lua {

AudioMix::AudioMix(std::chrono::steady_clock::time_point start) : start(start), samples(rate * 4) {}

AudioMix::~AudioMix() {
    for (auto& input : inputs) if (input.stream) {
        pa_stream_disconnect(input.stream);
        pa_stream_unref(input.stream);
    }
    if (context) {
        pa_context_disconnect(context);
        pa_context_unref(context);
    }
    if (loop) pa_mainloop_free(loop);
}

void AudioMix::connect(const std::array<std::string, 2>& sources, const std::atomic<bool>& cancelled) {
    loop = pa_mainloop_new();
    if (!loop) throw std::bad_alloc();
    context = pa_context_new(pa_mainloop_get_api(loop), "Hyprworks recording");
    if (!context || pa_context_connect(context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0)
        throw std::runtime_error("cannot connect to audio server");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    const auto wait = [&] {
        if (cancelled) throw std::runtime_error("recording cancelled");
        if (std::chrono::steady_clock::now() >= deadline)
            throw std::runtime_error("audio setup timed out");
        if (pa_mainloop_prepare(loop, 10000) < 0 || pa_mainloop_poll(loop) < 0 || pa_mainloop_dispatch(loop) < 0)
            throw std::runtime_error("audio setup failed");
    };
    while (pa_context_get_state(context) != PA_CONTEXT_READY) {
        if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(context))) throw std::runtime_error("audio server unavailable");
        wait();
    }
    mixed = !sources[0].empty() && !sources[1].empty();
    const pa_sample_spec spec{PA_SAMPLE_S16NE, rate, 2};
    const pa_buffer_attr buffer{rate * 4, UINT32_MAX, UINT32_MAX, UINT32_MAX, 3840};
    for (std::size_t i = 0; i < sources.size(); ++i) {
        if (sources[i].empty()) continue;
        auto& stream = inputs[i].stream;
        stream = pa_stream_new(context, "Capture", &spec, nullptr);
        const auto flags = static_cast<pa_stream_flags_t>(PA_STREAM_ADJUST_LATENCY | PA_STREAM_AUTO_TIMING_UPDATE |
            PA_STREAM_INTERPOLATE_TIMING | PA_STREAM_DONT_MOVE);
        if (!stream || pa_stream_connect_record(stream, sources[i].c_str(), &buffer, flags) < 0)
            throw std::runtime_error("cannot connect recording source");
    }
    for (const auto& input : inputs) if (input.stream) {
        while (pa_stream_get_state(input.stream) != PA_STREAM_READY) {
            if (!PA_STREAM_IS_GOOD(pa_stream_get_state(input.stream))) throw std::runtime_error("recording source unavailable");
            wait();
        }
    }
}

bool AudioMix::collect() {
    const auto dispatched = pa_mainloop_iterate(loop, 0, nullptr);
    if (pa_context_get_state(context) != PA_CONTEXT_READY) return false;
    if (dispatched < 0) throw std::runtime_error("audio dispatch failed");
    bool connected = true;
    for (auto& input : inputs) {
        if (!input.stream) continue;
        if (pa_stream_get_state(input.stream) != PA_STREAM_READY) {
            connected = false;
            continue;
        }
        const auto bytes = pa_stream_readable_size(input.stream);
        if (bytes == static_cast<std::size_t>(-1)) throw std::runtime_error("cannot query recording buffer");
        if (!bytes) continue;
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
        pa_usec_t latency;
        int negative;
        std::int64_t delay = static_cast<std::int64_t>(bytes / 4);
        if (pa_stream_get_latency(input.stream, &latency, &negative) == 0 && !negative)
            delay = static_cast<std::int64_t>(latency * rate / 1000000);
        const auto timestamp = elapsed * rate / 1000000 - delay;
        if (input.next == -1 || std::abs(input.next - timestamp) > rate / 25) input.next = timestamp;
        for (;;) {
            const void* data;
            std::size_t size;
            if (pa_stream_peek(input.stream, &data, &size) < 0 || size % 4) throw std::runtime_error("invalid recording fragment");
            if (!size) break;
            const auto* pcm = static_cast<const std::int16_t*>(data);
            for (std::size_t i = 0; i < size / 4; ++i, ++input.next) {
                if (!pcm || input.next < position) continue;
                if (input.next - position >= rate * 2) throw std::runtime_error("recording audio buffer full");
                const auto index = static_cast<std::size_t>(input.next * 2) % samples.size();
                samples[index] += pcm[i * 2];
                samples[index + 1] += pcm[i * 2 + 1];
            }
            if (pa_stream_drop(input.stream) < 0) throw std::runtime_error("cannot release recording fragment");
        }
    }
    return connected;
}

void AudioMix::read(std::uint8_t* output, int frames) {
    for (int i = 0; i < frames * 2; ++i) {
        auto& sample = samples[static_cast<std::size_t>(position * 2 + i) % samples.size()];
        const auto value = std::clamp(mixed ? sample / 2 : sample, -32768, 32767);
        output[2 * i] = static_cast<std::uint8_t>(value);
        output[2 * i + 1] = static_cast<std::uint8_t>(value >> 8);
        sample = 0;
    }
    position += frames;
}

}
