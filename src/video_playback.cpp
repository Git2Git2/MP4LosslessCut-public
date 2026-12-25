#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "video_playback.h"
#include "video_renderer.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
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
    int InterruptVideoIo(void* opaque) noexcept
    {
        const auto* stopping = static_cast<const std::atomic_bool*>(opaque);
        return stopping && stopping->load() ? 1 : 0;
    }

    std::string ToUtf8Path(const std::wstring& path)
    {
        const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            path.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (size <= 1) return {};
        std::string result(static_cast<size_t>(size), '\0');
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            path.c_str(), -1, result.data(), size, nullptr, nullptr)) return {};
        result.pop_back();
        return result;
    }

    void LockD3D11(void* opaque)
    {
        static_cast<std::recursive_mutex*>(opaque)->lock();
    }

    void UnlockD3D11(void* opaque)
    {
        static_cast<std::recursive_mutex*>(opaque)->unlock();
    }

    AVBufferRef* CreateSharedD3D11Device(VideoRenderer* renderer)
    {
        if (!renderer || !renderer->D3D11VideoSupportEnabled() ||
            !renderer->D3D11Device())
            return nullptr;
        AVBufferRef* reference = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (!reference) return nullptr;
        auto* deviceContext = reinterpret_cast<AVHWDeviceContext*>(reference->data);
        auto* d3dContext = static_cast<AVD3D11VADeviceContext*>(deviceContext->hwctx);
        ID3D11Device* device = renderer->D3D11Device();
        device->AddRef();
        d3dContext->device = device;
        d3dContext->lock = LockD3D11;
        d3dContext->unlock = UnlockD3D11;
        d3dContext->lock_ctx = &renderer->D3D11Mutex();
        d3dContext->BindFlags |= D3D11_BIND_SHADER_RESOURCE;
        if (av_hwdevice_ctx_init(reference) < 0) {
            av_buffer_unref(&reference);
            return nullptr;
        }
        return reference;
    }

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

bool VideoPlayback::Start(const std::wstring& path, HWND notifyWindow, UINT frameMessage,
    const std::atomic<double>* audioClock,
    const std::atomic_bool* audioClockActive, double startSeconds,
    PlaybackStartGate* startGate, VideoRenderer* renderer, std::wstring& error)
{
    Stop();
    std::string utf8 = ToUtf8Path(path);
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
        framePresentationFailed_ = false;
    }
    try {
        worker_ = std::thread(&VideoPlayback::Run, this, std::move(utf8), startSeconds, renderer);
    } catch (...) {
        stopping_.store(true);
        error = L"映像再生スレッドを開始できません。";
        return false;
    }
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

void VideoPlayback::Run(std::string utf8Path, double startSeconds, VideoRenderer* renderer)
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

    AVFormatContext* format = avformat_alloc_context();
    if (!format) return;
    format->interrupt_callback.callback = InterruptVideoIo;
    format->interrupt_callback.opaque = &stopping_;
    int result = avformat_open_input(&format, utf8Path.c_str(), nullptr, nullptr);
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
    for (unsigned int i = 0; i < format->nb_streams; ++i) {
        if (format->streams[i] && static_cast<int>(i) != streamIndex)
            format->streams[i]->discard = AVDISCARD_ALL;
    }
    const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    AVCodecContext* codec = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    AVBufferRef* sharedD3D11Device = nullptr;
    bool codecOpened = false;
    if (decoder && renderer &&
        (stream->codecpar->codec_id == AV_CODEC_ID_H264 ||
            stream->codecpar->codec_id == AV_CODEC_ID_HEVC) &&
        HasD3D11DecoderConfig(decoder))
        sharedD3D11Device = CreateSharedD3D11Device(renderer);

    if (decoder && sharedD3D11Device) {
        codec = avcodec_alloc_context3(decoder);
        if (codec && avcodec_parameters_to_context(codec, stream->codecpar) >= 0) {
            codec->pkt_timebase = stream->time_base;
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
        if (codec && avcodec_parameters_to_context(codec, stream->codecpar) >= 0) {
            codec->pkt_timebase = stream->time_base;
            if (avcodec_open2(codec, decoder, nullptr) >= 0)
                codecOpened = true;
        }
    }
    av_buffer_unref(&sharedD3D11Device);
    if (!codecOpened || !codec || !packet || !frame) {
        av_frame_free(&frame); av_packet_free(&packet); avcodec_free_context(&codec);
        avformat_close_input(&format); return;
    }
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
        output.timestampValid = pts != AV_NOPTS_VALUE && stream->time_base.num > 0 && stream->time_base.den > 0;
        if (output.timestampValid) {
            output.pts = pts;
            output.timeBaseNum = stream->time_base.num;
            output.timeBaseDen = stream->time_base.den;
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
            while (startGate_ && !stopping_.load() && !startGate_->released.load())
                Sleep(2);
            if (stopping_.load()) return false;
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
            condition_.wait_for(lock, std::chrono::milliseconds(5),
                [&] { return stopping_.load() || paused_; });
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

        std::unique_lock<std::mutex> lock(mutex_);
        condition_.wait(lock, [&] { return stopping_.load() || !waitingForFrame_; });
        const bool presented = !framePresentationFailed_;
        framePresentationFailed_ = false;
        return !stopping_.load() && presented;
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
        result = av_read_frame(format, packet);
        if (result < 0)
            break;

        if (packet->stream_index == streamIndex) {
            bool packetAccepted = false;
            while (!stopping_.load() && !packetAccepted) {
                result = avcodec_send_packet(codec, packet);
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
        av_packet_unref(packet);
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

    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&codec);
    avformat_close_input(&format);
    if (!stopping_.load())
        PostMessageW(notifyWindow_, frameMessage_ + 1, 0, 0);
}
