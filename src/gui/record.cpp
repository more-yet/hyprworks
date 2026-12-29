#include "media_output.hpp"
#include "record_audio.hpp"
#include <algorithm>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

namespace hyprworks::lua {
namespace {

void video_check(int result) {
    if (result >= 0) return;
    std::array<char, AV_ERROR_MAX_STRING_SIZE> text{};
    av_strerror(result, text.data(), text.size());
    throw std::runtime_error(text.data());
}

struct Video {
    MediaOutput output;
    AVFormatContext* format = nullptr;
    AVCodecContext* codec = nullptr;
    AVIOContext* io = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* packet = nullptr;
    SwsContext* scaler = nullptr;
    AVStream* stream = nullptr;
    AVStream* audio = nullptr;
    std::optional<AudioMix> mix;
    explicit Video(MediaJob& job) : output(job) {}
    ~Video() {
        sws_freeContext(scaler);
        av_packet_free(&packet); av_frame_free(&frame);
        avcodec_free_context(&codec);
        avformat_free_context(format);
        if (io) { av_freep(&io->buffer); avio_context_free(&io); }
    }
    void open_video(const Image& image, int fps) {
        const auto* encoder = avcodec_find_encoder_by_name("libx264");
        if (!encoder) throw std::runtime_error("FFmpeg H.264 encoder is unavailable");
        codec = avcodec_alloc_context3(encoder);
        if (!codec) throw std::bad_alloc();
        codec->log_level_offset = AV_LOG_INFO - AV_LOG_WARNING;
        codec->width = (image.width + 1) & ~1; codec->height = (image.height + 1) & ~1;
        codec->pix_fmt = AV_PIX_FMT_YUV420P; codec->time_base = {1, 1000000}; codec->framerate = {fps, 1};
        codec->gop_size = fps * 2; codec->max_b_frames = 0; codec->thread_count = 2;
        if (format->oformat->flags & AVFMT_GLOBALHEADER) codec->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        AVDictionary* options = nullptr;
        av_dict_set(&options, "preset", "veryfast", 0); av_dict_set(&options, "crf", "23", 0);
        const auto opened = avcodec_open2(codec, encoder, &options);
        av_dict_free(&options); video_check(opened);
        stream = avformat_new_stream(format, nullptr);
        if (!stream) throw std::bad_alloc();
        stream->time_base = codec->time_base;
        video_check(avcodec_parameters_from_context(stream->codecpar, codec));
        frame = av_frame_alloc();
        if (!frame) throw std::bad_alloc();
        frame->pts = -1;
        frame->width = codec->width; frame->height = codec->height; frame->format = codec->pix_fmt;
        video_check(av_frame_get_buffer(frame, 32));
    }
    void open(const Image* image, int fps, const std::array<std::string, 2>& sources) {
        video_check(avformat_alloc_output_context2(&format, nullptr, "matroska", nullptr));
        if (image) open_video(*image, fps);
        if (!sources[0].empty() || !sources[1].empty()) {
            mix.emplace(output.job.started).connect(sources, output.job.cancelled);
            audio = avformat_new_stream(format, nullptr);
            if (!audio) throw std::bad_alloc();
            audio->time_base = {1, AudioMix::rate};
            auto* params = audio->codecpar;
            params->codec_type = AVMEDIA_TYPE_AUDIO;
            params->codec_id = AV_CODEC_ID_PCM_S16LE;
            params->sample_rate = AudioMix::rate;
            params->bits_per_coded_sample = 16;
            params->block_align = 4;
            av_channel_layout_default(&params->ch_layout, 2);
        }
        auto* buffer = static_cast<unsigned char*>(av_malloc(65536));
        if (!buffer) throw std::bad_alloc();
        io = avio_alloc_context(buffer, 65536, 1, &output, nullptr, [](void* data, const std::uint8_t* bytes, int size) -> int {
            auto& output = *static_cast<MediaOutput*>(data);
            try { output.write({reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(size)}); return size; }
            catch (const std::exception& error) {
                try { output.job.error = error.what(); } catch (...) {}
                return AVERROR(EIO);
            }
        }, nullptr);
        if (!io) { av_free(buffer); throw std::bad_alloc(); }
        format->pb = io; format->flags |= AVFMT_FLAG_CUSTOM_IO;
        video_check(avformat_write_header(format, nullptr));
        packet = av_packet_alloc();
        if (!packet) throw std::bad_alloc();
    }
    void append_audio(std::int64_t until) {
        const auto end = until * AudioMix::rate / 1000000;
        while (mix->position < end) {
            const auto frames = static_cast<int>(std::min<std::int64_t>(960, end - mix->position));
            video_check(av_new_packet(packet, frames * 4));
            packet->pts = packet->dts = mix->position;
            packet->duration = frames;
            packet->stream_index = audio->index;
            packet->flags |= AV_PKT_FLAG_KEY;
            mix->read(packet->data, frames);
            av_packet_rescale_ts(packet, {1, AudioMix::rate}, audio->time_base);
            video_check(av_interleaved_write_frame(format, packet));
            av_packet_unref(packet);
        }
    }
    void drain() {
        for (;;) {
            const auto result = avcodec_receive_packet(codec, packet);
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
            video_check(result);
            av_packet_rescale_ts(packet, codec->time_base, stream->time_base);
            packet->stream_index = stream->index;
            const auto written = av_interleaved_write_frame(format, packet);
            av_packet_unref(packet); video_check(written);
        }
    }
    void append(const MediaJob::Frame& input) {
        if (output.job.cancelled) throw std::runtime_error("recording cancelled");
        video_check(av_frame_make_writable(frame));
        const auto& image = *input.image;
        scaler = sws_getCachedContext(scaler, image.width, image.height, AV_PIX_FMT_BGRA,
            codec->width, codec->height, codec->pix_fmt, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!scaler) throw std::runtime_error("cannot convert recording pixels");
        const std::uint8_t* pixels[]{input.pixels};
        const int stride[]{input.stride};
        if (sws_scale(scaler, pixels, stride, 0, image.height, frame->data, frame->linesize) != codec->height)
            throw std::runtime_error("incomplete recording frame");
        send(std::max(frame->pts + 1, input.timestamp));
    }
    void send(std::int64_t timestamp) {
        frame->pts = timestamp;
        video_check(avcodec_send_frame(codec, frame)); drain();
        output.job.frames.fetch_add(1, std::memory_order_relaxed);
    }
    void finish() {
        if (codec) { video_check(avcodec_send_frame(codec, nullptr)); drain(); }
        video_check(av_write_trailer(format)); avio_flush(io); video_check(io->error);
        output.commit();
    }
};

}

void hyprworks_record(MediaJob& job, int fps, const std::array<std::string, 2>& sources) {
    Video video(job);
    if (!fps) video.open(nullptr, 0, sources);
    std::int64_t finish_timestamp = 0;
    bool disconnected = false;
    for (;;) {
        MediaJob::Frame frame;
        bool last;
        {
            std::unique_lock lock(job.mutex);
            const auto ready = [&] { return job.cancelled || job.finishing || !job.queue.empty(); };
            if (video.audio) job.changed.wait_for(lock, std::chrono::milliseconds(10), ready);
            else job.changed.wait(lock, ready);
            if (job.cancelled) throw std::runtime_error("recording cancelled");
            if (!job.queue.empty()) {
                frame = std::move(job.queue.front());
                job.queue.erase(job.queue.begin());
            }
            last = job.finishing && job.queue.empty();
            if (last) finish_timestamp = job.finish_timestamp;
        }
        if (frame.image) {
            if (!video.format) video.open(frame.image.get(), fps, sources);
            video.append(frame);
        }
        if (video.audio && !disconnected && !video.mix->collect()) {
            disconnected = true;
            job.finish(source_disconnected);
        }
        if (last) break;
        if (video.audio && !disconnected) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - job.started).count();
            video.append_audio(elapsed - 120000);
        }
    }
    if (!video.format) throw std::runtime_error("recording ended before a frame arrived");
    if (video.audio) video.append_audio(finish_timestamp);
    if (video.frame && finish_timestamp > video.frame->pts) video.send(finish_timestamp);
    video.finish();
}

}
