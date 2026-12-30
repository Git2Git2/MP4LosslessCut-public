#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "seek_preview_worker.h"
#include "decoder_session.h"
#include "decoder_frame_loop.h"
#include "d3d11_device.h"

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
        bool sharedDevice = false;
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
    UINT message, VideoRenderer* renderer, std::wstring& error)
{
    Stop();
    notifyWindow_ = notifyWindow;
    message_ = message;
    renderer_ = renderer;
    stopping_.store(false);
    latestSerial_.store(0);
    cancelActive_.store(false);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_ = false;
        requestActive_ = false;
        waitingForPresentation_ = false;
        waitingPresentationSerial_ = 0;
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
    condition_.notify_all();
}

void SeekPreviewWorker::AcknowledgeFrame(std::uint64_t serial)
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (waitingForPresentation_ && waitingPresentationSerial_ == serial)
            waitingForPresentation_ = false;
    }
    condition_.notify_all();
}

void SeekPreviewWorker::Stop()
{
    stopping_.store(true);
    condition_.notify_all();
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    pending_ = false;
    requestActive_ = false;
    waitingForPresentation_ = false;
    waitingPresentationSerial_ = 0;
    renderer_ = nullptr;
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
    // The interrupt context must outlive AVFormatContext, which retains its pointer.
    PreviewInterruptContext interruptContext;
    DecoderSession format;
    interruptContext.stopping = &stopping_;
    interruptContext.cancelActive = &cancelActive_;
    if (format.Open(path, AVIOInterruptCB{ InterruptPreviewIo, &interruptContext }) < 0 ||
        stopping_.load() || format.FindStreamInfo() < 0)
        return;

    const int videoIndex = av_find_best_stream(
        format.Get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (videoIndex < 0) return;
    AVStream* stream = format.Get()->streams[videoIndex];
    for (unsigned int i = 0; i < format.Get()->nb_streams; ++i) {
        if (format.Get()->streams[i] && static_cast<int>(i) != videoIndex)
            format.Get()->streams[i]->discard = AVDISCARD_ALL;
    }
    const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!decoder) return;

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
            hardwareDevice = CreateSharedD3D11Device(renderer_);
            hardwareState.sharedDevice = hardwareDevice != nullptr;
            if (!hardwareDevice &&
                av_hwdevice_ctx_create(&hardwareDevice, AV_HWDEVICE_TYPE_D3D11VA,
                    nullptr, nullptr, 0) < 0) {
                hardwareState.pixelFormat = AV_PIX_FMT_NONE;
                hardwareDevice = nullptr;
            }
            break;
        }
    }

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
    if (format.PrepareDecoder(stream, decoder) >= 0) {
        AVCodecContext* codec = format.GetDecoder();
        // Avoid frame-thread pipeline latency when decoding a seek preview.
        codec->thread_count = 2;
        codec->thread_type = FF_THREAD_SLICE;
        if (hardwareDevice && hardwareState.pixelFormat != AV_PIX_FMT_NONE) {
            codec->opaque = &hardwareState;
            codec->get_format = SelectPreviewHardwareFormat;
            codec->hw_device_ctx = av_buffer_ref(hardwareDevice);
        }
        decoderOpened = format.OpenDecoder() >= 0;
    }
    if (!decoderOpened && hardwareDevice) {
        // Hardware initialization is optional. Recreate a clean software
        // decoder when D3D11VA is unavailable for this stream or driver.
        if (format.PrepareDecoder(stream, decoder) >= 0) {
            hardwareState.pixelFormat = AV_PIX_FMT_NONE;
            AVCodecContext* codec = format.GetDecoder();
            codec->thread_count = 2;
            codec->thread_type = FF_THREAD_SLICE;
            decoderOpened = format.OpenDecoder() >= 0;
        }
    }
    if (!decoderOpened || !packet || !frame || !lastFrame || !transferFrame)
        return;
    AVCodecContext* codec = format.GetDecoder();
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
        const auto publishSelectedFrame = [&](const AVFrame* selectedFrame,
            std::int64_t selectedUs) -> bool {
            auto result = std::unique_ptr<SeekPreviewResult>(
                new (std::nothrow) SeekPreviewResult());
            if (!result) return false;
            const auto* hwFrames = selectedFrame && selectedFrame->hw_frames_ctx
                ? reinterpret_cast<const AVHWFramesContext*>(
                    selectedFrame->hw_frames_ctx->data) : nullptr;
            const bool gpuFrame = hardwareState.sharedDevice &&
                selectedFrame && selectedFrame->format == hardwareState.pixelFormat &&
                selectedFrame->format == AV_PIX_FMT_D3D11 &&
                selectedFrame->data[0] && hwFrames &&
                hwFrames->sw_format == AV_PIX_FMT_NV12 &&
                IsSupportedFrameSize(selectedFrame->width, selectedFrame->height) &&
                !(selectedFrame->width & 1) && !(selectedFrame->height & 1);
            if (gpuFrame) {
                AVFrame* held = av_frame_alloc();
                if (!held || av_frame_ref(held, selectedFrame) < 0) {
                    av_frame_free(&held);
                    return false;
                }
                result->gpuFrame = std::shared_ptr<AVFrame>(held,
                    [](AVFrame* value) { av_frame_free(&value); });
                result->frame.width = selectedFrame->width;
                result->frame.height = selectedFrame->height;
                result->frame.fullRange = selectedFrame->color_range == AVCOL_RANGE_JPEG;
                result->frame.bt709 = selectedFrame->colorspace == AVCOL_SPC_BT709 ||
                    (selectedFrame->colorspace == AVCOL_SPC_UNSPECIFIED &&
                        selectedFrame->height >= 720);
            } else if (selectedFrame &&
                (selectedFrame->format == AV_PIX_FMT_YUV420P ||
                    selectedFrame->format == AV_PIX_FMT_YUVJ420P) &&
                IsSupportedFrameSize(selectedFrame->width, selectedFrame->height) &&
                selectedFrame->data[0] && selectedFrame->data[1] &&
                selectedFrame->data[2] &&
                selectedFrame->linesize[0] >= selectedFrame->width &&
                selectedFrame->linesize[1] >= (selectedFrame->width + 1) / 2 &&
                selectedFrame->linesize[2] >= (selectedFrame->width + 1) / 2) {
                AVFrame* held = av_frame_alloc();
                if (!held || av_frame_ref(held, selectedFrame) < 0) {
                    av_frame_free(&held);
                    return false;
                }
                result->cpuFrame = std::shared_ptr<AVFrame>(held,
                    [](AVFrame* value) { av_frame_free(&value); });
                result->frame.width = selectedFrame->width;
                result->frame.height = selectedFrame->height;
                result->frame.fullRange =
                    selectedFrame->format == AV_PIX_FMT_YUVJ420P ||
                    selectedFrame->color_range == AVCOL_RANGE_JPEG;
                result->frame.bt709 =
                    selectedFrame->colorspace == AVCOL_SPC_BT709 ||
                    (selectedFrame->colorspace == AVCOL_SPC_UNSPECIFIED &&
                        selectedFrame->height >= 720);
            } else if (!CopyPreviewFrameForDecoder(
                selectedFrame, transferFrame, hardwareState.pixelFormat, result->frame)) {
                return false;
            }
            result->serial = serial;
            result->seconds = static_cast<double>(selectedUs) / AV_TIME_BASE;
            result->frame.pts = selectedFrame->best_effort_timestamp;
            result->frame.timestampValid = result->frame.pts != AV_NOPTS_VALUE;
            result->frame.timeBaseNum = stream->time_base.num;
            result->frame.timeBaseDen = stream->time_base.den;
            result->frame.seconds = result->seconds;
            if (cancelActive_.load() || stopping_.load())
                return true;
            SeekPreviewResult* raw = result.release();
            const bool awaitingPresentation =
                static_cast<bool>(raw->gpuFrame) || static_cast<bool>(raw->cpuFrame);
            if (awaitingPresentation) {
                std::lock_guard<std::mutex> lock(mutex_);
                waitingForPresentation_ = true;
                waitingPresentationSerial_ = serial;
            }
            if (!PostMessageW(notifyWindow_, message_, 0,
                reinterpret_cast<LPARAM>(raw))) {
                delete raw;
                if (awaitingPresentation) AcknowledgeFrame(serial);
                return false;
            }
            if (awaitingPresentation) {
                std::unique_lock<std::mutex> lock(mutex_);
                condition_.wait(lock, [&] {
                    return stopping_.load() || cancelActive_.load() ||
                        !waitingForPresentation_;
                });
                waitingForPresentation_ = false;
            }
            return true;
        };
        std::int64_t lastFrameUs = cursorUs;
        bool haveLast = decoderPositionValid;

        // Reuse the decoder for nearby forward moves. Backward movement
        // and large forward jumps use the demuxer's indexed seek points.
        constexpr std::int64_t kForwardDecodeReuseLimitUs = 1500000;
        const bool largeForwardJump = decoderPositionValid &&
            targetUs > cursorUs && targetUs - cursorUs > kForwardDecodeReuseLimitUs;
        if (!decoderPositionValid || targetUs < cursorUs || largeForwardJump) {
            const int seekResult = format.SeekFrame(videoIndex, targetTimestamp, AVSEEK_FLAG_BACKWARD);
            if (seekResult < 0) {
                if (!cancelActive_.load() && !stopping_.load())
                    PostPreviewFailure(notifyWindow_, message_, serial);
                finishRequest();
                av_packet_unref(packet);
                decoderPositionValid = false;
                continue;
            }
            format.FlushDecoderBuffers();
            av_frame_unref(lastFrame);
            lastFrameUs = 0;
            haveLast = false;
            decoderPositionValid = false;
        } else if (targetUs == cursorUs && haveLast) {
            const bool published = publishSelectedFrame(lastFrame, cursorUs);
            if (!published && !cancelActive_.load() && !stopping_.load())
                PostPreviewFailure(notifyWindow_, message_, serial);
            finishRequest();
            continue;
        }
        bool found = false;
        bool stopDecode = false;
        bool frameProcessingFailed = false;
        const auto publishFrame = [&](const AVFrame* selectedFrame,
            std::int64_t selectedUs) -> bool {
            return publishSelectedFrame(selectedFrame, selectedUs);
        };
        // One frame callback handles ordinary output and frames drained to
        // recover from send_packet(EAGAIN), keeping selection behavior identical.
        const auto processFrame = [&](AVFrame* decoded) -> bool {
            const std::int64_t pts = decoded->best_effort_timestamp;
            if (pts == AV_NOPTS_VALUE) {
                frameProcessingFailed = true;
                stopDecode = true;
                return false;
            }
            const std::int64_t frameUs =
                av_rescale_q(pts, stream->time_base, AV_TIME_BASE_Q) - originUs;
            if (!found && frameUs >= targetUs) {
                const AVFrame* selectedFrame = decoded;
                std::int64_t selectedUs = frameUs;
                if (haveLast &&
                    std::fabs(static_cast<long double>(lastFrameUs) - targetUs) <=
                    std::fabs(static_cast<long double>(frameUs) - targetUs)) {
                    selectedFrame = lastFrame;
                    selectedUs = lastFrameUs;
                }
                if (!publishFrame(selectedFrame, selectedUs)) {
                    frameProcessingFailed = true;
                    stopDecode = true;
                    return false;
                }
                found = true;
            }
            av_frame_unref(lastFrame);
            if (av_frame_ref(lastFrame, decoded) < 0) {
                frameProcessingFailed = true;
                stopDecode = true;
                return false;
            }
            haveLast = true;
            lastFrameUs = frameUs;
            if (found) {
                cursorUs = frameUs;
                decoderPositionValid = true;
            }
            return true;
        };

        const auto packetLoop = DecodeVideoPackets(format.Get(), videoIndex,
            codec, packet, frame,
            [&] { return stopping_.load() || cancelActive_.load(); },
            [&] { return stopDecode || found; }, processFrame);
        if (packetLoop.decoderFailure)
            stopDecode = true;

        const bool reachedEof =
            packetLoop.status == VideoPacketLoopStatus::EndOfFile;
        const bool readFailed = packetLoop.status == VideoPacketLoopStatus::Failed &&
            !packetLoop.decoderFailure &&
            !stopping_.load() && !cancelActive_.load();
        if (!found && reachedEof && !stopDecode &&
            !stopping_.load() && !cancelActive_.load()) {
            const auto flushed = FlushDecoder(codec, frame,
                [&] { return stopping_.load() || cancelActive_.load(); },
                processFrame);
            if (flushed.status == DecoderLoopStatus::Failed)
                frameProcessingFailed = true;
        }
        if (frameProcessingFailed)
            stopDecode = true;

        if (!found && reachedEof && !readFailed && haveLast &&
            !stopping_.load() && !cancelActive_.load() &&
            latestSerial_.load() == serial) {
            if (publishSelectedFrame(lastFrame, lastFrameUs))
                found = true;
        }
        if (!found && !cancelActive_.load() && !stopping_.load() &&
            latestSerial_.load() == serial)
            PostPreviewFailure(notifyWindow_, message_, serial);
        if (cancelActive_.load() || readFailed)
            decoderPositionValid = false;
        finishRequest();
    }

}
