#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "video_playback.h"
#include "video_renderer.h"
#include "d3d11_device.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/pixdesc.h>
#include <libavutil/mathematics.h>
}

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <utility>

namespace
{
    bool HasD3D11DecoderConfig(const AVCodec* decoder)
    {
        if (!decoder) return false;
        for (int index = 0;; ++index) {
            const AVCodecHWConfig* config = avcodec_get_hw_config(decoder, index);
            if (!config) break;
            if (config->pix_fmt == AV_PIX_FMT_D3D11 &&
                config->device_type == AV_HWDEVICE_TYPE_D3D11VA &&
                (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
                return true;
        }
        return false;
    }

    AVPixelFormat SelectD3D11Format(AVCodecContext*, const AVPixelFormat* formats)
    {
        if (!formats) return AV_PIX_FMT_NONE;
        for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format)
            if (*format == AV_PIX_FMT_D3D11) return *format;
        for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format) {
            const AVPixFmtDescriptor* descriptor = av_pix_fmt_desc_get(*format);
            if (descriptor && !(descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL))
                return *format;
        }
        return AV_PIX_FMT_NONE;
    }

    std::wstring ErrorText(int code)
    {
        char buffer[AV_ERROR_MAX_STRING_SIZE]{};
        av_strerror(code, buffer, sizeof(buffer));
        std::wstring result;
        for (const char* p = buffer; *p; ++p) result.push_back(static_cast<unsigned char>(*p));
        return result;
    }

}

VideoPlayback::~VideoPlayback() { Stop(); }

bool VideoPlayback::Start(PacketQueue* packets, AVCodecParameters* parameters,
    AVRational timeBase, std::int64_t streamStartTimestamp,
    HWND notifyWindow, UINT frameMessage,
    const std::atomic<double>* audioClock,
    const std::atomic_bool* audioClockActive, double startSeconds,
    PlaybackStartGate* startGate, VideoRenderer* renderer, std::wstring& error)
{
    Stop();
    if (!packets || !parameters) {
        error = L"映像再生の初期化情報が不足しています。";
        return false;
    }
    packets_ = packets;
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
        framePresentationFailed_ = false;
    }
    try {
        worker_ = std::thread(&VideoPlayback::Run, this, packets, parameters,
            timeBase, streamStartTimestamp, startSeconds, renderer);
    } catch (...) {
        packets_ = nullptr;
        error = L"映像再生スレッドを開始できません。";
        return false;
    }
    return true;
}

void VideoPlayback::NotifyAudioClockChanged()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++audioClockGeneration_;
    }
    condition_.notify_one();
}

void VideoPlayback::TogglePause()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        paused_ = !paused_;
    }
    condition_.notify_all();
}

void VideoPlayback::RequestStop()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (startGate_)
            startGate_->RequestStop(stopping_);
        else
            stopping_.store(true);
    }
    condition_.notify_all();
}

void VideoPlayback::Join()
{
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    waitingForFrame_ = false;
    audioClock_ = nullptr;
    audioClockActive_ = nullptr;
    startGate_ = nullptr;
    packets_ = nullptr;
}

void VideoPlayback::Stop()
{
    if (packets_) packets_->Close(true);
    RequestStop();
    Join();
}

void VideoPlayback::FramePresented(bool success)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        framePresentationFailed_ = !success;
        waitingForFrame_ = false;
    }
    condition_.notify_all();
}

const VideoFrameView* VideoPlayback::PendingFrameView()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return waitingForFrame_ ? &currentFrameView_ : nullptr;
}

void VideoPlayback::Run(PacketQueue* packets, AVCodecParameters* parameters,
    AVRational timeBase, std::int64_t streamStartTimestamp,
    double startSeconds, VideoRenderer* renderer)
{
    struct StartupStatus
    {
        PlaybackStartGate* gate = nullptr;
        bool ready = false;
        ~StartupStatus()
        {
            if (gate && !ready) {
                gate->SetVideoStartup(true, true);
            }
        }
        void MarkReady()
        {
            if (gate) gate->SetVideoStartup(true, false);
            ready = true;
        }
    } startup{ startGate_ };

    int result = 0;
    const AVCodec* decoder = avcodec_find_decoder(parameters->codec_id);
    AVCodecContext* codec = nullptr;
    PacketQueue::Item packet;
    AVFrame* frame = av_frame_alloc();
    AVFrame* displayFrame = av_frame_alloc();
    AVBufferRef* sharedD3D11Device = nullptr;
    bool codecOpened = false;
    if (decoder && renderer &&
        (parameters->codec_id == AV_CODEC_ID_H264 ||
            parameters->codec_id == AV_CODEC_ID_HEVC) &&
        HasD3D11DecoderConfig(decoder))
        sharedD3D11Device = CreateSharedD3D11Device(renderer);

    if (decoder && sharedD3D11Device) {
        codec = avcodec_alloc_context3(decoder);
        if (codec && avcodec_parameters_to_context(codec, parameters) >= 0) {
            codec->pkt_timebase = timeBase;
            codec->get_format = SelectD3D11Format;
            codec->hw_device_ctx = av_buffer_ref(sharedD3D11Device);
            if (codec->hw_device_ctx && avcodec_open2(codec, decoder, nullptr) >= 0)
                codecOpened = true;
        }
        if (!codecOpened) avcodec_free_context(&codec);
    }

    // Fall back to software decoding if D3D11VA device or decoder setup fails.
    if (!codecOpened && decoder) {
        codec = avcodec_alloc_context3(decoder);
        if (codec && avcodec_parameters_to_context(codec, parameters) >= 0) {
            codec->pkt_timebase = timeBase;
            if (avcodec_open2(codec, decoder, nullptr) >= 0)
                codecOpened = true;
        }
    }
    av_buffer_unref(&sharedD3D11Device);
    if (!codecOpened || !codec || !frame || !displayFrame) {
        av_frame_free(&displayFrame);
        av_frame_free(&frame);
        avcodec_free_context(&codec);
        return;
    }
    if (startSeconds > 0.0) avcodec_flush_buffers(codec);
    double fallbackElapsed = 0.0;
    auto fallbackStart = std::chrono::steady_clock::now();
    bool fallbackStarted = false;
    bool audioClockWasActive = false;
    double lastAudioElapsed = 0.0;
    const double fallbackFrameSeconds = 1.0 / 30.0;
    // This becomes stable only after startup has settled and audio is known
    // to be unavailable, or after an active audio clock has stopped.
    bool stableFallbackClock = !audioClock_ || !audioClockActive_;

    auto deliver = [&](AVFrame* decoded) -> bool {
        const int64_t pts = decoded->best_effort_timestamp;
        double targetSeconds = fallbackElapsed;
        double displayedSeconds = startSeconds;
        if (pts != AV_NOPTS_VALUE) {
            displayedSeconds = static_cast<double>(
                pts - streamStartTimestamp) * av_q2d(timeBase);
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

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (framePresentationFailed_)
                return false;
            if (waitingForFrame_)
                return true;
        }
        av_frame_unref(displayFrame);
        // Transfer the decoded frame's references instead of duplicating them.
        // The decoder frame is empty afterward and is safe to unref in drainDecoder.
        av_frame_move_ref(displayFrame, decoded);
        decoded = displayFrame;

        const auto format = static_cast<AVPixelFormat>(decoded->format);
        const int width = decoded->width;
        const int height = decoded->height;
        const int chromaWidth = width > 0 ? width / 2 + width % 2 : 0;
        const bool d3d11Frame = format == AV_PIX_FMT_D3D11;
        if (!IsSupportedFrameSize(width, height))
            return false;
        if (d3d11Frame) {
            if (!decoded->data[0] || !decoded->hw_frames_ctx ||
                (width & 1) || (height & 1))
                return false;
        } else if ((format != AV_PIX_FMT_YUV420P && format != AV_PIX_FMT_YUVJ420P) ||
            !decoded->data[0] || !decoded->data[1] || !decoded->data[2] ||
            decoded->linesize[0] < width || decoded->linesize[1] < chromaWidth ||
            decoded->linesize[2] < chromaWidth) {
            return false;
        }

        // The view references the current AVFrame until the UI acknowledges
        // that its CPU copy or GPU draw commands have been submitted.
        VideoFrameView& output = currentFrameView_;
        output.width = width;
        output.height = height;
        output.d3d11 = d3d11Frame;
        output.d3d11Texture = d3d11Frame ? decoded->data[0] : nullptr;
        output.d3d11ArraySlice = d3d11Frame
            ? static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(decoded->data[1]))
            : 0;
        output.timestampValid = pts != AV_NOPTS_VALUE && timeBase.num > 0 && timeBase.den > 0;
        if (output.timestampValid) {
            output.pts = pts;
            output.timeBaseNum = timeBase.num;
            output.timeBaseDen = timeBase.den;
            output.seconds = displayedSeconds;
        }
        output.fullRange = format == AV_PIX_FMT_YUVJ420P ||
            decoded->color_range == AVCOL_RANGE_JPEG;
        output.bt709 = decoded->colorspace == AVCOL_SPC_BT709 ||
            (decoded->colorspace == AVCOL_SPC_UNSPECIFIED && height >= 720);
        for (int plane = 0; plane < 3; ++plane) {
            if (d3d11Frame) {
                output.planes[plane] = nullptr;
                output.strides[plane] = 0;
            } else {
                if (decoded->linesize[plane] <= 0)
                    return false;
                output.planes[plane] = decoded->data[plane];
                output.strides[plane] = decoded->linesize[plane];
            }
        }

        // The first displayable frame is ready without an intermediate CPU copy.
        // Keep the existing startup gate semantics, including slow seeks.
        if (!startup.ready) {
            startup.MarkReady();
            if (startGate_)
                startGate_->WaitUntilReleased(stopping_);
            if (stopping_.load()) return false;
        }

        if (!fallbackStarted && startGate_ && startGate_->audioAvailable.load() &&
            audioClockActive_) {
            // Hold the first video frame until the prepared audio clock actually
            // starts. This keeps the video timeline from running ahead while
            // the audio worker fills its initial output buffer.
            startGate_->WaitForAudioClock(stopping_, *audioClockActive_);
        }
        if (!fallbackStarted) {
            // The startup gate is released only after audio initialization has
            // completed. If a clock started and stopped before the first timing
            // sample, preserve its final position before switching to fallback.
            const bool clockStarted = startGate_ && audioClock_ &&
                startGate_->audioClockEverStarted.load();
            const bool clockActive = audioClockActive_ && audioClockActive_->load();
            if (clockStarted && !clockActive) {
                lastAudioElapsed = (std::max)(0.0,
                    audioClock_->load() - audioClockOrigin_);
                fallbackStart = std::chrono::steady_clock::now() -
                    std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                        std::chrono::duration<double>(lastAudioElapsed));
                stableFallbackClock = true;
            } else {
                if (startGate_ && !startGate_->audioAvailable.load())
                    stableFallbackClock = true;
                fallbackStart = std::chrono::steady_clock::now();
            }
            fallbackStarted = true;
        }

        while (!stopping_.load()) {
            {
                std::unique_lock<std::mutex> lock(mutex_);
                if (paused_)
                    condition_.wait(lock, [&] { return stopping_.load() || !paused_; });
                if (stopping_.load()) break;
            }

            std::uint64_t observedAudioClockGeneration = 0;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                observedAudioClockGeneration = audioClockGeneration_;
            }
            const bool useAudioClock = audioClock_ && audioClockActive_ &&
                audioClockActive_->load();
            if (useAudioClock) {
                lastAudioElapsed = (std::max)(0.0, audioClock_->load() - audioClockOrigin_);
                audioClockWasActive = true;
            } else {
                if (audioClockWasActive) {
                    fallbackStart = std::chrono::steady_clock::now() -
                        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                            std::chrono::duration<double>(lastAudioElapsed));
                    audioClockWasActive = false;
                    stableFallbackClock = true;
                } else if (startGate_ && audioClock_ &&
                    startGate_->audioClockEverStarted.load() && !stableFallbackClock) {
                    // The clock may start and stop before this thread samples
                    // its active state. Preserve its final position once, then
                    // continue from a stable fallback clock without polling.
                    lastAudioElapsed = (std::max)(0.0,
                        audioClock_->load() - audioClockOrigin_);
                    fallbackStart = std::chrono::steady_clock::now() -
                        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                            std::chrono::duration<double>(lastAudioElapsed));
                    stableFallbackClock = true;
                }
                // Covers audio startup failure when no clock ever started.
                if (startGate_ && !startGate_->audioAvailable.load())
                    stableFallbackClock = true;
            }
            const bool timeReached = useAudioClock
                ? lastAudioElapsed + 0.002 >= targetSeconds
                : std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - fallbackStart).count() >= targetSeconds;
            if (timeReached) break;

            std::unique_lock<std::mutex> lock(mutex_);
            const auto interrupted = [&] {
                return stopping_.load() || paused_ ||
                    audioClockGeneration_ != observedAudioClockGeneration;
            };
            if (useAudioClock) {
                condition_.wait(lock, interrupted);
            } else if (stableFallbackClock) {
                const auto deadline = fallbackStart +
                    std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                        std::chrono::duration<double>(targetSeconds));
                condition_.wait_until(lock, deadline, interrupted);
            } else {
                // Keep short polling while an audio clock may start or may
                // have ended, so clock-source transitions remain responsive.
                condition_.wait_for(lock, std::chrono::milliseconds(5), interrupted);
            }
        }
        if (stopping_.load()) return false;
        positionSeconds_.store(displayedSeconds);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            framePresentationFailed_ = false;
            waitingForFrame_ = true;
        }

        if (!PostMessageW(notifyWindow_, frameMessage_, 0, 0)) {
            std::lock_guard<std::mutex> lock(mutex_);
            waitingForFrame_ = false;
            return false;
        }

        return !stopping_.load();
    };

    auto drainDecoder = [&](bool& reachedEof) -> bool {
        reachedEof = false;
        while (!stopping_.load()) {
            result = avcodec_receive_frame(codec, frame);
            if (result == AVERROR(EAGAIN)) return true;
            if (result == AVERROR_EOF) {
                reachedEof = true;
                return true;
            }
            if (result < 0 || !deliver(frame))
                return false;
            av_frame_unref(frame);
        }
        return true;
    };

    bool keepGoing = true;
    while (keepGoing && !stopping_.load()) {
        if (!packets || !packets->Pop(packet, stopping_))
            break;

        bool packetAccepted = false;
        while (!stopping_.load() && !packetAccepted) {
            result = avcodec_send_packet(codec, &packet.packet);
            if (result == AVERROR(EAGAIN)) {
                bool reachedEof = false;
                if (!drainDecoder(reachedEof) || reachedEof) {
                    keepGoing = false;
                    break;
                }
                continue;
            }
            if (result < 0) {
                keepGoing = false;
                break;
            }
            packetAccepted = true;
            bool reachedEof = false;
            if (!drainDecoder(reachedEof) || reachedEof)
                keepGoing = false;
        }
    }

    // Flush only after all input packets have been submitted. If the decoder
    // asks for output to be drained first, retry the null flush packet.
    if (keepGoing && !stopping_.load()) {
        bool flushAccepted = false;
        while (!stopping_.load() && !flushAccepted) {
            const int flushResult = avcodec_send_packet(codec, nullptr);
            if (flushResult == AVERROR(EAGAIN)) {
                bool reachedEof = false;
                if (!drainDecoder(reachedEof))
                    break;
                if (reachedEof) {
                    flushAccepted = true;
                    break;
                }
                continue;
            }
            if (flushResult == AVERROR_EOF) {
                flushAccepted = true;
                break;
            }
            if (flushResult < 0)
                break;
            flushAccepted = true;
        }
        if (flushAccepted) {
            bool reachedEof = false;
            drainDecoder(reachedEof);
        }
    }

    {
        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [&] { return stopping_.load() || !waitingForFrame_; });
    }
    av_frame_free(&displayFrame);
    av_frame_free(&frame);
    avcodec_free_context(&codec);
    if (!stopping_.load())
        PostMessageW(notifyWindow_, frameMessage_ + 1, 0, 0);
}
