#include "boundary_search.h"

#include "access_unit_inspector.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
}

#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace
{
    constexpr std::size_t kMaximumPacketsToInspect = 50000;

    struct InterruptState
    {
        const std::atomic_bool* cancelled = nullptr;
    };

    int InterruptCallback(void* opaque)
    {
        const auto* state = static_cast<const InterruptState*>(opaque);
        return state && state->cancelled && state->cancelled->load() ? 1 : 0;
    }

    struct FormatOwner
    {
        AVFormatContext* context = nullptr;
        ~FormatOwner()
        {
            if (context)
                avformat_close_input(&context);
        }
    };

    struct PacketOwner
    {
        AVPacket* packet = av_packet_alloc();
        ~PacketOwner()
        {
            av_packet_free(&packet);
        }
    };

    bool ToUtf8(const std::wstring& value, std::string& output)
    {
        if (value.empty())
            return false;
        const int required = WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, value.c_str(),
            static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
        if (required <= 0)
            return false;
        std::vector<char> buffer(static_cast<std::size_t>(required));
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.c_str(),
            static_cast<int>(value.size()), buffer.data(), required,
            nullptr, nullptr) != required)
            return false;
        output.assign(buffer.begin(), buffer.end());
        return true;
    }

    bool IsSupportedBoundaryCodec(AVCodecID codecId)
    {
        return codecId == AV_CODEC_ID_H264 || codecId == AV_CODEC_ID_HEVC;
    }
}

bool IsValidBoundaryInterval(
    const BoundaryPoint& start,
    const BoundaryPoint& end)
{
    if (!start.valid || !end.valid ||
        start.timeBase.num <= 0 || start.timeBase.den <= 0 ||
        end.timeBase.num <= 0 || end.timeBase.den <= 0)
        return false;

    return av_compare_ts(start.pts, start.timeBase, end.pts, end.timeBase) < 0;
}

BoundarySearchResult FindSafeBoundary(
    const std::wstring& path,
    double requestedSeconds,
    BoundarySearchDirection direction,
    const std::atomic_bool& cancelled)
{
    BoundarySearchResult result;
    if (cancelled.load())
    {
        result.error = L"境界検索はキャンセルされました。";
        return result;
    }

    if (!std::isfinite(requestedSeconds) || requestedSeconds < 0.0 ||
        requestedSeconds > static_cast<double>(std::numeric_limits<std::int64_t>::max()) /
            AV_TIME_BASE)
    {
        result.error = L"指定された再生位置が不正です。";
        return result;
    }

    std::string utf8Path;
    if (!ToUtf8(path, utf8Path))
    {
        result.error = L"ファイルパスをUTF-8に変換できません。";
        return result;
    }

    InterruptState interruptState{ &cancelled };
    FormatOwner format;
    format.context = avformat_alloc_context();
    if (!format.context)
    {
        result.error = L"FFmpegのメモリ確保に失敗しました。";
        return result;
    }
    format.context->interrupt_callback.callback = InterruptCallback;
    format.context->interrupt_callback.opaque = &interruptState;

    int errorCode = avformat_open_input(
        &format.context, utf8Path.c_str(), nullptr, nullptr);
    if (errorCode < 0)
    {
        result.error = cancelled.load()
            ? L"境界検索はキャンセルされました。"
            : L"境界検索用にMP4を開けませんでした。";
        return result;
    }

    errorCode = avformat_find_stream_info(format.context, nullptr);
    if (errorCode < 0)
    {
        result.error = cancelled.load()
            ? L"境界検索はキャンセルされました。"
            : L"境界検索用のストリーム情報を取得できませんでした。";
        return result;
    }

    if (cancelled.load())
    {
        result.error = L"境界検索はキャンセルされました。";
        return result;
    }

    const int videoIndex = av_find_best_stream(
        format.context, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (videoIndex < 0 ||
        static_cast<unsigned int>(videoIndex) >= format.context->nb_streams)
    {
        result.error = L"映像トラックが見つかりません。";
        return result;
    }

    AVStream* videoStream = format.context->streams[videoIndex];
    if (!videoStream || !videoStream->codecpar ||
        !IsSupportedBoundaryCodec(videoStream->codecpar->codec_id))
    {
        result.error = L"境界検索に対応していない映像コーデックです。";
        return result;
    }

    if (videoStream->time_base.num <= 0 || videoStream->time_base.den <= 0)
    {
        result.error = L"映像トラックの時間単位が不正です。";
        return result;
    }

    std::int64_t originUs = format.context->start_time;
    if (originUs == AV_NOPTS_VALUE)
    {
        originUs = videoStream->start_time != AV_NOPTS_VALUE
            ? av_rescale_q(videoStream->start_time, videoStream->time_base, AV_TIME_BASE_Q)
            : 0;
    }

    const long double targetUsWide =
        static_cast<long double>(originUs) +
        static_cast<long double>(requestedSeconds) * AV_TIME_BASE;
    if (targetUsWide > static_cast<long double>(std::numeric_limits<std::int64_t>::max()) ||
        targetUsWide < static_cast<long double>(std::numeric_limits<std::int64_t>::min()))
    {
        result.error = L"指定された再生位置が範囲外です。";
        return result;
    }

    const std::int64_t targetUs =
        static_cast<std::int64_t>(std::llround(targetUsWide));
    const std::int64_t targetTimestamp =
        av_rescale_q(targetUs, AV_TIME_BASE_Q, videoStream->time_base);

    if (targetTimestamp == AV_NOPTS_VALUE ||
        av_seek_frame(format.context, videoIndex, targetTimestamp,
            AVSEEK_FLAG_BACKWARD) < 0)
    {
        result.error = cancelled.load()
            ? L"境界検索はキャンセルされました。"
            : L"指定位置付近のキーフレームへ移動できませんでした。";
        return result;
    }

    PacketOwner packet;
    if (!packet.packet)
    {
        result.error = L"境界検索用パケットを確保できませんでした。";
        return result;
    }

    bool reachedEnd = false;
    bool foundKeyAfterTarget = false;
    bool havePreviousKeyTimestamp = false;
    bool haveSafeBoundary = false;
    std::int64_t previousKeyTimestampUs = 0;
    BoundaryPoint lastSafeBoundary;

    for (std::size_t inspectedPackets = 0;
        inspectedPackets < kMaximumPacketsToInspect; ++inspectedPackets)
    {
        if (cancelled.load())
        {
            result.error = L"境界検索はキャンセルされました。";
            return result;
        }

        errorCode = av_read_frame(format.context, packet.packet);
        if (errorCode == AVERROR_EOF)
        {
            reachedEnd = true;
            break;
        }
        if (errorCode < 0)
        {
            result.error = cancelled.load()
                ? L"境界検索はキャンセルされました。"
                : L"境界候補の読み込み中にエラーが発生しました。";
            return result;
        }

        if (packet.packet->stream_index == videoIndex &&
            (packet.packet->flags & AV_PKT_FLAG_KEY) != 0)
        {
            if (packet.packet->pts == AV_NOPTS_VALUE)
            {
                av_packet_unref(packet.packet);
                result.error = L"キーフレーム候補の表示時刻を確認できないため、安全に判定できません。";
                return result;
            }

            const std::int64_t candidateUs = av_rescale_q(
                packet.packet->pts, videoStream->time_base, AV_TIME_BASE_Q);
            if (candidateUs == AV_NOPTS_VALUE)
            {
                av_packet_unref(packet.packet);
                result.error = L"キーフレーム候補の時刻を変換できません。";
                return result;
            }
            if (havePreviousKeyTimestamp && candidateUs <= previousKeyTimestampUs)
            {
                av_packet_unref(packet.packet);
                result.error = L"キーフレーム候補の表示時刻が単調増加していません。";
                return result;
            }
            havePreviousKeyTimestamp = true;
            previousKeyTimestampUs = candidateUs;

            if (direction == BoundarySearchDirection::AtOrBefore &&
                candidateUs > targetUs)
            {
                foundKeyAfterTarget = true;
                av_packet_unref(packet.packet);
                break;
            }

            if (direction == BoundarySearchDirection::AtOrAfter &&
                candidateUs < targetUs)
            {
                av_packet_unref(packet.packet);
                continue;
            }

            const AccessUnitInspection inspection =
                InspectMp4VideoPacket(videoStream->codecpar, packet.packet);

            if (inspection.valid && inspection.singleAccessUnit &&
                inspection.approvedIdr)
            {
                BoundaryPoint point;
                point.valid = true;
                point.pts = packet.packet->pts;
                point.timeBase = videoStream->time_base;
                point.seconds = static_cast<double>(
                    (static_cast<long double>(candidateUs) - originUs) /
                    static_cast<long double>(AV_TIME_BASE));

                if (point.seconds < 0.0)
                {
                    av_packet_unref(packet.packet);
                    result.error = L"ファイル開始位置より前の境界候補は使用できません。";
                    return result;
                }

                if (direction == BoundarySearchDirection::AtOrAfter)
                {
                    result.success = true;
                    result.point = point;
                    av_packet_unref(packet.packet);
                    return result;
                }

                lastSafeBoundary = point;
                haveSafeBoundary = true;
            }
        }

        av_packet_unref(packet.packet);
    }

    if (!reachedEnd && !foundKeyAfterTarget)
    {
        result.error = L"境界検索の上限に達したため、最後の安全な境界を確定できませんでした。";
        return result;
    }

    if (direction == BoundarySearchDirection::AtOrBefore && haveSafeBoundary)
    {
        result.success = true;
        result.point = lastSafeBoundary;
        return result;
    }

    result.error = direction == BoundarySearchDirection::AtOrAfter
        ? L"指定位置以降に安全なIDR境界が見つかりませんでした。"
        : L"指定位置以前に安全なIDR境界が見つかりませんでした。";
    return result;
}
