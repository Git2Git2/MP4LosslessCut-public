#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "video_playback.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
}

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <new>
#include <vector>

namespace
{
    std::string ToUtf8Path(const std::wstring& path)
    {
        const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            path.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (size <= 1) return {};
        std::vector<char> buffer(static_cast<size_t>(size));
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            path.c_str(), -1, buffer.data(), size, nullptr, nullptr)) return {};
        return std::string(buffer.data());
    }

    std::wstring ErrorText(int code)
    {
        char buffer[AV_ERROR_MAX_STRING_SIZE]{};
        av_strerror(code, buffer, sizeof(buffer));
        std::wstring result;
        for (const char* p = buffer; *p; ++p) result.push_back(static_cast<unsigned char>(*p));
        return result;
    }

    bool CopyFrame(const AVFrame* source, VideoFrame& output)
    {
        const auto format = static_cast<AVPixelFormat>(source->format);
        if (format != AV_PIX_FMT_YUV420P && format != AV_PIX_FMT_YUVJ420P)
            return false;
        const int w = source->width, h = source->height;
        const int cw = (w + 1) / 2, ch = (h + 1) / 2;
        if (w <= 0 || h <= 0 || source->linesize[0] < w ||
            source->linesize[1] < cw || source->linesize[2] < cw)
            return false;
        output.width = w; output.height = h;
        output.fullRange = format == AV_PIX_FMT_YUVJ420P ||
            source->color_range == AVCOL_RANGE_JPEG;
        output.bt709 = source->colorspace == AVCOL_SPC_BT709 ||
            (source->colorspace == AVCOL_SPC_UNSPECIFIED && h >= 720);
        output.y.resize(static_cast<size_t>(w) * h);
        output.u.resize(static_cast<size_t>(cw) * ch);
        output.v.resize(static_cast<size_t>(cw) * ch);
        for (int row = 0; row < h; ++row)
            std::memcpy(output.y.data() + static_cast<size_t>(row) * w,
                source->data[0] + static_cast<ptrdiff_t>(row) * source->linesize[0], w);
        for (int row = 0; row < ch; ++row) {
            std::memcpy(output.u.data() + static_cast<size_t>(row) * cw,
                source->data[1] + static_cast<ptrdiff_t>(row) * source->linesize[1], cw);
            std::memcpy(output.v.data() + static_cast<size_t>(row) * cw,
                source->data[2] + static_cast<ptrdiff_t>(row) * source->linesize[2], cw);
        }
        return true;
    }
}

VideoPlayback::~VideoPlayback() { Stop(); }

bool VideoPlayback::Start(const std::wstring& path, HWND notifyWindow, UINT frameMessage,
    const std::atomic<double>* audioClock,
    const std::atomic_bool* audioClockActive, double startSeconds,
    PlaybackStartGate* startGate, std::wstring& error)
{
    Stop();
    const std::string utf8 = ToUtf8Path(path);
    if (utf8.empty()) {
        error = L"動画ファイルのパスを変換できません。";
        return false;
    }
    notifyWindow_ = notifyWindow;
    frameMessage_ = frameMessage;
    audioClock_ = audioClock;
    audioClockActive_ = audioClockActive;
    audioClockOrigin_ = audioClock ? audioClock->load() : startSeconds;
    startGate_ = startGate;
    positionSeconds_.store(startSeconds);
    stopping_.store(false);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        paused_ = false;
        waitingForFrame_ = false;
    }
    worker_ = std::thread(&VideoPlayback::Run, this, path, startSeconds);
    return true;
}

void VideoPlayback::TogglePause()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        paused_ = !paused_;
    }
    condition_.notify_all();
}

void VideoPlayback::Stop()
{
    stopping_.store(true);
    condition_.notify_all();
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    waitingForFrame_ = false;
    audioClock_ = nullptr;
    audioClockActive_ = nullptr;
    startGate_ = nullptr;
}

void VideoPlayback::FramePresented()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        waitingForFrame_ = false;
    }
    condition_.notify_all();
}

void VideoPlayback::Run(std::wstring path, double startSeconds)
{
    struct StartupStatus
    {
        PlaybackStartGate* gate = nullptr;
        bool ready = false;
        ~StartupStatus()
        {
            if (gate && !ready) {
                gate->videoFailed.store(true);
                gate->videoReady.store(true);
            }
        }
        void MarkReady()
        {
            if (gate) gate->videoReady.store(true);
            ready = true;
        }
    } startup{ startGate_ };

    const std::string utf8 = ToUtf8Path(path);
    AVFormatContext* format = avformat_alloc_context();
    if (!format) return;
    int result = avformat_open_input(&format, utf8.c_str(), nullptr, nullptr);
    if (result < 0) { avformat_free_context(format); return; }
    if (avformat_find_stream_info(format, nullptr) < 0) {
        avformat_close_input(&format); return;
    }
    if (startSeconds > 0.0) {
        const int64_t seekTarget = static_cast<int64_t>(startSeconds * AV_TIME_BASE);
        if (av_seek_frame(format, -1, seekTarget, AVSEEK_FLAG_BACKWARD) < 0) {
            avformat_close_input(&format); return;
        }
    }

    const int streamIndex = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (streamIndex < 0) { avformat_close_input(&format); return; }
    AVStream* stream = format->streams[streamIndex];
    const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    AVCodecContext* codec = decoder ? avcodec_alloc_context3(decoder) : nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    if (!codec || !packet || !frame ||
        avcodec_parameters_to_context(codec, stream->codecpar) < 0 ||
        avcodec_open2(codec, decoder, nullptr) < 0) {
        av_frame_free(&frame); av_packet_free(&packet); avcodec_free_context(&codec);
        avformat_close_input(&format); return;
    }
    codec->pkt_timebase = stream->time_base;
    if (startSeconds > 0.0) avcodec_flush_buffers(codec);

    const int64_t streamStartTimestamp = stream->start_time != AV_NOPTS_VALUE
        ? stream->start_time : 0;
    double fallbackElapsed = 0.0;
    auto fallbackStart = std::chrono::steady_clock::now();
    bool fallbackStarted = false;
    const double fallbackFrameSeconds =
        stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0
        ? av_q2d(av_inv_q(stream->avg_frame_rate)) : 1.0 / 30.0;

    auto deliver = [&](AVFrame* decoded) -> bool {
        const int64_t pts = decoded->best_effort_timestamp;
        double targetSeconds = fallbackElapsed;
        double displayedSeconds = startSeconds;
        if (pts != AV_NOPTS_VALUE) {
            displayedSeconds = static_cast<double>(
                pts - streamStartTimestamp) * av_q2d(stream->time_base);
            // Seeking starts at a preceding random-access point. Do not display
            // preroll frames before the requested timeline position.
            if (displayedSeconds + 0.000001 < startSeconds)
                return true;
            targetSeconds = (std::max)(0.0, displayedSeconds - startSeconds);
            fallbackElapsed = targetSeconds + fallbackFrameSeconds;
        } else {
            fallbackElapsed += fallbackFrameSeconds;
            displayedSeconds = startSeconds + targetSeconds;
        }

        VideoFrame* output = new (std::nothrow) VideoFrame();
        if (!output) return false;
        if (!CopyFrame(decoded, *output)) { delete output; return false; }

        // The first displayable frame is fully decoded and copied before the
        // audio worker is allowed to start its clock. This also covers slow
        // seeks through a long GOP, not only demuxer/decoder initialization.
        if (!startup.ready) {
            startup.MarkReady();
            while (startGate_ && !stopping_.load() && !startGate_->released.load())
                Sleep(2);
            if (stopping_.load()) { delete output; return false; }
        }

        if (!fallbackStarted && startGate_ && startGate_->audioAvailable.load() &&
            audioClockActive_) {
            // Hold the first video frame until the prepared audio clock actually
            // starts. This keeps the video timeline from running ahead while
            // the audio worker fills its initial output buffer.
            while (!stopping_.load() && startGate_->audioAvailable.load() &&
                !audioClockActive_->load())
                Sleep(1);
        }
        if (!fallbackStarted) {
            fallbackStart = std::chrono::steady_clock::now();
            fallbackStarted = true;
        }

        while (!stopping_.load()) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                if (paused_)
                    condition_.wait(lock, [&] { return stopping_.load() || !paused_; });
                if (stopping_.load()) break;
            }

            const bool useAudioClock = audioClock_ && audioClockActive_ &&
                audioClockActive_->load();
            const bool timeReached = useAudioClock
                ? (audioClock_->load() - audioClockOrigin_) + 0.002 >= targetSeconds
                : std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - fallbackStart).count() >= targetSeconds;
            if (timeReached) break;

            std::unique_lock<std::mutex> lock(mutex_);
            condition_.wait_for(lock, std::chrono::milliseconds(2),
                [&] { return stopping_.load() || paused_; });
        }
        if (stopping_.load()) { delete output; return false; }
        positionSeconds_.store(displayedSeconds);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            waitingForFrame_ = true;
        }

        if (!PostMessageW(notifyWindow_, frameMessage_, 0, reinterpret_cast<LPARAM>(output))) {
            delete output;
            std::lock_guard<std::mutex> lock(mutex_);
            waitingForFrame_ = false;
            return false;
        }

        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [&] { return stopping_.load() || !waitingForFrame_; });
        return !stopping_.load();
    };

    bool keepGoing = true;
    while (keepGoing && !stopping_.load() && av_read_frame(format, packet) >= 0) {
        if (packet->stream_index == streamIndex) {
            result = avcodec_send_packet(codec, packet);
            if (result >= 0 || result == AVERROR(EAGAIN)) {
                while (!stopping_.load()) {
                    result = avcodec_receive_frame(codec, frame);
                    if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) break;
                    if (result < 0 || !deliver(frame)) { keepGoing = false; break; }
                    av_frame_unref(frame);
                }
            } else keepGoing = false;
        }
        av_packet_unref(packet);
    }

    // Drain delayed B-frames at end of stream before reporting completion.
    if (!stopping_.load()) {
        const int flushResult = avcodec_send_packet(codec, nullptr);
        if (flushResult >= 0 || flushResult == AVERROR_EOF) {
            while (!stopping_.load()) {
                const int receiveResult = avcodec_receive_frame(codec, frame);
                if (receiveResult == AVERROR(EAGAIN) || receiveResult == AVERROR_EOF)
                    break;
                if (receiveResult < 0 || !deliver(frame))
                    break;
                av_frame_unref(frame);
            }
        }
    }

    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&codec);
    avformat_close_input(&format);
    if (!stopping_.load())
        PostMessageW(notifyWindow_, frameMessage_ + 1, 0, 0);
}
