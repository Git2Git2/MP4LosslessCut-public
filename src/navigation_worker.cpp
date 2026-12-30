#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "navigation_worker.h"
#include "decoder_session.h"
#include "decoder_frame_loop.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
}

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <memory>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <utility>

namespace
{
    int InterruptAvio(void* opaque) noexcept
    {
        const auto* cancelled = static_cast<std::atomic_bool*>(opaque);
        return cancelled && cancelled->load() ? 1 : 0;
    }

    std::wstring AvError(int code)
    {
        char buffer[AV_ERROR_MAX_STRING_SIZE]{};
        av_strerror(code, buffer, sizeof(buffer));
        std::wstring value;
        for (const char* p = buffer; *p; ++p)
            value.push_back(static_cast<unsigned char>(*p));
        return value;
    }

    bool CopyDecodedFrame(const AVFrame* source, VideoFrame& output)
    {
        const auto format = static_cast<AVPixelFormat>(source->format);
        if (format != AV_PIX_FMT_YUV420P && format != AV_PIX_FMT_YUVJ420P)
            return false;
        const int width = source->width, height = source->height;
        if (!IsSupportedFrameSize(width, height) ||
            !source->data[0] || !source->data[1] || !source->data[2])
            return false;
        const int chromaWidth = (width + 1) / 2;
        const int chromaHeight = (height + 1) / 2;
        if (source->linesize[0] < width ||
            source->linesize[1] < chromaWidth || source->linesize[2] < chromaWidth)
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
            std::memcpy(output.u.data() + static_cast<size_t>(row) * chromaWidth,
                source->data[1] + static_cast<ptrdiff_t>(row) * source->linesize[1], chromaWidth);
            std::memcpy(output.v.data() + static_cast<size_t>(row) * chromaWidth,
                source->data[2] + static_cast<ptrdiff_t>(row) * source->linesize[2], chromaWidth);
        }
        return true;
    }

    bool HoldDecodedFrame(const AVFrame* source, VideoFrame& metadata,
        std::shared_ptr<AVFrame>& held)
    {
        if (!source) return false;
        const auto format = static_cast<AVPixelFormat>(source->format);
        const int width = source->width;
        const int height = source->height;
        const int chromaWidth = (width + 1) / 2;
        if ((format != AV_PIX_FMT_YUV420P && format != AV_PIX_FMT_YUVJ420P) ||
            !IsSupportedFrameSize(width, height) ||
            !source->data[0] || !source->data[1] || !source->data[2] ||
            source->linesize[0] < width ||
            source->linesize[1] < chromaWidth ||
            source->linesize[2] < chromaWidth)
            return false;

        AVFrame* copy = av_frame_alloc();
        if (!copy || av_frame_ref(copy, source) < 0) {
            av_frame_free(&copy);
            return false;
        }
        held = std::shared_ptr<AVFrame>(copy,
            [](AVFrame* value) { av_frame_free(&value); });
        metadata.width = width;
        metadata.height = height;
        metadata.fullRange = format == AV_PIX_FMT_YUVJ420P ||
            source->color_range == AVCOL_RANGE_JPEG;
        metadata.bt709 = source->colorspace == AVCOL_SPC_BT709 ||
            (source->colorspace == AVCOL_SPC_UNSPECIFIED && height >= 720);
        return true;
    }

    struct PacketOwner {
        AVPacket* value = av_packet_alloc();
        ~PacketOwner() { av_packet_free(&value); }
    };
    struct FrameOwner {
        AVFrame* value = nullptr;
        ~FrameOwner() { av_frame_free(&value); }
    };

}

NavigationWorker::NavigationWorker() = default;

NavigationWorker::~NavigationWorker()
{
    CancelAndJoin();
}

void NavigationWorker::AcknowledgeResult(std::uint64_t requestId) noexcept
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (awaitingAck_ && awaitingAckId_ == requestId)
            awaitingAck_ = false;
    }
    condition_.notify_all();
}

void NavigationWorker::CancelAndJoin()
{
    cancelled_.store(true);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopRequested_ = true;
        requestPending_ = false;
        awaitingAck_ = false;
    }
    condition_.notify_all();
    if (worker_.joinable())
        worker_.join();
    sessionReady_.store(false);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopRequested_ = false;
        awaitingAckId_ = 0;
    }
}

bool NavigationWorker::Start(const std::wstring& path, double currentSeconds,
    NavigationKind kind, HWND notifyWindow, UINT completedMessage,
    std::uint64_t generation, std::wstring& error)
{
    error.clear();
    const auto setStartError = [&error](const wchar_t* message) noexcept {
        try { error = message; } catch (...) {}
    };

    std::unique_ptr<NavigationResult> result(new (std::nothrow) NavigationResult());
    if (!result) {
        setStartError(L"フレーム移動用のメモリを確保できませんでした。");
        return false;
    }
    result->generation = generation;

    if (worker_.joinable() && !workerRunning_.load())
        worker_.join();

    try {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!worker_.joinable()) {
            cancelled_.store(false);
            stopRequested_ = false;
            requestPending_ = false;
            awaitingAck_ = false;
            workerRunning_.store(true);
            try {
                worker_ = std::thread(&NavigationWorker::Run, this);
            } catch (...) {
                workerRunning_.store(false);
                throw;
            }
        }
        Request request;
        request.path = path;
        request.currentSeconds = currentSeconds;
        request.kind = kind;
        request.notifyWindow = notifyWindow;
        request.completedMessage = completedMessage;
        request.generation = generation;
        request.requestId = nextRequestId_++;
        request.result = std::move(result);
        pendingRequest_ = std::move(request);
        requestPending_ = true;
    } catch (...) {
        setStartError(L"フレーム移動スレッドまたは要求を開始できませんでした。");
        return false;
    }
    condition_.notify_all();
    return true;
}

void NavigationWorker::Run() noexcept
{
    try {
        PacketOwner packet;
        FrameOwner frame;
        frame.value = av_frame_alloc();
        auto freeFrame = [](AVFrame* value) { av_frame_free(&value); };
        std::unique_ptr<AVFrame, void(*)(AVFrame*)> lastFrame(nullptr, freeFrame);
        for (;;) {
            Request request;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                condition_.wait(lock, [&] {
                    return stopRequested_ || requestPending_;
                });
                if (stopRequested_)
                    break;
                request = std::move(pendingRequest_);
                requestPending_ = false;
            }

            std::unique_ptr<NavigationResult> result;
            try {
                result = ProcessRequest(std::move(request), packet.value, frame.value, lastFrame);
            } catch (...) {
                sessionReady_.store(false);
                format_.reset();
                result.reset(new (std::nothrow) NavigationResult());
                if (result) {
                    result->generation = request.generation;
                    result->requestId = request.requestId;
                    result->internalError = true;
                }
            }
            if (!result || cancelled_.load())
                continue;

            result->requestId = request.requestId;
            NavigationResult* posted = result.release();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                awaitingAck_ = true;
                awaitingAckId_ = request.requestId;
            }
            if (!PostMessageW(request.notifyWindow, request.completedMessage, 0,
                reinterpret_cast<LPARAM>(posted))) {
                delete posted;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    awaitingAck_ = false;
                    stopRequested_ = true;
                }
                condition_.notify_all();
                break;
            }

            std::unique_lock<std::mutex> lock(mutex_);
            condition_.wait(lock, [&] {
                return stopRequested_ ||
                    (!awaitingAck_ && awaitingAckId_ == request.requestId);
            });
            if (stopRequested_)
                break;

            // Release the idle decoder session only after the UI has finished
            // consuming the result. A new request cancels the timeout.
            const auto idleDeadline = std::chrono::steady_clock::now() +
                std::chrono::seconds(5);
            const bool interrupted = condition_.wait_until(lock, idleDeadline, [&] {
                return stopRequested_ || requestPending_;
            });
            if (!interrupted) {
                if (packet.value) av_packet_unref(packet.value);
                if (frame.value) av_frame_unref(frame.value);
                lastFrame.reset();
                format_.reset();
                sessionPath_.clear();
                cursorValid_ = false;
                cursorUs_ = 0;
                sessionReady_.store(false);
            }
            if (stopRequested_)
                break;
        }
    } catch (...) {
        sessionReady_.store(false);
        format_.reset();
    }
    sessionReady_.store(false);
    cursorValid_ = false;
    format_.reset();
    workerRunning_.store(false);
}

std::unique_ptr<NavigationResult> NavigationWorker::ProcessRequest(Request request, AVPacket* packet, AVFrame* frame,
    std::unique_ptr<AVFrame, void(*)(AVFrame*)>& lastFrame)
{
    std::unique_ptr<NavigationResult> result = std::move(request.result);
    if (!result)
        return nullptr;
    struct BufferReset {
        AVPacket* packet;
        AVFrame* frame;
        AVFrame* last;
        ~BufferReset() {
            if (packet) av_packet_unref(packet);
            if (frame) av_frame_unref(frame);
            if (last) av_frame_unref(last);
        }
    } reset{packet, frame, lastFrame.get()};
    result->generation = request.generation;
    const std::wstring& path = request.path;
    const double currentSeconds = request.currentSeconds;
    const NavigationKind kind = request.kind;

    try {

    const auto fail = [&](const std::wstring& message) {
        result->success = false;
        result->error = message;
    };

    {
        if (!format_ || (format_->Get() && sessionPath_ != path)) {
            format_.reset();
            cursorValid_ = false;
            sessionReady_.store(false);
            format_ = std::make_unique<DecoderSession>();
            sessionPath_ = path;
        }
        DecoderSession& format = *format_;
        int code = 0;
        if (!format.Get()) {
            code = format.Open(path, AVIOInterruptCB{ InterruptAvio, &cancelled_ });
            if (code < 0) {
                fail(L"フレーム移動用に動画を開けません: " + AvError(code));
            } else if ((code = format.FindStreamInfo()) < 0) {
                fail(L"動画情報を読み取れません: " + AvError(code));
            } else {
                sessionReady_.store(true);
            }
        }
        if (!result->error.empty()) {
            // Opening or probing failed; discard this session after the request.
        } else if (cancelled_.load()) {
            fail(L"フレーム移動はキャンセルされました。");
        } else {
            const int videoIndex = av_find_best_stream(
                format.Get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            if (videoIndex < 0) {
                fail(L"映像ストリームが見つかりません。");
            } else {
                AVStream* stream = format.Get()->streams[videoIndex];
                for (unsigned int i = 0; i < format.Get()->nb_streams; ++i) {
                    if (format.Get()->streams[i] && static_cast<int>(i) != videoIndex)
                        format.Get()->streams[i]->discard = AVDISCARD_ALL;
                }
                const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
                const bool previousDirection =
                    kind == NavigationKind::PreviousFrame ||
                    kind == NavigationKind::PreviousKeyframe;
                if (kind == NavigationKind::LastFrame || previousDirection)
                    if (!lastFrame) lastFrame.reset(av_frame_alloc());
                bool decoderReady = format.GetDecoder() != nullptr;
                if (!decoder && result->error.empty()) {
                    fail(L"この映像コーデックのデコーダーがありません。");
                } else if (!decoderReady && decoder &&
                    format.PrepareDecoder(stream, decoder) >= 0) {
                    format.GetDecoder()->thread_count = 1;
                    decoderReady = format.OpenDecoder() >= 0;
                }
                if (result->error.empty() && (!packet || !frame ||
                    ((kind == NavigationKind::LastFrame || previousDirection) &&
                        !lastFrame) || !decoderReady)) {
                    fail(L"フレーム移動用デコーダーを初期化できません。");
                }
                if (result->error.empty()) {
                    AVCodecContext* codec = format.GetDecoder();
                        bool& cursorValid = cursorValid_;
                        std::int64_t& cursorUs = cursorUs_;
                        const std::int64_t origin = stream->start_time != AV_NOPTS_VALUE
                            ? stream->start_time : 0;
                        const long double targetWide =
                            static_cast<long double>(currentSeconds) * AV_TIME_BASE;
                        if (!std::isfinite(currentSeconds) || currentSeconds < 0.0 ||
                            targetWide > static_cast<long double>(
                                std::numeric_limits<std::int64_t>::max())) {
                            fail(L"現在位置の時刻が不正です。");
                        } else {
                            const std::int64_t targetUs =
                                static_cast<std::int64_t>(std::llround(targetWide));
                            const std::int64_t targetOffset = av_rescale_q(
                                targetUs, AV_TIME_BASE_Q, stream->time_base);
                            if (targetOffset > 0 &&
                                origin > std::numeric_limits<std::int64_t>::max() - targetOffset) {
                                fail(L"現在位置の時刻が範囲外です。");
                            } else {
                            const std::int64_t targetTimestamp = origin + targetOffset;
                            std::int64_t seekTimestamp = targetTimestamp;
                            if (kind == NavigationKind::LastFrame) {
                                std::int64_t durationTicks = 0;
                                if (stream->duration != AV_NOPTS_VALUE && stream->duration > 0)
                                    durationTicks = stream->duration;
                                if (durationTicks <= 0 ||
                                    origin > std::numeric_limits<std::int64_t>::max() - durationTicks) {
                                    fail(L"映像ストリームの長さを確認できないため最終フレームへ移動できません。");
                                } else {
                                    seekTimestamp = origin + durationTicks;
                                }
                            }
                            // Start previous navigation two seconds before the target.
                            // This gives long MP4 indexes with coarse/late seek points
                            // enough preroll to decode frames preceding the target.
                            // The normal path remains a single backward seek and scan.
                            if (previousDirection) {
                                const std::int64_t prerollTicks = std::max<std::int64_t>(
                                    2, av_rescale_q(2, AVRational{ 1, 1 }, stream->time_base));
                                seekTimestamp = targetTimestamp <
                                    std::numeric_limits<std::int64_t>::min() + prerollTicks
                                    ? std::numeric_limits<std::int64_t>::min()
                                    : targetTimestamp - prerollTicks;
                            }
                            const bool forward = kind == NavigationKind::NextFrame ||
                                kind == NavigationKind::NextKeyframe;
                            const bool reuse = forward && cursorValid && cursorUs >= 0 &&
                                targetUs >= cursorUs && targetUs - cursorUs <= 1500000;
                            if (!result->error.empty()) {
                                // A required timestamp (notably stream duration for
                                // last-frame navigation) was unavailable.
                            } else if (!reuse && format.SeekFrame(videoIndex, seekTimestamp, AVSEEK_FLAG_BACKWARD) < 0) {
                                fail(L"現在位置付近へ移動できませんでした。");
                            } else {
                                if (!reuse) {
                                    format.FlushDecoderBuffers();
                                    cursorValid = true;
                                    cursorUs = std::numeric_limits<std::int64_t>::min();
                                }
                                bool stopAfterPacket = false;
                                bool selected = false;
                                std::int64_t selectedUs = 0;
                                const std::int64_t originUs = av_rescale_q(
                                    origin, stream->time_base, AV_TIME_BASE_Q);
                                auto inspectFrame = [&](AVFrame* decoded) -> bool {
                                    if (cancelled_.load()) return false;
                                    const std::int64_t pts = decoded->best_effort_timestamp;
                                    if (pts == AV_NOPTS_VALUE) {
                                        fail(L"映像フレームの表示時刻を確認できないため移動できません。");
                                        return false;
                                    }
                                    const std::int64_t absoluteUs = av_rescale_q(
                                        pts, stream->time_base, AV_TIME_BASE_Q);
                                    const std::int64_t frameUs = absoluteUs - originUs;
                                    if (cursorUs != std::numeric_limits<std::int64_t>::min() && frameUs <= cursorUs) cursorValid = false;
                                    cursorUs = frameUs;
                                    const bool decodedKeyframe =
                                        (decoded->flags & AV_FRAME_FLAG_KEY) != 0;
                                    const bool eligible = IsNavigationFrameCandidate(
                                        kind, frameUs, targetUs, decodedKeyframe);
                                    const bool previous =
                                        kind == NavigationKind::PreviousFrame ||
                                        kind == NavigationKind::PreviousKeyframe;

                                    if (kind == NavigationKind::LastFrame) {
                                        av_frame_unref(lastFrame.get());
                                        if (av_frame_ref(lastFrame.get(), decoded) < 0) {
                                            fail(L"最終フレームを保持できませんでした。");
                                            return false;
                                        }
                                        selectedUs = frameUs;
                                        result->frame.pts = pts;
                                        selected = true;
                                        return true;
                                    }
                                    if (previous) {
                                        if (stopAfterPacket) return true;
                                        if (IsNavigationScanPastTarget(kind, frameUs, targetUs)) { stopAfterPacket = true; return true; }
                                        if (eligible) {
                                            av_frame_unref(lastFrame.get());
                                            if (av_frame_ref(lastFrame.get(), decoded) < 0) {
                                                fail(L"選択フレームを保持できませんでした。");
                                                return false;
                                            }
                                            selectedUs = frameUs;
                                            result->frame.pts = pts;
                                            selected = true;
                                        }
                                        return true;
                                    }
                                    if (!previous && eligible && !selected) {
                                        if (!HoldDecodedFrame(decoded, result->frame, result->avFrame) &&
                                            !CopyDecodedFrame(decoded, result->frame)) {
                                            fail(L"選択フレームの画素形式には対応していません。");
                                            return false;
                                        }
                                        selectedUs = frameUs;
                                        result->frame.pts = pts;
                                        selected = true;
                                        stopAfterPacket = true;
                                        return true;
                                    }
                                    return true;
                                };

                                const auto packetLoop = DecodeVideoPackets(format.Get(),
                                    videoIndex, codec, packet, frame,
                                    [&] { return cancelled_.load(); },
                                    [&] { return stopAfterPacket; }, inspectFrame);
                                if (packetLoop.status == VideoPacketLoopStatus::EndOfFile || cancelled_.load() || !result->error.empty()) cursorValid = false;
                                if (packetLoop.decoderFailure) {
                                    fail(packetLoop.error == AVERROR(EAGAIN)
                                        ? L"映像デコーダーの処理順序を確認できません。"
                                        : L"映像パケットまたはフレームのデコードに失敗しました。");
                                } else if (packetLoop.status == VideoPacketLoopStatus::Failed) {
                                    fail(L"映像パケットの読み込みに失敗しました。");
                                }

                                if (!cancelled_.load() &&
                                    packetLoop.status == VideoPacketLoopStatus::EndOfFile) {
                                    const auto flushed = FlushDecoder(codec, frame,
                                        [&] { return cancelled_.load(); }, inspectFrame);
                                    if (flushed.status == DecoderLoopStatus::Failed &&
                                        result->error.empty()) {
                                        fail(L"映像デコーダーの終了処理に失敗しました。");
                                    }
                                }

                                if (!cancelled_.load() && selected && result->error.empty() &&
                                    (kind == NavigationKind::LastFrame || previousDirection) &&
                                    !HoldDecodedFrame(lastFrame.get(), result->frame, result->avFrame) &&
                                    !CopyDecodedFrame(lastFrame.get(), result->frame)) {
                                    fail(kind == NavigationKind::LastFrame
                                        ? L"最終フレームの画素形式には対応していません。"
                                        : L"選択フレームの画素形式には対応していません。");
                                }

                                // A later frame from the same packet cannot be replayed.
                                // Reuse only when the displayed frame is also the decode cursor.
                                if (forward && (!selected || selectedUs != cursorUs))
                                    cursorValid = false;
                                if (cancelled_.load()) {
                                    fail(L"フレーム移動はキャンセルされました。");
                                } else if (!selected) {
                                    if (result->error.empty()) {
                                        fail(kind == NavigationKind::NextFrame ||
                                            kind == NavigationKind::NextKeyframe
                                            ? L"次の該当フレームがありません。"
                                            : L"前の該当フレームがありません。");
                                    }
                                } else if (result->error.empty()) {
                                    result->success = true;
                                    result->seconds = static_cast<double>(selectedUs) / static_cast<double>(AV_TIME_BASE);
                                    result->frame.timestampValid = result->frame.pts != AV_NOPTS_VALUE;
                                    result->frame.timeBaseNum = stream->time_base.num;
                                    result->frame.timeBaseDen = stream->time_base.den;
                                    result->frame.seconds = result->seconds;
                                }
                            }
                            }
                        }
                    }
            }
        }
    }


    } catch (...) {
        result->success = false;
        result->internalError = true;
        format_.reset();
        sessionReady_.store(false);
    }

    if (!result->success || cancelled_.load()) {
        cursorValid_ = false;
        format_.reset();
        sessionReady_.store(false);
    }
    if (cancelled_.load())
        return nullptr;
    if (format_ && format_->Get())
        sessionReady_.store(true);
    return result;
}
