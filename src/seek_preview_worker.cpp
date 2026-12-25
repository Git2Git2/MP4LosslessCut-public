#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "seek_preview_worker.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/mathematics.h>
}

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <cmath>
#include <new>
#include <limits>
#include <memory>

namespace
{
    struct PreviewInterruptContext
    {
        const std::atomic_bool* stopping = nullptr;
        const std::atomic_bool* cancelActive = nullptr;
    };

    int InterruptPreviewIo(void* opaque) noexcept
    {
        const auto* context = static_cast<const PreviewInterruptContext*>(opaque);
        if (!context) return 0;
        if (context->stopping && context->stopping->load()) return 1;
        if (context->cancelActive && context->cancelActive->load())
            return 1;
        return 0;
    }

    std::string ToUtf8(const std::wstring& path)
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

    bool CopyPreviewFrame(const AVFrame* source, VideoFrame& output)
    {
        if (!source) return false;
        const auto format = static_cast<AVPixelFormat>(source->format);
        const bool planar420 = format == AV_PIX_FMT_YUV420P ||
            format == AV_PIX_FMT_YUVJ420P;
        const bool semiPlanar420 = format == AV_PIX_FMT_NV12;
        if (!planar420 && !semiPlanar420)
            return false;
        const int width = source->width;
        const int height = source->height;
        if (!IsSupportedFrameSize(width, height) || !source->data[0] ||
            !source->data[1] || (planar420 && !source->data[2]))
            return false;
        const int chromaWidth = (width + 1) / 2;
        const int chromaHeight = (height + 1) / 2;
        if (source->linesize[0] < width ||
            source->linesize[1] < (semiPlanar420 ? chromaWidth * 2 : chromaWidth) ||
            (planar420 && source->linesize[2] < chromaWidth))
            return false;

        output.width = width;
        output.height = height;
        output.fullRange = format == AV_PIX_FMT_YUVJ420P ||
            source->color_range == AVCOL_RANGE_JPEG;
        output.bt709 = source->colorspace == AVCOL_SPC_BT709 ||
            (source->colorspace == AVCOL_SPC_UNSPECIFIED && height >= 720);
        output.y.resize(static_cast<size_t>(width) * height);
        output.u.resize(static_cast<size_t>(chromaWidth) * chromaHeight);
        output.v.resize(static_cast<size_t>(chromaWidth) * chromaHeight);
        for (int row = 0; row < height; ++row)
            std::memcpy(output.y.data() + static_cast<size_t>(row) * width,
                source->data[0] + static_cast<ptrdiff_t>(row) * source->linesize[0], width);
        for (int row = 0; row < chromaHeight; ++row) {
            const auto* sourceU = source->data[1] +
                static_cast<ptrdiff_t>(row) * source->linesize[1];
            auto* destinationU = output.u.data() + static_cast<size_t>(row) * chromaWidth;
            auto* destinationV = output.v.data() + static_cast<size_t>(row) * chromaWidth;
            if (semiPlanar420) {
                for (int column = 0; column < chromaWidth; ++column) {
                    destinationU[column] = sourceU[column * 2];
                    destinationV[column] = sourceU[column * 2 + 1];
                }
            } else {
                std::memcpy(destinationU, sourceU, chromaWidth);
                std::memcpy(destinationV, source->data[2] +
                    static_cast<ptrdiff_t>(row) * source->linesize[2], chromaWidth);
            }
        }
        return true;
    }

    struct PreviewFormat
    {
        AVFormatContext* value = nullptr;
        ~PreviewFormat() { if (value) avformat_close_input(&value); }
    };
    struct PreviewCodec
    {
        AVCodecContext* value = nullptr;
        ~PreviewCodec() { avcodec_free_context(&value); }
    };

    void PostPreviewFailure(HWND window, UINT message, std::uint64_t serial,
        bool workerFailed = false) noexcept
    {
        if (!window || !message) return;
        auto* result = new (std::nothrow) SeekPreviewResult();
        if (!result) return;
        result->serial = serial;
        result->success = false;
        result->workerFailed = workerFailed;
        if (!PostMessageW(window, message, 0, reinterpret_cast<LPARAM>(result)))
            delete result;
    }

    struct PreviewHardwareState
    {
        AVPixelFormat pixelFormat = AV_PIX_FMT_NONE;
    };

    AVPixelFormat SelectPreviewHardwareFormat(AVCodecContext* context,
        const AVPixelFormat* formats)
    {
        auto* state = static_cast<PreviewHardwareState*>(context->opaque);
        if (state && formats) {
            for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format) {
                if (*format == state->pixelFormat) {
                    return *format;
                }
            }
        }
        return formats ? formats[0] : AV_PIX_FMT_NONE;
    }

    bool CopyPreviewFrameForDecoder(const AVFrame* source, AVFrame* transferFrame,
        AVPixelFormat hardwareFormat, VideoFrame& output)
    {
        if (source && source->format == hardwareFormat &&
            hardwareFormat != AV_PIX_FMT_NONE) {
            if (!transferFrame || av_hwframe_transfer_data(transferFrame, source, 0) < 0)
                return false;
            const bool copied = CopyPreviewFrame(transferFrame, output);
            av_frame_unref(transferFrame);
            return copied;
        }
        return CopyPreviewFrame(source, output);
    }
}

SeekPreviewWorker::~SeekPreviewWorker() { Stop(); }

bool SeekPreviewWorker::Start(const std::wstring& path, HWND notifyWindow,
    UINT message, std::wstring& error)
{
    Stop();
    notifyWindow_ = notifyWindow;
    message_ = message;
    stopping_.store(false);
    latestSerial_.store(0);
    cancelActive_.store(false);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_ = false;
        requestActive_ = false;
        activeTargetSeconds_ = 0.0;
    }
    try {
        worker_ = std::thread(&SeekPreviewWorker::Run, this, path);
    } catch (...) {
        error = L"シークプレビューを開始できませんでした。";
        return false;
    }
    return true;
}

void SeekPreviewWorker::Request(double seconds, std::uint64_t serial, bool interruptActive)
{
    if (stopping_.load()) return;
    const double target = (std::max)(0.0, seconds);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        requestedSeconds_ = target;
        requestedSerial_ = serial;
        pending_ = true;
        latestSerial_.store(serial);
        // A forward drag should not interrupt the current GOP decode. It can
        // finish at the current cursor and continue from there for the newest
        // request. A backward drag invalidates that cursor and requests a seek.
        if (requestActive_ &&
            (interruptActive || target < activeTargetSeconds_))
            cancelActive_.store(true);
    }
    condition_.notify_one();
}

void SeekPreviewWorker::Stop()
{
    stopping_.store(true);
    condition_.notify_all();
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    pending_ = false;
    requestActive_ = false;
    notifyWindow_ = nullptr;
    message_ = 0;
}

void SeekPreviewWorker::Run(std::wstring path) noexcept
{
    try {
        RunImpl(std::move(path));
    } catch (...) {
        if (!stopping_.load())
            PostPreviewFailure(notifyWindow_, message_, latestSerial_.load(), true);
    }
}

void SeekPreviewWorker::RunImpl(std::wstring path)
{
    bool initialized = false;
    struct InitializationGuard
    {
        bool& initialized;
        const std::atomic_bool& stopping;
        const std::atomic<std::uint64_t>& latestSerial;
        HWND window;
        UINT message;
        ~InitializationGuard()
        {
            if (!initialized && !stopping.load())
                PostPreviewFailure(window, message, latestSerial.load(), true);
        }
    } initializationGuard{ initialized, stopping_, latestSerial_, notifyWindow_, message_ };
    const std::string utf8 = ToUtf8(path);
    if (utf8.empty()) return;

    PreviewFormat format;
    format.value = avformat_alloc_context();
    if (!format.value) return;
    PreviewInterruptContext interruptContext;
    interruptContext.stopping = &stopping_;
    interruptContext.cancelActive = &cancelActive_;
    format.value->interrupt_callback.callback = InterruptPreviewIo;
    format.value->interrupt_callback.opaque = &interruptContext;
    if (avformat_open_input(&format.value, utf8.c_str(), nullptr, nullptr) < 0 ||
        stopping_.load() || avformat_find_stream_info(format.value, nullptr) < 0)
        return;

    const int videoIndex = av_find_best_stream(
        format.value, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (videoIndex < 0) return;
    AVStream* stream = format.value->streams[videoIndex];
    for (unsigned int i = 0; i < format.value->nb_streams; ++i) {
        if (format.value->streams[i] && static_cast<int>(i) != videoIndex)
            format.value->streams[i]->discard = AVDISCARD_ALL;
    }
    const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!decoder) return;

    PreviewCodec codec;
    PreviewHardwareState hardwareState;
    AVBufferRef* hardwareDevice = nullptr;
    struct HardwareDeviceCleanup
    {
        AVBufferRef*& value;
        ~HardwareDeviceCleanup() { av_buffer_unref(&value); }
    } hardwareDeviceCleanup{ hardwareDevice };
    for (int index = 0;; ++index) {
        const AVCodecHWConfig* config = avcodec_get_hw_config(decoder, index);
        if (!config) break;
        if (config->device_type == AV_HWDEVICE_TYPE_D3D11VA &&
            (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) {
            hardwareState.pixelFormat = config->pix_fmt;
            if (av_hwdevice_ctx_create(&hardwareDevice, AV_HWDEVICE_TYPE_D3D11VA,
                nullptr, nullptr, 0) < 0) {
                hardwareState.pixelFormat = AV_PIX_FMT_NONE;
                hardwareDevice = nullptr;
            }
            break;
        }
    }

    codec.value = avcodec_alloc_context3(decoder);
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    AVFrame* lastFrame = av_frame_alloc();
    AVFrame* transferFrame = av_frame_alloc();
    struct AvFrameCleanup
    {
        AVPacket*& packet;
        AVFrame*& frame;
        AVFrame*& lastFrame;
        AVFrame*& transferFrame;
        ~AvFrameCleanup()
        {
            av_packet_free(&packet);
            av_frame_free(&frame);
            av_frame_free(&lastFrame);
            av_frame_free(&transferFrame);
        }
    } avFrameCleanup{ packet, frame, lastFrame, transferFrame };
    bool decoderOpened = false;
    if (codec.value &&
        avcodec_parameters_to_context(codec.value, stream->codecpar) >= 0) {
        codec.value->pkt_timebase = stream->time_base;
        // Avoid frame-thread pipeline latency when decoding a seek preview.
        codec.value->thread_count = 0;
        codec.value->thread_type = FF_THREAD_SLICE;
        if (hardwareDevice && hardwareState.pixelFormat != AV_PIX_FMT_NONE) {
            codec.value->opaque = &hardwareState;
            codec.value->get_format = SelectPreviewHardwareFormat;
            codec.value->hw_device_ctx = av_buffer_ref(hardwareDevice);
        }
        decoderOpened = avcodec_open2(codec.value, decoder, nullptr) >= 0;
    }
    if (!decoderOpened && hardwareDevice) {
        // Hardware initialization is optional. Recreate a clean software
        // decoder when D3D11VA is unavailable for this stream or driver.
        avcodec_free_context(&codec.value);
        codec.value = avcodec_alloc_context3(decoder);
        hardwareState.pixelFormat = AV_PIX_FMT_NONE;
        if (codec.value &&
            avcodec_parameters_to_context(codec.value, stream->codecpar) >= 0) {
            codec.value->pkt_timebase = stream->time_base;
            codec.value->thread_count = 0;
            codec.value->thread_type = FF_THREAD_SLICE;
            decoderOpened = avcodec_open2(codec.value, decoder, nullptr) >= 0;
        }
    }
    if (!decoderOpened || !packet || !frame || !lastFrame || !transferFrame)
        return;
    initialized = true;
    const std::int64_t origin = stream->start_time != AV_NOPTS_VALUE
        ? stream->start_time : 0;
    const std::int64_t originUs = av_rescale_q(origin, stream->time_base, AV_TIME_BASE_Q);
    bool decoderPositionValid = false;
    std::int64_t cursorUs = 0;

    const auto finishRequest = [this]() {
        std::lock_guard<std::mutex> lock(mutex_);
        requestActive_ = false;
    };

    while (!stopping_.load()) {
        double targetSeconds = 0.0;
        std::uint64_t serial = 0;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            condition_.wait(lock, [&] { return stopping_.load() || pending_; });
            if (stopping_.load()) break;
            targetSeconds = requestedSeconds_;
            serial = requestedSerial_;
            pending_ = false;
            activeTargetSeconds_ = targetSeconds;
            requestActive_ = true;
            cancelActive_.store(false);
        }

        const long double targetWide =
            static_cast<long double>(targetSeconds) * AV_TIME_BASE;
        if (targetWide < 0.0L ||
            targetWide > static_cast<long double>(std::numeric_limits<std::int64_t>::max())) {
            PostPreviewFailure(notifyWindow_, message_, serial);
            finishRequest();
            continue;
        }
        const std::int64_t targetUs = static_cast<std::int64_t>(targetWide);
        const std::int64_t targetTimestamp = origin +
            av_rescale_q(targetUs, AV_TIME_BASE_Q, stream->time_base);
        std::int64_t lastFrameUs = cursorUs;
        bool haveLast = decoderPositionValid;

        // Reuse the decoder for nearby forward moves. Backward movement
        // and large forward jumps use the demuxer's indexed seek points.
        constexpr std::int64_t kForwardDecodeReuseLimitUs = 1500000;
        const bool largeForwardJump = decoderPositionValid &&
            targetUs > cursorUs && targetUs - cursorUs > kForwardDecodeReuseLimitUs;
        if (!decoderPositionValid || targetUs < cursorUs || largeForwardJump) {
            const int seekResult = av_seek_frame(format.value, videoIndex, targetTimestamp,
                AVSEEK_FLAG_BACKWARD);
            if (seekResult < 0) {
                if (!cancelActive_.load() && !stopping_.load())
                    PostPreviewFailure(notifyWindow_, message_, serial);
                finishRequest();
                av_packet_unref(packet);
                decoderPositionValid = false;
                continue;
            }
            avcodec_flush_buffers(codec.value);
            av_frame_unref(lastFrame);
            lastFrameUs = 0;
            haveLast = false;
            decoderPositionValid = false;
        } else if (targetUs == cursorUs && haveLast) {
            auto result = std::unique_ptr<SeekPreviewResult>(
                new (std::nothrow) SeekPreviewResult());
            const bool copied = result && CopyPreviewFrameForDecoder(lastFrame, transferFrame, hardwareState.pixelFormat, result->frame);
            if (copied) {
                result->serial = serial;
                result->seconds = static_cast<double>(cursorUs) / AV_TIME_BASE;
                result->frame.pts = lastFrame->best_effort_timestamp;
                result->frame.timestampValid = result->frame.pts != AV_NOPTS_VALUE;
                result->frame.timeBaseNum = stream->time_base.num;
                result->frame.timeBaseDen = stream->time_base.den;
                result->frame.seconds = result->seconds;
                if (!cancelActive_.load() && !stopping_.load()) {
                    SeekPreviewResult* raw = result.release();
                    if (!PostMessageW(notifyWindow_, message_, 0,
                        reinterpret_cast<LPARAM>(raw)))
                        delete raw;
                }
            }
            if (!copied && !cancelActive_.load() && !stopping_.load())
                PostPreviewFailure(notifyWindow_, message_, serial);
            finishRequest();
            continue;
        }
        bool found = false;

        int readResult = 0;
        while (!stopping_.load() && !cancelActive_.load()) {
            readResult = av_read_frame(format.value, packet);
            if (readResult < 0)
                break;
            bool stopDecode = false;
            if (packet->stream_index == videoIndex) {
                int send = avcodec_send_packet(codec.value, packet);
                while (send == AVERROR(EAGAIN) &&
                    !stopping_.load() && !cancelActive_.load()) {
                    bool drained = false;
                    while (!stopping_.load() && !cancelActive_.load()) {
                        const int pending = avcodec_receive_frame(codec.value, frame);
                        if (pending == AVERROR(EAGAIN) || pending == AVERROR_EOF)
                            break;
                        if (pending < 0) {
                            stopDecode = true;
                            break;
                        }
                        drained = true;
                        const std::int64_t pts = frame->best_effort_timestamp;
                        if (pts != AV_NOPTS_VALUE) {
                            const std::int64_t frameUs =
                                av_rescale_q(pts, stream->time_base, AV_TIME_BASE_Q) - originUs;
                            av_frame_unref(lastFrame);
                            if (av_frame_ref(lastFrame, frame) >= 0) {
                                haveLast = true;
                                lastFrameUs = frameUs;
                            }
                        }
                        av_frame_unref(frame);
                    }
                    if (stopDecode || !drained)
                        break;
                    send = avcodec_send_packet(codec.value, packet);
                }
                if (send < 0) {
                    stopDecode = true;
                } else {
                    while (!stopping_.load() && !cancelActive_.load()) {
                        const int receive = avcodec_receive_frame(codec.value, frame);
                        if (receive == AVERROR(EAGAIN) || receive == AVERROR_EOF) break;
                        if (receive < 0) { stopDecode = true; break; }
                        const std::int64_t pts = frame->best_effort_timestamp;
                        if (pts == AV_NOPTS_VALUE) {
                            av_frame_unref(frame);
                            stopDecode = true;
                            break;
                        }
                        const std::int64_t frameUs =
                            av_rescale_q(pts, stream->time_base, AV_TIME_BASE_Q) - originUs;
                        if (frameUs >= targetUs) {
                            const AVFrame* selectedFrame = frame;
                            std::int64_t selectedUs = frameUs;
                            if (haveLast &&
                                std::fabs(static_cast<long double>(lastFrameUs) - targetUs) <=
                                std::fabs(static_cast<long double>(frameUs) - targetUs)) {
                                selectedFrame = lastFrame;
                                selectedUs = lastFrameUs;
                            }
                            auto result = std::unique_ptr<SeekPreviewResult>(
                                new (std::nothrow) SeekPreviewResult());
                            const bool copied = result && CopyPreviewFrameForDecoder(selectedFrame, transferFrame, hardwareState.pixelFormat, result->frame);
                            if (copied) {
                                result->serial = serial;
                                result->seconds = static_cast<double>(selectedUs) / AV_TIME_BASE;
                                result->frame.pts = selectedFrame->best_effort_timestamp;
                                result->frame.timestampValid = result->frame.pts != AV_NOPTS_VALUE;
                                result->frame.timeBaseNum = stream->time_base.num;
                                result->frame.timeBaseDen = stream->time_base.den;
                                result->frame.seconds = result->seconds;
                                found = true;
                                if (!cancelActive_.load() && !stopping_.load()) {
                                    SeekPreviewResult* raw = result.release();
                                    if (!PostMessageW(notifyWindow_, message_, 0,
                                        reinterpret_cast<LPARAM>(raw)))
                                        delete raw;
                                }
                            }
                            // Retain the upper frame as the next forward
                            // cursor, then drain any additional frames already
                            // produced from this packet. This avoids seeking
                            // again for successive rightward drag positions.
                            av_frame_unref(lastFrame);
                            if (av_frame_ref(lastFrame, frame) >= 0) {
                                haveLast = true;
                                lastFrameUs = frameUs;
                                cursorUs = frameUs;
                                decoderPositionValid = true;
                            }
                            av_frame_unref(frame);
                            while (!stopping_.load() && !cancelActive_.load()) {
                                const int extra = avcodec_receive_frame(codec.value, frame);
                                if (extra == AVERROR(EAGAIN) || extra == AVERROR_EOF)
                                    break;
                                if (extra < 0) break;
                                const std::int64_t extraPts = frame->best_effort_timestamp;
                                if (extraPts != AV_NOPTS_VALUE) {
                                    const std::int64_t extraUs =
                                        av_rescale_q(extraPts, stream->time_base, AV_TIME_BASE_Q) - originUs;
                                    av_frame_unref(lastFrame);
                                    if (av_frame_ref(lastFrame, frame) >= 0) {
                                        haveLast = true;
                                        lastFrameUs = extraUs;
                                        cursorUs = extraUs;
                                        decoderPositionValid = true;
                                    }
                                }
                                av_frame_unref(frame);
                            }
                            stopDecode = true;
                            break;
                        }
                        av_frame_unref(lastFrame);
                        if (av_frame_ref(lastFrame, frame) >= 0) {
                            haveLast = true;
                            lastFrameUs = frameUs;
                        }
                        av_frame_unref(frame);
                    }
                }
            }
            av_packet_unref(packet);
            if (stopDecode || found) break;
        }

        const bool reachedEof = readResult == AVERROR_EOF;
        const bool readFailed = readResult < 0 && !reachedEof &&
            !stopping_.load() && !cancelActive_.load();
        if (!found && reachedEof && !stopping_.load() && !cancelActive_.load()) {
            int flush = avcodec_send_packet(codec.value, nullptr);
            while (flush == AVERROR(EAGAIN) &&
                !stopping_.load() && !cancelActive_.load()) {
                bool drained = false;
                while (!stopping_.load() && !cancelActive_.load()) {
                    const int pending = avcodec_receive_frame(codec.value, frame);
                    if (pending == AVERROR(EAGAIN) || pending == AVERROR_EOF)
                        break;
                    if (pending < 0) break;
                    drained = true;
                    const std::int64_t pts = frame->best_effort_timestamp;
                    if (pts != AV_NOPTS_VALUE) {
                        const std::int64_t frameUs =
                            av_rescale_q(pts, stream->time_base, AV_TIME_BASE_Q) - originUs;
                        av_frame_unref(lastFrame);
                        if (av_frame_ref(lastFrame, frame) >= 0) {
                            haveLast = true;
                            lastFrameUs = frameUs;
                        }
                    }
                    av_frame_unref(frame);
                }
                if (!drained) break;
                flush = avcodec_send_packet(codec.value, nullptr);
            }
            if (flush >= 0 || flush == AVERROR_EOF) {
                while (!stopping_.load() && !cancelActive_.load()) {
                    const int receive = avcodec_receive_frame(codec.value, frame);
                    if (receive == AVERROR(EAGAIN) || receive == AVERROR_EOF)
                        break;
                    if (receive < 0) break;
                    const std::int64_t pts = frame->best_effort_timestamp;
                    if (pts != AV_NOPTS_VALUE) {
                        const std::int64_t frameUs =
                            av_rescale_q(pts, stream->time_base, AV_TIME_BASE_Q) - originUs;
                        if (frameUs >= targetUs) {
                            const AVFrame* selectedFrame = frame;
                            std::int64_t selectedUs = frameUs;
                            if (haveLast &&
                                std::fabs(static_cast<long double>(lastFrameUs) - targetUs) <=
                                std::fabs(static_cast<long double>(frameUs) - targetUs)) {
                                selectedFrame = lastFrame;
                                selectedUs = lastFrameUs;
                            }
                            auto result = std::unique_ptr<SeekPreviewResult>(
                                new (std::nothrow) SeekPreviewResult());
                            const bool copied = result && CopyPreviewFrameForDecoder(selectedFrame, transferFrame, hardwareState.pixelFormat, result->frame);
                            if (copied) {
                                result->serial = serial;
                                result->seconds = static_cast<double>(selectedUs) / AV_TIME_BASE;
                                result->frame.pts = selectedFrame->best_effort_timestamp;
                                result->frame.timestampValid = result->frame.pts != AV_NOPTS_VALUE;
                                result->frame.timeBaseNum = stream->time_base.num;
                                result->frame.timeBaseDen = stream->time_base.den;
                                result->frame.seconds = result->seconds;
                                if (!cancelActive_.load()) {
                                    SeekPreviewResult* raw = result.release();
                                    if (!PostMessageW(notifyWindow_, message_, 0,
                                        reinterpret_cast<LPARAM>(raw)))
                                        delete raw;
                                }
                                found = true;
                            }
                            av_frame_unref(lastFrame);
                            if (av_frame_ref(lastFrame, frame) >= 0) {
                                haveLast = true;
                                lastFrameUs = frameUs;
                                cursorUs = frameUs;
                                decoderPositionValid = true;
                            }
                            av_frame_unref(frame);
                            break;
                        }
                        av_frame_unref(lastFrame);
                        if (av_frame_ref(lastFrame, frame) >= 0) {
                            haveLast = true;
                            lastFrameUs = frameUs;
                        }
                    }
                    av_frame_unref(frame);
                }
            }
        }

        if (!found && reachedEof && !readFailed && haveLast &&
            !stopping_.load() && !cancelActive_.load() &&
            latestSerial_.load() == serial) {
            auto result = std::unique_ptr<SeekPreviewResult>(
                new (std::nothrow) SeekPreviewResult());
            const bool copied = result && CopyPreviewFrameForDecoder(lastFrame, transferFrame, hardwareState.pixelFormat, result->frame);
            if (copied) {
                const std::int64_t pts = lastFrame->best_effort_timestamp;
                result->serial = serial;
                result->seconds = pts == AV_NOPTS_VALUE ? targetSeconds :
                    static_cast<double>(lastFrameUs) / AV_TIME_BASE;
                result->frame.pts = pts;
                result->frame.timestampValid = pts != AV_NOPTS_VALUE;
                result->frame.timeBaseNum = stream->time_base.num;
                result->frame.timeBaseDen = stream->time_base.den;
                result->frame.seconds = result->seconds;
                SeekPreviewResult* raw = result.release();
                if (!PostMessageW(notifyWindow_, message_, 0, reinterpret_cast<LPARAM>(raw)))
                    delete raw;
                found = true;
            }
        }
        if (!found && !cancelActive_.load() && !stopping_.load() &&
            latestSerial_.load() == serial)
            PostPreviewFailure(notifyWindow_, message_, serial);
        if (cancelActive_.load() || readFailed)
            decoderPositionValid = false;
        finishRequest();
    }

}
