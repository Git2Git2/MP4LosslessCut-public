#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "navigation_worker.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
}

#include <algorithm>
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

    int OpenInputInterruptible(AVFormatContext** context, const char* path,
        std::atomic_bool* cancelled)
    {
        *context = avformat_alloc_context();
        if (!*context)
            return AVERROR(ENOMEM);
        (*context)->interrupt_callback.callback = InterruptAvio;
        (*context)->interrupt_callback.opaque = cancelled;
        return avformat_open_input(context, path, nullptr, nullptr);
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

    struct FormatOwner {
        AVFormatContext* value = nullptr;
        ~FormatOwner() { if (value) avformat_close_input(&value); }
    };
    struct CodecOwner {
        AVCodecContext* value = nullptr;
        ~CodecOwner() { avcodec_free_context(&value); }
    };
    struct PacketOwner {
        AVPacket* value = av_packet_alloc();
        ~PacketOwner() { av_packet_free(&value); }
    };
    struct FrameOwner {
        AVFrame* value = nullptr;
        ~FrameOwner() { av_frame_free(&value); }
    };

}

NavigationWorker::~NavigationWorker()
{
    CancelAndJoin();
}

void NavigationWorker::CancelAndJoin()
{
    cancelled_.store(true);
    if (worker_.joinable())
        worker_.join();
}

bool NavigationWorker::Start(const std::wstring& path, double currentSeconds,
    NavigationKind kind, HWND notifyWindow, UINT completedMessage,
    std::uint64_t generation, std::wstring& error)
{
    CancelAndJoin();
    error.clear();
    const auto setStartError = [&error](const wchar_t* message) noexcept {
        try {
            error = message;
        } catch (...) {
        }
    };

    std::unique_ptr<NavigationResult> result;
    try {
        result.reset(new (std::nothrow) NavigationResult());
    } catch (...) {
        setStartError(L"フレーム移動用のメモリを確保できませんでした。");
        return false;
    }
    if (!result) {
        setStartError(L"フレーム移動用のメモリを確保できませんでした。");
        return false;
    }

    result->generation = generation;
    cancelled_.store(false);
    try {
        worker_ = std::thread(&NavigationWorker::Run, this, std::move(result),
            path, currentSeconds, kind, notifyWindow, completedMessage, generation);
    } catch (...) {
        setStartError(L"フレーム移動スレッドを開始できませんでした。");
        return false;
    }
    return true;
}

void NavigationWorker::Run(std::unique_ptr<NavigationResult> result,
    std::wstring path, double currentSeconds, NavigationKind kind,
    HWND notifyWindow, UINT completedMessage, std::uint64_t generation)
{
    try {

    const auto fail = [&](const std::wstring& message) {
        result->success = false;
        result->error = message;
    };

    const std::string utf8 = ToUtf8Path(path);
    if (utf8.empty()) {
        fail(L"動画ファイルのパスを変換できません。");
    } else {
        FormatOwner format;
        int code = OpenInputInterruptible(&format.value, utf8.c_str(), &cancelled_);
        if (code < 0) {
            fail(L"フレーム移動用に動画を開けません: " + AvError(code));
        } else if ((code = avformat_find_stream_info(format.value, nullptr)) < 0) {
            fail(L"動画情報を読み取れません: " + AvError(code));
        } else if (cancelled_.load()) {
            fail(L"フレーム移動はキャンセルされました。");
        } else {
            const int videoIndex = av_find_best_stream(
                format.value, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            if (videoIndex < 0) {
                fail(L"映像ストリームが見つかりません。");
            } else {
                AVStream* stream = format.value->streams[videoIndex];
                for (unsigned int i = 0; i < format.value->nb_streams; ++i) {
                    if (format.value->streams[i] && static_cast<int>(i) != videoIndex)
                        format.value->streams[i]->discard = AVDISCARD_ALL;
                }
                const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
                CodecOwner codec;
                PacketOwner packet;
                FrameOwner frame;
                FrameOwner lastFrame;
                frame.value = av_frame_alloc();
                if (kind == NavigationKind::LastFrame)
                    lastFrame.value = av_frame_alloc();
                if (!decoder) {
                    fail(L"この映像コーデックのデコーダーがありません。");
                } else {
                    codec.value = avcodec_alloc_context3(decoder);
                    if (!codec.value || !packet.value || !frame.value ||
                        (kind == NavigationKind::LastFrame && !lastFrame.value) ||
                        avcodec_parameters_to_context(codec.value, stream->codecpar) < 0 ||
                        avcodec_open2(codec.value, decoder, nullptr) < 0) {
                        fail(L"フレーム移動用デコーダーを初期化できません。");
                    } else {
                        codec.value->pkt_timebase = stream->time_base;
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
                            const bool previousDirection =
                                kind == NavigationKind::PreviousFrame ||
                                kind == NavigationKind::PreviousKeyframe;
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
                            if (!result->error.empty()) {
                                // A required timestamp (notably stream duration for
                                // last-frame navigation) was unavailable.
                            } else if (av_seek_frame(format.value, videoIndex, seekTimestamp,
                                AVSEEK_FLAG_BACKWARD) < 0) {
                                fail(L"現在位置付近へ移動できませんでした。");
                            } else {
                                avcodec_flush_buffers(codec.value);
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
                                    const bool decodedKeyframe =
                                        (decoded->flags & AV_FRAME_FLAG_KEY) != 0;
                                    const bool eligible = IsNavigationFrameCandidate(
                                        kind, frameUs, targetUs, decodedKeyframe);
                                    const bool previous =
                                        kind == NavigationKind::PreviousFrame ||
                                        kind == NavigationKind::PreviousKeyframe;

                                    if (kind == NavigationKind::LastFrame) {
                                        av_frame_unref(lastFrame.value);
                                        if (av_frame_ref(lastFrame.value, decoded) < 0) {
                                            fail(L"最終フレームを保持できませんでした。");
                                            return false;
                                        }
                                        selectedUs = frameUs;
                                        result->frame.pts = pts;
                                        selected = true;
                                        return true;
                                    }
                                    if (previous) {
                                        if (IsNavigationScanPastTarget(kind, frameUs, targetUs))
                                            return false;
                                        if (eligible) {
                                            if (!CopyDecodedFrame(decoded, result->frame)) {
                                                fail(L"選択フレームの画素形式には対応していません。");
                                                return false;
                                            }
                                            selectedUs = frameUs;
                                            result->frame.pts = pts;
                                            selected = true;
                                        }
                                        return true;
                                    }
                                    if (!previous && eligible) {
                                        if (!CopyDecodedFrame(decoded, result->frame)) {
                                            fail(L"選択フレームの画素形式には対応していません。");
                                            return false;
                                        }
                                        selectedUs = frameUs;
                                        result->frame.pts = pts;
                                        selected = true;
                                        return false;
                                    }
                                    return true;
                                };

                                bool stopDecoding = false;
                                while (!cancelled_.load() && !stopDecoding &&
                                    (code = av_read_frame(format.value, packet.value)) >= 0) {
                                    if (packet.value->stream_index == videoIndex) {
                                        const int send = avcodec_send_packet(codec.value, packet.value);
                                        if (send == AVERROR(EAGAIN)) {
                                            // Every accepted packet is drained below before the
                                            // next packet is submitted. EAGAIN here would mean
                                            // the decoder still has pending output; dropping this
                                            // compressed packet could silently skip a frame.
                                            fail(L"映像デコーダーの処理順序を確認できません。");
                                            stopDecoding = true;
                                        } else if (send < 0) {
                                            fail(L"映像パケットをデコーダーへ渡せませんでした。");
                                            stopDecoding = true;
                                        } else {
                                            while (!cancelled_.load()) {
                                                const int receive = avcodec_receive_frame(
                                                    codec.value, frame.value);
                                                if (receive == AVERROR(EAGAIN) ||
                                                    receive == AVERROR_EOF) break;
                                                if (receive < 0) {
                                                    fail(L"映像フレームのデコードに失敗しました。");
                                                    stopDecoding = true;
                                                    break;
                                                }
                                                const bool keepGoing = inspectFrame(frame.value);
                                                av_frame_unref(frame.value);
                                                if (!keepGoing) {
                                                    stopDecoding = true;
                                                    break;
                                                }
                                            }
                                        }
                                    }
                                    av_packet_unref(packet.value);
                                }

                                if (!cancelled_.load() && !stopDecoding &&
                                    code == AVERROR_EOF) {
                                    const int flush = avcodec_send_packet(codec.value, nullptr);
                                    if (flush >= 0 || flush == AVERROR_EOF) {
                                        while (!cancelled_.load()) {
                                            const int receive = avcodec_receive_frame(
                                                codec.value, frame.value);
                                            if (receive == AVERROR_EOF ||
                                                receive == AVERROR(EAGAIN)) break;
                                            if (receive < 0) {
                                                fail(L"映像デコーダーの終了処理に失敗しました。");
                                                break;
                                            }
                                            if (!inspectFrame(frame.value)) break;
                                            av_frame_unref(frame.value);
                                        }
                                    } else if (result->error.empty()) {
                                        fail(L"映像デコーダーを終了できませんでした。");
                                    }
                                } else if (code < 0 && code != AVERROR_EOF &&
                                    !stopDecoding && result->error.empty()) {
                                    fail(L"映像パケットの読み込みに失敗しました。");
                                }

                                if (!cancelled_.load() && kind == NavigationKind::LastFrame &&
                                    selected && result->error.empty() &&
                                    !CopyDecodedFrame(lastFrame.value, result->frame)) {
                                    fail(L"最終フレームの画素形式には対応していません。");
                                }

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
    }

    } catch (...) {
        result->success = false;
        result->internalError = true;
    }

    if (cancelled_.load()) return;
    NavigationResult* posted = result.release();
    if (!PostMessageW(notifyWindow, completedMessage, 0,
        reinterpret_cast<LPARAM>(posted)))
        delete posted;
}
